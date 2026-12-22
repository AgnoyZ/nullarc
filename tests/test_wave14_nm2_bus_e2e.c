/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave14_nm2_bus_e2e.c - Wave 14 W14-NM2 (Item 250) offline
 * ASan/UBSan suite for the 4-stage Compute -> Render -> CP-DMA Blit ->
 * Windowed Present unified-bus ordering and the multi-session ObjC TAKEOVER.
 *
 * Strictly offline: in-memory mock transport only, zero GPU/IOKit calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_native_metal_bus.h"
#include "nvmtl_native_metal_bus_objc.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_pm4_gfx11_render.h"

#define W14_PKT3_OP_DMA_DATA 0x50u

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); } \
} while (0)

static int walk_pm4(const uint32_t *ib, uint32_t ndw, int *out_dma, int *out_event,
                    int *out_acquire, int *out_release, int *out_vgt)
{
    if (out_dma) *out_dma = 0;
    if (out_event) *out_event = 0;
    if (out_acquire) *out_acquire = 0;
    if (out_release) *out_release = 0;
    if (out_vgt) *out_vgt = 0;
    if (!ib || ndw == 0u) return 0;
    uint32_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != 3u) return 0;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t pay = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (pos + 1u + pay > ndw) return 0;
        if (op == W14_PKT3_OP_DMA_DATA && out_dma) (*out_dma)++;
        if (op == NVMTL_PKT3_OP_EVENT_WRITE) {
            if (out_event) (*out_event)++;
            if (out_vgt && pay >= 1u && (ib[pos + 1u] & 0x3Fu) == 36u &&
                ((ib[pos + 1u] >> 8) & 0x1Fu) == 0u)
                (*out_vgt)++;
        }
        if (op == NVMTL_PKT3_OP_ACQUIRE_MEM && out_acquire) (*out_acquire)++;
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && out_release) (*out_release)++;
        pos += 1u + pay;
    }
    return 1;
}

static nvmtl_gfx11_ext_rt_desc make_rt(uint64_t va, uint32_t w, uint32_t h, uint32_t pitch,
                                       nvmtl_gfx11_ext_format fmt, uint32_t samples)
{
    nvmtl_gfx11_ext_rt_desc rt;
    memset(&rt, 0, sizeof rt);
    rt.gpu_va = va;
    rt.width = w;
    rt.height = h;
    rt.pitch_bytes = pitch;
    rt.format = fmt;
    rt.sample_count = samples;
    rt.write_mask = 0xFu;
    return rt;
}

static nvmtl_present_desc make_present_desc(uint64_t va, uint32_t sid, uint64_t cookie,
                                            uint32_t w, uint32_t h, uint32_t bpr, uint64_t len)
{
    nvmtl_present_desc d;
    memset(&d, 0, sizeof d);
    d.surface_id = sid;
    d.plane = 0u;
    d.share_cookie = cookie;
    d.gpu_va = va;
    d.width = w;
    d.height = h;
    d.bytes_per_row = bpr;
    d.length = len;
    d.format = NVMTL_PRESENT_FMT_BGRA8_UNORM;
    d.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
    return d;
}

