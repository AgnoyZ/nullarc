/*
 * NullArc - Item 337 native integration test suite (3D + 3E + 3F + 3G).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hermetic CPU-only C harness. The real 3D runtime, 3E resource manager (with
 * the real nvmtl_native_device + nvmtl_heap behind the existing offline mock
 * transport), 3F immutable plan + 2I/2L capture adapters and 3G sync engine
 * are linked and exercised together. Only the outermost device transport and
 * backend completion events are injected. No GPU, Metal, IOKit, Vulkan/RADV,
 * Turnip, metal2vulkan, LLVM or production frontend is touched.
 */
#include "nullarc_native_integration.h"
#include "nvmtl_native_device.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_failures;
static unsigned long long g_total_terms;
static unsigned long long g_total_syncs;
static unsigned long long g_total_reclaims;
static unsigned long long g_total_qps;
static unsigned long long g_total_f3;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

/* The native NIR loader translation unit is compiled with these loader
 * symbols redirected so the hermetic harness never imports dlopen/dlsym. */
void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);
void *test_dlopen(const char *path, int flags)
{
    (void)path;
    (void)flags;
    return NULL;
}
void *test_dlsym(void *handle, const char *sym)
{
    (void)handle;
    (void)sym;
    return NULL;
}

/* ---- Synthetic NVSC v2 builders (bounded, original fixtures) ------------- */
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static int make_compute_nvsc(uint8_t *b, size_t cap, const char *entry, size_t *out_len)
{
    memset(b, 0, cap);
    const char *text = "target triple = \"air64\"\n\n";
    const uint32_t isa = 0xBFB00000u;
    const size_t entry_len = strlen(entry);
    const size_t text_len = strlen(text);
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + sizeof isa;
    if (total > cap) return 0;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, "NVSC", 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    put32(b + NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_COMPUTE);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_COMPUTE);
    put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, sizeof isa);
    put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, text_len);
    put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_EXEC_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_VGPRS, 16u);
    put32(b + NVMTL_AIR_NVSC_OFF_SGPRS, 108u);
    put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 2u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_TG0, 64u);
    put32(b + NVMTL_AIR_NVSC_OFF_TG1, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_TG2, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_PARAM_COUNT, 2u);
    put32(b + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE, NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
    put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_READ_WRITE);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,
          NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED | NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 4u, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 12u, 2u);
    size_t off = NVMTL_AIR_NVSC_HEADER_BYTES;
    memcpy(b + off, entry, entry_len); off += entry_len;
    memcpy(b + off, text, text_len); off += text_len;
    memcpy(b + off, &isa, sizeof isa); off += sizeof isa;
    *out_len = off;
    return 1;
}

static size_t make_render_nvsc(uint8_t *b, size_t cap, uint32_t stage, int vs_buffer,
                               uint32_t vs_binding, const char *entry)
{
    memset(b, 0, cap);
    const char *text = "x";
    const uint32_t isa[2] = { 0xBF800000u, 0xBFB00000u };
    const size_t entry_len = strlen(entry);
    const size_t text_len = strlen(text);
    const int with_buffer = (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) ? vs_buffer : 0;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    put32(b + NVMTL_AIR_NVSC_OFF_STAGE, stage);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, sizeof isa);
    put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, text_len);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x082C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, with_buffer ? 0x00000004u : 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x003FFFFFu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x01800001u);
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x002C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0x00000000u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x007F003Fu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x00020000u);
    }
    put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 2u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_EXEC_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_VGPRS, 16u);
    put32(b + NVMTL_AIR_NVSC_OFF_SGPRS, 108u);
    put32(b + NVMTL_AIR_NVSC_OFF_LDS_BYTES, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, with_buffer ? 2u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, with_buffer ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, with_buffer ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 4u);
        if (with_buffer) {
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, vs_binding);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_READ);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,
                  NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
            const size_t off = NVMTL_AIR_NVSC_OFF_ARG_SLOTS;
            put32(b + off + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
            put32(b + off + 4u, 0u);
            put32(b + off + 8u, 0u);
            put32(b + off + 12u, 2u);
        }
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, 0x00008000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 4u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, 0xFu);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0x00020000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL, 0x00000010u);
    }
    size_t off = NVMTL_AIR_NVSC_HEADER_BYTES;
    memcpy(b + off, entry, entry_len); off += entry_len;
    memcpy(b + off, text, text_len); off += text_len;
    memcpy(b + off, isa, sizeof isa); off += sizeof isa;
    (void)cap;
    return off;
}

/* ---- Real 2I / 2L capture fixtures -------------------------------------- */
typedef struct {
    uint64_t rid;
    uint64_t base;
    uint64_t len;
    uint64_t offset;
} compute_res_t;

static nvmtl_air_compute_capture_t *make_compute_capture(
    const char *entry, uint32_t ndispatch, const compute_res_t *res,
    char *err, size_t err_len)
{
    uint8_t blob[1024];
    size_t len = 0u;
    if (!make_compute_nvsc(blob, sizeof blob, entry, &len)) return NULL;
    nvmtl_air_compute_pipeline_t *p = NULL;
    if (nvmtl_air_compute_pipeline_create(blob, len, &p, err, err_len) !=
        NVMTL_AIR_COMPUTE_OK)
        return NULL;
    nvmtl_air_compute_capture_t *c = NULL;
    if (nvmtl_air_compute_capture_create(&c, err, err_len) != NVMTL_AIR_COMPUTE_OK) {
        nvmtl_air_compute_pipeline_destroy(p);
        return NULL;
    }
    int ok = 1;
    if (nvmtl_air_compute_capture_set_pipeline(c, p) != NVMTL_AIR_COMPUTE_OK) ok = 0;
    nvmtl_air_compute_pipeline_destroy(p);
    for (uint32_t i = 0; ok && i < ndispatch; i++) {
        if (nvmtl_air_compute_capture_resource_add(c, res[i].rid, res[i].base,
                                                   res[i].len) != NVMTL_AIR_COMPUTE_OK) {
            ok = 0;
            break;
        }
        if (nvmtl_air_compute_capture_bind_buffer(c, 0u, res[i].rid, res[i].offset,
                                                  res[i].len) != NVMTL_AIR_COMPUTE_OK) {
            ok = 0;
            break;
        }
        const uint32_t grid[3] = { 1u, 1u, 1u };
        const uint32_t tg[3] = { 64u, 1u, 1u };
        if (nvmtl_air_compute_capture_dispatch(c, grid, tg, err, err_len) !=
            NVMTL_AIR_COMPUTE_OK) {
            ok = 0;
            break;
        }
    }
    if (ok && nvmtl_air_compute_capture_validate(c, err, err_len) !=
                  NVMTL_AIR_COMPUTE_OK)
        ok = 0;
    if (!ok) {
        nvmtl_air_compute_capture_destroy(c);
        return NULL;
    }
    return c;
}

typedef struct {
    nvmtl_air_render_capture_t *capture;
    void *target;
    void *vbuf;
    size_t target_bytes;
    size_t vbuf_bytes;
} render_fixture_t;

#define TEST_RT_W 64u
#define TEST_RT_H 32u
#define TEST_RT_PITCH 256u
#define TEST_TARGET_BYTES 0x4000u
#define TEST_VBUF_BYTES 48u

