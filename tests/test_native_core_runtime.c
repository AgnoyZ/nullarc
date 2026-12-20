/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * tests/test_native_core_runtime.c - Item 189 (P8-4): Synthetic offline
 * ASan + UBSan end-to-end test suite for the Standalone Native Metal Core
 * Runtime Orchestrator (nvmtl_native_core_runtime.h/.c).
 *
 * Strictly offline, CPU-only, zero Vulkan, zero RADV, zero IOKit, zero live
 * GPU submissions. Uses nvmtl_native_mock_transport and a temporary mkdtemp
 * cache directory cleaned up on exit.
 */
#define _DARWIN_C_SOURCE 1

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvmtl_native_core_runtime.h"

/* ---- Test Framework -------------------------------------------------------------------------------------------- */

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        if (cond) {                                                             \
            g_pass++;                                                           \
        } else {                                                                \
            g_fail++;                                                           \
            fprintf(stderr, "FAIL [%s:%d]: " fmt "\n",                          \
                    __FILE__, __LINE__, ##__VA_ARGS__);                         \
        }                                                                       \
    } while (0)

/* ---- Temp Directory Helpers ------------------------------------------------------------------------------------ */

static int make_temp_dir(char *out_buf, size_t cap)
{
    if (!out_buf || cap < 64u) return -1;
    snprintf(out_buf, cap, "/tmp/nvmtl_core_rt_test_XXXXXX");
    return mkdtemp(out_buf) ? 0 : -1;
}

