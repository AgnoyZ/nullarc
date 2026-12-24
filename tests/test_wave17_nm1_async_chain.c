/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave17_nm1_async_chain.c - Wave 17 W17-NM1 (Item 269) offline internal-event ordering test for the
 * mixed Render G2 (IP_GFX) -> native MEC blit (IP_COMPUTE) chain submission.
 *
 * Exercises nvmtl_native_async_submit_raw_ib_chain() against a pure host-memory mock transport (zero GPU/IOKit):
 *   1. First IB submits immediately on IP_GFX; second IB stays deferred on IP_COMPUTE until the render retirement
 *      callback signals the internal native event from the retirement thread, then submits strictly after.
 *   2. Refusal (malformed second IB / tail NOPs / overflow / already-satisfied chain event) consumes no ring
 *      slot, submits nothing and runs no callback (atomic enqueue).
 *   3. A first-slot transport failure fails the dependent second slot without submitting it; both callbacks run
 *      in FIFO order and the final status is an error.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_native_async.h"
#include "nvmtl_pm4_compute.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

#define MOCK_MAX_BOS 2048u
#define MOCK_MAX_SUBMITS 128u
#define MOCK_LOW_BASE  0x0000000200000000ull
#define MOCK_LOW_LAST  (MOCK_LOW_BASE + 0x80000000ull)
#define MOCK_HIGH_BASE 0xFFFF800000000000ull
#define MOCK_HIGH_LAST (MOCK_HIGH_BASE + 0x40000000ull)

typedef struct {
    pthread_mutex_t lock;
    uint32_t next_handle;
    uint64_t low_next, high_next;
    uint64_t next_seqno;
    uint64_t submit_calls;
    uint32_t live_bos;
    int retire_enabled;
    int fail_submit;
    struct { nvmtl_pm4_ip_type ip; uint64_t seqno; } submits[MOCK_MAX_SUBMITS];
    uint32_t n_submits;
    struct { uint32_t handle; uint64_t va, size; void *mem; int live; } bo[MOCK_MAX_BOS];
    uint32_t n_bo;
} mock_rt;

static uint64_t align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096u;
    return (v + a - 1u) & ~(a - 1u);
}

static void mock_init(mock_rt *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->low_next = MOCK_LOW_BASE;
    m->high_next = MOCK_HIGH_BASE;
    m->retire_enabled = 1;
}

static void mock_destroy(mock_rt *m)
{
    for (uint32_t i = 0; i < m->n_bo; i++)
        if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
    pthread_mutex_destroy(&m->lock);
}

static int mock_bo_alloc(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                         uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    mock_rt *m = (mock_rt *)ctx;
    (void)domain;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->n_bo >= MOCK_MAX_BOS) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = align_up(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : (uint64_t)align;
    const uint64_t va = align_up(m->low_next, step);
    if (va + rounded - 1u < va || va + rounded - 1u > MOCK_LOW_LAST) {
        pthread_mutex_unlock(&m->lock);
        return 0;
    }
    void *mem = calloc(1u, (size_t)rounded);
    if (!mem) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint32_t h = ++m->next_handle;
    m->bo[m->n_bo].handle = h;
    m->bo[m->n_bo].va = va;
    m->bo[m->n_bo].size = rounded;
    m->bo[m->n_bo].mem = mem;
    m->bo[m->n_bo].live = 1;
    m->n_bo++;
    m->low_next = align_up(va + rounded, 0x10000u);
    m->live_bos++;
    pthread_mutex_unlock(&m->lock);
    *handle = h; *gpu_va = va; *out_size = rounded;
    return 1;
}

static int mock_bo_free(void *ctx, uint32_t handle)
{
    mock_rt *m = (mock_rt *)ctx;
    if (!m || !handle) return 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem);
            m->bo[i].mem = NULL;
            m->bo[i].live = 0;
            if (m->live_bos) m->live_bos--;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *mock_cpu_map(void *ctx, uint32_t handle)
{
    mock_rt *m = (mock_rt *)ctx;
    void *r = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++)
        if (m->bo[i].live && m->bo[i].handle == handle) { r = m->bo[i].mem; break; }
    pthread_mutex_unlock(&m->lock);
    return r;
}

static int mock_ctx_create(void *ctx, uint32_t *ctx_id)
{
    (void)ctx;
    if (!ctx_id) return 0;
    *ctx_id = 1u;
    return 1;
}