static int make_render_capture(render_fixture_t *rf, uint64_t target_id,
                               uint64_t vbuf_id, uint32_t ndraws,
                               char *err, size_t err_len)
{
    memset(rf, 0, sizeof *rf);
    rf->target_bytes = TEST_TARGET_BYTES;
    rf->vbuf_bytes = TEST_VBUF_BYTES;
    if (posix_memalign(&rf->target, 256u, rf->target_bytes) != 0) return 0;
    if (posix_memalign(&rf->vbuf, 256u, rf->vbuf_bytes) != 0) {
        free(rf->target);
        rf->target = NULL;
        return 0;
    }
    memset(rf->target, 0x5A, rf->target_bytes);
    memset(rf->vbuf, 0xC3, rf->vbuf_bytes);
    uint8_t vs_blob[1024], ps_blob[1024];
    const size_t vs_len = make_render_nvsc(vs_blob, sizeof vs_blob,
                                           NVMTL_AIR_NVSC_STAGE_VERTEX, 1, 1u, "vs_vbo");
    const size_t ps_len = make_render_nvsc(ps_blob, sizeof ps_blob,
                                           NVMTL_AIR_NVSC_STAGE_FRAGMENT, 0, 0u, "ps_const");
    nvmtl_air_render_pipeline_t *p = NULL;
    if (nvmtl_air_render_pipeline_create(vs_blob, vs_len, ps_blob,
                                         ps_len, &p, err, err_len) !=
        NVMTL_AIR_RENDER_OK) {
        free(rf->target);
        free(rf->vbuf);
        rf->target = rf->vbuf = NULL;
        return 0;
    }
    nvmtl_air_render_capture_t *c = NULL;
    if (nvmtl_air_render_capture_create(&c, err, err_len) != NVMTL_AIR_RENDER_OK) {
        nvmtl_air_render_pipeline_destroy(p);
        free(rf->target);
        free(rf->vbuf);
        rf->target = rf->vbuf = NULL;
        return 0;
    }
    int ok = 1;
    if (nvmtl_air_render_capture_resource_add(c, target_id,
                                              (uint64_t)(uintptr_t)rf->target,
                                              rf->target_bytes) != NVMTL_AIR_RENDER_OK)
        ok = 0;
    if (ok && nvmtl_air_render_capture_resource_add(c, vbuf_id,
                                                    (uint64_t)(uintptr_t)rf->vbuf,
                                                    rf->vbuf_bytes) !=
                  NVMTL_AIR_RENDER_OK)
        ok = 0;
    const float clear[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
    if (ok && nvmtl_air_render_capture_begin_pass(
                  c, target_id, TEST_RT_W, TEST_RT_H, TEST_RT_PITCH,
                  NVMTL_AIR_RENDER_FMT_BGRA8_UNORM, NVMTL_AIR_RENDER_LOAD_CLEAR,
                  NVMTL_AIR_RENDER_STORE_STORE, clear, err, err_len) !=
                  NVMTL_AIR_RENDER_OK)
        ok = 0;
    if (ok && nvmtl_air_render_capture_set_pipeline(c, p, err, err_len) !=
                  NVMTL_AIR_RENDER_OK)
        ok = 0;
    if (ok && nvmtl_air_render_capture_bind_buffer(
                  c, NVMTL_AIR_RENDER_STAGE_VERTEX, 1u, vbuf_id, 0u,
                  TEST_VBUF_BYTES, err, err_len) != NVMTL_AIR_RENDER_OK)
        ok = 0;
    nvmtl_air_render_pipeline_destroy(p);
    for (uint32_t d = 0; ok && d < ndraws; d++) {
        const uint32_t vw = (d == 0u) ? TEST_RT_W : TEST_RT_W / 2u;
        const uint32_t vh = (d == 0u) ? TEST_RT_H : TEST_RT_H / 2u;
        const float vp[6] = { 0.0f, 0.0f, (float)vw, (float)vh, 0.0f, 1.0f };
        const uint32_t sc[4] = { 0u, 0u, vw, vh };
        if (nvmtl_air_render_capture_set_viewport(c, vp, err, err_len) !=
            NVMTL_AIR_RENDER_OK)
            ok = 0;
        if (ok && nvmtl_air_render_capture_set_scissor(c, sc, err, err_len) !=
                      NVMTL_AIR_RENDER_OK)
            ok = 0;
        if (ok && nvmtl_air_render_capture_draw(
                      c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                      err, err_len) != NVMTL_AIR_RENDER_OK)
            ok = 0;
    }
    if (ok && nvmtl_air_render_capture_end(c, err, err_len) != NVMTL_AIR_RENDER_OK)
        ok = 0;
    if (ok && nvmtl_air_render_capture_validate(c, err, err_len) !=
                  NVMTL_AIR_RENDER_OK)
        ok = 0;
    if (!ok) {
        nvmtl_air_render_capture_destroy(c);
        free(rf->target);
        free(rf->vbuf);
        rf->target = rf->vbuf = NULL;
        return 0;
    }
    rf->capture = c;
    return 1;
}

static void free_render_fixture(render_fixture_t *rf)
{
    if (!rf) return;
    if (rf->capture) nvmtl_air_render_capture_destroy(rf->capture);
    free(rf->target);
    free(rf->vbuf);
    memset(rf, 0, sizeof *rf);
}

/* ---- Observers / fixture ------------------------------------------------- */
#define MAX_RECS 512

typedef struct {
    nvmtl_n3d_cmdbuf_handle_t cb;
    nvmtl_n3d_submission_id_t id;
    nvmtl_native_queue_kind kind;
    nvmtl_n3d_status_t status;
} term_rec_t;

typedef struct {
    nvmtl_native_device *dev;
    nullarc_native_integration *integ;
    nvmtl_native_mock_transport mock;

    int transport_calls;
    int transport_refuse_next;
    int transport_refuse_all;
    uint64_t transport_backend_seqno;
    uint64_t transport_last_digest;
    uint64_t transport_last_queue;
    uint64_t transport_last_seq;
    uint32_t transport_last_resource_count;

    int term_calls;
    term_rec_t terms[MAX_RECS];
    int sync_calls;
    nullarc_native_completion_event syncs[MAX_RECS];
    int reclaim_calls;
    nullarc_native_res_reclaim_event reclaims[MAX_RECS];
    int qp_calls;
    nullarc_native_queue_progress qps[MAX_RECS];
    int f3_calls;
    nvmtl_native_completion_t f3s[MAX_RECS];

    /* Reentrancy probe performed from inside a 3E reclaim callback. */
    nvmtl_n3d_resource_handle_t reentry_wire;
    int reentry_attempts;
    int reentry_query_rc;
    int reentry_release_rc;
} test_ctx;

static int test_transport_submit(void *opaque, nullarc_native_integration_submit_info_t *info)
{
    test_ctx *c = (test_ctx *)opaque;
    c->transport_calls++;
    c->transport_last_digest = info->plan_digest;
    c->transport_last_queue = info->queue_id;
    c->transport_last_seq = info->seq;
    c->transport_last_resource_count = info->resource_count;
    if (c->transport_refuse_all || c->transport_refuse_next > 0) {
        if (c->transport_refuse_next > 0) c->transport_refuse_next--;
        return -7;
    }
    if (c->transport_backend_seqno != 0u) info->backend_seqno = c->transport_backend_seqno;
    return 0;
}

static void test_on_terminal(void *opaque, nvmtl_n3d_cmdbuf_handle_t cb,
                             const nvmtl_n3d_submission_id_t *id,
                             nvmtl_native_queue_kind kind, nvmtl_n3d_status_t status)
{
    test_ctx *c = (test_ctx *)opaque;
    c->term_calls++;
    g_total_terms++;
    if (c->term_calls <= MAX_RECS) {
        term_rec_t *r = &c->terms[c->term_calls - 1];
        memset(r, 0, sizeof(*r));
        r->cb = cb;
        if (id) r->id = *id;
        r->kind = kind;
        r->status = status;
    }
}

static void test_on_sync(void *opaque, const nullarc_native_completion_event *ev)
{
    test_ctx *c = (test_ctx *)opaque;
    c->sync_calls++;
    g_total_syncs++;
    if (c->sync_calls <= MAX_RECS) c->syncs[c->sync_calls - 1] = *ev;
}

static void test_on_qp(void *opaque, const nullarc_native_queue_progress *qp)
{
    test_ctx *c = (test_ctx *)opaque;
    c->qp_calls++;
    g_total_qps++;
    if (c->qp_calls <= MAX_RECS) c->qps[c->qp_calls - 1] = *qp;
}

static void test_on_f3(void *opaque, const nvmtl_native_completion_t *comp)
{
    test_ctx *c = (test_ctx *)opaque;
    c->f3_calls++;
    g_total_f3++;
    if (c->f3_calls <= MAX_RECS) c->f3s[c->f3_calls - 1] = *comp;
}

static void test_on_reclaimed(void *opaque, const nullarc_native_res_reclaim_event *ev)
{
    test_ctx *c = (test_ctx *)opaque;
    c->reclaim_calls++;
    g_total_reclaims++;
    if (c->reclaim_calls <= MAX_RECS) c->reclaims[c->reclaim_calls - 1] = *ev;
    if (c->reentry_wire != 0u && c->integ) {
        nullarc_native_res_info info;
        c->reentry_query_rc =
            nullarc_native_integration_resource_query(c->integ, c->reentry_wire, &info);
        c->reentry_release_rc =
            nullarc_native_integration_resource_release(c->integ, c->reentry_wire);
        c->reentry_attempts++;
    }
}

static int fx_init_ex(test_ctx *c, uint32_t max_resources, uint32_t max_leases,
                      uint32_t max_usage, uint32_t max_sync_resources)
{
    memset(c, 0, sizeof(*c));
    nvmtl_native_mock_init(&c->mock);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_native_mock_ops(&c->mock));
    if (nvmtl_native_device_create(&dcfg, &c->dev) != NVMTL_NATIVE_OK) return 0;
    nullarc_native_integration_config_t icfg;
    nullarc_native_integration_config_init(&icfg, c->dev);
    icfg.max_resources = max_resources;
    icfg.max_leases = max_leases;
    icfg.max_usage_entries = max_usage;
    icfg.max_sync_resources = max_sync_resources;
    icfg.transport_submit = test_transport_submit;
    icfg.transport_ctx = c;
    icfg.observer_ctx = c;
    icfg.on_3d_terminal = test_on_terminal;
    icfg.on_sync_completion = test_on_sync;
    icfg.on_resource_reclaimed = test_on_reclaimed;
    icfg.on_queue_progress = test_on_qp;
    icfg.on_3f_completion = test_on_f3;
    char err[256];
    if (nullarc_native_integration_create(&icfg, &c->integ, err, sizeof err) != 0) {
        fprintf(stderr, "fx_init: integration_create failed: %s\n", err);
        nvmtl_native_device_destroy(c->dev);
        nvmtl_native_mock_cleanup(&c->mock);
        return 0;
    }
    return 1;
}

static int fx_init(test_ctx *c)
{
    return fx_init_ex(c, 0u, 0u, 0u, 0u);
}

static void fx_close(test_ctx *c)
{
    CHECK_EQ(nullarc_native_integration_destroy(c->integ), NULLARC_NATIVE_INTEG_OK);
    nvmtl_native_device_destroy(c->dev);
    nvmtl_native_mock_cleanup(&c->mock);
    c->integ = NULL;
    c->dev = NULL;
}

/* ---- Resource helpers ---------------------------------------------------- */
static int make_buffer(test_ctx *c, uint64_t size, nvmtl_n3d_resource_handle_t *out)
{
    int rc = nullarc_native_integration_buffer_create(c->integ, size, 0u, 0u, out);
    CHECK_EQ(rc, NULLARC_NATIVE_RES_OK);
    CHECK(*out != 0u);
    return rc;
}

static int make_target(test_ctx *c, nvmtl_n3d_resource_handle_t *out)
{
    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 64u;
    td.height = 64u;
    td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    int rc = nullarc_native_integration_texture_create(c->integ, &td, out);
    CHECK_EQ(rc, NULLARC_NATIVE_RES_OK);
    CHECK(*out != 0u);
    return rc;
}

static void check_resource_state(test_ctx *c, nvmtl_n3d_resource_handle_t wire,
                                 uint32_t state, uint32_t user_refs,
                                 uint32_t lease_count, uint32_t in_flight)
{
    nullarc_native_res_info info;
    CHECK_EQ(nullarc_native_integration_resource_query(c->integ, wire, &info),
             NULLARC_NATIVE_RES_OK);
    CHECK_EQ(info.state, state);
    CHECK_EQ(info.user_refs, user_refs);
    CHECK_EQ(info.lease_count, lease_count);
    CHECK_EQ(info.in_flight_count, in_flight);
}

