#!/usr/bin/env python3
"""Deterministic regressions for device loss in the Metal completion path.

The harness compiles the real first-failure/completion state machine
(src/nmplugin/nvmtl_completion.h) against a fake backend. No GPU, WindowServer,
EFI or Vulkan device is touched: the fake returns the same codes the RADV-backed
submit layer returns (0 success, -1 submission failure, -2 device lost).
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "nvmtl_completion.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

/* What nvmtl_vk_submit_begin/finish return. -2 is the device-loss answer from
   vkQueueSubmit / vkWaitForFences (VK_ERROR_DEVICE_LOST, or a disabled backend). */
typedef struct {
    int next_result;
    int submissions;
    nvmtl_cb_state first;
} fake_backend;

static int fake_submit(fake_backend *b) {
    b->submissions++;
    if (!b->next_result) return 0;
    int fault = b->next_result == -2 ? NVMTL_CB_FAULT_LOST : NVMTL_CB_FAULT_SUBMIT;
    int vk = b->next_result == -2 ? NVMTL_VK_ERROR_DEVICE_LOST : NVMTL_VK_ERROR_UNKNOWN;
    (void)nvmtl_cb_note_fault(&b->first, fault, vk, "vkQueueSubmit");
    return b->next_result;
}

static void test_device_loss_traces_to_metal_error(void) {
    fake_backend b = { -2, 0, {0} };
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    CHECK(fake_submit(&b) == -2);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, b.first.vk_result, b.first.detail) == 1);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
    char cause[320]; nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "VK_ERROR_DEVICE_LOST") != NULL);
    CHECK(strstr(cause, "VkResult -4") != NULL);
    CHECK(strstr(cause, "vkQueueSubmit") != NULL);
    CHECK(strstr(cause, "first failure retained") != NULL);
}

static void test_duplicate_completion_and_callback(void) {
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    /* The synchronous pump and the async worker may both finalize. One wins. */
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == NVMTL_CB_FINALIZE_ERROR);
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_COMPLETED) == NVMTL_CB_FINALIZE_DUPLICATE);
    CHECK(nvmtl_cb_outcome_of(&cb) == NVMTL_CB_OUTCOME_ERROR);
    /* The completed-handler list is taken once, so a duplicate completion does not run it twice. */
    CHECK(nvmtl_cb_take_callbacks(&cb) == 1);
    CHECK(nvmtl_cb_take_callbacks(&cb) == 0);
    /* A handler added after completion is late, not appended to a list that will never run. */
    CHECK(nvmtl_cb_late_handler(&cb, 0) == 0);
    CHECK(nvmtl_cb_late_handler(&cb, 1) == 1);
    CHECK(atomic_load(&cb.late_callbacks) == 1u);
}

/* A fault accepted before finalize forces ERROR even when the finish path still believes it succeeded. */
static void test_fault_wins_serialization_point(void) {
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "vkQueueSubmit") == 1);
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_COMPLETED) == NVMTL_CB_FINALIZE_ERROR);
    CHECK(nvmtl_cb_outcome_of(&cb) == NVMTL_CB_OUTCOME_ERROR);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
}

/* Faults that arrive after the completion transition are refused: outcome and first cause do not change. */
static void test_late_fault_after_finalize_does_not_mutate(void) {
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    char before[320], after[320];

    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_COMPLETED) == NVMTL_CB_FINALIZE_COMPLETED);
    nvmtl_cb_cause(&cb, before, sizeof before);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "late vkWaitForFences") == 0);
    CHECK(nvmtl_cb_outcome_of(&cb) == NVMTL_CB_OUTCOME_COMPLETED);
    CHECK(nvmtl_cb_recorded(&cb) == 0);
    nvmtl_cb_cause(&cb, after, sizeof after);
    CHECK(strcmp(before, after) == 0);
    CHECK(strstr(after, "no failure recorded") != NULL);

    /* An already-failed buffer keeps its first cause too. */
    nvmtl_cb_state_init(&cb);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_ENCODING, 0, "sample positions refused") == 1);
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == NVMTL_CB_FINALIZE_ERROR);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "late vkQueueSubmit") == 0);
    nvmtl_cb_cause(&cb, after, sizeof after);
    CHECK(strstr(after, "sample positions refused") != NULL);
    CHECK(strstr(after, "VK_ERROR_DEVICE_LOST") == NULL);
    CHECK(nvmtl_cb_outcome_of(&cb) == NVMTL_CB_OUTCOME_ERROR);
}

/*
 * The race the review found: finalize read recorded==0, then a fault was accepted, then finalize published
 * COMPLETED. note_fault and finalize now share one lock, so over many simultaneous starts the invariant is exact:
 * a note_fault return of 1 forces finalize to return ERROR, and a finalize return of COMPLETED means no fault was
 * accepted. Late faults after the transition are refused as well.
 */
#define RACE_STRESS_ROUNDS 100000
#define RACE_CONTROLLED_ROUNDS 200

/* A small sense-reversing barrier (Darwin does not expose pthread_barrier_t under strict C11). */
typedef struct {
    atomic_int count, generation;
    int parties;
} test_barrier;

static void test_barrier_init(test_barrier *b, int parties) {
    atomic_init(&b->count, 0);
    atomic_init(&b->generation, 0);
    b->parties = parties;
}

static void test_barrier_wait(test_barrier *b) {
    int gen = atomic_load_explicit(&b->generation, memory_order_acquire);
    if (atomic_fetch_add_explicit(&b->count, 1, memory_order_acq_rel) + 1 == b->parties) {
        atomic_store_explicit(&b->count, 0, memory_order_release);
        atomic_fetch_add_explicit(&b->generation, 1, memory_order_release);
    } else {
        while (atomic_load_explicit(&b->generation, memory_order_acquire) == gen) sched_yield();
    }
}

typedef struct {
    nvmtl_cb_state *state;
    test_barrier *start, *done;
    atomic_int *stop, *delay_side;   /* 0 = simultaneous stress, 1 = note delays, 2 = finalize delays */
    int note_ret, finalize_ret;
} race_ctx;

static void race_delay(void) {
    for (int i = 0; i < 1000; i++) sched_yield();
}

static void *race_note_thread(void *arg) {
    race_ctx *c = arg;
    for (;;) {
        test_barrier_wait(c->start);
        if (atomic_load(c->stop)) break;
        if (atomic_load(c->delay_side) == 1) race_delay();
        c->note_ret = nvmtl_cb_note_fault(c->state, NVMTL_CB_FAULT_LOST,
                                          NVMTL_VK_ERROR_DEVICE_LOST, "vkWaitForFences");
        test_barrier_wait(c->done);
    }
    return NULL;
}

static void *race_finalize_thread(void *arg) {
    race_ctx *c = arg;
    for (;;) {
        test_barrier_wait(c->start);
        if (atomic_load(c->stop)) break;
        if (atomic_load(c->delay_side) == 2) race_delay();
        c->finalize_ret = nvmtl_cb_finalize(c->state, NVMTL_CB_OUTCOME_COMPLETED);
        test_barrier_wait(c->done);
    }
    return NULL;
}

/* Check the one invariant that the review's race violated. */
static void race_check_invariant(const race_ctx *note, const race_ctx *fin, nvmtl_cb_state *state) {
    if (note->note_ret == 1) {
        CHECK(fin->finalize_ret == NVMTL_CB_FINALIZE_ERROR);
        CHECK(nvmtl_cb_outcome_of(state) == NVMTL_CB_OUTCOME_ERROR);
        CHECK(nvmtl_cb_metal_code(state) == NVMTL_CB_METAL_DEVICE_REMOVED);
    } else {
        CHECK(fin->finalize_ret == NVMTL_CB_FINALIZE_COMPLETED);
        CHECK(nvmtl_cb_outcome_of(state) == NVMTL_CB_OUTCOME_COMPLETED);
        CHECK(nvmtl_cb_recorded(state) == 0);
    }
}

static void test_concurrent_note_vs_finalize(void) {
    nvmtl_cb_state state;
    test_barrier start, done;
    atomic_int stop, delay_side;
    race_ctx note = { &state, &start, &done, &stop, &delay_side, 0, 0 };
    race_ctx fin  = { &state, &start, &done, &stop, &delay_side, 0, 0 };
    pthread_t nt, ft;
    int fault_first = 0, finish_first = 0;

    atomic_init(&stop, 0);
    atomic_init(&delay_side, 0);
    test_barrier_init(&start, 3);
    test_barrier_init(&done, 3);
    CHECK(pthread_create(&nt, NULL, race_note_thread, &note) == 0);
    CHECK(pthread_create(&ft, NULL, race_finalize_thread, &fin) == 0);

    /* Phase 1: both threads leave the barrier together and race freely. This is the schedule that exposed
       finalize reading recorded==0 before a fault was accepted. */
    for (int r = 0; r < RACE_STRESS_ROUNDS; r++) {
        nvmtl_cb_state_init(&state);
        note.note_ret = 0;
        fin.finalize_ret = NVMTL_CB_FINALIZE_DUPLICATE;
        atomic_store(&delay_side, 0);
        test_barrier_wait(&start);
        test_barrier_wait(&done);
        race_check_invariant(&note, &fin, &state);
    }

    /* Phase 2: controlled interleavings. The alternating delay forces each order without trusting the scheduler,
       proving the fault-first outcome is ERROR and the finalize-first outcome refuses the late fault. */
    for (int r = 0; r < RACE_CONTROLLED_ROUNDS; r++) {
        for (int side = 1; side <= 2; side++) {
            nvmtl_cb_state_init(&state);
            note.note_ret = 0;
            fin.finalize_ret = NVMTL_CB_FINALIZE_DUPLICATE;
            atomic_store(&delay_side, side);
            test_barrier_wait(&start);
            test_barrier_wait(&done);
            race_check_invariant(&note, &fin, &state);
            if (side == 1) {   /* note delayed: finalize wins, the late fault is refused */
                CHECK(note.note_ret == 0);
                CHECK(fin.finalize_ret == NVMTL_CB_FINALIZE_COMPLETED);
                finish_first++;
            } else {           /* finalize delayed: the fault wins and forces ERROR */
                CHECK(note.note_ret == 1);
                CHECK(fin.finalize_ret == NVMTL_CB_FINALIZE_ERROR);
                fault_first++;
            }
        }
    }
    CHECK(fault_first == RACE_CONTROLLED_ROUNDS);
    CHECK(finish_first == RACE_CONTROLLED_ROUNDS);

    atomic_store(&stop, 1);
    test_barrier_wait(&start);   /* release the workers so they observe stop */
    pthread_join(nt, NULL);
    pthread_join(ft, NULL);
}

static void test_subsequent_submissions_keep_first_cause(void) {
    fake_backend b = { -2, 0, {0} };
    nvmtl_cb_state first_cb, later_cb; nvmtl_cb_state_init(&first_cb); nvmtl_cb_state_init(&later_cb);
    CHECK(fake_submit(&b) == -2);
    CHECK(nvmtl_cb_note_fault(&first_cb, NVMTL_CB_FAULT_LOST, b.first.vk_result, b.first.detail) == 1);
    char first_detail[sizeof b.first.detail];
    snprintf(first_detail, sizeof first_detail, "%s", b.first.detail);

    /* The backend stays disabled; every later submission returns the same -2. */
    CHECK(fake_submit(&b) == -2);
    CHECK(b.submissions == 2);
    CHECK(nvmtl_cb_note_fault(&later_cb, NVMTL_CB_FAULT_LOST, b.first.vk_result, b.first.detail) == 1);
    CHECK(strcmp(b.first.detail, first_detail) == 0);
    CHECK(b.first.vk_result == NVMTL_VK_ERROR_DEVICE_LOST);
    CHECK(later_cb.vk_result == NVMTL_VK_ERROR_DEVICE_LOST);
    CHECK(nvmtl_cb_metal_code(&later_cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
}

static void test_readable_first_cause(void) {
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    char cause[320];

    /* An encoding refusal that precedes the loss is the app's cause. */
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_ENCODING, 0, "sample positions refused") == 1);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "vkQueueSubmit") == 0);
    nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "encoding error: sample positions refused") != NULL);
    CHECK(strstr(cause, "VK_ERROR_DEVICE_LOST") == NULL);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_INTERNAL);

    /* And a loss that comes first is not replaced by a later encoding refusal. */
    nvmtl_cb_state_init(&cb);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "vkWaitForFences") == 1);
    CHECK(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_ENCODING, 0, "counter recording failed") == 0);
    nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "VK_ERROR_DEVICE_LOST") != NULL);
    CHECK(strstr(cause, "counter recording failed") == NULL);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
}

/* WindowServer's contract, modelled offline: commitAndWaitUntilSubmitted returns NO after a loss, the command
   buffer's status is Error, its -error names the retained cause, and the completion handler ran exactly once even
   though a second completion path arrives. */
static int commit_and_wait_until_submitted(nvmtl_cb_state *cb) {
    /* -[NVMTLCommandBuffer commitAndWaitUntilSubmitted] returns self.status != MTLCommandBufferStatusError.
       MTLCommandBufferStatusError is what nvmtlFinishExecution sets from nvmtl_cb_finalize's error outcome. */
    int status_error = nvmtl_cb_outcome_of(cb) == NVMTL_CB_OUTCOME_ERROR;
    return !status_error;
}

static void test_metal_error_mapping(void) {
    CHECK(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_DEVICE_REMOVED) == NVMTL_CB_FAULT_LOST);
    CHECK(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_OUT_OF_MEMORY) == NVMTL_CB_FAULT_ENCODING);
    CHECK(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_INTERNAL) == NVMTL_CB_FAULT_SUBMIT);
    CHECK(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_NONE) == NVMTL_CB_FAULT_SUBMIT);

    /* An NSError carrying MTLCommandBufferErrorDeviceRemoved arriving directly on the completion path must keep
       the DeviceRemoved classification (LOST), not be downgraded to an internal submit error. */
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    CHECK(nvmtl_cb_note_fault(&cb, nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_DEVICE_REMOVED), 0,
                              "device removed") == 1);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
    char cause[320]; nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "device unavailable") != NULL);
}

/* One command buffer losing the device must not disturb another (innocent client / WindowServer) command
   buffer: independent state, independent exactly-once completion and callback dispatch. */
static void test_innocent_command_buffer_unaffected(void) {
    nvmtl_cb_state lost, innocent;
    nvmtl_cb_state_init(&lost); nvmtl_cb_state_init(&innocent);
    CHECK(nvmtl_cb_note_fault(&lost, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "vkQueueSubmit") == 1);
    CHECK(nvmtl_cb_finalize(&lost, NVMTL_CB_OUTCOME_ERROR) == NVMTL_CB_FINALIZE_ERROR);
    CHECK(nvmtl_cb_take_callbacks(&lost) == 1);
    CHECK(nvmtl_cb_take_callbacks(&lost) == 0);

    CHECK(nvmtl_cb_finalize(&innocent, NVMTL_CB_OUTCOME_COMPLETED) == NVMTL_CB_FINALIZE_COMPLETED);
    CHECK(nvmtl_cb_outcome_of(&innocent) == NVMTL_CB_OUTCOME_COMPLETED);
    CHECK(nvmtl_cb_recorded(&innocent) == 0);
    CHECK(nvmtl_cb_metal_code(&innocent) == NVMTL_CB_METAL_NONE);
    CHECK(nvmtl_cb_take_callbacks(&innocent) == 1);
    CHECK(nvmtl_cb_take_callbacks(&innocent) == 0);
    CHECK(nvmtl_cb_note_fault(&innocent, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST, "late") == 0);
    CHECK(nvmtl_cb_outcome_of(&innocent) == NVMTL_CB_OUTCOME_COMPLETED);
}

static void test_windowserver_recovery_contract_offline(void) {
    fake_backend backend = { -2, 0, {0} };
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    int handler_runs = 0;

    /* commit -> submission reports device loss */
    CHECK(fake_submit(&backend) == -2);
    (void)nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, backend.first.vk_result, backend.first.detail);
    /* completion transition */
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == NVMTL_CB_FINALIZE_ERROR);
    if (nvmtl_cb_take_callbacks(&cb)) handler_runs++;
    /* a duplicate completion from the other pump must be a no-op */
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == NVMTL_CB_FINALIZE_DUPLICATE);
    if (nvmtl_cb_take_callbacks(&cb)) handler_runs++;
    CHECK(handler_runs == 1);
    CHECK(nvmtl_cb_outcome_of(&cb) == NVMTL_CB_OUTCOME_ERROR);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
    /* WindowServer sees NO (status Error), so it takes its recovery path instead of presenting the frame */
    CHECK(commit_and_wait_until_submitted(&cb) == 0);
    char cause[320]; nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "VK_ERROR_DEVICE_LOST") != NULL);
}

int main(void) {
    test_device_loss_traces_to_metal_error();
    test_duplicate_completion_and_callback();
    test_fault_wins_serialization_point();
    test_late_fault_after_finalize_does_not_mutate();
    test_subsequent_submissions_keep_first_cause();
    test_readable_first_cause();
    test_windowserver_recovery_contract_offline();
    test_metal_error_mapping();
    test_innocent_command_buffer_unaffected();
    test_concurrent_note_vs_finalize();
    return failures ? 1 : 0;
}
'''


class DeviceLossRegressionTests(unittest.TestCase):
    def test_fake_backend_state_machine(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test.c"
            exe = Path(td) / "test"
            src.write_text(HARNESS)
            subprocess.run([
                "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-pthread",
                "-I", str(ROOT / "src/nmplugin"), str(src), "-o", str(exe),
            ], check=True, timeout=60)
            subprocess.run([str(exe)], check=True, timeout=30)

    def test_driver_wires_completion_state_machine(self):
        header = (ROOT / "src/nmplugin/nvmtl_completion.h").read_text()
        event_sync = (ROOT / "src/nmplugin/NVMTLEventSync.m").read_text()
        objects = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()

        # note_fault and finalize share one serialization point
        note = header[header.index("static inline int nvmtl_cb_note_fault"):]
        self.assertIn("nvmtl_cb_lock(s);", note)
        self.assertIn("if (!s->finalized && !s->recorded)", note)
        finalize = header[header.index("static inline int nvmtl_cb_finalize"):]
        self.assertIn("nvmtl_cb_lock(s);", finalize)
        self.assertIn("s->outcome = (s->recorded || outcome != NVMTL_CB_OUTCOME_COMPLETED)", finalize)

        # completion is exactly-once, first error wins, and a late fault forces ERROR locally
        finish = event_sync[event_sync.index("- (void)nvmtlFinishExecution:"):]
        self.assertIn("nvmtl_cb_finalize(&_fault", finish)
        self.assertIn("nvmtl_cb_recorded(&_fault)", finish)
        self.assertIn("if (finalized == NVMTL_CB_FINALIZE_ERROR && !error)", finish)
        # a DeviceRemoved NSError on this path stays LOST (DeviceRemoved), never downgraded to Internal
        self.assertIn("nvmtl_cb_fault_from_metal_error((int)error.code)", finish)
        self.assertIn("NVMTL_CB_METAL_DEVICE_REMOVED) return NVMTL_CB_FAULT_LOST", header)
        self.assertIn("nvmtl_vk_first_fault(&vk, &stage)", event_sync)
        callbacks = event_sync[event_sync.index("- (void)nvmtlFinishCallbacks"):]
        self.assertIn("nvmtl_cb_take_callbacks(&_fault)", callbacks)
        # handlers added after completion are dispatched, not appended forever
        add = objects[objects.index("- (void)addCompletedHandler:"):]
        self.assertIn("nvmtl_cb_late_handler(&_fault, _completionReady)", add)
        self.assertIn("if (late) [self nvmtlDispatchHandlers:@[copy] scheduled:NO];", add)
        # first cause survives later encoding errors; a refused note cannot publish an NSError
        record = objects[objects.index("- (void)nvmtlRecordEncodingError:"):]
        self.assertIn("if (!error) return;", record)
        self.assertIn("if (![self nvmtlNoteFault:", record)


if __name__ == "__main__":
    unittest.main()