static int mock_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                          nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    mock_rt *m = (mock_rt *)ctx;
    (void)ctx_id; (void)ib_gpu_va; (void)ib_dwords;
    if (!m || !seqno) return 0;
    pthread_mutex_lock(&m->lock);
    m->submit_calls++;
    if (m->fail_submit) { pthread_mutex_unlock(&m->lock); return 0; }
    if (m->n_submits < MOCK_MAX_SUBMITS) {
        m->submits[m->n_submits].ip = ip;
        m->submits[m->n_submits].seqno = ++m->next_seqno;
        *seqno = m->submits[m->n_submits].seqno;
        m->n_submits++;
    } else {
        *seqno = ++m->next_seqno;
    }
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static int mock_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    mock_rt *m = (mock_rt *)ctx;
    (void)seqno; (void)timeout_ns;
    if (!m || !retired) return 0;
    pthread_mutex_lock(&m->lock);
    *retired = m->retire_enabled ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static nvmtl_native_async *open_rt(mock_rt *m)
{
    nvmtl_pm4_transport t;
    memset(&t, 0, sizeof t);
    t.bo_alloc = mock_bo_alloc;
    t.bo_free = mock_bo_free;
    t.ctx_create = mock_ctx_create;
    t.submit_ib = mock_submit_ib;
    t.wait_seq = mock_wait_seq;
    t.ctx = m;
    nvmtl_native_async_maps maps;
    memset(&maps, 0, sizeof maps);
    maps.bo_cpu_map = mock_cpu_map;
    maps.ctx = m;
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, MOCK_LOW_BASE, MOCK_LOW_LAST,
                                MOCK_HIGH_BASE, MOCK_HIGH_LAST, 1000000000ull) != 0)
        return NULL;
    return rt;
}

/* ---- chain callbacks (run on the retirement thread) ---- */

typedef struct {
    nvmtl_native_event *chain_ev;
    atomic_int *order_counter;
    atomic_int *render_done;
    atomic_int *final_done;
    int render_order;
    int final_order;
    int render_status;
    int final_status;
    int render_calls;
    int final_calls;
    pthread_mutex_t lock;
} cb_state;

static void first_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    cb_state *s = (cb_state *)user;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->render_calls++;
    s->render_status = (int)status;
    s->render_order = atomic_fetch_add(s->order_counter, 1);
    pthread_mutex_unlock(&s->lock);
    /* Mirror nvmtl_chain_render_done: signal the internal ordering event from the retirement callback. */
    nvmtl_native_event_signal(s->chain_ev, 1ull);
    atomic_store(s->render_done, 1);
}

static void second_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    cb_state *s = (cb_state *)user;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->final_calls++;
    s->final_status = (int)status;
    s->final_order = atomic_fetch_add(s->order_counter, 1);
    pthread_mutex_unlock(&s->lock);
    atomic_store(s->final_done, 1);
}

static int wait_flag(atomic_int *flag, int ms)
{
    for (int i = 0; i < ms; i++) {
        if (atomic_load(flag)) return 1;
        usleep(1000);
    }
    return atomic_load(flag) ? 1 : 0;
}

static void make_ib(uint32_t out[4], uint32_t tag)
{
    out[0] = tag;
    out[1] = 0x22222222u;
    out[2] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    out[3] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
}