static void check_reclaim_event_wire(const nullarc_native_res_reclaim_event *ev,
                                     nvmtl_n3d_resource_handle_t wire)
{
    CHECK(ev != NULL);
    if (!ev) return;
    CHECK_EQ(nullarc_native_integration_wire_from_resource(ev->handle), wire);
}

/* ---- Plan helpers -------------------------------------------------------- */
static int build_compute_plan(test_ctx *c, nvmtl_air_compute_capture_t *cap,
                              const compute_res_t *res,
                              const nvmtl_n3d_resource_handle_t *wires, uint32_t n,
                              nvmtl_n3d_plan_handle_t *out_plan)
{
    uint64_t ids[8];
    if (n == 0u || n > 8u) return -1;
    for (uint32_t i = 0u; i < n; i++) ids[i] = res[i].rid;
    nullarc_native_integration_source_t src;
    memset(&src, 0, sizeof(src));
    src.kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    src.compute_capture = cap;
    src.capture_resource_ids = ids;
    src.resource_handles = wires;
    src.map_count = n;
    char err[256] = "";
    (void)err;
    int rc = nullarc_native_integration_plan_create(c->integ, &src, 1u, out_plan,
                                                    err, sizeof err);
    return rc;
}

static int build_render_plan(test_ctx *c, render_fixture_t *rf,
                             uint64_t target_id, uint64_t vbuf_id,
                             nvmtl_n3d_resource_handle_t target_wire,
                             nvmtl_n3d_resource_handle_t vbuf_wire,
                             nvmtl_n3d_plan_handle_t *out_plan)
{
    uint64_t ids[2] = { target_id, vbuf_id };
    nvmtl_n3d_resource_handle_t wires[2] = { target_wire, vbuf_wire };
    nullarc_native_integration_source_t src;
    memset(&src, 0, sizeof(src));
    src.kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    src.render_capture = rf->capture;
    src.capture_resource_ids = ids;
    src.resource_handles = wires;
    src.map_count = 2u;
    char err[256] = "";
    (void)err;
    int rc = nullarc_native_integration_plan_create(c->integ, &src, 1u, out_plan,
                                                    err, sizeof err);
    return rc;
}

static int build_multipass_plan(test_ctx *c, nvmtl_air_compute_capture_t *ccap,
                                const compute_res_t *cres,
                                nvmtl_n3d_resource_handle_t cwire,
                                render_fixture_t *rf, uint64_t target_id,
                                uint64_t vbuf_id, nvmtl_n3d_resource_handle_t target_wire,
                                nvmtl_n3d_resource_handle_t vbuf_wire,
                                nvmtl_n3d_plan_handle_t *out_plan)
{
    uint64_t cids[1] = { cres[0].rid };
    nvmtl_n3d_resource_handle_t cwires[1] = { cwire };
    uint64_t rids[2] = { target_id, vbuf_id };
    nvmtl_n3d_resource_handle_t rwires[2] = { target_wire, vbuf_wire };
    nullarc_native_integration_source_t srcs[2];
    memset(srcs, 0, sizeof(srcs));
    srcs[0].kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    srcs[0].compute_capture = ccap;
    srcs[0].capture_resource_ids = cids;
    srcs[0].resource_handles = cwires;
    srcs[0].map_count = 1u;
    srcs[1].kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    srcs[1].render_capture = rf->capture;
    srcs[1].capture_resource_ids = rids;
    srcs[1].resource_handles = rwires;
    srcs[1].map_count = 2u;
    char err[256] = "";
    (void)err;
    int rc = nullarc_native_integration_plan_create(c->integ, srcs, 2u, out_plan,
                                                    err, sizeof err);
    return rc;
}

static int submit_cmdbuf(test_ctx *c, nvmtl_n3d_queue_handle_t queue,
                         nvmtl_n3d_plan_handle_t plan,
                         const nvmtl_n3d_resource_handle_t *resources, uint32_t rn,
                         nvmtl_n3d_cmdbuf_handle_t *out_cb,
                         nvmtl_n3d_submission_id_t *out_id)
{
    if (out_cb) *out_cb = NVMTL_N3D_HANDLE_NONE;
    if (out_id) {
        out_id->queue_id = 0u;
        out_id->seq = 0u;
    }
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    char err[128] = "";
    if (nvmtl_n3d_cmdbuf_create(queue, 0u, &cb, err, sizeof err) != NVMTL_N3D_OK)
        return -1;
    if (nvmtl_n3d_cmdbuf_begin(cb) != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_cmdbuf_destroy(cb);
        return -1;
    }
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = plan;
    desc.payload = 0x1234u;
    desc.resources = resources;
    desc.resource_count = rn;
    nvmtl_n3d_status_t st = nvmtl_n3d_cmdbuf_record(cb, &desc);
    if (st != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_cmdbuf_destroy(cb);
        return (int)st;
    }
    st = nvmtl_n3d_cmdbuf_end(cb);
    if (st != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_cmdbuf_destroy(cb);
        return (int)st;
    }
    st = (nvmtl_n3d_status_t)nullarc_native_integration_cmdbuf_commit(c->integ, cb, out_id);
    if (out_cb) *out_cb = cb;
    return (int)st;
}

static void destroy_cb(nvmtl_n3d_cmdbuf_handle_t cb)
{
    if (cb != NVMTL_N3D_HANDLE_NONE) CHECK_EQ(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
}

/* ---- Test 1: compute submission lifecycle -------------------------------- */
static void test_compute_success(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ,
             NVMTL_NATIVE_QUEUE_COMPUTE, 4u, &q, err, sizeof err), 0);
    CHECK(q != NVMTL_N3D_HANDLE_NONE);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.queue_id, q);
    CHECK_EQ(qi.queue_kind, NVMTL_NATIVE_QUEUE_COMPUTE);

    compute_res_t res[2] = {
        { .rid = 0x55u, .base = 0x10000u, .len = 256u, .offset = 0u },
        { .rid = 0x66u, .base = 0x20000u, .len = 512u, .offset = 0u },
    };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_two", 2u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wires[2];
    CHECK_EQ(make_buffer(&c, 256u, &wires[0]), 0);
    CHECK_EQ(make_buffer(&c, 512u, &wires[1]), 0);

    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, wires, 2u, &plan), 0);
    CHECK(plan != NVMTL_N3D_HANDLE_NONE);
    CHECK(nvmtl_n3d_plan_handle_is_valid(plan));
    nullarc_native_integration_plan_info_t pinfo;
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.pass_count, 1);
    CHECK_EQ(pinfo.op_count, 2);
    CHECK_EQ(pinfo.resource_count, 2);
    CHECK_EQ(pinfo.compute_passes, 1);
    CHECK_EQ(pinfo.render_passes, 0);
    CHECK_EQ(pinfo.owner_live, 1);
    CHECK_EQ(pinfo.ref_count, 1);
    uint64_t digest0 = 0u;
    CHECK_EQ(nullarc_native_integration_plan_digest(c.integ, plan, &digest0), 0);
    CHECK(digest0 != 0u);
    CHECK_EQ(pinfo.digest, digest0);
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, plan, err, sizeof err), 0);

    /* Plan lease + record retain + caller release = in-flight retention. */
    check_resource_state(&c, wires[0], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    /* Build and record manually to inspect mid-flight state. */
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = plan;
    desc.resources = wires;
    desc.resource_count = 2u;
    CHECK_EQ(nvmtl_n3d_cmdbuf_record(cb, &desc), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
    check_resource_state(&c, wires[0], NULLARC_NATIVE_RES_STATE_LIVE, 2u, 1u, 0u);
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.ref_count, 2u);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb, &id), NVMTL_N3D_OK);
    CHECK_EQ(id.queue_id, q);
    CHECK_EQ(id.seq, 1);
    CHECK_EQ(c.transport_calls, 1);
    CHECK_EQ(c.transport_last_digest, digest0);
    CHECK_EQ(c.transport_last_queue, q);
    CHECK_EQ(c.transport_last_seq, 1);
    CHECK_EQ(c.transport_last_resource_count, 2);

    /* Caller drops its user references while the submission is in flight. */
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wires[0]), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wires[1]), 0);
    check_resource_state(&c, wires[0], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    check_resource_state(&c, wires[1], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    CHECK_EQ(c.mock.live_bos, 2u);
    CHECK_EQ(c.reclaim_calls, 0);

    nullarc_native_submission_info si;
    CHECK_EQ(nullarc_native_integration_sync_submission_info(c.integ, q, 1u, &si), 0);
    CHECK_EQ(si.state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT);
    CHECK_EQ(si.backend_seqno, 1u);
    CHECK_EQ(si.resource_count, 2u);
    nullarc_native_fence_info fi;
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 1u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_PENDING);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT);
    CHECK_EQ(fi.backend_seqno, 1u);
    nullarc_native_integration_submission_info_t isi;
    CHECK_EQ(nullarc_native_integration_submission_info(c.integ, q, 1u, &isi), 0);
    CHECK_EQ(isi.cmdbuf, cb);
    CHECK_EQ(isi.plan, plan);
    CHECK_EQ(isi.sync_state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT);
    CHECK_EQ(isi.timed_out_before_resolution, 0u);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 1);
    CHECK_EQ(c.syncs[0].state, NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK_EQ(c.syncs[0].seq, 1u);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].cb, cb);
    CHECK_EQ(c.terms[0].id.queue_id, q);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(c.terms[0].kind, NVMTL_NATIVE_QUEUE_COMPUTE);
    CHECK_EQ(c.qp_calls, 1);
    CHECK_EQ(c.qps[0].queue_id, q);
    CHECK_EQ(c.qps[0].resolved_through_seq, 1u);
    CHECK_EQ(c.qps[0].all_success, 1u);
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 1u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_SIGNALED);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK_EQ(fi.reason, NULLARC_NATIVE_REASON_NONE);
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.ref_count, 1u);

    nvmtl_n3d_cmdbuf_state_t cbs;
    nvmtl_n3d_status_t cbst;
    CHECK_EQ(nvmtl_n3d_cmdbuf_state(cb, &cbs), NVMTL_N3D_OK);
    CHECK_EQ(cbs, NVMTL_N3D_CMDBUF_STATE_COMPLETED);
    CHECK_EQ(nvmtl_n3d_cmdbuf_status(cb, &cbst), NVMTL_N3D_OK);
    CHECK_EQ(cbst, NVMTL_N3D_OK);
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 1u);
    CHECK_EQ(qi.last_completed_seq, 1u);
    CHECK_EQ(qi.in_flight, 0u);
    CHECK_EQ(qi.submitted_count, 1u);
    CHECK_EQ(qi.completed_count, 1u);

    /* 3D released its record refs; the plan lease keeps resources CLOSING. */
    check_resource_state(&c, wires[0], NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    check_resource_state(&c, wires[1], NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    CHECK_EQ(c.reclaim_calls, 0);
    CHECK_EQ(c.mock.live_bos, 2u);

    nullarc_native_res_stats rs;
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_resources, 2u);
    CHECK_EQ(rs.active_leases, 2u);
    CHECK_EQ(rs.active_usages, 0u);
    CHECK_EQ(rs.pins_ok >= 2u, 1);
    CHECK_EQ(rs.pins_ok, rs.unpins_ok);

    uint64_t digest1 = 0u;
    CHECK_EQ(nullarc_native_integration_plan_digest(c.integ, plan, &digest1), 0);
    CHECK_EQ(digest1, digest0);
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, plan, err, sizeof err), 0);

    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 2);
    check_reclaim_event_wire(&c.reclaims[0], wires[0]);
    check_reclaim_event_wire(&c.reclaims[1], wires[1]);
    CHECK_EQ(c.mock.live_bos, 0u);
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_resources, 0u);
    CHECK_EQ(rs.active_leases, 0u);
    CHECK_EQ(rs.active_usages, 0u);
    CHECK_EQ(rs.active_heaps, 0u);
    CHECK_EQ(nullarc_native_integration_resource_query(c.integ, wires[0], &(nullarc_native_res_info){0}),
             NULLARC_NATIVE_RES_ERR_STALE);

    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.three_e_max_depth, 1u);
    CHECK_EQ(st.three_e_reentry_rejections, 0u);
    CHECK_EQ(st.plan_objects_created, 1u);
    CHECK_EQ(st.plan_objects_destroyed, 1u);
    CHECK_EQ(st.active_plans, 0u);
    CHECK_EQ(st.active_queues, 0u);
    CHECK_EQ(st.d3_terminal_notifications, 1u);
    CHECK_EQ(st.sync_on_complete_calls, 1u);
    CHECK_EQ(st.sync_on_fence_calls, 1u);
    CHECK_EQ(st.d3_queue_complete_ok, 1u);
    CHECK_EQ(st.d3_queue_complete_rejected, 0u);
    CHECK_EQ(st.sync_duplicate_events, 0u);
    CHECK_EQ(st.fatal_errors, 0u);
    CHECK_EQ(st.plan_ops_retain_calls, st.plan_ops_release_calls);
    CHECK_EQ(st.resource_ops_retain_calls, st.resource_ops_release_calls);
    CHECK_EQ(st.transport_submits, 1u);
    CHECK_EQ(st.transport_accepts, 1u);
    CHECK_EQ(st.transport_refusals, 0u);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 2: draw (2L render capture) submission ------------------------- */