static void rm_tree(const char *path)
{
    if (!path || !path[0]) return;
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *ent = NULL;
    char child[1024];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            rm_tree(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(d);
    (void)rmdir(path);
}

/* ---- Synthetic GFX11 Shader Fixtures & Pluggable Compiler ------------------------------------------------------ */

typedef struct {
    uint32_t compile_calls;
    uint32_t scratch_override;
    int      force_fail;
} synth_compiler_ctx;

static void fill_synth_meta(nvmtl_isa_entry_meta_t *m,
                            const char *entry_name,
                            uint32_t stage,
                            uint8_t ir_seed,
                            uint32_t scratch_bytes)
{
    memset(m, 0, sizeof(*m));
    m->air_nir_abi_version = (stage == NVMTL_ISA_STAGE_CS)
                             ? NVMTL_ISA_ABI_COMPUTE_V1
                             : NVMTL_ISA_ABI_GRAPHICS_V2;
    m->stage = stage;
    m->gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    m->wave_size = 32u;
    m->flags = 0u;
    snprintf(m->entry_name, sizeof(m->entry_name), "%s", entry_name);
    for (uint32_t i = 0u; i < NVMTL_ISA_SHA256_BYTES; i++) {
        m->input_ir_sha256[i] = (uint8_t)(ir_seed + i);
        m->spec_constants_sha256[i] = (uint8_t)(0x40u + i);
        m->compiler_build_fingerprint[i] = (uint8_t)(0xA0u + i);
    }
    m->rsrc1 = 0x00000040u;
    m->rsrc2 = 0x00000004u;
    m->rsrc3 = 0u;
    m->rsrc4 = 0u;
    m->lds_bytes = 0u;
    m->scratch_bytes = scratch_bytes;
    m->spi_ps_input_ena = (stage == NVMTL_ISA_STAGE_PS) ? 0x00000002u : 0u;
    m->spi_ps_input_addr = (stage == NVMTL_ISA_STAGE_PS) ? 0x00000002u : 0u;
    m->num_sgprs = 32u;
    m->num_vgprs = 24u;
}

static int synth_compile_fn(void *user_ctx,
                            const nvmtl_isa_entry_meta_t *request_meta,
                            nvmtl_isa_entry_meta_t *out_meta,
                            uint8_t **out_code, size_t *out_code_size,
                            uint8_t **out_resources, size_t *out_resource_size)
{
    synth_compiler_ctx *ctx = (synth_compiler_ctx *)user_ctx;
    if (ctx) ctx->compile_calls++;
    if (ctx && ctx->force_fail) return -1;

    *out_meta = *request_meta;
    if (ctx && ctx->scratch_override != UINT32_MAX) {
        out_meta->scratch_bytes = ctx->scratch_override;
    }

    /* Synthetic GFX11 ISA body (64 bytes, ends with s_endpgm 0xBFB00000). */
    const size_t code_len = 64u;
    uint32_t *code = (uint32_t *)calloc(code_len / 4u, sizeof(uint32_t));
    if (!code) return -1;
    for (size_t i = 0u; i < (code_len / 4u) - 1u; i++) {
        code[i] = 0xBF800000u; /* s_nop 0 */
    }
    code[(code_len / 4u) - 1u] = 0xBFB00000u; /* s_endpgm */

    const size_t res_len = 32u;
    uint8_t *res = (uint8_t *)calloc(1u, res_len);
    if (!res) {
        free(code);
        return -1;
    }
    res[0] = (uint8_t)(request_meta->stage & 0xFFu);
    res[1] = (uint8_t)(request_meta->input_ir_sha256[0]);

    *out_code = (uint8_t *)code;
    *out_code_size = code_len;
    *out_resources = res;
    *out_resource_size = res_len;
    return 0;
}

/* Valid 2-dword PKT3_NOP (type 3, op 0x10, count=0 -> 1 payload dword). */
static const uint32_t kSynthNopPkt[2] = { 0xC0001000u, 0x00000000u };

typedef struct {
    uint32_t count;
    uint64_t seqs[512];
    nvmtl_native_queue_kind queues[512];
    nvmtl_native_core_runtime_status statuses[512];
} cb_trace;

static void record_cb(void *user_ctx,
                      nvmtl_native_queue_kind queue_kind,
                      uint64_t submit_seq,
                      nvmtl_native_core_runtime_status status)
{
    cb_trace *tr = (cb_trace *)user_ctx;
    if (!tr || tr->count >= 512u) return;
    tr->seqs[tr->count] = submit_seq;
    tr->queues[tr->count] = queue_kind;
    tr->statuses[tr->count] = status;
    tr->count++;
}

/* ---- Test 1: Cold-start -> Compile -> Disk Cache -> Destroy -> Warm Restart -> Prewarm Hit --------------------- */

static void test_cold_to_warm_prewarm_cache(void)
{
    char cache_dir[256];
    CHECK(make_temp_dir(cache_dir, sizeof(cache_dir)) == 0, "mkdtemp failed");

    nvmtl_isa_entry_meta_t cs_meta;
    nvmtl_isa_entry_meta_t ps_meta;
    fill_synth_meta(&cs_meta, "synth_cs_main", NVMTL_ISA_STAGE_CS, 0x11u, 0u);
    fill_synth_meta(&ps_meta, "synth_ps_main", NVMTL_ISA_STAGE_PS, 0x22u, 4096u);

    /* Cold run: compile both pipelines and persist into ISA disk cache. */
    nvmtl_native_mock_transport mock1;
    nvmtl_native_mock_init(&mock1);
    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock1));
    snprintf(cfg.isa_cache_dir, sizeof(cfg.isa_cache_dir), "%s", cache_dir);
    cfg.isa_cache_auto_prewarm = 1;

    nvmtl_native_core_runtime *rt1 = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt1) == NVMTL_CORE_RT_OK && rt1 != NULL,
          "cold runtime create failed");

    synth_compiler_ctx comp1 = { .compile_calls = 0u, .scratch_override = UINT32_MAX, .force_fail = 0 };
    uint64_t h_cs = 0ull, h_ps = 0ull, h_cs_dup = 0ull;
    nvmtl_native_core_pipeline_info info_cs, info_ps, info_dup;

    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt1, &cs_meta, synth_compile_fn, &comp1, &h_cs, &info_cs)
          == NVMTL_CORE_RT_OK, "cold resolve CS failed");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt1, &ps_meta, synth_compile_fn, &comp1, &h_ps, &info_ps)
          == NVMTL_CORE_RT_OK, "cold resolve PS failed");
    CHECK(comp1.compile_calls == 2u, "expected 2 cold compile calls, got %u", comp1.compile_calls);
    CHECK(info_cs.from_disk_cache == 0 && info_cs.from_prewarm == 0, "cold CS should be compiled");
    CHECK(info_ps.scratch_bytes_per_wave == 4096u, "PS scratch bytes mismatch");
    CHECK(info_cs.isa_gpu_va != 0ull && info_ps.isa_gpu_va != 0ull, "ISA BO GPU VA missing");

    /* Repeated resolve hits resident table with 0 extra compiles. */
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt1, &cs_meta, synth_compile_fn, &comp1, &h_cs_dup, &info_dup)
          == NVMTL_CORE_RT_OK, "resident resolve failed");
    CHECK(h_cs_dup == h_cs && comp1.compile_calls == 2u, "resident hit should reuse handle without compiling");

    nvmtl_native_core_runtime_stats st1;
    nvmtl_native_core_runtime_get_stats(rt1, &st1);
    CHECK(st1.pipeline_compile_calls == 2u, "stats compile calls mismatch");
    CHECK(st1.pipeline_resident_hits == 1u, "stats resident hits mismatch");
    CHECK(st1.pipeline_isa_upload_bytes == 128u, "stats ISA upload bytes mismatch");
    CHECK(st1.isa_cache_enabled == 1, "ISA cache should be enabled");

    nvmtl_native_core_runtime_destroy(rt1);
    CHECK(mock1.live_bos == 0u, "cold runtime leaked %u BOs", mock1.live_bos);
    nvmtl_native_mock_cleanup(&mock1);

    /* Warm restart #1: auto-prewarm loads both pipelines into resident table -> 0 compiler calls! */
    nvmtl_native_mock_transport mock2;
    nvmtl_native_mock_init(&mock2);
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock2));
    snprintf(cfg.isa_cache_dir, sizeof(cfg.isa_cache_dir), "%s", cache_dir);
    cfg.isa_cache_auto_prewarm = 1;

    nvmtl_native_core_runtime *rt2 = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt2) == NVMTL_CORE_RT_OK && rt2 != NULL,
          "warm runtime create failed");

    nvmtl_native_core_runtime_stats st2;
    nvmtl_native_core_runtime_get_stats(rt2, &st2);
    CHECK(st2.isa_prewarm_loaded == 2u, "expected 2 prewarmed pipelines, got %llu",
          (unsigned long long)st2.isa_prewarm_loaded);
    CHECK(st2.resident_pipelines == 2u, "expected 2 resident pipelines after prewarm");

    synth_compiler_ctx comp2 = { .compile_calls = 0u, .scratch_override = UINT32_MAX, .force_fail = 1 };
    uint64_t h_cs2 = 0ull, h_ps2 = 0ull;
    nvmtl_native_core_pipeline_info info_cs2, info_ps2;
    /* Even with compile_fn=NULL (or failing), warm resolve succeeds via prewarmed resident entries! */
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt2, &cs_meta, NULL, NULL, &h_cs2, &info_cs2)
          == NVMTL_CORE_RT_OK, "warm prewarm CS resolve failed");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt2, &ps_meta, synth_compile_fn, &comp2, &h_ps2, &info_ps2)
          == NVMTL_CORE_RT_OK, "warm prewarm PS resolve failed");
    CHECK(comp2.compile_calls == 0u, "expected 0 compile calls on warm prewarm hit");
    CHECK(info_cs2.from_prewarm == 1 && info_cs2.from_disk_cache == 1, "CS should be marked from_prewarm");
    CHECK(info_ps2.from_prewarm == 1 && info_ps2.scratch_bytes_per_wave == 4096u, "PS prewarm metadata mismatch");

    nvmtl_native_core_runtime_destroy(rt2);
    CHECK(mock2.live_bos == 0u, "warm runtime #1 leaked %u BOs", mock2.live_bos);
    nvmtl_native_mock_cleanup(&mock2);

    /* Warm restart #2: auto-prewarm OFF -> direct disk cache load path (still 0 compiler calls!). */
    nvmtl_native_mock_transport mock3;
    nvmtl_native_mock_init(&mock3);
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock3));
    snprintf(cfg.isa_cache_dir, sizeof(cfg.isa_cache_dir), "%s", cache_dir);
    cfg.isa_cache_auto_prewarm = 0;

    nvmtl_native_core_runtime *rt3 = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt3) == NVMTL_CORE_RT_OK && rt3 != NULL,
          "warm runtime #2 create failed");
    synth_compiler_ctx comp3 = { .compile_calls = 0u, .scratch_override = UINT32_MAX, .force_fail = 1 };
    uint64_t h_cs3 = 0ull;
    nvmtl_native_core_pipeline_info info_cs3;
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt3, &cs_meta, synth_compile_fn, &comp3, &h_cs3, &info_cs3)
          == NVMTL_CORE_RT_OK, "direct disk cache load failed");
    CHECK(comp3.compile_calls == 0u, "expected 0 compile calls on direct disk cache hit");
    CHECK(info_cs3.from_disk_cache == 1 && info_cs3.from_prewarm == 0, "direct disk hit flags mismatch");

    nvmtl_native_core_runtime_stats st3;
    nvmtl_native_core_runtime_get_stats(rt3, &st3);
    CHECK(st3.pipeline_disk_cache_hits == 1u && st3.pipeline_compile_calls == 0u,
          "direct disk cache telemetry mismatch");

    nvmtl_native_core_runtime_destroy(rt3);
    CHECK(mock3.live_bos == 0u, "warm runtime #2 leaked %u BOs", mock3.live_bos);
    nvmtl_native_mock_cleanup(&mock3);

    rm_tree(cache_dir);
}

