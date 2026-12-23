/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_wave16_nm2_g2_async_pool.c - Wave 16 W16-NM2 offline shader-pool capacity + safe LRU eviction test.
 * Pure host-memory mock transport; zero GPU/IOKit calls.
 */
#include <pthread.h>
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
#define MOCK_LOW_BASE  0x0000000200000000ull
#define MOCK_LOW_LAST  (MOCK_LOW_BASE + 0x80000000ull)
#define MOCK_HIGH_BASE 0xFFFF800000000000ull
#define MOCK_HIGH_LAST (MOCK_HIGH_BASE + 0x40000000ull)

typedef struct {
    pthread_mutex_t lock;
    uint32_t next_handle;
    uint64_t low_next, high_next;
    uint64_t next_seqno;
    uint64_t submits;
    uint32_t live_bos;
    int retire_enabled;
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
}

static void mock_destroy(mock_rt *m)
{
    for (uint32_t i = 0; i < m->n_bo; i++) if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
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
    const int high = (align >= 0x10000u && size >= 0x100000u) ? 0 : 0;
    (void)high;
    const uint64_t va = align_up(m->low_next, step);
    if (va + rounded - 1u < va || va + rounded - 1u > MOCK_LOW_LAST) { pthread_mutex_unlock(&m->lock); return 0; }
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
    (void)ctx_id; (void)ib_gpu_va; (void)ib_dwords; (void)ip;
    if (!m || !seqno) return 0;
    pthread_mutex_lock(&m->lock);
    m->submits++;
    *seqno = ++m->next_seqno;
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

static void mock_set_retire(mock_rt *m, int en)
{
    pthread_mutex_lock(&m->lock);
    m->retire_enabled = en;
    pthread_mutex_unlock(&m->lock);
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

static void make_isa(uint32_t out[8], uint32_t tag)
{
    out[0] = 0xC0000000u | tag;
    out[1] = 0x22222222u;
    out[2] = 0x33333333u;
    out[3] = 0x44444444u;
    out[4] = 0x55555555u;
    out[5] = 0x66666666u;
    out[6] = 0x77777777u;
    out[7] = NVMTL_GFX11_S_ENDPGM;
}

static void test_capacity_and_eviction(void)
{
    mock_rt m;
    mock_init(&m);
    nvmtl_native_async *rt = open_rt(&m);
    CHECK(rt != NULL, "W16 async pool runtime opens");
    if (!rt) { mock_destroy(&m); return; }
    nvmtl_native_async_stats st0;
    nvmtl_native_async_stats_get(rt, &st0);
    const uint32_t base_live = m.live_bos;

    uint64_t va_first = 0, va_last = 0;
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_MAX_SHADERS; i++) {
        uint32_t isa[8];
        make_isa(isa, i + 1u);
        uint64_t va = 0;
        const int rc = nvmtl_native_async_register_shader(rt, isa, 8u, &va);
        if (rc != 0) fprintf(stderr, "register %u failed\n", i);
        CHECK(rc == 0 && va != 0ull, "W16 pool registers distinct shader up to capacity");
        if (i == 0u) va_first = va;
        if (i + 1u == NVMTL_NATIVE_ASYNC_MAX_SHADERS) va_last = va;
    }
    nvmtl_native_async_stats st1;
    nvmtl_native_async_stats_get(rt, &st1);
    CHECK(st1.shaders_registered == NVMTL_NATIVE_ASYNC_MAX_SHADERS && m.live_bos == base_live + NVMTL_NATIVE_ASYNC_MAX_SHADERS,
          "W16 pool holds MAX_SHADERS distinct ISAs at capacity");

    /* Never-submitted pool: a new shader still fails closed cleanly (no eviction candidate). */
    uint32_t extra[8];
    make_isa(extra, 0xABC001u);
    uint64_t va_extra = 0;
    CHECK(nvmtl_native_async_register_shader(rt, extra, 8u, &va_extra) == -1 &&
          st1.shaders_evicted == 0ull && va_extra == 0ull,
          "W16 pool at capacity without any submit fails closed");

    /* Reuse hit still works when full. */
    uint32_t isa0[8];
    make_isa(isa0, 1u);
    uint64_t va_again = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa0, 8u, &va_again) == 0 && va_again == va_first,
          "W16 pool content-addressed reuse still works when full");

    /* Enqueue one dummy raw IB (no shader reference) -> bumps submit_epoch; eviction becomes eligible. */
    uint32_t dummy[2] = { NVMTL_PM4_VERIFIED_CLEAR_NOP, NVMTL_PM4_VERIFIED_CLEAR_NOP };
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit_raw_ib(rt, dummy, 2u, NULL, NULL, 0u, NULL, 0ull, NULL, 0ull,
                                           NULL, NULL, &seq) == NVMTL_PM4_OK && seq != 0ull,
          "W16 dummy raw IB enqueues");
    /* The oldest entry (tag 1) was just reused, so tag 2 is now the LRU. */
    uint64_t va_new = 0;
    const int erc = nvmtl_native_async_register_shader(rt, extra, 8u, &va_new);
    nvmtl_native_async_stats st2;
    nvmtl_native_async_stats_get(rt, &st2);
    CHECK(erc == 0 && va_new != 0ull && va_new != va_last && st2.shaders_evicted == 1ull &&
          m.live_bos == base_live + NVMTL_NATIVE_ASYNC_MAX_SHADERS,
          "W16 pool evicts one idle LRU shader and recycles its BO");

    /* The evicted shader (tag 2) must re-allocate a new BO/VA (not reuse). */
    uint32_t isa2[8];
    make_isa(isa2, 2u);
    uint64_t va_2 = 0;
    const uint64_t allocs_before = st2.bo_allocs;
    CHECK(nvmtl_native_async_register_shader(rt, isa2, 8u, &va_2) == 0 && va_2 != 0ull,
          "W16 evicted shader re-registers");
    nvmtl_native_async_stats st3;
    nvmtl_native_async_stats_get(rt, &st3);
    CHECK(st3.bo_allocs == allocs_before + 1ull && st3.shaders_evicted == 2ull,
          "W16 re-registering an evicted shader allocates a fresh BO (LRU wraparound)");

    /* Drain and close cleanly. */
    mock_set_retire(&m, 1);
    CHECK(nvmtl_native_async_drain_all(rt, 2000000000ull) == 0, "W16 drain_all retires dummy IB");
    nvmtl_native_async_close(rt);
    CHECK(m.live_bos == 0u, "W16 close frees every shader/IB BO");
    mock_destroy(&m);
}