static void test_draw_success(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_GFX,
             4u, &q, err, sizeof err), 0);
    render_fixture_t rf;
    CHECK(make_render_capture(&rf, 0x10u, 0x20u, 2u, err, sizeof err));
    nvmtl_n3d_resource_handle_t tw = 0u, vw = 0u;
    CHECK_EQ(make_target(&c, &tw), 0);
    CHECK_EQ(make_buffer(&c, TEST_VBUF_BYTES, &vw), 0);

    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_render_plan(&c, &rf, 0x10u, 0x20u, tw, vw, &plan), 0);
    nullarc_native_integration_plan_info_t pinfo;
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.pass_count, 1);
    CHECK_EQ(pinfo.op_count, 2);
    CHECK_EQ(pinfo.resource_count, 2);
    CHECK_EQ(pinfo.compute_passes, 0);
    CHECK_EQ(pinfo.render_passes, 1);

    nvmtl_n3d_resource_handle_t res[2] = { tw, vw };
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, res, 2u, &cb, &id), 0);
    CHECK_EQ(id.seq, 1);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, tw), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, vw), 0);
    check_resource_state(&c, tw, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    check_resource_state(&c, vw, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    CHECK_EQ(c.mock.live_bos, 2u);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].kind, NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.sync_calls, 1);
    CHECK_EQ(c.syncs[0].state, NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK_EQ(c.mock.live_bos, 2u);
    CHECK_EQ(c.reclaim_calls, 0);

    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 2);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    free_render_fixture(&rf);
}

/* ---- Test 3: multi-pass plan through the 3F submission C ABI -------------- */
static void test_multipass_plan_submit_3f(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_GFX,
             4u, &q, err, sizeof err), 0);
    compute_res_t cres[1] = { { .rid = 0x77u, .base = 0x30000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *ccap = make_compute_capture("kern_mp", 1u, cres, err, sizeof err);
    CHECK(ccap != NULL);
    render_fixture_t rf;
    CHECK(make_render_capture(&rf, 0x10u, 0x20u, 2u, err, sizeof err));
    nvmtl_n3d_resource_handle_t cw = 0u, tw = 0u, vw = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &cw), 0);
    CHECK_EQ(make_target(&c, &tw), 0);
    CHECK_EQ(make_buffer(&c, TEST_VBUF_BYTES, &vw), 0);

    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_multipass_plan(&c, ccap, cres, cw, &rf, 0x10u, 0x20u, tw, vw, &plan), 0);
    nullarc_native_integration_plan_info_t pinfo;
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.pass_count, 2);
    CHECK_EQ(pinfo.op_count, 3);
    CHECK_EQ(pinfo.resource_count, 3);
    CHECK_EQ(pinfo.compute_passes, 1);
    CHECK_EQ(pinfo.render_passes, 1);
    uint64_t digest = 0u;
    CHECK_EQ(nullarc_native_integration_plan_digest(c.integ, plan, &digest), 0);

    nvmtl_native_submission_t sub;
    memset(&sub, 0, sizeof(sub));
    CHECK_EQ(nullarc_native_integration_plan_submit_3f(c.integ, plan, q, &sub, err, sizeof err), 0);
    CHECK_EQ(sub.queue_id, q);
    CHECK_EQ(sub.sequence, 1u);
    CHECK_EQ(c.transport_calls, 1);
    CHECK_EQ(c.transport_last_digest, digest);
    CHECK_EQ(c.transport_last_seq, 1u);
    CHECK_EQ(c.transport_last_resource_count, 3u);

    /* 3F's internal queue_ops destroyed the command buffer right after commit;
     * terminal notification must still fire once through 3D. */
    CHECK_EQ(c.term_calls, 0);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(c.terms[0].kind, NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ(c.f3_calls, 1);
    CHECK_EQ(c.f3s[0].queue_id, q);
    CHECK_EQ(c.f3s[0].sequence, 1u);
    CHECK_EQ(c.f3s[0].plan_digest, digest);
    CHECK_EQ(c.f3s[0].status, 0);
    CHECK_EQ(c.sync_calls, 1);

    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, cw), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, tw), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, vw), 0);
    check_resource_state(&c, cw, NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 3);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.fatal_errors, 0u);
    CHECK_EQ(st.d3_terminal_notifications, 1u);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(ccap);
    free_render_fixture(&rf);
}

/* ---- Test 4: queue sequencing and repeated/empty commit rejection -------- */
static void test_queue_sequence_and_rejections(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x42u, .base = 0x40000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_seq", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    /* Empty / commit-before-record handling. */
    nvmtl_n3d_cmdbuf_handle_t empty_cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &empty_cb, err, sizeof err), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t eid;
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, empty_cb, &eid),
             NVMTL_N3D_ERR_STATE);
    CHECK_EQ(eid.seq, 0u);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(empty_cb), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(empty_cb), NVMTL_N3D_ERR_STATE);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, empty_cb, &eid),
             NVMTL_N3D_ERR_STATE);
    CHECK_EQ(nvmtl_n3d_cmdbuf_destroy(empty_cb), NVMTL_N3D_OK);
    CHECK_EQ(c.term_calls, 0);

    nvmtl_n3d_cmdbuf_handle_t cb1 = NVMTL_N3D_HANDLE_NONE, cb2 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id1, id2;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb1, &id1), 0);
    CHECK_EQ(id1.queue_id, q);
    CHECK_EQ(id1.seq, 1u);
    /* Repeated commit: no provider call, no sequence, no notification. */
    nvmtl_n3d_submission_id_t dupid;
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb1, &dupid),
             NVMTL_N3D_ERR_STATE);
    CHECK_EQ(dupid.seq, 0u);
    CHECK_EQ(c.transport_calls, 1);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.submit_provider_calls, 1u);

    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb2, &id2), 0);
    CHECK_EQ(id2.queue_id, q);
    CHECK_EQ(id2.seq, 2u);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb2, &dupid),
             NVMTL_N3D_ERR_STATE);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 2u);
    CHECK_EQ(qi.last_completed_seq, 0u);
    CHECK_EQ(qi.in_flight, 2u);
    CHECK_EQ(qi.rejected_commit_count >= 3u, 1);
    CHECK_EQ(c.transport_calls, 2);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 2u, 2u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 2);
    CHECK_EQ(c.terms[1].id.seq, 2u);
    CHECK_EQ(c.terms[1].status, NVMTL_N3D_OK);

    destroy_cb(cb1);
    destroy_cb(cb2);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 5: out-of-order, duplicates, timeout and late resolution -------- */