/* ---- Test 2: Dynamic GFX11 Scratch Growth (0B -> 4KiB -> 16KiB) & EOP-Pinned Retirement ----------------------- */

static void test_dynamic_scratch_growth_and_eop_retirement(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);

    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock));

    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL,
          "runtime create failed");

    synth_compiler_ctx comp = { .compile_calls = 0u, .scratch_override = UINT32_MAX, .force_fail = 0 };
    nvmtl_isa_entry_meta_t m0, m4k, m16k;
    fill_synth_meta(&m0,   "cs_scratch_0",   NVMTL_ISA_STAGE_CS, 0x30u, 0u);
    fill_synth_meta(&m4k,  "cs_scratch_4k",  NVMTL_ISA_STAGE_CS, 0x31u, 4096u);
    fill_synth_meta(&m16k, "cs_scratch_16k", NVMTL_ISA_STAGE_CS, 0x32u, 16384u);

    uint64_t p0 = 0ull, p4k = 0ull, p16k = 0ull;
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &m0,   synth_compile_fn, &comp, &p0,   NULL) == NVMTL_CORE_RT_OK, "p0 resolve");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &m4k,  synth_compile_fn, &comp, &p4k,  NULL) == NVMTL_CORE_RT_OK, "p4k resolve");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &m16k, synth_compile_fn, &comp, &p16k, NULL) == NVMTL_CORE_RT_OK, "p16k resolve");

    /* Submission 1: 0B scratch -> emits zeroed COMPUTE scratch regs (7 dwords), 0 scratch BOs allocated. */
    nvmtl_native_core_cmdbuf *cb1 = NULL;
    uint64_t seq1 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb1) == NVMTL_CORE_RT_OK, "cb1 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb1, p0, 0u) == NVMTL_CORE_RT_OK, "cb1 bind p0");
    CHECK(nvmtl_native_core_cmdbuf_ib_dwords(cb1) == NVMTL_SCRATCH_COMPUTE_CONFIG_DWORDS, "cb1 scratch dwords");
    CHECK(nvmtl_native_core_cmdbuf_end(cb1) == NVMTL_CORE_RT_OK, "cb1 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb1, NULL, NULL, &seq1) == NVMTL_CORE_RT_OK && seq1 == 1ull, "cb1 commit");

    nvmtl_native_core_runtime_stats st;
    nvmtl_native_core_runtime_get_stats(rt, &st);
    CHECK(st.scratch_bos_allocated == 0u && st.scratch_growth_events == 0u,
          "0B pipeline should not allocate scratch BO");

    /* Submission 2: 4KiB/wave -> grows scratch ring (1st scratch BO allocated, active_va_1). */
    nvmtl_native_core_cmdbuf *cb2 = NULL;
    uint64_t seq2 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb2) == NVMTL_CORE_RT_OK, "cb2 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb2, p4k, 0u) == NVMTL_CORE_RT_OK, "cb2 bind p4k");
    CHECK(nvmtl_native_core_cmdbuf_end(cb2) == NVMTL_CORE_RT_OK, "cb2 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb2, NULL, NULL, &seq2) == NVMTL_CORE_RT_OK && seq2 == 2ull, "cb2 commit");

    nvmtl_native_core_runtime_get_stats(rt, &st);
    uint64_t va_4k = st.scratch[NVMTL_NATIVE_QUEUE_COMPUTE].active_va;
    CHECK(st.scratch_growth_events == 1u && st.scratch_bos_allocated == 1u && va_4k != 0ull,
          "4KiB growth failed");
    CHECK(nvmtl_native_mock_find_bo_va(&mock, va_4k) != NULL, "4KiB scratch BO must be live in mock");

    /* Submission 3 (while seq2 is STILL IN FLIGHT!): 16KiB/wave -> allocates 2nd scratch BO,
     * defers old 4KiB BO until seq2 completes! */
    nvmtl_native_core_cmdbuf *cb3 = NULL;
    uint64_t seq3 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb3) == NVMTL_CORE_RT_OK, "cb3 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb3, p16k, 0u) == NVMTL_CORE_RT_OK, "cb3 bind p16k");
    CHECK(nvmtl_native_core_cmdbuf_end(cb3) == NVMTL_CORE_RT_OK, "cb3 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb3, NULL, NULL, &seq3) == NVMTL_CORE_RT_OK && seq3 == 3ull, "cb3 commit");

    nvmtl_native_core_runtime_get_stats(rt, &st);
    uint64_t va_16k = st.scratch[NVMTL_NATIVE_QUEUE_COMPUTE].active_va;
    CHECK(st.scratch_growth_events == 2u && st.scratch_bos_allocated == 2u, "16KiB growth count mismatch");
    CHECK(va_16k != 0ull && va_16k != va_4k, "16KiB scratch BO must have distinct VA");
    CHECK(st.scratch_bos_retired == 0u, "old 4KiB scratch BO must NOT be retired before seq2 EOP");
    CHECK(st.scratch[NVMTL_NATIVE_QUEUE_COMPUTE].retired_pending_count == 1u,
          "expected 1 deferred scratch BO pending seq2");
    CHECK(nvmtl_native_mock_find_bo_va(&mock, va_4k) != NULL,
          "old 4KiB scratch BO must stay live & pinned while seq2 is in flight");

    /* Complete seq1 only -> seq2 still in flight -> 4KiB scratch BO must STILL remain pinned & live. */
    CHECK(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull) == NVMTL_NATIVE_OK, "complete 1");
    nvmtl_native_core_poll_result pres;
    CHECK(nvmtl_native_core_runtime_poll(rt, &pres) == NVMTL_CORE_RT_OK, "poll 1");
    CHECK(pres.scratch_bos_retired == 0u, "4KiB scratch BO retired prematurely at seq1");
    CHECK(nvmtl_native_mock_find_bo_va(&mock, va_4k) != NULL, "4KiB scratch BO freed before seq2");

    /* Complete seq2 -> poll retires old 4KiB scratch BO cleanly while 16KiB BO stays active. */
    CHECK(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, 2ull) == NVMTL_NATIVE_OK, "complete 2");
    CHECK(nvmtl_native_core_runtime_poll(rt, &pres) == NVMTL_CORE_RT_OK, "poll 2");
    CHECK(pres.scratch_bos_retired == 1u, "expected 1 retired scratch BO at seq2, got %u", pres.scratch_bos_retired);
    CHECK(nvmtl_native_mock_find_bo_va(&mock, va_4k) == NULL, "old 4KiB scratch BO was not freed after seq2 EOP");
    CHECK(nvmtl_native_mock_find_bo_va(&mock, va_16k) != NULL, "active 16KiB scratch BO must stay live");

    /* Submission 4: bind smaller 4KiB pipeline -> reuses 16KiB high-water scratch BO (0 new growth). */
    nvmtl_native_core_cmdbuf *cb4 = NULL;
    uint64_t seq4 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb4) == NVMTL_CORE_RT_OK, "cb4 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb4, p4k, 0u) == NVMTL_CORE_RT_OK, "cb4 bind p4k");
    CHECK(nvmtl_native_core_cmdbuf_end(cb4) == NVMTL_CORE_RT_OK, "cb4 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb4, NULL, NULL, &seq4) == NVMTL_CORE_RT_OK && seq4 == 4ull, "cb4 commit");

    nvmtl_native_core_runtime_get_stats(rt, &st);
    CHECK(st.scratch_growth_events == 2u && st.scratch[NVMTL_NATIVE_QUEUE_COMPUTE].reuse_count >= 1u,
          "4KiB pipeline should reuse 16KiB high-water scratch ring");

    /* Complete seq4 and clean up. */
    CHECK(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, 4ull) == NVMTL_NATIVE_OK, "complete 4");
    CHECK(nvmtl_native_core_cmdbuf_wait(cb4, 0ull) == NVMTL_CORE_RT_OK, "wait cb4");

    nvmtl_native_core_cmdbuf_destroy(cb1);
    nvmtl_native_core_cmdbuf_destroy(cb2);
    nvmtl_native_core_cmdbuf_destroy(cb3);
    nvmtl_native_core_cmdbuf_destroy(cb4);
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(mock.live_bos == 0u, "scratch test leaked %u BOs", mock.live_bos);
    nvmtl_native_mock_cleanup(&mock);
}