static void test_four_stage_bus_ordering(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    mock.auto_complete = 1;
    nvmtl_native_bus_config cfg;
    nvmtl_native_bus_config_init(&cfg, nvmtl_native_mock_ops(&mock));
    cfg.enabled = 1;
    cfg.max_ib_dwords = 32768u;
    nvmtl_native_bus *bus = NULL;
    CHECK(nvmtl_native_bus_create(&cfg, &bus) == NVMTL_NATIVE_BUS_OK && bus != NULL,
          "bus create for 4-stage ordering");
    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof dec);

    uint64_t src_res = 0ull, dst_res = 0ull, rt_res = 0ull;
    nvmtl_native_bo_info src_bo, dst_bo, rt_bo;
    memset(&src_bo, 0, sizeof src_bo);
    memset(&dst_bo, 0, sizeof dst_bo);
    memset(&rt_bo, 0, sizeof rt_bo);
    CHECK(nvmtl_native_bus_bo_alloc(bus, 65536u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED, &src_res, &src_bo, &dec) ==
          NVMTL_NATIVE_BUS_OK, "alloc src BO");
    CHECK(nvmtl_native_bus_bo_alloc(bus, 65536u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED, &dst_res, &dst_bo, &dec) ==
          NVMTL_NATIVE_BUS_OK, "alloc dst BO");
    CHECK(nvmtl_native_bus_bo_alloc(bus, 65536u, 65536u, NVMTL_NATIVE_BO_CPU_MAPPED, &rt_res, &rt_bo, &dec) ==
          NVMTL_NATIVE_BUS_OK, "alloc rt BO");
    nvmtl_native_blit_buffer src = { src_bo.gpu_va, src_bo.size };
    nvmtl_native_blit_buffer dst = { dst_bo.gpu_va, dst_bo.size };

    /* Stage 1 (COMPUTE): CP-DMA fill + event signal (compute output producer). */
    uint32_t ev_id = 0u;
    uint64_t ev_va = 0ull;
    CHECK(nvmtl_native_bus_create_event(bus, &ev_id, &ev_va, &dec) == NVMTL_NATIVE_BUS_OK && ev_va != 0ull,
          "stage1 create cross-queue event");
    nvmtl_native_bus_cmdbuf *cb1 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb1, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage1 compute begin");
    CHECK(nvmtl_native_bus_blit_fill_buffer(bus, cb1, &dst, 0u, 4096u, 0x5Au, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage1 compute CP-DMA fill");
    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb1, ev_id, 1ull, NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH, &dec) ==
          NVMTL_NATIVE_BUS_OK, "stage1 compute signals event=1");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb1, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "same-queue dependency rejected");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb1, NVMTL_NATIVE_QUEUE_GFX, 0ull, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "zero dependency seq rejected");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb1, &dec) == NVMTL_NATIVE_BUS_OK, "stage1 end");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb1, NVMTL_NATIVE_QUEUE_GFX, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "dependency after end rejected");
    uint32_t s1_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb1);
    const uint32_t *s1_ib = nvmtl_native_bus_cmdbuf_ib_data(cb1);
    int s1_dma = 0, s1_ev = 0, s1_acq = 0, s1_rel = 0, s1_vgt = 0;
    CHECK(walk_pm4(s1_ib, s1_dw, &s1_dma, &s1_ev, &s1_acq, &s1_rel, &s1_vgt) &&
          s1_dma >= 1 && s1_ev >= 1, "stage1 IB has CP-DMA + event signal");
    uint64_t seq1 = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb1, NULL, NULL, &seq1, &dec) == NVMTL_NATIVE_BUS_OK && seq1 != 0ull,
          "stage1 compute commit");

    /* Stage 2 (GFX): render_ext consumes stage1 output; depends on stage1 seq. */
    nvmtl_gfx11_ext_rt_desc rt = make_rt(rt_bo.gpu_va, 128u, 64u, 512u, NVMTL_GFX11_FMT_RGBA8_UNORM, 1u);
    nvmtl_native_bus_cmdbuf *cb2 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb2, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage2 render begin");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb2, NVMTL_NATIVE_QUEUE_COMPUTE, seq1, &dec) ==
          NVMTL_NATIVE_BUS_OK, "stage2 GFX depends on compute seq");
    CHECK(nvmtl_native_bus_render_ext_cb0(bus, cb2, &rt, NVMTL_GFX11_BLEND_OPAQUE,
                                          NVMTL_V_028714_SPI_SHADER_32_ABGR, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage2 render_ext cb0");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb2, &dec) == NVMTL_NATIVE_BUS_OK, "stage2 end");
    uint32_t s2_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb2);
    const uint32_t *s2_ib = nvmtl_native_bus_cmdbuf_ib_data(cb2);
    CHECK(s2_dw > 0u && walk_pm4(s2_ib, s2_dw, NULL, NULL, NULL, NULL, NULL), "stage2 IB frames as PM4");
    uint64_t seq2 = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb2, NULL, NULL, &seq2, &dec) == NVMTL_NATIVE_BUS_OK && seq2 != 0ull,
          "stage2 render commit");

    /* Stage 3 (COMPUTE): CP-DMA blit copies render output; depends on stage2 seq. */
    nvmtl_native_bus_cmdbuf *cb3 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb3, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage3 blit begin");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb3, NVMTL_NATIVE_QUEUE_GFX, seq2, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage3 blit depends on render seq");
    CHECK(nvmtl_native_bus_blit_copy_buffer(bus, cb3, &src, 0u, &dst, 0u, 4096u, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage3 CP-DMA copy");
    CHECK(nvmtl_native_bus_blit_synchronize_resource(bus, cb3, &dst, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage3 CP-DMA synchronizeResource");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb3, &dec) == NVMTL_NATIVE_BUS_OK, "stage3 end");
    uint32_t s3_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb3);
    const uint32_t *s3_ib = nvmtl_native_bus_cmdbuf_ib_data(cb3);
    int s3_dma = 0, s3_acq = 0, s3_ev = 0;
    CHECK(walk_pm4(s3_ib, s3_dw, &s3_dma, &s3_ev, &s3_acq, NULL, NULL) && s3_dma >= 1 && s3_acq >= 1,
          "stage3 IB has CP-DMA + cache ACQUIRE_MEM barrier");
    uint64_t seq3 = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb3, NULL, NULL, &seq3, &dec) == NVMTL_NATIVE_BUS_OK && seq3 != 0ull,
          "stage3 blit commit");

    /* Stage 4 (GFX): windowed present record (epilogue PWS release/acquire + EOP fence), depends on stage3. */
    nvmtl_native_bus_cmdbuf *cb4 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb4, &dec) == NVMTL_NATIVE_BUS_OK,
          "stage4 present begin");
    CHECK(nvmtl_native_bus_cmdbuf_set_dependency(cb4, NVMTL_NATIVE_QUEUE_COMPUTE, seq3, &dec) ==
          NVMTL_NATIVE_BUS_OK, "stage4 present depends on blit seq");
    nvmtl_present_desc pd = make_present_desc(rt_bo.gpu_va, 0x5151u, 0xABCDEF01ull, 64u, 64u, 256u, 16384ull);
    uint64_t fseq = 0ull;
    CHECK(nvmtl_native_bus_present_record(bus, cb4, &pd, 0, &fseq, &dec) == NVMTL_NATIVE_BUS_OK && fseq != 0ull,
          "stage4 present_record");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb4, &dec) == NVMTL_NATIVE_BUS_OK, "stage4 end");
    uint32_t s4_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb4);
    const uint32_t *s4_ib = nvmtl_native_bus_cmdbuf_ib_data(cb4);
    int s4_rel = 0, s4_acq = 0, s4_vgt = 0, s4_ev = 0;
    CHECK(walk_pm4(s4_ib, s4_dw, NULL, &s4_ev, &s4_acq, &s4_rel, &s4_vgt) &&
          s4_vgt >= 1 && s4_rel >= 2 && s4_acq >= 1, "stage4 IB has VGT flush + PWS release/acquire + EOP fence");
    uint64_t seq4 = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb4, NULL, NULL, &seq4, &dec) == NVMTL_NATIVE_BUS_OK && seq4 != 0ull,
          "stage4 present commit");

    /* Submit order is exactly COMPUTE -> GFX -> COMPUTE -> GFX with host dependencies waited. */
    CHECK(mock.total_submits == 4u, "four stage submissions reached the transport");
    const nvmtl_native_mock_submit *ms0 = nvmtl_native_mock_submit_nth(&mock, 0ull);
    const nvmtl_native_mock_submit *ms1 = nvmtl_native_mock_submit_nth(&mock, 1ull);
    const nvmtl_native_mock_submit *ms2 = nvmtl_native_mock_submit_nth(&mock, 2ull);
    const nvmtl_native_mock_submit *ms3 = nvmtl_native_mock_submit_nth(&mock, 3ull);
    CHECK(ms0 && ms1 && ms2 && ms3, "all four submits logged");
    if (ms0 && ms1 && ms2 && ms3) {
        CHECK(ms0->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE, "submit 0 compute");
        CHECK(ms1->queue_kind == NVMTL_NATIVE_QUEUE_GFX, "submit 1 gfx");
        CHECK(ms2->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE, "submit 2 compute");
        CHECK(ms3->queue_kind == NVMTL_NATIVE_QUEUE_GFX, "submit 3 gfx");
    }
    nvmtl_native_bus_stats stats;
    memset(&stats, 0, sizeof stats);
    nvmtl_native_bus_get_stats(bus, &stats);
    CHECK(stats.core.cmdsched.dependencies_waited >= 3u, "all three cross-queue dependencies waited");

    nvmtl_native_bus_poll_result pr;
    memset(&pr, 0, sizeof pr);
    CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK, "poll retires presents");
    CHECK(pr.presents_retired == 1u, "stage4 present retired");
    nvmtl_native_bus_counters counters;
    nvmtl_native_bus_get_counters(bus, &counters);
    CHECK(counters.bus_present_retired == 1u, "present_retired counter");

    nvmtl_native_bus_cmdbuf_destroy(cb1);
    nvmtl_native_bus_cmdbuf_destroy(cb2);
    nvmtl_native_bus_cmdbuf_destroy(cb3);
    nvmtl_native_bus_cmdbuf_destroy(cb4);
    nvmtl_native_bus_destroy(bus);
    CHECK(mock.live_bos == 0u, "bus teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);
}