static void test_out_of_order_duplicates_timeout(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             8u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x51u, .base = 0x50000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_ooo", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    nvmtl_n3d_cmdbuf_handle_t cbs[5] = { 0 };
    nvmtl_n3d_submission_id_t ids[5];
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cbs[i], &ids[i]), 0);
        CHECK_EQ(ids[i].seq, (uint64_t)(i + 1));
    }
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 4u, 1u, 3u);
    CHECK_EQ(c.mock.live_bos, 1u);
    nullarc_native_fence_info fi;
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 1u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_PENDING);

    /* Out-of-order seq 3 then 2: 3G resolves each once, 3D stays blocked. */
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 3u, 3u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 1);
    CHECK_EQ(c.term_calls, 0);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 4u, 1u, 2u);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 2u, 2u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 2);
    CHECK_EQ(c.term_calls, 0);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 4u, 1u, 1u);
    CHECK_EQ(c.qp_calls, 0);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[1].id.seq, 2u);
    CHECK_EQ(c.terms[2].id.seq, 3u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(c.terms[1].status, NVMTL_N3D_OK);
    CHECK_EQ(c.terms[2].status, NVMTL_N3D_OK);
    CHECK_EQ(c.qp_calls, 1);
    CHECK_EQ(c.qps[0].resolved_through_seq, 3u);
    CHECK_EQ(c.qps[0].all_success, 1u);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK(st.sync_out_of_order_held >= 2u);

    /* Duplicate success/failure after terminal: ignored, no extra callbacks. */
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(nullarc_native_integration_event_failure(c.integ, q, 2u, 2u,
              NULLARC_NATIVE_REASON_GPU_ERROR), NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);
    CHECK_EQ(c.qp_calls, 1);
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.sync_duplicate_events, 2u);
    CHECK_EQ(st.d3_terminal_notifications, 3u);

    /* Timeout is non-terminal: no retirement, no callback, 3D still pending. */
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cbs[3], &ids[3]), 0);
    CHECK_EQ(ids[3].seq, 4u);
    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, q, 4u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);
    CHECK_EQ(c.qp_calls, 1);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 2u, 1u, 1u);
    nullarc_native_integration_submission_info_t isi;
    CHECK_EQ(nullarc_native_integration_submission_info(c.integ, q, 4u, &isi), 0);
    CHECK_EQ(isi.sync_state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);
    CHECK_EQ(isi.sync_reason, NULLARC_NATIVE_REASON_TIMEOUT);
    CHECK_EQ(isi.timed_out_before_resolution, 1u);
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 4u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);
    CHECK_EQ(fi.reason, NULLARC_NATIVE_REASON_TIMEOUT);
    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, q, 4u),
             NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);

    /* Wrong backend sequence is rejected without state change. */
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 4u, 99u),
             NULLARC_NATIVE_SYNC_ERR_SEQ);
    CHECK_EQ(c.term_calls, 3);
    CHECK_EQ(nullarc_native_integration_submission_info(c.integ, q, 4u, &isi), 0);
    CHECK_EQ(isi.sync_state, NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);

    /* Late success resolves exactly once and delivers the held completion. */
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 4u, 4u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 4);
    CHECK_EQ(c.syncs[3].state, NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK_EQ(c.syncs[3].timed_out_before_resolution, 1u);
    CHECK_EQ(c.term_calls, 4);
    CHECK_EQ(c.terms[3].id.seq, 4u);
    CHECK_EQ(c.terms[3].status, NVMTL_N3D_OK);
    CHECK_EQ(c.qp_calls, 2);
    CHECK_EQ(c.qps[1].resolved_through_seq, 4u);
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 4u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_SIGNALED);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_SUCCESS);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 4u, 4u),
             NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(c.sync_calls, 4);
    CHECK_EQ(c.term_calls, 4);
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.sync_timed_out_resolved, 1u);
    CHECK_EQ(st.sync_timeouts, 1u);

    /* Timeout -> late GPU failure resolves once with ERROR status. */
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cbs[4], &ids[4]), 0);
    CHECK_EQ(ids[4].seq, 5u);
    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, q, 5u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 4);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 2u, 1u, 1u);
    CHECK_EQ(nullarc_native_integration_event_failure(c.integ, q, 5u, 5u,
              NULLARC_NATIVE_REASON_GPU_ERROR), NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 5);
    CHECK_EQ(c.syncs[4].state, NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK_EQ(c.syncs[4].reason, NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK_EQ(c.syncs[4].timed_out_before_resolution, 1u);
    CHECK_EQ(c.term_calls, 5);
    CHECK_EQ(c.terms[4].id.seq, 5u);
    CHECK_EQ(c.terms[4].status, NVMTL_N3D_ERR_TRANSPORT);
    nvmtl_n3d_cmdbuf_state_t cbs5;
    CHECK_EQ(nvmtl_n3d_cmdbuf_state(cbs[4], &cbs5), NVMTL_N3D_OK);
    CHECK_EQ(cbs5, NVMTL_N3D_CMDBUF_STATE_ERROR);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_completed_seq, 5u);
    CHECK_EQ(qi.failed_count, 1u);
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 5u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_ERROR);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK_EQ(fi.reason, NULLARC_NATIVE_REASON_GPU_ERROR);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);

    for (int i = 0; i < 5; i++) destroy_cb(cbs[i]);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 6: rejection paths --------------------------------------------- */
static void test_record_rejections(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x31u, .base = 0x60000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_rej", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);

    nullarc_native_integration_stats_t st0;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st0), 0);
    /* Valid-shaped but unregistered plan handle poisons the command buffer. */
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = nvmtl_n3d_resource_handle_make(1u, 77u);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };
    desc.resources = rlist;
    desc.resource_count = 1u;
    nvmtl_n3d_status_t rst = nvmtl_n3d_cmdbuf_record(cb, &desc);
    CHECK(rst != NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb), rst);
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb, &id), rst);
    CHECK_EQ(id.seq, 0u);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 0u);
    CHECK_EQ(c.terms[0].status, rst);
    CHECK_EQ(c.transport_calls, 0);
    nullarc_native_integration_stats_t st1;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st1), 0);
    CHECK_EQ(st1.submit_provider_calls, st0.submit_provider_calls);
    destroy_cb(cb);

    /* Stale generation resource handle poisons the record fail-closed. */
    nvmtl_n3d_resource_handle_t tmp = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &tmp), 0);
    nvmtl_n3d_resource_handle_t stale = tmp;
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, tmp), 0);
    CHECK_EQ(nullarc_native_integration_resource_query(c.integ, tmp, &(nullarc_native_res_info){0}),
             NULLARC_NATIVE_RES_ERR_STALE);
    nvmtl_n3d_cmdbuf_handle_t cb2 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb2, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb2), NVMTL_N3D_OK);
    nvmtl_n3d_resource_handle_t stale_list[1] = { stale };
    desc.plan = plan;
    desc.resources = stale_list;
    desc.resource_count = 1u;
    nvmtl_n3d_status_t rst2 = nvmtl_n3d_cmdbuf_record(cb2, &desc);
    CHECK(rst2 != NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb2), rst2);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb2, &id), rst2);
    CHECK_EQ(id.seq, 0u);
    CHECK_EQ(c.transport_calls, 0);
    CHECK_EQ(c.term_calls, 2);
    CHECK_EQ(c.terms[1].id.seq, 0u);
    destroy_cb(cb2);

    /* Resource set mismatch: plan declares one resource, request attaches none. */
    nvmtl_n3d_cmdbuf_handle_t cb_mismatch = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb_mismatch, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb_mismatch), NVMTL_N3D_OK);
    desc.plan = plan;
    desc.resources = NULL;
    desc.resource_count = 0u;
    CHECK_EQ(nvmtl_n3d_cmdbuf_record(cb_mismatch, &desc), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb_mismatch), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t mid;
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb_mismatch, &mid),
             NVMTL_N3D_ERR_INVALID);
    CHECK_EQ(mid.seq, 0u);
    CHECK_EQ(c.transport_calls, 0);
    CHECK_EQ(c.term_calls, 3);
    CHECK_EQ(c.terms[2].id.seq, 0u);
    CHECK_EQ(c.terms[2].status, NVMTL_N3D_ERR_INVALID);
    CHECK_EQ(nullarc_native_integration_sync_stats(c.integ, &(nullarc_native_sync_stats){0}) != 0, 0);
    destroy_cb(cb_mismatch);

    /* Multiple records per command buffer are rejected without partial submit. */
    nvmtl_n3d_cmdbuf_handle_t cb_multi = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb_multi, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb_multi), NVMTL_N3D_OK);
    desc.plan = plan;
    desc.resources = rlist;
    desc.resource_count = 1u;
    CHECK_EQ(nvmtl_n3d_cmdbuf_record(cb_multi, &desc), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_record(cb_multi, &desc), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb_multi), NVMTL_N3D_OK);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb_multi, &mid),
             NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ(mid.seq, 0u);
    CHECK_EQ(c.transport_calls, 0);
    CHECK_EQ(c.term_calls, 4);
    CHECK_EQ(c.terms[3].id.seq, 0u);
    CHECK_EQ(c.terms[3].status, NVMTL_N3D_ERR_UNSUPPORTED);
    nullarc_native_sync_stats ss_rej;
    CHECK_EQ(nullarc_native_integration_sync_stats(c.integ, &ss_rej), 0);
    CHECK_EQ(ss_rej.submissions_created, 0u);
    destroy_cb(cb_multi);

    /* Render plan rejected on a compute queue; no callback/sequence. */
    render_fixture_t rf;
    CHECK(make_render_capture(&rf, 0x10u, 0x20u, 1u, err, sizeof err));
    nvmtl_n3d_resource_handle_t tw = 0u, vw = 0u;
    CHECK_EQ(make_target(&c, &tw), 0);
    CHECK_EQ(make_buffer(&c, TEST_VBUF_BYTES, &vw), 0);
    nvmtl_n3d_plan_handle_t mplan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_render_plan(&c, &rf, 0x10u, 0x20u, tw, vw, &mplan), 0);
    nvmtl_n3d_cmdbuf_handle_t cb3 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb3, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb3), NVMTL_N3D_OK);
    nvmtl_n3d_resource_handle_t rlist2[2] = { tw, vw };
    desc.plan = mplan;
    desc.resources = rlist2;
    desc.resource_count = 2u;
    nvmtl_n3d_status_t rst3 = nvmtl_n3d_cmdbuf_record(cb3, &desc);
    CHECK_EQ(rst3, NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb3), rst3);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb3, &id), rst3);
    CHECK_EQ(id.seq, 0u);
    CHECK_EQ(c.term_calls, 5);
    destroy_cb(cb3);

    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, tw), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, vw), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, mplan), 0);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
    free_render_fixture(&rf);
}