static void test_chain_ordering(void)
{
    mock_rt m;
    mock_init(&m);
    m.retire_enabled = 0; /* hold retirement so we can observe the deferred second slot */
    nvmtl_native_async *rt = open_rt(&m);
    CHECK(rt != NULL, "runtime opens");
    if (!rt) { mock_destroy(&m); return; }

    nvmtl_native_event chain_ev;
    CHECK(nvmtl_native_event_init(&chain_ev) == 0, "internal chain event init");
    atomic_int order, rd, fd;
    atomic_init(&order, 0);
    atomic_init(&rd, 0);
    atomic_init(&fd, 0);
    cb_state st;
    memset(&st, 0, sizeof st);
    st.chain_ev = &chain_ev;
    st.order_counter = &order;
    st.render_done = &rd;
    st.final_done = &fd;
    pthread_mutex_init(&st.lock, NULL);

    uint32_t ib1[4], ib2[4];
    make_ib(ib1, 0x11111111u);
    make_ib(ib2, 0x33333333u);
    uint64_t seq1 = 0, seq2 = 0;
    const nvmtl_pm4_status rc = nvmtl_native_async_submit_raw_ib_chain(
        rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
        NULL, 0ull, NULL, 0ull, first_cb, &st,
        ib2, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
        &chain_ev, 1ull, NULL, 0ull, second_cb, &st,
        &seq1, &seq2);
    CHECK(rc == NVMTL_PM4_OK, "chain enqueues atomically");
    CHECK(seq1 != 0ull && seq2 == 0ull, "first submits immediately, second deferred");

    pthread_mutex_lock(&m.lock);
    CHECK(m.submit_calls == 1u && m.n_submits == 1u, "only render IB submitted while render unretired");
    CHECK(m.submits[0].ip == NVMTL_PM4_IP_GFX, "first IB submitted on IP_GFX");
    pthread_mutex_unlock(&m.lock);

    /* Even with time passing, the blit must not submit before the render retires. */
    usleep(20000);
    pthread_mutex_lock(&m.lock);
    CHECK(m.submit_calls == 1u, "blit stays deferred until internal event signaled");
    pthread_mutex_unlock(&m.lock);
    CHECK(atomic_load(&fd) == 0, "final callback has not run yet");

    /* Release retirement: render retires -> callback signals chain event -> blit submits -> final callback. */
    pthread_mutex_lock(&m.lock);
    m.retire_enabled = 1;
    pthread_mutex_unlock(&m.lock);
    CHECK(wait_flag(&fd, 3000), "final callback runs after blit retirement");
    CHECK(wait_flag(&rd, 1000), "render callback ran");

    pthread_mutex_lock(&m.lock);
    CHECK(m.n_submits == 2u, "both IBs submitted after chain");
    CHECK(m.n_submits >= 2u && m.submits[0].ip == NVMTL_PM4_IP_GFX &&
          m.submits[1].ip == NVMTL_PM4_IP_COMPUTE,
          "blit submitted strictly after render retirement on IP_COMPUTE");
    pthread_mutex_unlock(&m.lock);
    CHECK(st.render_calls == 1 && st.final_calls == 1, "each segment callback ran once");
    CHECK(st.render_order == 0 && st.final_order == 1, "render callback precedes final callback");
    CHECK(st.render_status == (int)NVMTL_PM4_OK && st.final_status == (int)NVMTL_PM4_OK,
          "both segments retired OK");
    nvmtl_native_async_stats stats;
    nvmtl_native_async_stats_get(rt, &stats);
    CHECK(stats.submits == 2ull && stats.completed == 2ull && stats.failed == 0ull,
          "runtime stats record two completed submissions");
    CHECK(nvmtl_native_async_inflight(rt) == 0u, "ring drained");

    nvmtl_native_event_destroy(&chain_ev);
    pthread_mutex_destroy(&st.lock);
    nvmtl_native_async_close(rt);
    mock_destroy(&m);
}

static void test_chain_refusal_atomicity(void)
{
    mock_rt m;
    mock_init(&m);
    nvmtl_native_async *rt = open_rt(&m);
    CHECK(rt != NULL, "runtime opens");
    if (!rt) { mock_destroy(&m); return; }

    nvmtl_native_event chain_ev;
    CHECK(nvmtl_native_event_init(&chain_ev) == 0, "internal chain event init");
    atomic_int order, rd, fd;
    atomic_init(&order, 0);
    atomic_init(&rd, 0);
    atomic_init(&fd, 0);
    cb_state st;
    memset(&st, 0, sizeof st);
    st.chain_ev = &chain_ev;
    st.order_counter = &order;
    st.render_done = &rd;
    st.final_done = &fd;
    pthread_mutex_init(&st.lock, NULL);

    uint32_t ib1[4], ib_bad[4], ib_long[NVMTL_NATIVE_ASYNC_IB_DWORDS + 1u];
    make_ib(ib1, 0x11111111u);
    make_ib(ib_bad, 0x33333333u);
    ib_bad[3] = 0xDEADBEEFu; /* missing second tail NOP -> refused */
    memset(ib_long, 0, sizeof ib_long);
    ib_long[NVMTL_NATIVE_ASYNC_IB_DWORDS - 2u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib_long[NVMTL_NATIVE_ASYNC_IB_DWORDS - 1u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;

    uint64_t s1 = 0, s2 = 0;
    /* Malformed second IB. */
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib_bad, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              &chain_ev, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_ERR_STATE,
          "malformed second IB refused");
    /* Oversized second IB. */
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib_long, NVMTL_NATIVE_ASYNC_IB_DWORDS + 1u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              &chain_ev, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_ERR_ARG,
          "oversized second IB refused");
    /* NULL chain event / bad IP. */
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              NULL, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_ERR_ARG,
          "null chain event refused");
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, (nvmtl_pm4_ip_type)99,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              &chain_ev, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_ERR_ARG,
          "invalid IP refused");

    pthread_mutex_lock(&m.lock);
    CHECK(m.submit_calls == 0u && m.n_submits == 0u, "no refusal submitted anything");
    pthread_mutex_unlock(&m.lock);
    CHECK(st.render_calls == 0 && st.final_calls == 0, "no callbacks ran on refusal");
    CHECK(nvmtl_native_async_inflight(rt) == 0u, "no ring slot consumed on refusal");

    /* Chain event already satisfied: cannot guarantee ordering -> refused before enqueue. */
    nvmtl_native_event_signal(&chain_ev, 1ull);
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              &chain_ev, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_ERR_STATE,
          "pre-satisfied chain event refused");
    CHECK(nvmtl_native_async_inflight(rt) == 0u, "still no slot consumed");

    nvmtl_native_event_destroy(&chain_ev);
    pthread_mutex_destroy(&st.lock);
    nvmtl_native_async_close(rt);
    mock_destroy(&m);
}