static void test_inflight_shader_pinned(void)
{
    mock_rt m;
    mock_init(&m);
    nvmtl_native_async *rt = open_rt(&m);
    CHECK(rt != NULL, "W16 async pool runtime opens (pinned test)");
    if (!rt) { mock_destroy(&m); return; }
    uint64_t vas[NVMTL_NATIVE_ASYNC_MAX_SHADERS];
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_MAX_SHADERS; i++) {
        uint32_t isa[8];
        make_isa(isa, 0x10000u + i);
        vas[i] = 0;
        const int rc = nvmtl_native_async_register_shader(rt, isa, 8u, &vas[i]);
        if (rc != 0) fprintf(stderr, "pinned register %u failed\n", i);
        CHECK(rc == 0 && vas[i] != 0ull, "W16 pinned pool fills to capacity");
    }
    /* Build an in-flight raw IB referencing every shader PGM_LO (va >> 8). Slot stays in-flight because
     * retire is disabled. */
    uint32_t *ib = (uint32_t *)calloc((size_t)NVMTL_NATIVE_ASYNC_MAX_SHADERS + 2u, sizeof(uint32_t));
    if (!ib) { nvmtl_native_async_close(rt); mock_destroy(&m); return; }
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_MAX_SHADERS; i++) ib[i] = (uint32_t)(vas[i] >> 8);
    ib[NVMTL_NATIVE_ASYNC_MAX_SHADERS] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib[NVMTL_NATIVE_ASYNC_MAX_SHADERS + 1u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit_raw_ib(rt, ib, NVMTL_NATIVE_ASYNC_MAX_SHADERS + 2u, NULL, NULL, 0u,
                                           NULL, 0ull, NULL, 0ull, NULL, NULL, &seq) == NVMTL_PM4_OK &&
          nvmtl_native_async_inflight(rt) == 1u, "W16 IB referencing all shaders is in flight");

    /* All shaders pinned: a new shader must fail closed (never free in-flight shaders). */
    uint32_t extra[8];
    make_isa(extra, 0xBEEF01u);
    uint64_t va_extra = 0;
    nvmtl_native_async_stats s0;
    nvmtl_native_async_stats_get(rt, &s0);
    CHECK(nvmtl_native_async_register_shader(rt, extra, 8u, &va_extra) == -1 && va_extra == 0ull,
          "W16 all-pinned pool refuses eviction (never frees in-flight shaders)");
    nvmtl_native_async_stats s1;
    nvmtl_native_async_stats_get(rt, &s1);
    CHECK(s1.shaders_evicted == s0.shaders_evicted && s1.bo_allocs == s0.bo_allocs && m.live_bos > 0u,
          "W16 pinned refusal leaks no BO and evicts nothing");

    /* Reuse still works for a pinned shader while full. */
    uint32_t isa_keep[8];
    make_isa(isa_keep, 0x10000u);
    uint64_t va_keep = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa_keep, 8u, &va_keep) == 0 && va_keep == vas[0],
          "W16 pinned shader resolves by content-addressed reuse while full");

    /* Allow retirement -> slot becomes idle -> eviction succeeds. */
    mock_set_retire(&m, 1);
    CHECK(nvmtl_native_async_drain_all(rt, 2000000000ull) == 0 && nvmtl_native_async_inflight(rt) == 0u,
          "W16 in-flight slot retires");
    uint64_t va_after = 0;
    CHECK(nvmtl_native_async_register_shader(rt, extra, 8u, &va_after) == 0 && va_after != 0ull,
          "W16 idle shader becomes evictable after retirement");

    nvmtl_native_async_close(rt);
    CHECK(m.live_bos == 0u, "W16 pinned close frees every BO");
    free(ib);
    mock_destroy(&m);
}

int main(void)
{
    test_capacity_and_eviction();
    test_inflight_shader_pinned();
    printf("test_wave16_nm2_g2_async_pool: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