/* ---- Test 3: MTLHeap Sub-Allocation, Aliasing, Deferred Retirement & Compute->GFX MTLEvent Handoff ------------ */

static void test_heap_aliasing_and_cross_queue_handoff(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);

    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock));

    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL,
          "runtime create failed");

    /* Create a 1 MiB Placement heap owned by the Compute queue (64 KiB alignment). */
    uint64_t heap_h = 0ull;
    nvmtl_native_core_heap_info hinfo;
    CHECK(nvmtl_native_core_runtime_create_heap(
              rt, 1024ull * 1024ull, 65536ull, 0u,
              NVMTL_HEAP_TYPE_PLACEMENT, NVMTL_NATIVE_QUEUE_COMPUTE,
              &heap_h, &hinfo) == NVMTL_CORE_RT_OK, "create heap failed");

    /* Sub-allocate A (256 KiB @ offset 0) and B (256 KiB @ offset 256 KiB). */
    nvmtl_native_core_heap_alloc alloc_a, alloc_b, alloc_alias;
    CHECK(nvmtl_native_core_runtime_alloc_placement_from_heap(
              rt, heap_h, 0ull, 256ull * 1024ull, 65536u, NVMTL_HEAP_HAZARD_TRACKED, &alloc_a)
          == NVMTL_CORE_RT_OK, "alloc A failed");
    CHECK(nvmtl_native_core_runtime_alloc_placement_from_heap(
              rt, heap_h, 256ull * 1024ull, 256ull * 1024ull, 65536u, NVMTL_HEAP_HAZARD_TRACKED, &alloc_b)
          == NVMTL_CORE_RT_OK, "alloc B failed");

    /* Create two cross-queue MTLEvents (cs_to_gfx and gfx_done) and an intra-queue Compute MTLFence. */
    uint32_t ev_cs_to_gfx = 0u, ev_gfx_done = 0u, fence_id = 0u;
    uint64_t ev_va = 0ull, ev2_va = 0ull, fence_va = 0ull;
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_cs_to_gfx, &ev_va) == NVMTL_CORE_RT_OK && ev_va != 0ull,
          "create cs_to_gfx event failed");
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_gfx_done, &ev2_va) == NVMTL_CORE_RT_OK && ev2_va != 0ull && ev2_va != ev_va,
          "create gfx_done event failed");
    CHECK(nvmtl_native_core_runtime_create_fence(rt, &fence_id, &fence_va) == NVMTL_CORE_RT_OK && fence_va != 0ull,
          "create fence failed");

    /* Compute CB #1: uses alloc_a, updates & waits intra-queue fence, signals ev_cs_to_gfx=1. */
    cb_trace trace;
    memset(&trace, 0, sizeof(trace));

    nvmtl_native_core_cmdbuf *cb_cs1 = NULL;
    uint64_t cs_seq1 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb_cs1) == NVMTL_CORE_RT_OK, "cs1 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_use_heap_alloc(cb_cs1, heap_h, alloc_a.alloc_id) == NVMTL_CORE_RT_OK, "cs1 use A");
    CHECK(nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb_cs1, kSynthNopPkt, 2u) == NVMTL_CORE_RT_OK, "cs1 nop");
    CHECK(nvmtl_native_core_cmdbuf_encode_update_fence(cb_cs1, fence_id) == NVMTL_CORE_RT_OK, "cs1 update fence");
    CHECK(nvmtl_native_core_cmdbuf_encode_wait_fence(cb_cs1, fence_id) == NVMTL_CORE_RT_OK, "cs1 wait fence");
    CHECK(nvmtl_native_core_cmdbuf_encode_signal_event(
              cb_cs1, ev_cs_to_gfx, 1ull, NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH) == NVMTL_CORE_RT_OK, "cs1 signal ev=1");
    CHECK(nvmtl_native_core_cmdbuf_end(cb_cs1) == NVMTL_CORE_RT_OK, "cs1 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb_cs1, record_cb, &trace, &cs_seq1) == NVMTL_CORE_RT_OK && cs_seq1 == 1ull,
          "cs1 commit");

    /* GFX CB #1: waits for ev_cs_to_gfx >= 1 (cross-queue handoff), signals ev_gfx_done=1.
     * Also verify intra-queue Compute fence cannot be used on GFX queue (ERR_FENCE_SCOPE). */
    nvmtl_native_core_cmdbuf *cb_gfx1 = NULL;
    uint64_t gfx_seq1 = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_GFX, &cb_gfx1) == NVMTL_CORE_RT_OK, "gfx1 begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_wait_fence(cb_gfx1, fence_id) == NVMTL_CORE_RT_ERR_FENCE_SCOPE,
          "cross-queue MTLFence use must fail with ERR_FENCE_SCOPE");
    CHECK(nvmtl_native_core_cmdbuf_encode_wait_event(cb_gfx1, ev_cs_to_gfx, 1ull, UINT64_MAX, 4u) == NVMTL_CORE_RT_OK,
          "gfx1 wait ev_cs_to_gfx=1");
    CHECK(nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb_gfx1, kSynthNopPkt, 2u) == NVMTL_CORE_RT_OK, "gfx1 nop");
    CHECK(nvmtl_native_core_cmdbuf_encode_signal_event(
              cb_gfx1, ev_gfx_done, 1ull, NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS) == NVMTL_CORE_RT_OK, "gfx1 signal ev_gfx_done=1");
    CHECK(nvmtl_native_core_cmdbuf_end(cb_gfx1) == NVMTL_CORE_RT_OK, "gfx1 end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb_gfx1, record_cb, &trace, &gfx_seq1) == NVMTL_CORE_RT_OK && gfx_seq1 == 1ull,
          "gfx1 commit");

    /* Mark alloc_b aliasable and create a tracked aliased placement overlay at offset 256 KiB
     * (fence 2 > alloc_b fence 1 -> allowed). */
    CHECK(nvmtl_native_core_runtime_heap_make_aliasable(rt, heap_h, alloc_b.alloc_id) == NVMTL_CORE_RT_OK,
          "make_aliasable B");
    CHECK(nvmtl_native_core_runtime_alloc_placement_from_heap(
              rt, heap_h, 256ull * 1024ull, 128ull * 1024ull, 65536u, NVMTL_HEAP_HAZARD_TRACKED, &alloc_alias)
          == NVMTL_CORE_RT_OK, "aliased placement over B failed");
    CHECK(alloc_alias.info.aliased == 1, "overlay should be marked aliased");

    /* Free alloc_a WHILE Compute CB #1 (seq=1) is STILL IN FLIGHT -> deferred retirement!
     * Attempting to placement-allocate at offset 0 MUST fail with ERR_DEFERRED (no premature reuse). */
    CHECK(nvmtl_native_core_runtime_free_to_heap(rt, heap_h, alloc_a.alloc_id) == NVMTL_CORE_RT_OK, "free A");
    nvmtl_heap_stats hst;
    CHECK(nvmtl_native_core_runtime_get_heap_stats(rt, heap_h, &hst) == NVMTL_CORE_RT_OK, "heap stats");
    CHECK(hst.deferred_bytes == 256ull * 1024ull && hst.deferred_count == 1u,
          "A should be parked in deferred queue before EOP");

    nvmtl_native_core_heap_alloc reuse_try;
    CHECK(nvmtl_native_core_runtime_alloc_placement_from_heap(
              rt, heap_h, 0ull, 256ull * 1024ull, 65536u, NVMTL_HEAP_HAZARD_TRACKED, &reuse_try)
          == NVMTL_CORE_RT_ERR_DEFERRED, "premature reuse of deferred range must fail with ERR_DEFERRED");

    /* Complete Compute seq 1 -> poll retires A and ev_cs_to_gfx=1, then complete GFX seq 1 -> retires ev_gfx_done=1. */
    CHECK(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull) == NVMTL_NATIVE_OK, "complete cs 1");
    nvmtl_native_core_poll_result pres;
    CHECK(nvmtl_native_core_runtime_poll(rt, &pres) == NVMTL_CORE_RT_OK, "poll after cs1");
    CHECK(pres.heap_entries_retired == 1u, "expected 1 retired heap entry");
    CHECK(pres.event_signals_retired == 1u, "expected 1 retired event signal");
    CHECK(trace.count == 1u && trace.queues[0] == NVMTL_NATIVE_QUEUE_COMPUTE && trace.seqs[0] == 1ull,
          "FIFO callback #0 mismatch");

    uint64_t ev_sig = 0ull, ev_comp = 0ull;
    CHECK(nvmtl_native_core_runtime_get_event_state(rt, ev_cs_to_gfx, &ev_sig, &ev_comp) == NVMTL_CORE_RT_OK, "ev state 1");
    CHECK(ev_sig == 1ull && ev_comp == 1ull, "ev_cs_to_gfx state after cs1 mismatch (%llu/%llu)",
          (unsigned long long)ev_sig, (unsigned long long)ev_comp);

    /* Now offset 0 is reclaimed and can be allocated cleanly. */
    CHECK(nvmtl_native_core_runtime_alloc_placement_from_heap(
              rt, heap_h, 0ull, 256ull * 1024ull, 65536u, NVMTL_HEAP_HAZARD_TRACKED, &reuse_try)
          == NVMTL_CORE_RT_OK, "post-EOP reuse of offset 0 should succeed");

    CHECK(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_GFX, 1ull) == NVMTL_NATIVE_OK, "complete gfx 1");
    CHECK(nvmtl_native_core_runtime_poll(rt, &pres) == NVMTL_CORE_RT_OK, "poll after gfx1");
    CHECK(pres.event_signals_retired == 1u, "expected ev_gfx_done signal retired");
    CHECK(trace.count == 2u && trace.queues[1] == NVMTL_NATIVE_QUEUE_GFX && trace.seqs[1] == 1ull,
          "FIFO callback #1 mismatch");
    CHECK(nvmtl_native_core_runtime_get_event_state(rt, ev_gfx_done, &ev_sig, &ev_comp) == NVMTL_CORE_RT_OK, "ev state 2");
    CHECK(ev_sig == 1ull && ev_comp == 1ull, "ev_gfx_done state after gfx1 mismatch");

    nvmtl_native_core_cmdbuf_destroy(cb_cs1);
    nvmtl_native_core_cmdbuf_destroy(cb_gfx1);
    CHECK(nvmtl_native_core_runtime_destroy_heap(rt, heap_h) == NVMTL_CORE_RT_OK, "destroy heap");
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(mock.live_bos == 0u, "heap/handoff test leaked %u BOs", mock.live_bos);
    nvmtl_native_mock_cleanup(&mock);
}