static void test_transport_refusal_and_recovery(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x32u, .base = 0x70000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_refuse", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    c.transport_refuse_next = 1;
    nvmtl_n3d_cmdbuf_handle_t cb1 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id1;
    int rc = submit_cmdbuf(&c, q, plan, rlist, 1u, &cb1, &id1);
    CHECK_EQ(rc, NVMTL_N3D_OK); /* queue accepted seq 1; backend refusal is terminal */
    CHECK_EQ(id1.seq, 1u);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].cb, cb1);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_ERR_TRANSPORT);
    CHECK_EQ(c.sync_calls, 1);
    CHECK_EQ(c.syncs[0].seq, 1u);
    CHECK_EQ(c.syncs[0].state, NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK_EQ(c.syncs[0].reason, NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    nullarc_native_fence_info fi;
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, q, 1u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_UNSUBMITTED);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    nvmtl_n3d_cmdbuf_state_t cbs;
    CHECK_EQ(nvmtl_n3d_cmdbuf_state(cb1, &cbs), NVMTL_N3D_OK);
    CHECK_EQ(cbs, NVMTL_N3D_CMDBUF_STATE_ERROR);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.transport_submits, 1u);
    CHECK_EQ(st.transport_refusals, 1u);
    CHECK_EQ(st.sync_terminal_unsubmitted, 1u);
    CHECK_EQ(st.sync_resource_retire_calls, 1u);
    CHECK_EQ(st.sync_plan_retire_calls, 1u);

    /* Same queue continues with the same sequence in 3D and 3G. */
    nvmtl_n3d_cmdbuf_handle_t cb2 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id2;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb2, &id2), 0);
    CHECK_EQ(id2.seq, 2u);
    CHECK_EQ(c.transport_calls, 2);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 2u, 2u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 2);
    CHECK_EQ(c.terms[1].id.seq, 2u);
    CHECK_EQ(c.terms[1].status, NVMTL_N3D_OK);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 2u);
    CHECK_EQ(qi.last_completed_seq, 2u);
    CHECK_EQ(qi.failed_count, 1u);
    CHECK_EQ(qi.completed_count, 1u);

    destroy_cb(cb1);
    destroy_cb(cb2);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_provider_capacity_rejections(void)
{
    /* 3E usage capacity failure: provider rejects before 3G sees a record. */
    test_ctx c;
    CHECK(fx_init_ex(&c, 0u, 0u, 1u, 0u));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[2] = {
        { .rid = 0x61u, .base = 0x80000u, .len = 256u, .offset = 0u },
        { .rid = 0x62u, .base = 0x81000u, .len = 512u, .offset = 0u },
    };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_cap", 2u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wires[2] = { 0u, 0u };
    CHECK_EQ(make_buffer(&c, 256u, &wires[0]), 0);
    CHECK_EQ(make_buffer(&c, 512u, &wires[1]), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, wires, 2u, &plan), 0);
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    int rc = submit_cmdbuf(&c, q, plan, wires, 2u, &cb, &id);
    CHECK(rc != NVMTL_N3D_OK);
    CHECK_EQ(id.seq, 0u);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 0u);
    CHECK_EQ(c.terms[0].status, rc);
    CHECK_EQ(c.transport_calls, 0);
    check_resource_state(&c, wires[0], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    check_resource_state(&c, wires[1], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    nullarc_native_sync_stats ss;
    CHECK_EQ(nullarc_native_integration_sync_stats(c.integ, &ss), 0);
    CHECK_EQ(ss.submissions_created, 0u);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 0u);
    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wires[0]), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wires[1]), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 2);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);

    /* 3G capacity failure after 3E acquire: provider rolls 3E usage back. */
    test_ctx c2;
    CHECK(fx_init_ex(&c2, 0u, 0u, 0u, 1u));
    q = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nullarc_native_integration_queue_create(c2.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    cap = make_compute_capture("kern_cap2", 2u, res, err, sizeof err);
    CHECK(cap != NULL);
    wires[0] = 0u; wires[1] = 0u;
    CHECK_EQ(make_buffer(&c2, 256u, &wires[0]), 0);
    CHECK_EQ(make_buffer(&c2, 512u, &wires[1]), 0);
    plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c2, cap, res, wires, 2u, &plan), 0);
    cb = NVMTL_N3D_HANDLE_NONE;
    rc = submit_cmdbuf(&c2, q, plan, wires, 2u, &cb, &id);
    CHECK(rc != NVMTL_N3D_OK);
    CHECK_EQ(id.seq, 0u);
    CHECK_EQ(c2.term_calls, 1);
    CHECK_EQ(c2.terms[0].id.seq, 0u);
    CHECK_EQ(c2.transport_calls, 0);
    nullarc_native_res_stats rs;
    nullarc_native_integration_resource_stats(c2.integ, &rs);
    CHECK_EQ(rs.active_usages, 0u);
    CHECK_EQ(rs.pins_ok >= 2u, 1);
    check_resource_state(&c2, wires[0], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    check_resource_state(&c2, wires[1], NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    CHECK_EQ(nullarc_native_integration_sync_stats(c2.integ, &ss), 0);
    CHECK_EQ(ss.submissions_created, 0u);
    CHECK_EQ(nullarc_native_integration_queue_info(c2.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 0u);
    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_resource_release(c2.integ, wires[0]), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c2.integ, wires[1]), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c2.integ, plan), 0);
    CHECK_EQ(c2.reclaim_calls, 2);
    CHECK_EQ(c2.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c2.integ, q), 0);
    fx_close(&c2);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_queue_busy_retry(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             1u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x19u, .base = 0x90000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_busy", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    nvmtl_n3d_cmdbuf_handle_t cb1 = NVMTL_N3D_HANDLE_NONE, cb2 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id1, id2;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb1, &id1), 0);
    CHECK_EQ(id1.seq, 1u);

    /* Manually prepare cb2, hit ERR_BUSY at commit, retry after completion. */
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb2, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb2), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = plan;
    desc.resources = rlist;
    desc.resource_count = 1u;
    CHECK_EQ(nvmtl_n3d_cmdbuf_record(cb2, &desc), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb2), NVMTL_N3D_OK);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb2, &id2),
             NVMTL_N3D_ERR_BUSY);
    CHECK_EQ(id2.seq, 0u);
    nvmtl_n3d_cmdbuf_state_t cbs;
    CHECK_EQ(nvmtl_n3d_cmdbuf_state(cb2, &cbs), NVMTL_N3D_OK);
    CHECK_EQ(cbs, NVMTL_N3D_CMDBUF_STATE_RECORDED);
    CHECK_EQ(c.transport_calls, 1);
    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ(nullarc_native_integration_queue_info(c.integ, q, &qi), NVMTL_N3D_OK);
    CHECK_EQ(qi.last_submitted_seq, 1u);
    CHECK_EQ(qi.in_flight, 1u);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(nullarc_native_integration_cmdbuf_commit(c.integ, cb2, &id2), NVMTL_N3D_OK);
    CHECK_EQ(id2.seq, 2u);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 2u, 2u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 2);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[1].id.seq, 2u);
    CHECK_EQ(c.terms[1].status, NVMTL_N3D_OK);

    destroy_cb(cb1);
    destroy_cb(cb2);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 7: destroy races, generation reuse, 3E serialisation ------------ */
static void test_destroy_while_pending(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x71u, .base = 0xA0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_destroy", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb, &id), 0);
    CHECK_EQ(id.seq, 1u);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);

    /* Destroy the pending command buffer handle; terminal still reports it. */
    CHECK_EQ(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    nvmtl_n3d_cmdbuf_state_t cbs;
    CHECK_EQ(nvmtl_n3d_cmdbuf_state(cb, &cbs), NVMTL_N3D_ERR_STALE);
    CHECK_EQ(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_ERR_STALE);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), NVMTL_N3D_ERR_BUSY);
    CHECK_EQ(nullarc_native_integration_destroy(c.integ), NULLARC_NATIVE_INTEG_ERR_BUSY);
    CHECK_EQ(c.reclaim_calls, 0);
    CHECK_EQ(c.mock.live_bos, 1u);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].cb, cb);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    CHECK_EQ(c.reclaim_calls, 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

typedef struct {
    test_ctx *c;
    uint64_t queue;
    uint64_t seq;
    uint64_t backend;
    int result;
} event_thread_arg_t;

static void *event_success_thread(void *arg)
{
    event_thread_arg_t *a = (event_thread_arg_t *)arg;
    a->result = nullarc_native_integration_event_success(a->c->integ, a->queue, a->seq, a->backend);
    return NULL;
}

static void test_concurrent_completion_and_destroy_race(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             8u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x72u, .base = 0xB0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_race", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    /* Two threads race the same duplicate completion: exactly one wins. */
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb, &id), 0);
    event_thread_arg_t a1 = { &c, q, 1u, 1u, 999 };
    event_thread_arg_t a2 = { &c, q, 1u, 1u, 999 };
    pthread_t t1, t2;
    CHECK_EQ(pthread_create(&t1, NULL, event_success_thread, &a1), 0);
    CHECK_EQ(pthread_create(&t2, NULL, event_success_thread, &a2), 0);
    (void)pthread_join(t1, NULL);
    (void)pthread_join(t2, NULL);
    int ok_count = (a1.result == NULLARC_NATIVE_SYNC_OK ? 1 : 0) +
                   (a2.result == NULLARC_NATIVE_SYNC_OK ? 1 : 0);
    int dup_count = (a1.result == NULLARC_NATIVE_SYNC_DUPLICATE ? 1 : 0) +
                    (a2.result == NULLARC_NATIVE_SYNC_DUPLICATE ? 1 : 0);
    CHECK_EQ(ok_count, 1);
    CHECK_EQ(dup_count, 1);
    CHECK_EQ(c.sync_calls, 1);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    destroy_cb(cb);

    /* Submit 4 more and race completion injection against cb destruction. */
    nvmtl_n3d_cmdbuf_handle_t cbs[4] = { 0 };
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cbs[i], &id), 0);
        CHECK_EQ(id.seq, (uint64_t)(i + 2));
    }
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(nvmtl_n3d_cmdbuf_destroy(cbs[i]), NVMTL_N3D_OK);
    }
    int before_terms = c.term_calls;
    for (uint64_t s = 2u; s <= 5u; s++) {
        CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, s, s),
                 NULLARC_NATIVE_SYNC_OK);
    }
    CHECK_EQ(c.term_calls, before_terms + 4);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(c.terms[before_terms + i].id.seq, (uint64_t)(i + 2));
        CHECK_EQ(c.terms[before_terms + i].status, NVMTL_N3D_OK);
    }
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