typedef struct {
    volatile int done;
    int status;
    uint64_t seq;
} takeover_wait_ctx;

static void takeover_done_cb(void *user, int queue_kind, uint64_t seq, int status)
{
    (void)queue_kind;
    takeover_wait_ctx *c = (takeover_wait_ctx *)user;
    if (!c) return;
    c->status = status;
    c->seq = seq;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}

static void test_objc_multisession_blit_present_takeover(void)
{
    const char *envs[] = {
        "NVMTL_BACKEND", "NVMTL_NATIVE_BUS_TAKEOVER", "NVMTL_NATIVE_BUS_PRESENT",
        "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED"
    };
    char saved[4][128];
    memset(saved, 0, sizeof saved);
    for (int i = 0; i < 4; i++) {
        const char *v = getenv(envs[i]);
        if (v) snprintf(saved[i], sizeof saved[i], "%s", v);
        unsetenv(envs[i]);
    }
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    mock.auto_complete = 1;
    const nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_decision dec;

    setenv("NVMTL_BACKEND", "native", 1);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    setenv("NVMTL_NATIVE_BUS_PRESENT", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK && nvmtl_native_bus_objc_bus_is_active() == 1,
          "multi-session bridge configured");

    /* One command buffer records a COMPUTE session (CP-DMA blit) and a GFX session (present record). */
    void *tok = (void *)(uintptr_t)0x9401;
    const uint64_t src_va = 0x0000000200000000ull;
    const uint64_t dst_va = 0x0000000200010000ull;
    const uint64_t present_va = 0x0000000200100000ull;
    CHECK(nvmtl_native_bus_objc_encode_blit_copy(tok, src_va, 65536u, 0u, dst_va, 65536u, 0u, 4096u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "multi-session blit copy recorded on COMPUTE session");
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok, dst_va, 65536u, 0u, 1024u, 0x3Cu, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "multi-session blit fill recorded on COMPUTE session");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok, 0x6001u, present_va, 65536ull,
                                                      64u, 64u, 256u, 1, 0, 0xBEEF01ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "multi-session present record recorded on GFX session");

    takeover_wait_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    const int tk = nvmtl_native_bus_objc_session_takeover(tok, takeover_done_cb, &ctx);
    CHECK(tk == 1, "two-session (COMPUTE+GFX) takeover commits instead of falling back");
    for (int i = 0; i < 1000 && !__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE); i++) usleep(1000);
    CHECK(__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE) == 1 && ctx.status == 0 && ctx.seq != 0ull,
          "multi-session takeover completion fires OK after both queues retire");
    CHECK(mock.total_submits == 2u, "multi-session takeover submits both queue sessions");
    const nvmtl_native_mock_submit *ms0 = nvmtl_native_mock_submit_nth(&mock, 0ull);
    const nvmtl_native_mock_submit *ms1 = nvmtl_native_mock_submit_nth(&mock, 1ull);
    CHECK(ms0 && ms1 && ms0->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE &&
          ms1->queue_kind == NVMTL_NATIVE_QUEUE_GFX,
          "COMPUTE session submits before dependent GFX session");
    nvmtl_native_bus_objc_telemetry tel;
    memset(&tel, 0, sizeof tel);
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_commits == 1ull && tel.bus_takeover_fallbacks == 0ull,
          "multi-session takeover telemetry: 1 commit, 0 fallbacks");
    CHECK(tel.bus_blit_ops >= 2u && tel.bus_present_ops >= 1u,
          "multi-session takeover counted blit + present ops");

    /* Unsupported op still poisons takeover (RADV fallback) and submits nothing. */
    void *tok_bad = (void *)(uintptr_t)0x9402;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok_bad, dst_va, 65536u, 0u, 64u, 0x11u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "poison token records supported op");
    nvmtl_native_bus_objc_mark_unsupported(tok_bad, "test.mixed");
    const uint64_t submits_before = mock.total_submits;
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_bad, NULL, NULL) == 0,
          "poisoned session still refuses takeover");
    CHECK(mock.total_submits == submits_before, "refused takeover submits nothing");

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "multi-session teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    for (int i = 0; i < 4; i++) {
        if (saved[i][0]) setenv(envs[i], saved[i], 1); else unsetenv(envs[i]);
    }
}