/* ---- Test 4: Cross-Queue Deadlock Detection (Fail-Closed Rejection Before Submission) -------------------------- */

static void test_cross_queue_deadlock_rejection(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);

    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock));

    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL,
          "runtime create failed");

    uint32_t ev_a = 0u, ev_b = 0u;
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_a, NULL) == NVMTL_CORE_RT_OK, "create ev_a");
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_b, NULL) == NVMTL_CORE_RT_OK, "create ev_b");

    /* Construct a 2-queue cycle:
     *   Compute waits on ev_b >= 1 (pending) and signals ev_a = 1.
     *   GFX waits on ev_a >= 1 (pending) and attempts to signal ev_b = 1 -> CYCLE! */
    nvmtl_native_core_cmdbuf *cb_cs = NULL;
    nvmtl_native_core_cmdbuf *cb_gfx = NULL;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb_cs) == NVMTL_CORE_RT_OK, "cs begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_wait_event(cb_cs, ev_b, 1ull, UINT64_MAX, 4u) == NVMTL_CORE_RT_OK,
          "cs wait ev_b=1");
    CHECK(nvmtl_native_core_cmdbuf_encode_signal_event(cb_cs, ev_a, 1ull, NVMTL_SYNC_SIGNAL_CS_DONE)
          == NVMTL_CORE_RT_OK, "cs signal ev_a=1");

    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_GFX, &cb_gfx) == NVMTL_CORE_RT_OK, "gfx begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_wait_event(cb_gfx, ev_a, 1ull, UINT64_MAX, 4u) == NVMTL_CORE_RT_OK,
          "gfx wait ev_a=1");

    uint32_t ib_len_before = nvmtl_native_core_cmdbuf_ib_dwords(cb_gfx);
    CHECK(nvmtl_native_core_cmdbuf_encode_signal_event(cb_gfx, ev_b, 1ull, NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS)
          == NVMTL_CORE_RT_ERR_DEADLOCK, "cross-queue cycle must be rejected with ERR_DEADLOCK");
    CHECK(nvmtl_native_core_cmdbuf_ib_dwords(cb_gfx) == ib_len_before,
          "deadlock rejection must leave IB untouched");

    /* Self-deadlock: Compute already waits on ev_b=1; signaling ev_b=1 on Compute must fail with ERR_DEADLOCK. */
    CHECK(nvmtl_native_core_cmdbuf_encode_signal_event(cb_cs, ev_b, 1ull, NVMTL_SYNC_SIGNAL_CS_DONE)
          == NVMTL_CORE_RT_ERR_DEADLOCK, "self-deadlock must be rejected with ERR_DEADLOCK");

    /* Malformed PM4 dword stream must also be rejected atomically before commit. */
    uint32_t bad_pm4[2] = { 0x00000000u, 0xDEADBEEFu }; /* type 0, not type 3 */
    CHECK(nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb_gfx, bad_pm4, 2u) == NVMTL_CORE_RT_ERR_MALFORMED_PM4,
          "malformed PM4 must be rejected");

    nvmtl_native_core_runtime_stats st;
    nvmtl_native_core_runtime_get_stats(rt, &st);
    CHECK(st.sync.deadlock_rejections >= 2u, "deadlock rejections must be counted in stats");
    CHECK(st.cmdsched.submits_ok == 0u, "zero submissions should have occurred on deadlock");

    nvmtl_native_core_cmdbuf_destroy(cb_cs);
    nvmtl_native_core_cmdbuf_destroy(cb_gfx);
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(mock.live_bos == 0u, "deadlock test leaked %u BOs", mock.live_bos);
    nvmtl_native_mock_cleanup(&mock);
}