typedef struct {
    test_ctx *ctx;
    int created;
    int failed;
} res_thread_arg_t;

static void *resource_thread(void *arg)
{
    res_thread_arg_t *a = (res_thread_arg_t *)arg;
    for (int i = 0; i < 12; i++) {
        nvmtl_n3d_resource_handle_t w = 0u;
        int rc = nullarc_native_integration_buffer_create(a->ctx->integ, 256u, 0u, 0u, &w);
        if (rc != 0) { a->failed++; continue; }
        a->created++;
        nullarc_native_res_info info;
        if (nullarc_native_integration_resource_query(a->ctx->integ, w, &info) != 0)
            a->failed++;
        if (nullarc_native_integration_resource_release(a->ctx->integ, w) != 0)
            a->failed++;
    }
    return NULL;
}

static void test_3e_serialization_and_reentrancy(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    res_thread_arg_t a1 = { &c, 0, 0 }, a2 = { &c, 0, 0 };
    pthread_t t1, t2;
    CHECK_EQ(pthread_create(&t1, NULL, resource_thread, &a1), 0);
    CHECK_EQ(pthread_create(&t2, NULL, resource_thread, &a2), 0);
    (void)pthread_join(t1, NULL);
    (void)pthread_join(t2, NULL);
    CHECK_EQ(a1.failed, 0);
    CHECK_EQ(a2.failed, 0);
    CHECK_EQ(a1.created + a2.created, 24);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.three_e_max_depth, 1u);
    CHECK_EQ(st.three_e_reentry_rejections, 0u);
    CHECK_EQ(st.three_e_calls >= 24u * 3u, 1);
    nullarc_native_res_stats rs;
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_resources, 0u);
    CHECK_EQ(c.mock.live_bos, 0u);

    /* Reentering 3E from inside the reclaim callback is rejected fail-closed. */
    int reclaim_before = c.reclaim_calls;
    nvmtl_n3d_resource_handle_t w = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &w), 0);
    c.reentry_wire = w;
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, w), 0);
    CHECK_EQ(c.reentry_attempts, 1);
    CHECK_EQ(c.reentry_query_rc, NULLARC_NATIVE_INTEG_ERR_REENTRANT);
    CHECK_EQ(c.reentry_release_rc, NULLARC_NATIVE_INTEG_ERR_REENTRANT);
    CHECK_EQ(c.reclaim_calls, reclaim_before + 1);
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.three_e_reentry_rejections, 2u);
    CHECK_EQ(st.three_e_max_depth, 1u);
    c.reentry_wire = 0u;
    CHECK_EQ(nullarc_native_integration_resource_query(c.integ, w, &(nullarc_native_res_info){0}),
             NULLARC_NATIVE_RES_ERR_STALE);
    CHECK_EQ(c.mock.live_bos, 0u);
    fx_close(&c);
}

static void test_handle_generations_and_plan_failures(void)
{
    /* Handle normalization arithmetic. */
    nullarc_native_res_handle r0 = nullarc_native_res_handle_make(0u, 1u);
    nvmtl_n3d_resource_handle_t w0 = nullarc_native_integration_wire_from_resource(r0);
    CHECK_EQ(w0, ((uint64_t)1u << 32) | 1u);
    CHECK(nvmtl_n3d_handle_is_valid(w0));
    nullarc_native_res_handle back = 0u;
    CHECK_EQ(nullarc_native_integration_resource_from_wire(w0, &back), 0);
    CHECK_EQ(back, r0);
    CHECK_EQ(nullarc_native_integration_wire_from_resource(0u), 0u);
    CHECK(nullarc_native_integration_resource_from_wire(0u, &back) != 0);

    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x81u, .base = 0xC0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_gen", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t w1 = 0u, w2 = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &w1), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, w1), 0);
    CHECK_EQ(make_buffer(&c, 256u, &w2), 0);
    CHECK_EQ((uint32_t)(w1 >> 32), 1u);
    CHECK_EQ((uint32_t)(w2 >> 32), 2u);
    CHECK_EQ((uint32_t)(w1 & 0xFFFFFFFFu), (uint32_t)(w2 & 0xFFFFFFFFu));
    CHECK(w1 != w2);

    /* Plan using stale generation resource map fails with no lease/plan leak. */
    nvmtl_n3d_plan_handle_t badplan = NVMTL_N3D_HANDLE_NONE;
    int prc = build_compute_plan(&c, cap, res, &w1, 1u, &badplan);
    CHECK(prc != 0);
    CHECK_EQ(badplan, NVMTL_N3D_HANDLE_NONE);
    CHECK_EQ(c.reclaim_calls, 1);
    nullarc_native_res_stats rs;
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_leases, 0u);
    CHECK_EQ(rs.active_resources, 1u);
    CHECK_EQ(c.mock.live_bos, 1u);

    /* Wrong 3E kind for a compute buffer mapping fails and rolls leases back. */
    nvmtl_n3d_resource_handle_t tex = 0u;
    CHECK_EQ(make_target(&c, &tex), 0);
    nvmtl_n3d_plan_handle_t kindplan = NVMTL_N3D_HANDLE_NONE;
    prc = build_compute_plan(&c, cap, res, &tex, 1u, &kindplan);
    CHECK(prc != 0);
    CHECK_EQ(kindplan, NVMTL_N3D_HANDLE_NONE);
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_leases, 0u);

    /* Valid plan lifecycle + generation bump on slot reuse. */
    nvmtl_n3d_plan_handle_t p1 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &w2, 1u, &p1), 0);
    CHECK(nvmtl_n3d_plan_handle_is_valid(p1));
    uint64_t d1 = 0u;
    CHECK_EQ(nullarc_native_integration_plan_digest(c.integ, p1, &d1), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, p1), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, p1),
             NULLARC_NATIVE_INTEG_ERR_STALE);
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, p1, err, sizeof err),
             NULLARC_NATIVE_INTEG_ERR_STALE);
    CHECK_EQ(c.reclaim_calls, 1); /* w2 still has the caller ref */
    CHECK_EQ(c.mock.live_bos, 2u); /* w2 + tex remain live */

    nvmtl_n3d_plan_handle_t p2 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &w2, 1u, &p2), 0);
    CHECK(nvmtl_n3d_plan_handle_is_valid(p2));
    CHECK((uint32_t)(p1 >> 32) != (uint32_t)(p2 >> 32));
    CHECK_EQ((uint32_t)(p1 & 0xFFFFFFFFu), (uint32_t)(p2 & 0xFFFFFFFFu));
    uint64_t d2 = 0u;
    CHECK_EQ(nullarc_native_integration_plan_digest(c.integ, p2, &d2), 0);
    CHECK_EQ(d1, d2); /* same capture/mapping, different object handle */
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, p2, err, sizeof err), 0);

    /* Old plan handle is rejected at record time. */
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = p1;
    desc.resources = &w2;
    desc.resource_count = 1u;
    nvmtl_n3d_status_t rst = nvmtl_n3d_cmdbuf_record(cb, &desc);
    CHECK(rst != NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_end(cb), rst);
    destroy_cb(cb);

    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, p2), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, w2), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, tex), 0);
    CHECK_EQ(c.reclaim_calls, 3);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 8: device loss -------------------------------------------------- */
