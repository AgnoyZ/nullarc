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
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == 1);
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_COMPLETED) == 0);
    CHECK(cb.outcome == NVMTL_CB_OUTCOME_ERROR);
    /* The completed-handler list is taken once, so a duplicate completion does not run it twice. */
    CHECK(nvmtl_cb_take_callbacks(&cb) == 1);
    CHECK(nvmtl_cb_take_callbacks(&cb) == 0);
    /* A handler added after completion is late, not appended to a list that will never run. */
    CHECK(nvmtl_cb_late_handler(&cb, 0) == 0);
    CHECK(nvmtl_cb_late_handler(&cb, 1) == 1);
    CHECK(atomic_load(&cb.late_callbacks) == 1u);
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
    int status_error = cb->finalized && cb->outcome == NVMTL_CB_OUTCOME_ERROR;
    return !status_error;
}

static void test_windowserver_recovery_contract_offline(void) {
    fake_backend backend = { -2, 0, {0} };
    nvmtl_cb_state cb; nvmtl_cb_state_init(&cb);
    int handler_runs = 0;

    /* commit -> submission reports device loss */
    CHECK(fake_submit(&backend) == -2);
    (void)nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, backend.first.vk_result, backend.first.detail);
    /* completion transition */
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == 1);
    if (nvmtl_cb_take_callbacks(&cb)) handler_runs++;
    /* a duplicate completion from the other pump must be a no-op */
    CHECK(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR) == 0);
    if (nvmtl_cb_take_callbacks(&cb)) handler_runs++;
    CHECK(handler_runs == 1);
    CHECK(cb.outcome == NVMTL_CB_OUTCOME_ERROR);
    CHECK(nvmtl_cb_metal_code(&cb) == NVMTL_CB_METAL_DEVICE_REMOVED);
    /* WindowServer sees NO (status Error), so it takes its recovery path instead of presenting the frame */
    CHECK(commit_and_wait_until_submitted(&cb) == 0);
    char cause[320]; nvmtl_cb_cause(&cb, cause, sizeof cause);
    CHECK(strstr(cause, "VK_ERROR_DEVICE_LOST") != NULL);
}

int main(void) {
    test_device_loss_traces_to_metal_error();
    test_duplicate_completion_and_callback();
    test_subsequent_submissions_keep_first_cause();
    test_readable_first_cause();
    test_windowserver_recovery_contract_offline();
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
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(ROOT / "src/nmplugin"), str(src), "-o", str(exe),
            ], check=True, timeout=60)
            subprocess.run([str(exe)], check=True, timeout=30)

    def test_driver_wires_completion_state_machine(self):
        event_sync = (ROOT / "src/nmplugin/NVMTLEventSync.m").read_text()
        objects = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()

        # completion is exactly-once and first error wins in the execution path
        finish = event_sync[event_sync.index("- (void)nvmtlFinishExecution:"):]
        self.assertIn("nvmtl_cb_finalize(&_fault", finish)
        self.assertIn("nvmtl_cb_recorded(&_fault)", finish)
        self.assertIn("nvmtl_vk_first_fault(&vk, &stage)", event_sync)
        callbacks = event_sync[event_sync.index("- (void)nvmtlFinishCallbacks"):]
        self.assertIn("nvmtl_cb_take_callbacks(&_fault)", callbacks)
        # handlers added after completion are dispatched, not appended forever
        add = objects[objects.index("- (void)addCompletedHandler:"):]
        self.assertIn("nvmtl_cb_late_handler(&_fault, _completionReady)", add)
        self.assertIn("if (late) [self nvmtlDispatchHandlers:@[copy] scheduled:NO];", add)
        # first cause survives later encoding errors
        record = objects[objects.index("- (void)nvmtlRecordEncodingError:"):]
        self.assertIn("if (!error || _cbError) return;", record)


if __name__ == "__main__":
    unittest.main()