/* ---- Test 5: 240-Frame Alternating Compute + GFX Stress Loop with Heap Churn & Event Sync --------------------- */

static void test_multiframe_stress_loop(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);

    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock));
    cfg.ring_slot_count = 16u;
    cfg.retire_depth = 32u;

    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL,
          "stress runtime create failed");

    synth_compiler_ctx comp = { .compile_calls = 0u, .scratch_override = UINT32_MAX, .force_fail = 0 };
    nvmtl_isa_entry_meta_t cs_m, gfx_m;
    fill_synth_meta(&cs_m,  "stress_cs", NVMTL_ISA_STAGE_CS, 0x51u, 2048u);
    fill_synth_meta(&gfx_m, "stress_ps", NVMTL_ISA_STAGE_PS, 0x52u, 1024u);

    uint64_t p_cs = 0ull, p_gfx = 0ull;
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &cs_m,  synth_compile_fn, &comp, &p_cs,  NULL) == NVMTL_CORE_RT_OK, "stress p_cs");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &gfx_m, synth_compile_fn, &comp, &p_gfx, NULL) == NVMTL_CORE_RT_OK, "stress p_gfx");

    uint64_t cs_heap = 0ull, gfx_heap = 0ull;
    CHECK(nvmtl_native_core_runtime_create_heap(
              rt, 2ull * 1024ull * 1024ull, 65536ull, 0u,
              NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_COMPUTE, &cs_heap, NULL) == NVMTL_CORE_RT_OK,
          "stress cs heap");
    CHECK(nvmtl_native_core_runtime_create_heap(
              rt, 2ull * 1024ull * 1024ull, 65536ull, 0u,
              NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_GFX, &gfx_heap, NULL) == NVMTL_CORE_RT_OK,
          "stress gfx heap");

    uint32_t ev_cs_done = 0u, ev_gfx_done = 0u;
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_cs_done, NULL) == NVMTL_CORE_RT_OK, "stress cs event");
    CHECK(nvmtl_native_core_runtime_create_event(rt, &ev_gfx_done, NULL) == NVMTL_CORE_RT_OK, "stress gfx event");

    const uint32_t total_frames = 240u;
    int all_ok = 1;

    for (uint32_t f = 0u; f < total_frames; f++) {
        uint64_t frame_val = (uint64_t)f + 1ull;
        nvmtl_native_core_heap_alloc a_cs, a_gfx;
        if (nvmtl_native_core_runtime_alloc_from_heap(rt, cs_heap, 16384ull, 4096u, NVMTL_HEAP_HAZARD_TRACKED, &a_cs) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_runtime_alloc_from_heap(rt, gfx_heap, 16384ull, 4096u, NVMTL_HEAP_HAZARD_TRACKED, &a_gfx) != NVMTL_CORE_RT_OK) {
            all_ok = 0;
            break;
        }

        /* Compute stage -> signal ev_cs_done = frame_val */
        nvmtl_native_core_cmdbuf *cb_cs = NULL;
        uint64_t cs_seq = 0ull;
        if (nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb_cs) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb_cs, p_cs, 0u) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_use_heap_alloc(cb_cs, cs_heap, a_cs.alloc_id) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_signal_event(cb_cs, ev_cs_done, frame_val, NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_end(cb_cs) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_commit(cb_cs, NULL, NULL, &cs_seq) != NVMTL_CORE_RT_OK) {
            nvmtl_native_core_cmdbuf_destroy(cb_cs);
            all_ok = 0;
            break;
        }

        /* GFX stage -> wait ev_cs_done >= frame_val, signal ev_gfx_done = frame_val */
        nvmtl_native_core_cmdbuf *cb_gfx = NULL;
        uint64_t gfx_seq = 0ull;
        if (nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_GFX, &cb_gfx) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_wait_event(cb_gfx, ev_cs_done, frame_val, UINT64_MAX, 4u) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_bind_pipeline(cb_gfx, p_gfx, 0u) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_use_heap_alloc(cb_gfx, gfx_heap, a_gfx.alloc_id) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_encode_signal_event(cb_gfx, ev_gfx_done, frame_val, NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_end(cb_gfx) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_cmdbuf_commit(cb_gfx, NULL, NULL, &gfx_seq) != NVMTL_CORE_RT_OK) {
            nvmtl_native_core_cmdbuf_destroy(cb_cs);
            nvmtl_native_core_cmdbuf_destroy(cb_gfx);
            all_ok = 0;
            break;
        }

        /* Free both allocations immediately while in flight -> deferred until EOP. */
        if (nvmtl_native_core_runtime_free_to_heap(rt, cs_heap, a_cs.alloc_id) != NVMTL_CORE_RT_OK ||
            nvmtl_native_core_runtime_free_to_heap(rt, gfx_heap, a_gfx.alloc_id) != NVMTL_CORE_RT_OK) {
            nvmtl_native_core_cmdbuf_destroy(cb_cs);
            nvmtl_native_core_cmdbuf_destroy(cb_gfx);
            all_ok = 0;
            break;
        }

        /* Retire in 4-frame pipelined batches to exercise ring wrap + deferred heap coalescing. */
        if (((f + 1u) % 4u) == 0u || f + 1u == total_frames) {
            (void)nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, cs_seq);
            (void)nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_GFX, gfx_seq);
            if (nvmtl_native_core_runtime_poll(rt, NULL) != NVMTL_CORE_RT_OK) {
                nvmtl_native_core_cmdbuf_destroy(cb_cs);
                nvmtl_native_core_cmdbuf_destroy(cb_gfx);
                all_ok = 0;
                break;
            }
        }

        nvmtl_native_core_cmdbuf_destroy(cb_cs);
        nvmtl_native_core_cmdbuf_destroy(cb_gfx);
    }

    CHECK(all_ok == 1, "240-frame stress loop encountered an error");

    nvmtl_native_core_runtime_stats st;
    nvmtl_native_core_runtime_get_stats(rt, &st);
    CHECK(st.cmdbufs_committed == (uint64_t)total_frames * 2ull,
          "expected %u committed cmdbufs, got %llu",
          total_frames * 2u, (unsigned long long)st.cmdbufs_committed);
    CHECK(st.cmdsched.completed_submissions == (uint64_t)total_frames * 2ull,
          "all stress submissions should be completed");
    CHECK(st.heap_used_bytes == 0ull && st.heap_deferred_bytes == 0ull,
          "all heap bytes should be reclaimed (used=%llu deferred=%llu)",
          (unsigned long long)st.heap_used_bytes, (unsigned long long)st.heap_deferred_bytes);
    CHECK(st.heap_reclaimed_count == (uint64_t)total_frames * 2ull,
          "expected %u deferred heap retirements, got %llu",
          total_frames * 2u, (unsigned long long)st.heap_reclaimed_count);
    CHECK(st.event_signals_retired == (uint64_t)total_frames * 2ull,
          "expected %u event signal retirements, got %llu",
          total_frames * 2u, (unsigned long long)st.event_signals_retired);

    nvmtl_native_core_runtime_destroy(rt);
    CHECK(mock.live_bos == 0u, "stress test leaked %u BOs", mock.live_bos);
    nvmtl_native_mock_cleanup(&mock);
}