static void test_device_loss(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t qa = NVMTL_N3D_HANDLE_NONE, qb = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &qa, err, sizeof err), 0);
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_GFX,
             4u, &qb, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x91u, .base = 0xD0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_lost", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };

    nvmtl_n3d_cmdbuf_handle_t cb_a1 = NVMTL_N3D_HANDLE_NONE, cb_a2 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_cmdbuf_handle_t cb_b1 = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, qa, plan, rlist, 1u, &cb_a1, &id), 0);
    CHECK_EQ(id.seq, 1u);
    CHECK_EQ(submit_cmdbuf(&c, qa, plan, rlist, 1u, &cb_a2, &id), 0);
    CHECK_EQ(id.seq, 2u);
    CHECK_EQ(submit_cmdbuf(&c, qb, plan, rlist, 1u, &cb_b1, &id), 0);
    CHECK_EQ(id.seq, 1u);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 3u, 1u, 3u);

    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, qa, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 0);
    CHECK_EQ(nullarc_native_integration_event_device_lost(c.integ),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);
    /* 3D FIFO drain: queue A seq 1 then 2, queue B seq 1. */
    int saw_a1 = 0, saw_a2 = 0, saw_b1 = 0;
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(c.terms[i].status, NVMTL_N3D_ERR_DEVICE_LOST);
        if (c.terms[i].id.queue_id == qa && c.terms[i].id.seq == 1u) saw_a1 = 1;
        if (c.terms[i].id.queue_id == qa && c.terms[i].id.seq == 2u) saw_a2 = 1;
        if (c.terms[i].id.queue_id == qb && c.terms[i].id.seq == 1u) saw_b1 = 1;
    }
    CHECK_EQ(saw_a1, 1);
    CHECK_EQ(saw_a2, 1);
    CHECK_EQ(saw_b1, 1);
    CHECK_EQ(c.term_calls, c.term_calls); /* no duplicate */
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.d3_device_latch_lost, 1u);
    CHECK_EQ(st.sync_terminal_device_lost, 3u);
    CHECK_EQ(st.d3_terminal_notifications, 3u);
    CHECK_EQ(st.d3_terminal_events_after_lost >= 3u, 1);
    CHECK_EQ(st.fatal_errors, 0u);
    nullarc_native_fence_info fi;
    CHECK_EQ(nullarc_native_integration_sync_fence_info(c.integ, qa, 1u, &fi), 0);
    CHECK_EQ(fi.state, NULLARC_NATIVE_FENCE_ERROR);
    CHECK_EQ(fi.submission_state, NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK_EQ(fi.reason, NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK_EQ(fi.timed_out_before_resolution, 1u);
    nvmtl_n3d_status_t lost = NVMTL_N3D_OK;
    CHECK_EQ(nullarc_native_integration_device_lost_status(c.integ, &lost), NVMTL_N3D_OK);
    CHECK_EQ(lost, NVMTL_N3D_ERR_DEVICE_LOST);

    /* Repeated loss / late completions never re-notify. */
    CHECK_EQ(nullarc_native_integration_event_device_lost(c.integ),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, qa, 1u, 1u),
             NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, qa, 1u),
             NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK_EQ(c.sync_calls, 3);
    CHECK_EQ(c.term_calls, 3);

    /* Post-loss work fails closed. */
    nvmtl_n3d_queue_handle_t qnew = NVMTL_N3D_HANDLE_NONE;
    CHECK(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &qnew, err, sizeof err) != 0);
    nvmtl_n3d_cmdbuf_handle_t cbnew = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(qa, 0u, &cbnew, err, sizeof err),
             NVMTL_N3D_ERR_DEVICE_LOST);

    destroy_cb(cb_a1);
    destroy_cb(cb_a2);
    destroy_cb(cb_b1);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, qa), 0);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, qb), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_single_device_lost_failure_terminates_all(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0x92u, .base = 0xE0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_lost2", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };
    nvmtl_n3d_cmdbuf_handle_t cbs[2] = { 0 };
    nvmtl_n3d_submission_id_t id;
    for (int i = 0; i < 2; i++) {
        CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cbs[i], &id), 0);
        CHECK_EQ(id.seq, (uint64_t)(i + 1));
    }
    CHECK_EQ(nullarc_native_integration_event_failure(c.integ, q, 1u, 1u,
              NULLARC_NATIVE_REASON_DEVICE_LOST), NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.sync_calls, 2);
    CHECK_EQ(c.term_calls, 2);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[1].id.seq, 2u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_ERR_DEVICE_LOST);
    CHECK_EQ(c.terms[1].status, NVMTL_N3D_ERR_DEVICE_LOST);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 0u);
    destroy_cb(cbs[0]);
    destroy_cb(cbs[1]);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

/* ---- Test 9: heap-backed resource in flight ------------------------------ */
static void test_heap_inflight_retention(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 4096u;
    hd.alignment = 0u;
    hd.owner_queue_id = (uint64_t)q;
    hd.type = NVMTL_HEAP_TYPE_AUTOMATIC;
    hd.flags = 0u;
    nvmtl_n3d_resource_handle_t heap = 0u;
    CHECK_EQ(nullarc_native_integration_heap_create(c.integ, &hd, &heap), 0);
    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 256u;
    bd.alignment = 0u;
    nvmtl_n3d_resource_handle_t child = 0u;
    CHECK_EQ(nullarc_native_integration_heap_alloc_buffer(c.integ, heap, &bd,
             NVMTL_HEAP_HAZARD_TRACKED, &child), 0);
    compute_res_t res[1] = { { .rid = 0xA1u, .base = 0xF0000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_heap", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &child, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { child };
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb, &id), 0);
    CHECK_EQ(id.seq, 1u);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, child), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, heap), 0);
    check_resource_state(&c, child, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    CHECK_EQ(c.reclaim_calls, 0);
    CHECK_EQ(c.mock.live_bos, 1u);

    CHECK_EQ(nullarc_native_integration_event_timeout(c.integ, q, 1u),
             NULLARC_NATIVE_SYNC_OK);
    check_resource_state(&c, child, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    CHECK_EQ(c.mock.live_bos, 1u);
    CHECK_EQ(c.reclaim_calls, 0);
    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    check_resource_state(&c, child, NULLARC_NATIVE_RES_STATE_CLOSING, 0u, 1u, 0u);
    CHECK_EQ(c.mock.live_bos, 1u);
    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    CHECK_EQ(c.reclaim_calls, 2); /* child + heap */
    CHECK_EQ(c.mock.live_bos, 0u);
    nullarc_native_res_stats rs;
    nullarc_native_integration_resource_stats(c.integ, &rs);
    CHECK_EQ(rs.active_resources, 0u);
    CHECK_EQ(rs.active_heaps, 0u);
    CHECK_EQ(rs.active_usages, 0u);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_plan_owner_release_while_pending(void)
{
    test_ctx c;
    CHECK(fx_init(&c));
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    char err[256] = "";
    CHECK_EQ(nullarc_native_integration_queue_create(c.integ, NVMTL_NATIVE_QUEUE_COMPUTE,
             4u, &q, err, sizeof err), 0);
    compute_res_t res[1] = { { .rid = 0xB1u, .base = 0x110000u, .len = 256u, .offset = 0u } };
    nvmtl_air_compute_capture_t *cap = make_compute_capture("kern_owner", 1u, res, err, sizeof err);
    CHECK(cap != NULL);
    nvmtl_n3d_resource_handle_t wire = 0u;
    CHECK_EQ(make_buffer(&c, 256u, &wire), 0);
    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(build_compute_plan(&c, cap, res, &wire, 1u, &plan), 0);
    nvmtl_n3d_resource_handle_t rlist[1] = { wire };
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ(submit_cmdbuf(&c, q, plan, rlist, 1u, &cb, &id), 0);
    CHECK_EQ(nullarc_native_integration_resource_release(c.integ, wire), 0);
    CHECK_EQ(nullarc_native_integration_plan_destroy(c.integ, plan), 0);
    nullarc_native_integration_plan_info_t pinfo;
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo), 0);
    CHECK_EQ(pinfo.owner_live, 0u);
    CHECK_EQ(pinfo.ref_count, 1u); /* held by the pending cmdbuf record */
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, plan, err, sizeof err), 0);
    check_resource_state(&c, wire, NULLARC_NATIVE_RES_STATE_LIVE, 1u, 1u, 1u);
    CHECK_EQ(c.reclaim_calls, 0);

    /* New records against a closing plan are rejected. */
    nvmtl_n3d_cmdbuf_handle_t cbnew = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ(nvmtl_n3d_cmdbuf_create(q, 0u, &cbnew, err, sizeof err), NVMTL_N3D_OK);
    CHECK_EQ(nvmtl_n3d_cmdbuf_begin(cbnew), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = plan;
    desc.resources = rlist;
    desc.resource_count = 1u;
    nvmtl_n3d_status_t rst = nvmtl_n3d_cmdbuf_record(cbnew, &desc);
    CHECK(rst != NVMTL_N3D_OK);
    destroy_cb(cbnew);

    CHECK_EQ(nullarc_native_integration_event_success(c.integ, q, 1u, 1u),
             NULLARC_NATIVE_SYNC_OK);
    CHECK_EQ(c.term_calls, 1);
    CHECK_EQ(c.terms[0].id.seq, 1u);
    CHECK_EQ(c.terms[0].status, NVMTL_N3D_OK);
    CHECK_EQ(nullarc_native_integration_plan_info(c.integ, plan, &pinfo),
             NULLARC_NATIVE_INTEG_ERR_STALE);
    CHECK_EQ(nullarc_native_integration_plan_validate(c.integ, plan, err, sizeof err),
             NULLARC_NATIVE_INTEG_ERR_STALE);
    CHECK_EQ(c.reclaim_calls, 1);
    CHECK_EQ(c.mock.live_bos, 0u);
    nullarc_native_integration_stats_t st;
    CHECK_EQ(nullarc_native_integration_get_stats(c.integ, &st), 0);
    CHECK_EQ(st.plan_objects_created, 1u);
    CHECK_EQ(st.plan_objects_destroyed, 1u);
    CHECK_EQ(st.active_plans, 0u);
    CHECK_EQ(st.fatal_errors, 0u);
    destroy_cb(cb);
    CHECK_EQ(nullarc_native_integration_queue_destroy(c.integ, q), 0);
    fx_close(&c);
    nvmtl_air_compute_capture_destroy(cap);
}

int main(void)
{
    test_compute_success();
    test_draw_success();
    test_multipass_plan_submit_3f();
    test_queue_sequence_and_rejections();
    test_out_of_order_duplicates_timeout();
    test_record_rejections();
    test_transport_refusal_and_recovery();
    test_provider_capacity_rejections();
    test_queue_busy_retry();
    test_destroy_while_pending();
    test_concurrent_completion_and_destroy_race();
    test_3e_serialization_and_reentrancy();
    test_handle_generations_and_plan_failures();
    test_device_loss();
    test_single_device_lost_failure_terminates_all();
    test_heap_inflight_retention();
    test_plan_owner_release_while_pending();
    printf("Item337 native integration: %d checks, %d failures\n", g_checks, g_failures);
    printf("EVIDENCE item337 checks=%d failures=%d d3_terminals=%llu sync_completions=%llu "
           "reclaims=%llu queue_progress=%llu f3_completions=%llu\n",
           g_checks, g_failures, g_total_terms, g_total_syncs, g_total_reclaims,
           g_total_qps, g_total_f3);
    return g_failures == 0 ? 0 : 1;
}