static void test_first_submit_failure(void)
{
    mock_rt m;
    mock_init(&m);
    m.fail_submit = 1; /* first transport submit fails */
    nvmtl_native_async *rt = open_rt(&m);
    CHECK(rt != NULL, "runtime opens");
    if (!rt) { mock_destroy(&m); return; }

    nvmtl_native_event chain_ev;
    CHECK(nvmtl_native_event_init(&chain_ev) == 0, "internal chain event init");
    atomic_int order, rd, fd;
    atomic_init(&order, 0);
    atomic_init(&rd, 0);
    atomic_init(&fd, 0);
    cb_state st;
    memset(&st, 0, sizeof st);
    st.chain_ev = &chain_ev;
    st.order_counter = &order;
    st.render_done = &rd;
    st.final_done = &fd;
    pthread_mutex_init(&st.lock, NULL);

    uint32_t ib1[4], ib2[4];
    make_ib(ib1, 0x11111111u);
    make_ib(ib2, 0x33333333u);
    uint64_t s1 = 0, s2 = 0;
    CHECK(nvmtl_native_async_submit_raw_ib_chain(
              rt, ib1, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_GFX,
              NULL, 0ull, NULL, 0ull, first_cb, &st,
              ib2, 4u, NULL, NULL, 0u, NVMTL_PM4_IP_COMPUTE,
              &chain_ev, 1ull, NULL, 0ull, second_cb, &st, &s1, &s2) == NVMTL_PM4_OK,
          "chain enqueued");
    CHECK(wait_flag(&fd, 3000), "final callback runs on failed first submit");
    CHECK(wait_flag(&rd, 1000), "render callback runs");
    pthread_mutex_lock(&m.lock);
    CHECK(m.submit_calls == 1u, "dependent blit slot is never submitted after first submit failure");
    pthread_mutex_unlock(&m.lock);
    CHECK(st.render_calls == 1 && st.final_calls == 1, "both callbacks ran once");
    CHECK(st.render_order == 0 && st.final_order == 1, "FIFO callback order preserved");
    CHECK(st.render_status == (int)NVMTL_PM4_ERR_TRANSPORT &&
          st.final_status == (int)NVMTL_PM4_ERR_TRANSPORT,
          "both segments report transport failure");
    nvmtl_native_async_stats stats;
    nvmtl_native_async_stats_get(rt, &stats);
    CHECK(stats.submits == 2ull && stats.failed == 2ull && stats.completed == 0ull,
          "runtime stats record two failed submissions");
    CHECK(nvmtl_native_async_inflight(rt) == 0u, "ring drained");

    nvmtl_native_event_destroy(&chain_ev);
    pthread_mutex_destroy(&st.lock);
    nvmtl_native_async_close(rt);
    mock_destroy(&m);
}

int main(void)
{
    test_chain_ordering();
    test_chain_refusal_atomicity();
    test_first_submit_failure();
    printf("test_wave17_nm1_async_chain: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