/* ---- Test 6: Simulated GPU Hang -> Diagnostics -> Quarantine Propagation -> Zero-Leak Teardown ---------------- */

static void test_gpu_hang_quarantine_propagation(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);

    nvmtl_native_core_runtime_config cfg;
    nvmtl_native_core_runtime_config_init(&cfg, nvmtl_native_mock_ops(&mock));
    cfg.hang_timeout_threshold = 2u;

    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&cfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL,
          "hang test runtime create failed");

    /* Allocate a user BO and submit a GFX cmdbuf that never completes. */
    uint64_t user_bo = 0ull;
    CHECK(nvmtl_native_core_runtime_bo_alloc(rt, 4096ull, 4096ull, 0u, &user_bo, NULL) == NVMTL_CORE_RT_OK,
          "alloc user BO");

    nvmtl_native_core_cmdbuf *cb = NULL;
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_GFX, &cb) == NVMTL_CORE_RT_OK, "hang cb begin");
    CHECK(nvmtl_native_core_cmdbuf_encode_pin_bo(cb, user_bo) == NVMTL_CORE_RT_OK, "hang cb pin bo");
    CHECK(nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb, kSynthNopPkt, 2u) == NVMTL_CORE_RT_OK, "hang cb nop");
    CHECK(nvmtl_native_core_cmdbuf_end(cb) == NVMTL_CORE_RT_OK, "hang cb end");
    CHECK(nvmtl_native_core_cmdbuf_commit(cb, NULL, NULL, &seq) == NVMTL_CORE_RT_OK && seq == 1ull, "hang cb commit");

    /* 1st wait times out (below threshold=2) -> ERR_TIMEOUT, not yet quarantined. */
    CHECK(nvmtl_native_core_cmdbuf_wait(cb, 1000000ull) == NVMTL_CORE_RT_ERR_TIMEOUT,
          "1st wait should return ERR_TIMEOUT");
    CHECK(nvmtl_native_core_runtime_is_quarantined(rt) == 0, "should not be quarantined after 1 timeout");

    /* 2nd consecutive wait hits threshold=2 -> latches quarantine across scheduler + device + runtime! */
    CHECK(nvmtl_native_core_cmdbuf_wait(cb, 1000000ull) == NVMTL_CORE_RT_ERR_DEVICE_LOST,
          "2nd wait should latch quarantine and return ERR_DEVICE_LOST");
    CHECK(nvmtl_native_core_runtime_is_quarantined(rt) == 1, "runtime must be quarantined");
    CHECK(mock.reset_calls == 1u, "transport reset_or_quarantine should be invoked once");

    /* Verify structured hang diagnostics snapshot. */
    nvmtl_native_hang_diag diag;
    CHECK(nvmtl_native_core_runtime_get_hang_diag(rt, &diag) == 1, "hang diag must be present");
    CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_GFX, "diag queue mismatch");
    CHECK(diag.stuck_submit_seq == 1ull && diag.wait_target_seq == 1ull, "diag stuck seq mismatch");
    CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT, "diag failure reason mismatch");
    CHECK(diag.pinned_bo_count == 1u, "diag pinned BO count mismatch");

    /* Verify quarantine propagates fail-closed to all subsequent operations (alloc, heap, cmdbuf, poll, pipeline). */
    uint64_t bo2 = 0ull, heap2 = 0ull, pipe2 = 0ull;
    nvmtl_native_core_cmdbuf *cb2 = NULL;
    nvmtl_isa_entry_meta_t m;
    fill_synth_meta(&m, "post_hang_cs", NVMTL_ISA_STAGE_CS, 0x99u, 0u);

    CHECK(nvmtl_native_core_runtime_bo_alloc(rt, 4096ull, 4096ull, 0u, &bo2, NULL) == NVMTL_CORE_RT_ERR_DEVICE_LOST,
          "post-quarantine bo_alloc must fail closed");
    CHECK(nvmtl_native_core_runtime_create_heap(rt, 65536ull, 65536ull, 0u, NVMTL_HEAP_TYPE_AUTOMATIC,
                                                NVMTL_NATIVE_QUEUE_GFX, &heap2, NULL) == NVMTL_CORE_RT_ERR_DEVICE_LOST,
          "post-quarantine create_heap must fail closed");
    CHECK(nvmtl_native_core_runtime_resolve_pipeline(rt, &m, synth_compile_fn, NULL, &pipe2, NULL)
          == NVMTL_CORE_RT_ERR_DEVICE_LOST, "post-quarantine resolve_pipeline must fail closed");
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_COMPUTE, &cb2) == NVMTL_CORE_RT_ERR_DEVICE_LOST,
          "post-quarantine cmdbuf_begin must fail closed");
    CHECK(nvmtl_native_core_runtime_poll(rt, NULL) == NVMTL_CORE_RT_ERR_DEVICE_LOST,
          "post-quarantine poll must fail closed");

    nvmtl_native_core_runtime_stats st;
    nvmtl_native_core_runtime_get_stats(rt, &st);
    CHECK(st.quarantined == 1 && st.post_quarantine_rejects >= 5u,
          "post-quarantine telemetry mismatch (quarantined=%d rejects=%llu)",
          st.quarantined, (unsigned long long)st.post_quarantine_rejects);

    /* Cleanup must succeed cleanly even while quarantined, releasing every BO with zero leaks. */
    CHECK(nvmtl_native_core_runtime_bo_unref(rt, user_bo) == NVMTL_CORE_RT_OK, "unref user BO while quarantined");
    nvmtl_native_core_cmdbuf_destroy(cb);
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(mock.live_bos == 0u, "quarantined teardown leaked %u BOs", mock.live_bos);
    nvmtl_native_mock_cleanup(&mock);
}

/* ---- Main ------------------------------------------------------------------------------------------------------ */

int main(void)
{
    test_cold_to_warm_prewarm_cache();
    test_dynamic_scratch_growth_and_eop_retirement();
    test_heap_aliasing_and_cross_queue_handoff();
    test_cross_queue_deadlock_rejection();
    test_multiframe_stress_loop();
    test_gpu_hang_quarantine_propagation();

    printf("test_native_core_runtime: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