/* Wave 14D (Item 257): host-backed IOSurface drawable present records must be a clean PASSTHROUGH
 * (never INVALID_ARG aborting the command buffer), and a command buffer that cannot be taken over
 * because a non-bus encoder poisoned it must not count a spurious bus_takeover_fallback unless it
 * actually recorded GPU bus work. */
static void test_objc_present_host_backed_and_no_spurious_fallback(void)
{
    const char *envs[] = {
        "NVMTL_BACKEND", "NVMTL_NATIVE_BUS_TAKEOVER", "NVMTL_NATIVE_BUS_PRESENT",
        "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED"
    };
    char saved[4][128];
    memset(saved, 0, sizeof saved);
    for (int i = 0; i < 4; i++) {
        const char *v = getenv(envs[i]);
        if (v) snprintf(saved[i], sizeof saved[i], "%s", v);
        unsetenv(envs[i]);
    }
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    mock.auto_complete = 1;
    const nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_decision dec;
    nvmtl_native_bus_objc_telemetry tel;

    setenv("NVMTL_BACKEND", "native", 1);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    setenv("NVMTL_NATIVE_BUS_PRESENT", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK && nvmtl_native_bus_objc_bus_is_active() == 1,
          "W14D bridge configured for present/fallback contracts");

    const uint64_t present_va = 0x0000000200100000ull;
    nvmtl_native_bus_objc_get_telemetry(&tel);
    const uint64_t base_commits = tel.bus_takeover_commits;
    const uint64_t base_fallbacks = tel.bus_takeover_fallbacks;

    /* Host-backed CAMetalLayer drawable shape: _hostOn=YES, _backBuf=nil -> sid/cookie only, no VA/len/pitch.
     * Must be a clean PASSTHROUGH to the existing native-present / RADV path, never REJECT INVALID_ARG. */
    void *tok_host = (void *)(uintptr_t)0x9501;
    memset(&dec, 0, sizeof dec);
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_host, 42u, 0ull, 0ull, 64u, 64u, 0u,
                                                      1, 0, 0ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_PRESENT_STATE,
          "host-backed present record without VMID-B backing passes through cleanly");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_host, 42u, present_va, 0ull, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH,
          "present record with zero length passes through");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_host, 42u, present_va, 16384ull, 64u, 64u, 0u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH,
          "present record with zero pitch passes through");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_host, 42u, present_va, 16384ull, 0u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT && dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG,
          "present record with zero width still rejects INVALID_ARG");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_host, 42u, present_va, 16384ull, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 2, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT && dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG,
          "present record with bad depth flag still rejects INVALID_ARG");
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_host, NULL, NULL) == 0,
          "pass-through present opened no session and takes over nothing");
    nvmtl_native_bus_objc_session_finish(tok_host, 0);

    /* A command buffer with no bus work at all is not a bus fallback. */
    void *tok_none = (void *)(uintptr_t)0x9502;
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_none, NULL, NULL) == 0,
          "no-session takeover returns 0");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_commits == base_commits && tel.bus_takeover_fallbacks == base_fallbacks,
          "clean pass-through/no-session commands count zero fallbacks");

    /* A poisoned command buffer (render/compute encoder) records no present session. */
    void *tok_pois = (void *)(uintptr_t)0x9503;
    nvmtl_native_bus_objc_mark_unsupported(tok_pois, "encoder.render");
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_pois, 42u, present_va, 16384ull, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP,
          "poisoned command buffer present record passes through without a session");
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_pois, NULL, NULL) == 0,
          "poisoned present-only token takes over nothing");
    nvmtl_native_bus_objc_session_finish(tok_pois, 0);

    /* Sync-only session on a poisoned command buffer (event wait/signal recorded before the render
     * encoder) is discarded silently: it never carried GPU bus work, so no spurious fallback. */
    void *tok_sync = (void *)(uintptr_t)0x9504, *ev = (void *)(uintptr_t)0x9505;
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok_sync, ev, 1ull, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "sync-only event signal opens a session");
    nvmtl_native_bus_objc_mark_unsupported(tok_sync, "encoder.render");
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_sync, NULL, NULL) == 0,
          "sync-only poisoned session refuses takeover");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_fallbacks == base_fallbacks,
          "sync-only poisoned session does not count a bus fallback");

    void *tok_sync2 = (void *)(uintptr_t)0x9506;
    nvmtl_native_bus_objc_mark_unsupported(tok_sync2, "encoder.render");
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok_sync2, ev, 2ull, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP,
          "event signal on an already-poisoned command buffer opens no session");
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_sync2, NULL, NULL) == 0,
          "already-poisoned event token takes over nothing");
    nvmtl_native_bus_objc_session_finish(tok_sync2, 0);

    /* Genuine GPU bus work on a poisoned command buffer still counts one fallback. */
    void *tok_gpu = (void *)(uintptr_t)0x9507;
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_gpu, 42u, present_va, 16384ull, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "backed present record opens a GFX session");
    nvmtl_native_bus_objc_mark_unsupported(tok_gpu, "encoder.render");
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_gpu, NULL, NULL) == 0,
          "poisoned GPU-work session refuses takeover");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_fallbacks == base_fallbacks + 1ull,
          "poisoned GPU-work session counts exactly one fallback");

    /* A healthy present-only command buffer still commits through the unified bus. */
    void *tok_ok = (void *)(uintptr_t)0x9508;
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_ok, 42u, present_va, 16384ull, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "healthy present-only session recorded");
    takeover_wait_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_ok, takeover_done_cb, &ctx) == 1,
          "healthy present-only session commits via TAKEOVER");
    for (int i = 0; i < 1000 && !__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE); i++) usleep(1000);
    CHECK(__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE) == 1 && ctx.status == 0 && ctx.seq != 0ull,
          "present-only takeover completion fires OK");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_commits == base_commits + 1ull &&
          tel.bus_takeover_fallbacks == base_fallbacks + 1ull,
          "healthy present commit advances commits and leaves fallbacks unchanged");

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "W14D present/fallback teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    for (int i = 0; i < 4; i++) {
        if (saved[i][0]) setenv(envs[i], saved[i], 1); else unsetenv(envs[i]);
    }
}

int main(void)
{
    test_four_stage_bus_ordering();
    test_objc_multisession_blit_present_takeover();
    test_objc_present_host_backed_and_no_spurious_fallback();
    printf("test_wave14_nm2_bus_e2e: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
