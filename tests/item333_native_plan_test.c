/*
 * NullArc - Item 333 3F native unified immutable command plan tests.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hermetic CPU-only C harness. It drives the REAL pure-C 2I compute capture
 * and 2L render capture modules with synthetic NVSC v2 fixtures (real native
 * dispatch/PM4 preparation and real G1 render package preparation, no device),
 * converts the resulting records into unified 3F plans, compares them against
 * the original command sequences, and exercises budgets, bounds, invalid
 * input rejection, 3D/3E/3G typed callbacks and no-partial-submission
 * behavior. No GPU, Metal, IOKit, shader compiler or device submission is
 * used or claimed.
 */
#include "nvmtl_native_plan.h"
#include "nvmtl_native_plan_capture.h"
#include "nvmtl_air_compute_capture.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_nir_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_failures;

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

#define CHECK_STR(a, b) do { \
    const char *_a = (a), *_b = (b); \
    g_checks++; \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        fprintf(stderr, "FAIL %s:%d: %s='%s' != %s='%s'\n", __FILE__, __LINE__, \
                #a, _a ? _a : "(null)", #b, _b ? _b : "(null)"); \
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

/* ---- Synthetic NVSC v2 builders (mirrors the guarded 2I/2L fixtures) ----- */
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
    nvmtl_air_compute_pipeline_destroy(p); /* capture retains its reference */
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

/* Resource maps for the multi-pass scenario. */
static nvmtl_native_plan_resource_map_t g_map_c1[2];
static nvmtl_native_plan_resource_map_t g_map_r1[2];
static nvmtl_native_plan_resource_map_t g_map_c2[1];
static nvmtl_native_plan_resource_map_t g_map_r2[2];

static void init_maps(void)
{
    g_map_c1[0].capture_resource_id = 0x55u;
    g_map_c1[0].handle = nvmtl_native_resource_handle_make(1u, 7u);
    g_map_c1[1].capture_resource_id = 0x66u;
    g_map_c1[1].handle = nvmtl_native_resource_handle_make(2u, 9u);
    g_map_r1[0].capture_resource_id = 0x10u;
    g_map_r1[0].handle = nvmtl_native_resource_handle_make(3u, 5u);
    g_map_r1[1].capture_resource_id = 0x20u;
    g_map_r1[1].handle = nvmtl_native_resource_handle_make(4u, 2u);
    g_map_c2[0].capture_resource_id = 0x77u;
    g_map_c2[0].handle = nvmtl_native_resource_handle_make(5u, 1u);
    g_map_r2[0].capture_resource_id = 0x30u;
    g_map_r2[0].handle = nvmtl_native_resource_handle_make(6u, 3u);
    g_map_r2[1].capture_resource_id = 0x40u;
    g_map_r2[1].handle = nvmtl_native_resource_handle_make(7u, 4u);
}

/* ---- Typed 3D/3E/3G callback mocks -------------------------------------- */
typedef struct {
    nvmtl_native_resource_handle_t handle;
    uint32_t kind;
    uint64_t length;
    uint32_t live;
} mock_res_entry_t;

enum {
    MOCK_RES_OK = 0,
    MOCK_RES_ERROR = 1,
    MOCK_RES_DEAD = 2,
    MOCK_RES_SHORT = 3,
    MOCK_RES_KIND = 4,
    MOCK_RES_WRONG_HANDLE = 5,
    MOCK_RES_BAD_ABI = 6,
    MOCK_RES_STALE_ON_CALL = 7,
    MOCK_RES_RESERVED = 8
};

typedef struct {
    int calls;
    int mode;
    int stale_on_call;
    mock_res_entry_t entries[16];
    int entry_count;
} mock_res_t;

static int mock_res_query(void *ctx, nvmtl_native_resource_handle_t handle,
                          nvmtl_native_resource_info_t *out)
{
    mock_res_t *m = (mock_res_t *)ctx;
    m->calls++;
    if (!m || !out) return 1;
    if (m->mode == MOCK_RES_ERROR) return 1;
    const mock_res_entry_t *e = NULL;
    for (int i = 0; i < m->entry_count; i++)
        if (m->entries[i].handle == handle) e = &m->entries[i];
    if (!e) return 1;
    memset(out, 0, sizeof *out);
    out->abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    out->live = e->live;
    out->kind = e->kind;
    out->handle = handle;
    out->length = e->length;
    if (m->mode == MOCK_RES_DEAD ||
        (m->mode == MOCK_RES_STALE_ON_CALL && m->calls == m->stale_on_call))
        out->live = 0u;
    if (m->mode == MOCK_RES_SHORT && out->length > 0u) out->length--;
    if (m->mode == MOCK_RES_KIND) out->kind = (out->kind == NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET)
                                                 ? NVMTL_NATIVE_RESOURCE_KIND_BUFFER
                                                 : NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET;
    if (m->mode == MOCK_RES_WRONG_HANDLE) out->handle = handle ^ 1ull;
    if (m->mode == MOCK_RES_BAD_ABI) out->abi_version = 99u;
    if (m->mode == MOCK_RES_RESERVED) out->reserved = 1u;
    return 0;
}

static void mock_res_load_plan(mock_res_t *m, const nvmtl_native_plan_t *plan)
{
    memset(m, 0, sizeof *m);
    uint32_t n = nvmtl_native_plan_resource_count(plan);
    if (n > 16u) n = 16u;
    m->entry_count = (int)n;
    for (uint32_t i = 0; i < n; i++) {
        nvmtl_native_plan_resource_info_t ri;
        memset(&ri, 0, sizeof ri);
        CHECK_EQ(nvmtl_native_plan_get_resource(plan, i, &ri), NVMTL_NATIVE_PLAN_OK);
        m->entries[i].handle = ri.handle;
        m->entries[i].kind = ri.kind;
        m->entries[i].length = ri.length;
        m->entries[i].live = 1u;
    }
}

static nvmtl_native_resource_ops_t make_res_ops(mock_res_t *m)
{
    nvmtl_native_resource_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    ops.struct_size = (uint32_t)sizeof ops;
    ops.ctx = m;
    ops.query = mock_res_query;
    return ops;
}

enum {
    MOCK_Q_OK = 0,
    MOCK_Q_SUBMIT_ERROR = 1,
    MOCK_Q_ZERO_SEQ = 2,
    MOCK_Q_WRONG_QUEUE = 3,
    MOCK_Q_DUP_SEQ = 4,
    MOCK_Q_LAST_SEQ_ERROR = 5
};

typedef struct {
    uint64_t last_seq;
    int submit_calls;
    int last_seq_calls;
    int mode;
    uint64_t seen_queue_id;
    uint64_t seen_digest;
    uint32_t seen_passes;
    uint32_t seen_ops;
    const nvmtl_native_plan_t *last_plan;
    const nvmtl_native_completion_ops_t *last_completion;
} mock_queue_t;

static int mock_queue_submit(void *ctx, uint64_t queue_id,
                             const nvmtl_native_plan_t *plan,
                             const nvmtl_native_completion_ops_t *completion,
                             nvmtl_native_submission_t *out)
{
    mock_queue_t *q = (mock_queue_t *)ctx;
    q->submit_calls++;
    q->seen_queue_id = queue_id;
    q->seen_digest = nvmtl_native_plan_digest(plan);
    q->seen_passes = nvmtl_native_plan_pass_count(plan);
    q->seen_ops = nvmtl_native_plan_op_count(plan);
    q->last_plan = plan;
    q->last_completion = completion;
    if (!out || !completion || !completion->notify) return 1;
    if (q->mode == MOCK_Q_SUBMIT_ERROR) return 1;
    if (q->mode == MOCK_Q_ZERO_SEQ) {
        out->queue_id = queue_id;
        out->sequence = 0u;
        return 0;
    }
    if (q->mode == MOCK_Q_WRONG_QUEUE) {
        out->queue_id = queue_id + 7u;
        out->sequence = q->last_seq + 1u;
        return 0;
    }
    if (q->mode == MOCK_Q_DUP_SEQ) {
        out->queue_id = queue_id;
        out->sequence = q->last_seq ? q->last_seq : 1u;
        return 0;
    }
    q->last_seq++;
    out->queue_id = queue_id;
    out->sequence = q->last_seq;
    return 0;
}

static int mock_queue_last_sequence(void *ctx, uint64_t queue_id, uint64_t *out_last)
{
    mock_queue_t *q = (mock_queue_t *)ctx;
    (void)queue_id;
    q->last_seq_calls++;
    if (!out_last) return 1;
    if (q->mode == MOCK_Q_LAST_SEQ_ERROR) return 1;
    *out_last = q->last_seq;
    return 0;
}

static nvmtl_native_queue_ops_t make_queue_ops(mock_queue_t *q)
{
    nvmtl_native_queue_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    ops.struct_size = (uint32_t)sizeof ops;
    ops.ctx = q;
    ops.submit = mock_queue_submit;
    ops.last_sequence = mock_queue_last_sequence;
    return ops;
}

typedef struct {
    int notify_calls;
    nvmtl_native_completion_t last;
} mock_completion_t;

static int mock_completion_notify(void *ctx, const nvmtl_native_completion_t *c)
{
    mock_completion_t *m = (mock_completion_t *)ctx;
    m->notify_calls++;
    if (c) m->last = *c;
    return 0;
}

static nvmtl_native_completion_ops_t make_completion_ops(mock_completion_t *m)
{
    nvmtl_native_completion_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    ops.struct_size = (uint32_t)sizeof ops;
    ops.ctx = m;
    ops.notify = mock_completion_notify;
    return ops;
}

/* ---- Direct builder helpers --------------------------------------------- */
static void make_min_compute_op(nvmtl_native_plan_compute_dispatch_t *op,
                                nvmtl_native_resource_handle_t h,
                                uint64_t length, uint64_t offset, uint64_t required)
{
    memset(op, 0, sizeof *op);
    op->source_index = 0u;
    op->grid[0] = op->grid[1] = op->grid[2] = 1u;
    op->tg[0] = op->tg[1] = op->tg[2] = 1u;
    op->x_threads = 1u;
    op->total_threads = 1u;
    op->pipeline.stage = NVMTL_NATIVE_PLAN_STAGE_COMPUTE;
    op->pipeline.native_kind = NVMTL_NATIVE_PLAN_NATIVE_COMPUTE;
    strcpy(op->pipeline.entry_name, "kern");
    op->pipeline.isa_bytes = 4u;
    op->pipeline.instructions = 1u;
    op->pipeline.wave_size = 32u;
    op->pipeline.isa_fnv1a64 = 0x12345678ull;
    op->encoding.dwords = 4u;
    op->encoding.first = 0x11111111u;
    op->encoding.last = 0x22222222u;
    op->encoding.fnv1a64 = 0x3333333333333333ull;
    op->n_user_data = 2u;
    op->buffer_count = 1u;
    op->buffers[0].handle = h;
    op->buffers[0].role = NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER;
    op->buffers[0].stage = 0u;
    op->buffers[0].binding = 0u;
    op->buffers[0].access = NVMTL_NATIVE_PLAN_ACCESS_READ_WRITE;
    op->buffers[0].flags = NVMTL_NATIVE_PLAN_BUFFER_FLAG_ACCESSED;
    op->buffers[0].offset = offset;
    op->buffers[0].length = length;
    op->buffers[0].required = required;
    op->scalar_count = 1u;
    op->scalars[0].binding = 2u;
    op->scalars[0].value = 42u;
}

static void make_min_render_pass(nvmtl_native_plan_pass_info_t *pass,
                                 nvmtl_native_resource_handle_t target,
                                 uint64_t target_len)
{
    memset(pass, 0, sizeof *pass);
    pass->kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    pass->width = TEST_RT_W;
    pass->height = TEST_RT_H;
    pass->pitch = TEST_RT_PITCH;
    pass->format = NVMTL_NATIVE_PLAN_FMT_BGRA8_UNORM;
    pass->load_action = NVMTL_NATIVE_PLAN_LOAD_CLEAR;
    pass->store_action = NVMTL_NATIVE_PLAN_STORE_STORE;
    pass->clear_color[0] = 0.1f;
    pass->clear_color[1] = 0.2f;
    pass->clear_color[2] = 0.3f;
    pass->clear_color[3] = 1.0f;
    pass->target.handle = target;
    pass->target.role = NVMTL_NATIVE_PLAN_ROLE_TARGET;
    pass->target.stage = 0u;
    pass->target.binding = 0u;
    pass->target.access = NVMTL_NATIVE_PLAN_ACCESS_WRITE;
    pass->target.flags = 0u;
    pass->target.reserved = 0u;
    pass->target.offset = 0u;
    pass->target.length = target_len;
    pass->target.required = (uint64_t)TEST_RT_PITCH * (uint64_t)TEST_RT_H;
}

static void make_min_render_op(nvmtl_native_plan_render_draw_t *op,
                               const nvmtl_native_plan_pass_info_t *pass,
                               nvmtl_native_resource_handle_t vbuf,
                               uint64_t vbuf_len)
{
    memset(op, 0, sizeof *op);
    op->source_index = 0u;
    op->primitive_type = NVMTL_NATIVE_PLAN_PRIM_TRIANGLE;
    op->vertex_start = 0u;
    op->vertex_count = 3u;
    op->instance_count = 1u;
    op->base_instance = 0u;
    op->target = pass->target;
    op->vertex_buffer_count = 1u;
    op->vertex_buffer.handle = vbuf;
    op->vertex_buffer.role = NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER;
    op->vertex_buffer.stage = NVMTL_NATIVE_PLAN_STAGE_VERTEX;
    op->vertex_buffer.binding = 1u;
    op->vertex_buffer.access = NVMTL_NATIVE_PLAN_ACCESS_READ;
    op->vertex_buffer.flags = 0u;
    op->vertex_buffer.reserved = 0u;
    op->vertex_buffer.offset = 0u;
    op->vertex_buffer.length = vbuf_len;
    op->vertex_buffer.required = 48u;
    op->vs.stage = NVMTL_NATIVE_PLAN_STAGE_VERTEX;
    op->vs.native_kind = NVMTL_NATIVE_PLAN_NATIVE_GRAPHICS;
    strcpy(op->vs.entry_name, "vs");
    op->vs.isa_bytes = 4u;
    op->vs.instructions = 1u;
    op->vs.wave_size = 32u;
    op->vs.isa_fnv1a64 = 0xAAAAull;
    op->ps.stage = NVMTL_NATIVE_PLAN_STAGE_FRAGMENT;
    op->ps.native_kind = NVMTL_NATIVE_PLAN_NATIVE_GRAPHICS;
    strcpy(op->ps.entry_name, "ps");
    op->ps.isa_bytes = 4u;
    op->ps.instructions = 1u;
    op->ps.wave_size = 32u;
    op->ps.isa_fnv1a64 = 0xBBBBull;
    op->pipeline.has_vertex_buffer = 1u;
    op->pipeline.vertex_buffer_binding = 1u;
    op->pipeline.has_fragment_buffer = 0u;
    op->pipeline.fragment_buffer_binding = 0u;
    op->pipeline.color_write_mask = 0xFu;
    op->encoding.dwords = 8u;
    op->encoding.first = 0xCAFE0001u;
    op->encoding.last = 0xCAFE0002u;
    op->encoding.fnv1a64 = 0x4444444444444444ull;
    op->g1_draws_emitted = 2u;
    op->g1_emitted_attr_ring = 1u;
    op->g1_emitted_clear_quad = 1u;
    op->g1_barrier_count = 1u;
    op->g1_fallback_mask = 0u;
}

/* ---- Tests --------------------------------------------------------------- */
static void test_handles_and_limits(void)
{
    CHECK(!nvmtl_native_resource_handle_valid(0u));
    CHECK(!nvmtl_native_resource_handle_valid(nvmtl_native_resource_handle_make(0u, 1u)));
    CHECK(!nvmtl_native_resource_handle_valid(nvmtl_native_resource_handle_make(1u, 0u)));
    const nvmtl_native_resource_handle_t h =
        nvmtl_native_resource_handle_make(17u, 3u);
    CHECK(nvmtl_native_resource_handle_valid(h));
    CHECK_EQ(nvmtl_native_resource_handle_slot(h), 17u);
    CHECK_EQ(nvmtl_native_resource_handle_generation(h), 3u);

    nvmtl_native_plan_limits_t lim;
    CHECK_EQ(nvmtl_native_plan_limits_default(&lim), NVMTL_NATIVE_PLAN_OK);
    char err[128];
    CHECK_EQ(nvmtl_native_plan_limits_validate(&lim, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_limits_default(NULL), NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(nvmtl_native_plan_limits_validate(NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    nvmtl_native_plan_limits_t bad = lim;
    bad.max_passes = 0u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES);
    bad = lim; bad.max_ops = NVMTL_NATIVE_PLAN_MAX_OPS + 1u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS);
    bad = lim; bad.max_ops_per_pass = bad.max_ops + 1u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS);
    bad = lim; bad.max_resources = NVMTL_NATIVE_PLAN_MAX_RESOURCES + 1u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES);
    bad = lim; bad.max_total_encoding_dwords =
                   NVMTL_NATIVE_PLAN_HARD_ENCODING_BUDGET + 1u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING);
    bad = lim; bad.max_bindings_per_op = NVMTL_NATIVE_PLAN_MAX_BINDINGS + 1u;
    CHECK_EQ(nvmtl_native_plan_limits_validate(&bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS);

    CHECK_STR(nvmtl_native_plan_status_str(NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME),
              "resource lifetime invalid");
    CHECK_STR(nvmtl_native_plan_status_str(NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING),
              "encoding dword budget exceeded");
    CHECK(nvmtl_native_plan_status_str(12345) != NULL);
}

static void test_compute_adapter(void)
{
    char err[256];
    err[0] = 0;
    const compute_res_t res[2] = {
        { 0x55u, 0x600000000000ull, 256u, 0u },
        { 0x66u, 0x610000000000ull, 512u, 4u },
    };
    nvmtl_air_compute_capture_t *c = make_compute_capture("item333_cmp", 2u, res,
                                                          err, sizeof err);
    CHECK(c != NULL);
    if (!c) {
        fprintf(stderr, "compute fixture error: %s\n", err);
        return;
    }
    nvmtl_native_plan_t *plan = NULL;
    CHECK_EQ(nvmtl_native_plan_build_from_compute_capture(
                 c, g_map_c1, 2u, NULL, NULL, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_validate(plan, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_pass_count(plan), 1u);
        CHECK_EQ(nvmtl_native_plan_op_count(plan), 2u);
        CHECK_EQ(nvmtl_native_plan_resource_count(plan), 2u);
        nvmtl_native_plan_pass_info_t pass;
        CHECK_EQ(nvmtl_native_plan_get_pass(plan, 0u, &pass), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(pass.kind, NVMTL_NATIVE_PLAN_PASS_COMPUTE);
        CHECK_EQ(pass.op_count, 2u);
        CHECK_EQ(pass.first_op, 0u);
        CHECK(pass.target.handle == 0u);

        nvmtl_native_plan_op_t op;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op.kind, NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH);
        CHECK_EQ(op.pass_index, 0u);
        CHECK_EQ(op.op_index, 0u);
        CHECK_EQ(op.u.compute.source_index, 0u);
        CHECK_EQ(op.u.compute.buffer_count, 1u);
        CHECK(op.u.compute.buffers[0].handle == g_map_c1[0].handle);
        CHECK_EQ(op.u.compute.buffers[0].offset, 0u);
        CHECK_EQ(op.u.compute.buffers[0].length, 256u);
        CHECK_EQ(op.u.compute.buffers[0].required, 256u);
        CHECK_EQ(op.u.compute.buffers[0].access, NVMTL_NATIVE_PLAN_ACCESS_READ_WRITE);
        CHECK_EQ(op.u.compute.scalar_count, 0u);
        CHECK_EQ(op.u.compute.grid[0], 1u);
        CHECK_EQ(op.u.compute.tg[0], 64u);
        CHECK_EQ(op.u.compute.x_threads, 64u);
        CHECK(op.u.compute.encoding.dwords > 0u);
        CHECK_STR(op.u.compute.pipeline.entry_name, "item333_cmp");
        const uint64_t d0 = op.u.compute.encoding.fnv1a64;
        const uint64_t isa0 = op.u.compute.pipeline.isa_fnv1a64;

        nvmtl_native_plan_op_t op1;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 1u, &op1), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op1.u.compute.source_index, 1u);
        CHECK(op1.u.compute.buffers[0].handle == g_map_c1[1].handle);
        CHECK_EQ(op1.u.compute.buffers[0].offset, 4u);
        CHECK_EQ(op1.u.compute.buffers[0].length, 512u);
        CHECK_EQ(op1.u.compute.buffers[0].required, 256u);
        nvmtl_air_compute_dispatch_record_t caprec1;
        memset(&caprec1, 0, sizeof caprec1);
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(c, 1u, &caprec1),
                 NVMTL_AIR_COMPUTE_OK);
        CHECK_EQ(op1.u.compute.encoding.dwords, caprec1.pm4_dwords);
        CHECK(op1.u.compute.encoding.fnv1a64 ==
              nvmtl_native_plan_encoding_digest(caprec1.pm4_ib, caprec1.pm4_dwords));
        CHECK(op1.u.compute.encoding.fnv1a64 != d0);
        CHECK(op1.u.compute.pipeline.isa_fnv1a64 == isa0);

        printf("EVIDENCE item333_compute ops=2 dwords=%u dwords1=%u isa0=%016llx\n",
               op.u.compute.encoding.dwords, op1.u.compute.encoding.dwords,
               (unsigned long long)op.u.compute.pipeline.isa_fnv1a64);
        /* Field-level verify against the original 2I command sequence. */
        nvmtl_native_plan_source_t src;
        memset(&src, 0, sizeof src);
        src.kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
        src.compute_capture = c;
        src.resource_map = g_map_c1;
        src.resource_map_count = 2u;
        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, &src, 1u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);

        /* A different handle mapping must fail verification. */
        nvmtl_native_plan_resource_map_t badmap[2];
        memcpy(badmap, g_map_c1, sizeof badmap);
        badmap[0].handle = nvmtl_native_resource_handle_make(1u, 8u);
        nvmtl_native_plan_source_t badsrc = src;
        badsrc.resource_map = badmap;
        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, &badsrc, 1u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_VERIFY);

        /* Plan digest is deterministic and changes with a handle generation. */
        nvmtl_native_plan_t *plan2 = NULL;
        CHECK_EQ(nvmtl_native_plan_build_from_compute_capture(
                     c, g_map_c1, 2u, NULL, NULL, &plan2, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK(plan2 != NULL);
        if (plan2) {
            CHECK(nvmtl_native_plan_digest(plan2) == nvmtl_native_plan_digest(plan));
            CHECK(nvmtl_native_plan_digest(plan2) != 0u);
            nvmtl_native_plan_destroy(plan2);
        }
        nvmtl_native_plan_t *plan3 = NULL;
        CHECK_EQ(nvmtl_native_plan_build_from_compute_capture(
                     c, badmap, 2u, NULL, NULL, &plan3, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK(plan3 != NULL);
        if (plan3) {
            CHECK(nvmtl_native_plan_digest(plan3) != nvmtl_native_plan_digest(plan));
            nvmtl_native_plan_destroy(plan3);
        }
        nvmtl_native_plan_destroy(plan);
    }

    /* The original capture remains unmodified by conversion. */
    CHECK_EQ(nvmtl_air_compute_capture_validate(c, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    nvmtl_air_compute_capture_destroy(c);

    /* Mutating the capture order after plan construction is detected. */
    nvmtl_air_compute_capture_t *cm = make_compute_capture(
        "item333_mut", 1u, res, err, sizeof err);
    CHECK(cm != NULL);
    if (cm) {
        static nvmtl_native_plan_resource_map_t m1[1];
        m1[0].capture_resource_id = 0x55u;
        m1[0].handle = nvmtl_native_resource_handle_make(1u, 7u);
        nvmtl_native_plan_t *p = NULL;
        CHECK_EQ(nvmtl_native_plan_build_from_compute_capture(
                     cm, m1, 1u, NULL, NULL, &p, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK(p != NULL);
        if (p) {
            CHECK_EQ(nvmtl_air_compute_capture_dispatch(
                         cm, (const uint32_t[3]){ 1u, 1u, 1u },
                         (const uint32_t[3]){ 64u, 1u, 1u }, err, sizeof err),
                     NVMTL_AIR_COMPUTE_OK);
            nvmtl_native_plan_source_t src;
            memset(&src, 0, sizeof src);
            src.kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
            src.compute_capture = cm;
            src.resource_map = m1;
            src.resource_map_count = 1u;
            CHECK_EQ(nvmtl_native_plan_verify_sources(p, &src, 1u, err, sizeof err),
                     NVMTL_NATIVE_PLAN_ERR_VERIFY);
            nvmtl_native_plan_destroy(p);
        }
        nvmtl_air_compute_capture_destroy(cm);
    }
}

static void test_render_adapter(void)
{
    char err[256];
    err[0] = 0;
    render_fixture_t rf;
    CHECK(make_render_capture(&rf, 0x10u, 0x20u, 2u, err, sizeof err));
    if (!rf.capture) {
        fprintf(stderr, "render fixture error: %s\n", err);
        return;
    }
    nvmtl_native_plan_t *plan = NULL;
    CHECK_EQ(nvmtl_native_plan_build_from_render_capture(
                 rf.capture, g_map_r1, 2u, NULL, NULL, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_validate(plan, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_pass_count(plan), 1u);
        CHECK_EQ(nvmtl_native_plan_op_count(plan), 2u);
        CHECK_EQ(nvmtl_native_plan_resource_count(plan), 2u);
        nvmtl_native_plan_pass_info_t pass;
        CHECK_EQ(nvmtl_native_plan_get_pass(plan, 0u, &pass), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(pass.kind, NVMTL_NATIVE_PLAN_PASS_RENDER);
        CHECK_EQ(pass.width, TEST_RT_W);
        CHECK_EQ(pass.height, TEST_RT_H);
        CHECK_EQ(pass.pitch, TEST_RT_PITCH);
        CHECK_EQ(pass.format, NVMTL_NATIVE_PLAN_FMT_BGRA8_UNORM);
        CHECK_EQ(pass.op_count, 2u);
        CHECK(pass.target.handle == g_map_r1[0].handle);
        CHECK_EQ(pass.target.length, TEST_TARGET_BYTES);
        CHECK_EQ(pass.target.required, (uint64_t)TEST_RT_PITCH * TEST_RT_H);
        nvmtl_native_plan_op_t op0;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 0u, &op0), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op0.kind, NVMTL_NATIVE_PLAN_OP_RENDER_DRAW);
        CHECK_EQ(op0.u.render.source_index, 0u);
        CHECK_EQ(op0.u.render.primitive_type, NVMTL_NATIVE_PLAN_PRIM_TRIANGLE);
        CHECK_EQ(op0.u.render.vertex_count, 3u);
        CHECK_EQ(op0.u.render.has_viewport, 1u);
        CHECK_EQ(op0.u.render.has_scissor, 1u);
        CHECK_EQ(op0.u.render.viewport[2], (float)TEST_RT_W);
        CHECK(op0.u.render.target.handle == g_map_r1[0].handle);
        CHECK_EQ(op0.u.render.vertex_buffer_count, 1u);
        CHECK(op0.u.render.vertex_buffer.handle == g_map_r1[1].handle);
        CHECK_EQ(op0.u.render.vertex_buffer.offset, 0u);
        CHECK_EQ(op0.u.render.vertex_buffer.length, TEST_VBUF_BYTES);
        CHECK_EQ(op0.u.render.vertex_buffer.required, TEST_VBUF_BYTES);
        CHECK_EQ(op0.u.render.vertex_buffer.binding, 1u);
        CHECK_EQ(op0.u.render.pipeline.has_vertex_buffer, 1u);
        CHECK_EQ(op0.u.render.pipeline.vertex_buffer_binding, 1u);
        CHECK_EQ(op0.u.render.encoding.dwords > 0u, 1);
        CHECK_EQ(op0.u.render.g1_fallback_mask, 0u);
        CHECK_STR(op0.u.render.vs.entry_name, "vs_vbo");
        CHECK_STR(op0.u.render.ps.entry_name, "ps_const");

        nvmtl_native_plan_op_t op1;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 1u, &op1), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op1.u.render.source_index, 1u);
        CHECK_EQ(op1.u.render.has_viewport, 1u);
        CHECK_EQ(op1.u.render.has_scissor, 1u);
        CHECK_EQ(op1.u.render.viewport[2], (float)(TEST_RT_W / 2u));
        CHECK_EQ(op1.u.render.scissor[2], TEST_RT_W / 2u);
        CHECK(op1.u.render.encoding.fnv1a64 != op0.u.render.encoding.fnv1a64);

        printf("EVIDENCE item333_render ops=2 dwords0=%u dwords1=%u target_handle=%016llx "
               "vertex_handle=%016llx\n",
               op0.u.render.encoding.dwords, op1.u.render.encoding.dwords,
               (unsigned long long)op0.u.render.target.handle,
               (unsigned long long)op0.u.render.vertex_buffer.handle);
        nvmtl_native_plan_source_t src;
        memset(&src, 0, sizeof src);
        src.kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
        src.render_capture = rf.capture;
        src.resource_map = g_map_r1;
        src.resource_map_count = 2u;
        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, &src, 1u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        nvmtl_native_plan_destroy(plan);
    }
    free_render_fixture(&rf);
}

typedef struct {
    nvmtl_air_compute_capture_t *c1;
    nvmtl_air_compute_capture_t *c2;
    render_fixture_t r1;
    render_fixture_t r2;
    nvmtl_native_plan_source_t sources[4];
} multipass_fixture_t;

static int make_multipass_fixture(multipass_fixture_t *mf, char *err, size_t err_len)
{
    memset(mf, 0, sizeof *mf);
    const compute_res_t r1[2] = {
        { 0x55u, 0x600000000000ull, 256u, 0u },
        { 0x66u, 0x610000000000ull, 512u, 4u },
    };
    const compute_res_t r2[1] = { { 0x77u, 0x620000000000ull, 256u, 0u } };
    mf->c1 = make_compute_capture("item333_cmp", 2u, r1, err, err_len);
    mf->c2 = make_compute_capture("item333_cmp2", 1u, r2, err, err_len);
    if (!mf->c1 || !mf->c2) return 0;
    if (!make_render_capture(&mf->r1, 0x10u, 0x20u, 2u, err, err_len)) return 0;
    if (!make_render_capture(&mf->r2, 0x30u, 0x40u, 1u, err, err_len)) return 0;
    mf->sources[0].kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    mf->sources[0].compute_capture = mf->c1;
    mf->sources[0].resource_map = g_map_c1;
    mf->sources[0].resource_map_count = 2u;
    mf->sources[1].kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    mf->sources[1].render_capture = mf->r1.capture;
    mf->sources[1].resource_map = g_map_r1;
    mf->sources[1].resource_map_count = 2u;
    mf->sources[2].kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    mf->sources[2].compute_capture = mf->c2;
    mf->sources[2].resource_map = g_map_c2;
    mf->sources[2].resource_map_count = 1u;
    mf->sources[3].kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    mf->sources[3].render_capture = mf->r2.capture;
    mf->sources[3].resource_map = g_map_r2;
    mf->sources[3].resource_map_count = 2u;
    return 1;
}

static void free_multipass_fixture(multipass_fixture_t *mf)
{
    if (mf->c1) nvmtl_air_compute_capture_destroy(mf->c1);
    if (mf->c2) nvmtl_air_compute_capture_destroy(mf->c2);
    free_render_fixture(&mf->r1);
    free_render_fixture(&mf->r2);
    memset(mf, 0, sizeof *mf);
}

static nvmtl_native_plan_t *build_multipass(multipass_fixture_t *mf,
                                            const nvmtl_native_plan_limits_t *lim,
                                            const nvmtl_native_resource_ops_t *rops,
                                            int *rc_out, char *err, size_t err_len)
{
    nvmtl_native_plan_t *plan = NULL;
    int rc = nvmtl_native_plan_build_from_sources(mf->sources, 4u, lim, rops,
                                                  &plan, err, err_len);
    if (rc_out) *rc_out = rc;
    return plan;
}

static void test_multipass_order(void)
{
    char err[256];
    err[0] = 0;
    multipass_fixture_t mf;
    if (!make_multipass_fixture(&mf, err, sizeof err)) {
        fprintf(stderr, "multipass fixture error: %s\n", err);
        CHECK(0);
        free_multipass_fixture(&mf);
        return;
    }
    int rc = 0;
    nvmtl_native_plan_t *plan = build_multipass(&mf, NULL, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_pass_count(plan), 4u);
        CHECK_EQ(nvmtl_native_plan_op_count(plan), 6u); /* 2+2+1+1 */
        CHECK_EQ(nvmtl_native_plan_resource_count(plan), 7u);
        const uint32_t kinds[4] = {
            NVMTL_NATIVE_PLAN_PASS_COMPUTE, NVMTL_NATIVE_PLAN_PASS_RENDER,
            NVMTL_NATIVE_PLAN_PASS_COMPUTE, NVMTL_NATIVE_PLAN_PASS_RENDER,
        };
        const uint32_t opcounts[4] = { 2u, 2u, 1u, 1u };
        uint32_t expect_first = 0u;
        for (uint32_t i = 0; i < 4u; i++) {
            nvmtl_native_plan_pass_info_t pass;
            CHECK_EQ(nvmtl_native_plan_get_pass(plan, i, &pass), NVMTL_NATIVE_PLAN_OK);
            CHECK_EQ(pass.kind, kinds[i]);
            CHECK_EQ(pass.op_count, opcounts[i]);
            CHECK_EQ(pass.first_op, expect_first);
            expect_first += opcounts[i];
        }
        nvmtl_native_plan_op_t op;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK(op.u.compute.buffers[0].handle == g_map_c1[0].handle);
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 1u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op.kind, NVMTL_NATIVE_PLAN_OP_RENDER_DRAW);
        CHECK(op.u.render.target.handle == g_map_r1[0].handle);
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 2u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op.kind, NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH);
        CHECK(op.u.compute.buffers[0].handle == g_map_c2[0].handle);
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 3u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(op.kind, NVMTL_NATIVE_PLAN_OP_RENDER_DRAW);
        CHECK(op.u.render.target.handle == g_map_r2[0].handle);
        CHECK(op.u.render.vertex_buffer.handle == g_map_r2[1].handle);

        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, mf.sources, 4u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        uint64_t total_dwords = 0u;
        for (uint32_t i = 0; i < 6u; i++) {
            nvmtl_native_plan_op_t eop;
            CHECK_EQ(nvmtl_native_plan_get_op(plan, i < 2u ? 0u : (i < 4u ? 1u : (i < 5u ? 2u : 3u)),
                                              i < 2u ? i : (i < 4u ? i - 2u : (i < 5u ? 0u : 0u)),
                                              &eop), NVMTL_NATIVE_PLAN_OK);
            total_dwords += (eop.kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH)
                                ? eop.u.compute.encoding.dwords
                                : eop.u.render.encoding.dwords;
        }
        printf("EVIDENCE item333_multipass passes=4 ops=6 resources=7 dwords=%llu "
               "order_verified=1 multi_pass=1 budgets_checked=1 "
               "synthetic_nvsc_real_capture_api=1 cpu_only=1 gpu_submission=0\n",
               (unsigned long long)total_dwords);
        /* Pass order must match the original sequence exactly. */
        nvmtl_native_plan_source_t swapped[4];
        swapped[0] = mf.sources[1];
        swapped[1] = mf.sources[0];
        swapped[2] = mf.sources[2];
        swapped[3] = mf.sources[3];
        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, swapped, 4u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_VERIFY);
        /* Truncated sequence must fail. */
        CHECK_EQ(nvmtl_native_plan_verify_sources(plan, mf.sources, 3u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_VERIFY);
        /* Per-pass verification matches only its own pass. */
        CHECK_EQ(nvmtl_native_plan_verify_render_pass(
                     plan, 1u, mf.r1.capture, g_map_r1, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_verify_render_pass(
                     plan, 3u, mf.r2.capture, g_map_r2, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_verify_render_pass(
                     plan, 1u, mf.r2.capture, g_map_r2, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_VERIFY);
        /* Resource table accounting matches the multi-pass sequence. */
        nvmtl_native_plan_resource_info_t ri;
        CHECK_EQ(nvmtl_native_plan_find_resource(
                     plan, g_map_r1[0].handle, &ri), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(ri.kind, NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET);
        CHECK_EQ(ri.ref_count, 2u); /* two draws */
        CHECK_EQ(ri.length, TEST_TARGET_BYTES);
        CHECK_EQ(ri.max_end, (uint64_t)TEST_RT_PITCH * TEST_RT_H);
        CHECK_EQ(nvmtl_native_plan_find_resource(
                     plan, g_map_c1[0].handle, &ri), NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(ri.kind, NVMTL_NATIVE_RESOURCE_KIND_BUFFER);
        CHECK_EQ(ri.ref_count, 1u);
        CHECK_EQ(ri.length, 256u);
        CHECK_EQ(nvmtl_native_plan_find_resource(
                     plan, nvmtl_native_resource_handle_make(99u, 1u), &ri),
                 NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN);
        /* Accessor out-of-range boundaries. */
        nvmtl_native_plan_pass_info_t badpass;
        CHECK_EQ(nvmtl_native_plan_get_pass(plan, 4u, &badpass), NVMTL_NATIVE_PLAN_ERR_ARG);
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 2u, &op), NVMTL_NATIVE_PLAN_ERR_ARG);
        CHECK_EQ(nvmtl_native_plan_get_resource(plan, 7u, &ri), NVMTL_NATIVE_PLAN_ERR_ARG);
        nvmtl_native_plan_destroy(plan);
    }
    free_multipass_fixture(&mf);
}

static void test_budgets(void)
{
    char err[256];
    err[0] = 0;
    multipass_fixture_t mf;
    if (!make_multipass_fixture(&mf, err, sizeof err)) {
        CHECK(0);
        free_multipass_fixture(&mf);
        return;
    }
    nvmtl_native_plan_limits_t lim;
    int rc = 0;
    nvmtl_native_plan_t *plan = NULL;

    nvmtl_native_plan_limits_default(&lim);
    lim.max_passes = 1u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES);
    CHECK(plan == NULL);

    nvmtl_native_plan_limits_default(&lim);
    lim.max_ops = 1u;
    lim.max_ops_per_pass = 1u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS);
    CHECK(plan == NULL);

    nvmtl_native_plan_limits_default(&lim);
    lim.max_ops_per_pass = 1u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS);
    CHECK(plan == NULL);

    nvmtl_native_plan_limits_default(&lim);
    lim.max_resources = 1u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES);
    CHECK(plan == NULL);

    nvmtl_native_plan_limits_default(&lim);
    lim.max_total_encoding_dwords = 1u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING);
    CHECK(plan == NULL);

    nvmtl_native_plan_limits_default(&lim);
    lim.max_bindings_per_op = 1u;
    nvmtl_native_plan_t *rp = NULL;
    CHECK_EQ(nvmtl_native_plan_build_from_render_capture(
                 mf.r1.capture, g_map_r1, 2u, &lim, NULL, &rp, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS);
    CHECK(rp == NULL);

    /* A sufficient tight budget succeeds. */
    nvmtl_native_plan_limits_default(&lim);
    lim.max_passes = 4u;
    lim.max_ops = 6u;
    lim.max_ops_per_pass = 2u;
    lim.max_resources = 7u;
    lim.max_bindings_per_op = 2u;
    plan = build_multipass(&mf, &lim, NULL, &rc, err, sizeof err);
    CHECK_EQ(rc, NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_validate(plan, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        nvmtl_native_plan_destroy(plan);
    }
    free_multipass_fixture(&mf);
}

static void test_builder_core(void)
{
    char err[256];
    err[0] = 0;
    const nvmtl_native_resource_handle_t h =
        nvmtl_native_resource_handle_make(10u, 11u);
    nvmtl_native_plan_builder_t *b = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK(b != NULL);
    if (!b) return;

    /* Empty builder cannot finalize. */
    nvmtl_native_plan_t *plan = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_finalize(b, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PLAN_EMPTY);
    CHECK(plan == NULL);

    /* Pass state negatives. */
    nvmtl_native_plan_compute_dispatch_t cop;
    make_min_compute_op(&cop, h, 256u, 0u, 4u);
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PASS_STATE);
    CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PASS_STATE);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(b, 99u, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PASS_KIND);
    nvmtl_native_plan_pass_info_t rpass;
    make_min_render_pass(&rpass, nvmtl_native_resource_handle_make(20u, 21u),
                         TEST_TARGET_BYTES);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, &rpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);

    /* Invalid resource declarations and duplicate handling. */
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, 0u,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, nvmtl_native_resource_handle_make(0u, 1u),
                 NVMTL_NATIVE_RESOURCE_KIND_BUFFER, 256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, nvmtl_native_resource_handle_make(1u, 0u),
                 NVMTL_NATIVE_RESOURCE_KIND_BUFFER, 256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h, 99u, 256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    0u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    512u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, h, NVMTL_NATIVE_RESOURCE_KIND_TEXTURE, 256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_DUPLICATE);

    /* Opening a compute pass works, but an empty pass cannot end. */
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PASS_STATE);
    nvmtl_native_plan_builder_mark_t mark;
    CHECK_EQ(nvmtl_native_plan_builder_mark(b, &mark),
             NVMTL_NATIVE_PLAN_ERR_BUILDER_STATE);
    CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PASS_STATE);

    /* Pre-add bounds / handle / order / kind negatives leave staging clean. */
    nvmtl_native_plan_compute_dispatch_t bad = cop;
    bad.buffers[0].handle = nvmtl_native_resource_handle_make(10u, 12u);
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN);
    bad = cop;
    bad.buffers[0].handle = 0u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION);
    bad = cop;
    bad.buffers[0].offset = 253u;
    bad.buffers[0].required = 4u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    bad = cop;
    bad.buffers[0].offset = 256u;
    bad.buffers[0].required = 4u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    bad = cop;
    bad.buffers[0].offset = UINT64_MAX;
    bad.buffers[0].required = 4u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    bad = cop;
    bad.buffers[0].length = 128u; /* declaration extent is 256 */
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT);
    bad = cop;
    bad.source_index = 1u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ORDER);
    bad = cop;
    bad.pipeline.wave_size = 16u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_PIPELINE);
    bad = cop;
    bad.encoding.dwords = 0u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ENCODING);
    bad = cop;
    bad.buffer_count = 0u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    /* A render op cannot be added to a compute pass. */
    nvmtl_native_plan_render_draw_t rop;
    make_min_render_op(&rop, &rpass, nvmtl_native_resource_handle_make(30u, 31u), 48u);
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &rop, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_KIND);

    /* The valid compute op still adds and commits; builder transaction works. */
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_pass_count(b), 1u);
    CHECK_EQ(nvmtl_native_plan_builder_mark(b, &mark), NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, nvmtl_native_resource_handle_make(40u, 41u),
                 NVMTL_NATIVE_RESOURCE_KIND_BUFFER, 64u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    nvmtl_native_plan_compute_dispatch_t cop2 = cop;
    cop2.buffers[0].handle = nvmtl_native_resource_handle_make(40u, 41u);
    cop2.buffers[0].length = 64u;
    cop2.buffers[0].required = 4u;
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop2, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_rollback(b, &mark), NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_pass_count(b), 1u);
    CHECK_EQ(nvmtl_native_plan_builder_mark(b, &mark), NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(mark.pass_count, 1u);
    CHECK_EQ(mark.resource_count, 1u);

    CHECK_EQ(nvmtl_native_plan_builder_finalize(b, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_pass_count(plan), 1u);
        CHECK_EQ(nvmtl_native_plan_op_count(plan), 1u);
        CHECK_EQ(nvmtl_native_plan_resource_count(plan), 1u);
        CHECK_EQ(nvmtl_native_plan_validate(plan, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        nvmtl_native_plan_destroy(plan);
    }

    /* Declared-but-unused resource rejects finalize without a plan. */
    plan = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                                                    256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    nvmtl_native_plan_compute_dispatch_t cop3 = cop;
    cop3.buffers[0].handle = nvmtl_native_resource_handle_make(50u, 51u);
    cop3.buffers[0].length = 128u;
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, cop3.buffers[0].handle, NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
                 128u, err, sizeof err), NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop3, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_finalize(b, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNUSED);
    CHECK(plan == NULL);

    /* Kind mismatch for a declared resource. */
    nvmtl_native_plan_builder_destroy(b);
    b = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(b, h,
                                                    NVMTL_NATIVE_RESOURCE_KIND_TEXTURE,
                                                    256u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH);
    nvmtl_native_plan_builder_destroy(b);
}

static void test_builder_render_core(void)
{
    char err[256];
    err[0] = 0;
    const nvmtl_native_resource_handle_t th =
        nvmtl_native_resource_handle_make(60u, 61u);
    const nvmtl_native_resource_handle_t vh =
        nvmtl_native_resource_handle_make(62u, 63u);
    nvmtl_native_plan_pass_info_t pass;
    make_min_render_pass(&pass, th, TEST_TARGET_BYTES);
    nvmtl_native_plan_render_draw_t rop;
    make_min_render_op(&rop, &pass, vh, 48u);
    nvmtl_native_plan_builder_t *b = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    if (!b) return;
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, th, NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET,
                 TEST_TARGET_BYTES, err, sizeof err), NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, vh, NVMTL_NATIVE_RESOURCE_KIND_BUFFER, 48u, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &pass, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    /* Compute op cannot enter a render pass. */
    nvmtl_native_plan_compute_dispatch_t cop;
    make_min_compute_op(&cop, th, 48u, 0u, 4u);
    CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_KIND);
    /* Render negatives. */
    nvmtl_native_plan_render_draw_t bad = rop;
    bad.vertex_count = 2u;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    bad = rop;
    bad.vertex_buffer.offset = 4u;
    bad.vertex_buffer.required = 48u;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    bad = rop;
    bad.vertex_buffer.access = NVMTL_NATIVE_PLAN_ACCESS_WRITE;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    bad = rop;
    bad.target.handle = nvmtl_native_resource_handle_make(64u, 65u);
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    bad = rop;
    bad.vertex_buffer.handle = nvmtl_native_resource_handle_make(64u, 65u);
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN);
    bad = rop;
    bad.pipeline.has_vertex_buffer = 0u;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    bad = rop;
    bad.g1_fallback_mask = 1u;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    bad = rop;
    bad.has_viewport = 2u;
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &bad, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    CHECK_EQ(nvmtl_native_plan_builder_add_render(b, &rop, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    nvmtl_native_plan_t *plan = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_finalize(b, &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK(plan != NULL);
    if (plan) {
        CHECK_EQ(nvmtl_native_plan_validate(plan, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        nvmtl_native_plan_op_t op;
        CHECK_EQ(nvmtl_native_plan_get_op(plan, 0u, 0u, &op), NVMTL_NATIVE_PLAN_OK);
        CHECK(op.u.render.target.handle == th);
        CHECK(op.u.render.vertex_buffer.handle == vh);
        nvmtl_native_plan_destroy(plan);
    }
    nvmtl_native_plan_builder_destroy(b);

    /* Render pass metadata negatives. */
    b = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    if (!b) return;
    nvmtl_native_plan_pass_info_t badpass = pass;
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &badpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN);
    CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                 b, th, NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET,
                 TEST_TARGET_BYTES, err, sizeof err), NVMTL_NATIVE_PLAN_OK);
    badpass = pass;
    badpass.format = 1u;
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &badpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    badpass = pass;
    badpass.pitch = 0u;
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &badpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OP_INVALID);
    badpass = pass;
    badpass.target.required -= 1u;
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &badpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_BOUNDS);
    badpass = pass;
    badpass.target.length = TEST_TARGET_BYTES + 1u;
    CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                 b, NVMTL_NATIVE_PLAN_PASS_RENDER, &badpass, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT);
    nvmtl_native_plan_builder_destroy(b);
}

static void test_3e_finalize_queries(void)
{
    char err[256];
    err[0] = 0;
    const nvmtl_native_resource_handle_t h =
        nvmtl_native_resource_handle_make(70u, 71u);
    nvmtl_native_plan_compute_dispatch_t cop;
    make_min_compute_op(&cop, h, 64u, 0u, 4u);
    mock_res_t m;
    memset(&m, 0, sizeof m);
    m.entry_count = 1;
    m.entries[0].handle = h;
    m.entries[0].kind = NVMTL_NATIVE_RESOURCE_KIND_BUFFER;
    m.entries[0].length = 64u;
    m.entries[0].live = 1u;
    nvmtl_native_resource_ops_t rops = make_res_ops(&m);

    /* Malformed callback tables reject builder creation synchronously. */
    nvmtl_native_plan_builder_t *b = NULL;
    nvmtl_native_resource_ops_t badops = rops;
    badops.abi_version = 2u;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, &badops, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    CHECK(b == NULL);
    badops = rops;
    badops.struct_size = 4u;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, &badops, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    badops = rops;
    badops.query = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, &badops, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    badops = rops;
    badops.reserved[1] = 1u;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, &badops, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);

    /* Helper to assemble the single-resource plan and finalize with ops. */
    for (int mode = MOCK_RES_OK; mode <= MOCK_RES_RESERVED; mode++) {
        memset(&m, 0, sizeof m);
        m.entry_count = 1;
        m.entries[0].handle = h;
        m.entries[0].kind = NVMTL_NATIVE_RESOURCE_KIND_BUFFER;
        m.entries[0].length = 64u;
        m.entries[0].live = 1u;
        m.mode = mode;
        if (mode == MOCK_RES_STALE_ON_CALL) m.stale_on_call = 1;
        rops = make_res_ops(&m);
        b = NULL;
        CHECK_EQ(nvmtl_native_plan_builder_create(NULL, &rops, &b, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        if (!b) continue;
        CHECK_EQ(nvmtl_native_plan_builder_add_resource(
                     b, h, NVMTL_NATIVE_RESOURCE_KIND_BUFFER, 64u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_builder_begin_pass(
                     b, NVMTL_NATIVE_PLAN_PASS_COMPUTE, NULL, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_builder_add_compute(b, &cop, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_builder_end_pass(b, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        nvmtl_native_plan_t *plan = NULL;
        int rc = nvmtl_native_plan_builder_finalize(b, &plan, err, sizeof err);
        CHECK_EQ(m.calls, 1);
        if (mode == MOCK_RES_OK) {
            CHECK_EQ(rc, NVMTL_NATIVE_PLAN_OK);
            CHECK(plan != NULL);
            if (plan) nvmtl_native_plan_destroy(plan);
        } else if (mode == MOCK_RES_ERROR || mode == MOCK_RES_DEAD ||
                   mode == MOCK_RES_STALE_ON_CALL ||
                   mode == MOCK_RES_WRONG_HANDLE) {
            CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME);
            CHECK(plan == NULL);
        } else if (mode == MOCK_RES_SHORT) {
            CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT);
            CHECK(plan == NULL);
        } else {
            CHECK_EQ(rc, NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH);
            CHECK(plan == NULL);
        }
        nvmtl_native_plan_builder_destroy(b);
    }
}

/* Build the 4-pass plan once for callback tests. */
static nvmtl_native_plan_t *build_submit_plan(multipass_fixture_t *mf)
{
    char err[256];
    nvmtl_native_plan_t *plan = NULL;
    if (!make_multipass_fixture(mf, err, sizeof err)) return NULL;
    int rc = nvmtl_native_plan_build_from_sources(mf->sources, 4u, NULL, NULL,
                                                  &plan, err, sizeof err);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        nvmtl_native_plan_destroy(plan);
        nvmtl_native_plan_t *none = NULL;
        return none;
    }
    return plan;
}

static void test_submission_callbacks(void)
{
    multipass_fixture_t mf;
    nvmtl_native_plan_t *plan = build_submit_plan(&mf);
    CHECK(plan != NULL);
    if (!plan) {
        free_multipass_fixture(&mf);
        return;
    }
    char err[256];
    err[0] = 0;
    mock_res_t mres;
    mock_res_load_plan(&mres, plan);
    nvmtl_native_resource_ops_t rops = make_res_ops(&mres);
    mock_queue_t mq;
    memset(&mq, 0, sizeof mq);
    nvmtl_native_queue_ops_t qops = make_queue_ops(&mq);
    mock_completion_t mcomp;
    memset(&mcomp, 0, sizeof mcomp);
    nvmtl_native_completion_ops_t cops = make_completion_ops(&mcomp);

    nvmtl_native_plan_submit_request_t req;
    memset(&req, 0, sizeof req);
    req.queue_id = 42u;
    req.queue_ops = &qops;
    req.resource_ops = &rops;
    req.completion_ops = &cops;
    nvmtl_native_submission_t sub;
    memset(&sub, 0, sizeof sub);
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(sub.queue_id, 42u);
    CHECK_EQ(sub.sequence, 1u);
    CHECK_EQ(mq.submit_calls, 1);
    CHECK_EQ(mq.last_seq_calls, 1);
    CHECK_EQ(mres.calls, 7);
    CHECK_EQ(mq.seen_queue_id, 42u);
    CHECK_EQ(mq.seen_passes, 4u);
    CHECK_EQ(mq.seen_ops, 6u);
    CHECK(mq.seen_digest == nvmtl_native_plan_digest(plan));
    CHECK(mq.last_plan == plan);
    CHECK(mq.last_completion == &cops);

    /* 3G completion record correlates with the exact submission identity. */
    nvmtl_native_completion_t comp;
    memset(&comp, 0, sizeof comp);
    CHECK_EQ(nvmtl_native_plan_completion_init(plan, &sub, 0, &comp),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(comp.queue_id, 42u);
    CHECK_EQ(comp.sequence, 1u);
    CHECK(comp.plan_digest == nvmtl_native_plan_digest(plan));
    CHECK_EQ(comp.status, 0);
    CHECK_EQ(comp.reserved, 0u);
    CHECK_EQ(cops.notify(cops.ctx, &comp), 0);
    CHECK_EQ(mcomp.notify_calls, 1);
    CHECK_EQ(mcomp.last.queue_id, 42u);
    CHECK_EQ(mcomp.last.sequence, 1u);
    CHECK(mcomp.last.plan_digest == nvmtl_native_plan_digest(plan));

    /* Second submit on the same queue strictly increases the sequence. */
    nvmtl_native_submission_t sub2;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub2, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(sub2.queue_id, 42u);
    CHECK_EQ(sub2.sequence, 2u);
    CHECK_EQ(mq.submit_calls, 2);
    CHECK_EQ(mq.last_seq_calls, 2);
    CHECK_EQ(mres.calls, 14);
    CHECK_EQ(mcomp.notify_calls, 1); /* 3F never fabricates completion */

    /* Completion init argument negatives. */
    nvmtl_native_completion_t badcomp;
    CHECK_EQ(nvmtl_native_plan_completion_init(NULL, &sub, 0, &badcomp),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(nvmtl_native_plan_completion_init(plan, NULL, 0, &badcomp),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(nvmtl_native_plan_completion_init(plan, &sub, 0, NULL),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    nvmtl_native_submission_t zerosub = { 0u, 0u };
    CHECK_EQ(nvmtl_native_plan_completion_init(plan, &zerosub, 0, &badcomp),
             NVMTL_NATIVE_PLAN_ERR_SEQUENCE);
    zerosub.queue_id = 1u;
    zerosub.sequence = 0u;
    CHECK_EQ(nvmtl_native_plan_completion_init(plan, &zerosub, 0, &badcomp),
             NVMTL_NATIVE_PLAN_ERR_SEQUENCE);

    nvmtl_native_plan_destroy(plan);
    free_multipass_fixture(&mf);
}

static void test_submission_rejections(void)
{
    multipass_fixture_t mf;
    nvmtl_native_plan_t *plan = build_submit_plan(&mf);
    CHECK(plan != NULL);
    if (!plan) {
        free_multipass_fixture(&mf);
        return;
    }
    char err[256];
    err[0] = 0;
    mock_res_t mres;
    mock_res_load_plan(&mres, plan);
    nvmtl_native_resource_ops_t rops = make_res_ops(&mres);
    mock_queue_t mq;
    memset(&mq, 0, sizeof mq);
    nvmtl_native_queue_ops_t qops = make_queue_ops(&mq);
    mock_completion_t mcomp;
    memset(&mcomp, 0, sizeof mcomp);
    nvmtl_native_completion_ops_t cops = make_completion_ops(&mcomp);
    nvmtl_native_plan_submit_request_t req;
    nvmtl_native_submission_t sub;

    #define RESET_MOCKS() do { \
        memset(&mres, 0, sizeof mres); \
        mock_res_load_plan(&mres, plan); \
        rops = make_res_ops(&mres); \
        memset(&mq, 0, sizeof mq); \
        qops = make_queue_ops(&mq); \
        memset(&mcomp, 0, sizeof mcomp); \
        cops = make_completion_ops(&mcomp); \
        memset(&req, 0, sizeof req); \
        req.queue_id = 7u; \
        req.queue_ops = &qops; \
        req.resource_ops = &rops; \
        req.completion_ops = &cops; \
        memset(&sub, 0xAA, sizeof sub); \
    } while (0)

    RESET_MOCKS();
    CHECK_EQ(nvmtl_native_plan_submit(NULL, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(sub.queue_id, 0u);
    CHECK_EQ(sub.sequence, 0u);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);

    RESET_MOCKS();
    CHECK_EQ(nvmtl_native_plan_submit(plan, NULL, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(mq.submit_calls, 0);

    RESET_MOCKS();
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, NULL, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);

    /* Zero queue id rejects before any 3E query or 3D callback. */
    RESET_MOCKS();
    req.queue_id = 0u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_QUEUE);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.last_seq_calls, 0);
    CHECK_EQ(mq.submit_calls, 0);
    CHECK_EQ(sub.queue_id, 0u);

    /* Malformed 3D queue ops tables reject before any callback. */
    RESET_MOCKS(); qops.abi_version = 9u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);
    RESET_MOCKS(); qops.struct_size = 8u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    RESET_MOCKS(); qops.submit = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    RESET_MOCKS(); qops.reserved[3] = 1u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    RESET_MOCKS(); req.queue_ops = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);

    /* Malformed 3G completion ops tables reject before 3E/3D callbacks. */
    RESET_MOCKS(); cops.abi_version = 2u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);
    RESET_MOCKS(); cops.struct_size = 1u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    RESET_MOCKS(); cops.notify = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    RESET_MOCKS(); cops.reserved[0] = 1u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    RESET_MOCKS(); req.completion_ops = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 0);

    /* Malformed 3E resource ops table rejects before any queue callback. */
    RESET_MOCKS(); rops.abi_version = 3u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ABI);
    RESET_MOCKS(); rops.reserved[2] = 1u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_OPS);
    CHECK_EQ(mq.submit_calls, 0);

    /* 3E stale/dead/short/kind/handle/ABI errors reject before submit. */
    struct { int mode; int want; } resmodes[] = {
        { MOCK_RES_ERROR, NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME },
        { MOCK_RES_DEAD, NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME },
        { MOCK_RES_SHORT, NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT },
        { MOCK_RES_KIND, NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH },
        { MOCK_RES_WRONG_HANDLE, NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME },
        { MOCK_RES_BAD_ABI, NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH },
        { MOCK_RES_RESERVED, NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH },
    };
    for (size_t i = 0; i < sizeof resmodes / sizeof resmodes[0]; i++) {
        RESET_MOCKS();
        mres.mode = resmodes[i].mode;
        CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
                 resmodes[i].want);
        CHECK_EQ(mq.last_seq_calls, 0);
        CHECK_EQ(mq.submit_calls, 0);
        CHECK_EQ(mcomp.notify_calls, 0);
        CHECK_EQ(sub.queue_id, 0u);
        CHECK_EQ(sub.sequence, 0u);
    }
    /* Stale handle discovered on a later resource: no partial submission. */
    RESET_MOCKS();
    mres.mode = MOCK_RES_STALE_ON_CALL;
    mres.stale_on_call = 5;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME);
    CHECK_EQ(mres.calls, 5);
    CHECK_EQ(mq.last_seq_calls, 0);
    CHECK_EQ(mq.submit_calls, 0);
    CHECK_EQ(mcomp.notify_calls, 0);

    /* Without 3E resource ops, the plan snapshot is still validated. */
    RESET_MOCKS();
    req.resource_ops = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(mres.calls, 0);
    CHECK_EQ(mq.submit_calls, 1);

    /* 3D last_sequence failure rejects before submit. */
    RESET_MOCKS(); mq.mode = MOCK_Q_LAST_SEQ_ERROR;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_QUEUE);
    CHECK_EQ(mq.last_seq_calls, 1);
    CHECK_EQ(mq.submit_calls, 0);

    /* 3D submit rejection: no completion and zero submission output. */
    RESET_MOCKS(); mq.mode = MOCK_Q_SUBMIT_ERROR;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SUBMIT);
    CHECK_EQ(mq.submit_calls, 1);
    CHECK_EQ(mcomp.notify_calls, 0);
    CHECK_EQ(sub.queue_id, 0u);
    CHECK_EQ(sub.sequence, 0u);
    CHECK_EQ(mq.last_seq, 0u);

    /* Invalid returned submission identities are rejected. */
    RESET_MOCKS(); mq.mode = MOCK_Q_ZERO_SEQ;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SEQUENCE);
    CHECK_EQ(sub.sequence, 0u);
    RESET_MOCKS(); mq.mode = MOCK_Q_WRONG_QUEUE;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SEQUENCE);
    CHECK_EQ(sub.queue_id, 0u);
    RESET_MOCKS(); mq.mode = MOCK_Q_DUP_SEQ; mq.last_seq = 3u;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SEQUENCE);
    CHECK_EQ(sub.sequence, 0u);
    CHECK_EQ(mcomp.notify_calls, 0);

    /* last_sequence NULL still works and requires non-zero returned sequence. */
    RESET_MOCKS();
    qops.last_sequence = NULL;
    CHECK_EQ(nvmtl_native_plan_submit(plan, &req, &sub, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    CHECK_EQ(sub.sequence, 1u);
    CHECK_EQ(mq.last_seq_calls, 0);

    #undef RESET_MOCKS
    nvmtl_native_plan_destroy(plan);
    free_multipass_fixture(&mf);
}

static void test_no_partial_build_and_rollback(void)
{
    char err[256];
    err[0] = 0;
    multipass_fixture_t mf;
    if (!make_multipass_fixture(&mf, err, sizeof err)) {
        CHECK(0);
        free_multipass_fixture(&mf);
        return;
    }
    /* Second source has a missing mapping -> failure, no partial plan. */
    nvmtl_native_plan_source_t badsrc[2];
    badsrc[0] = mf.sources[0];
    badsrc[1] = mf.sources[1];
    nvmtl_native_plan_resource_map_t short_map[1];
    short_map[0] = g_map_r1[0];
    badsrc[1].resource_map = short_map;
    badsrc[1].resource_map_count = 1u;
    mock_res_t mres;
    memset(&mres, 0, sizeof mres);
    nvmtl_native_resource_ops_t rops = make_res_ops(&mres);
    nvmtl_native_plan_t *plan = (nvmtl_native_plan_t *)(uintptr_t)0x1;
    CHECK_EQ(nvmtl_native_plan_build_from_sources(badsrc, 2u, NULL, &rops,
                                                  &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH);
    CHECK(plan == NULL);
    CHECK_EQ(mres.calls, 0);

    /* An empty/invalid capture as second source fails without a plan. */
    nvmtl_air_compute_capture_t *empty = NULL;
    CHECK_EQ(nvmtl_air_compute_capture_create(&empty, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    badsrc[1].kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    badsrc[1].compute_capture = empty;
    badsrc[1].resource_map = g_map_c1;
    badsrc[1].resource_map_count = 2u;
    plan = (nvmtl_native_plan_t *)(uintptr_t)0x1;
    CHECK_EQ(nvmtl_native_plan_build_from_sources(badsrc, 2u, NULL, NULL,
                                                  &plan, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_SOURCE);
    CHECK(plan == NULL);
    nvmtl_air_compute_capture_destroy(empty);

    /* Adapter transaction rollback: failed second capture leaves the builder
     * with exactly the first committed pass. */
    nvmtl_native_plan_builder_t *b = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    if (b) {
        CHECK_EQ(nvmtl_native_plan_adapter_add_compute_capture(
                     b, mf.c1, g_map_c1, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_builder_pass_count(b), 1u);
        CHECK_EQ(nvmtl_native_plan_adapter_add_render_capture(
                     b, mf.r1.capture, short_map, 1u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH);
        CHECK_EQ(nvmtl_native_plan_builder_pass_count(b), 1u);
        nvmtl_native_plan_t *p = NULL;
        CHECK_EQ(nvmtl_native_plan_builder_finalize(b, &p, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK(p != NULL);
        if (p) {
            CHECK_EQ(nvmtl_native_plan_pass_count(p), 1u);
            CHECK_EQ(nvmtl_native_plan_verify_sources(
                         p, &mf.sources[0], 1u, err, sizeof err),
                     NVMTL_NATIVE_PLAN_OK);
            nvmtl_native_plan_destroy(p);
        }
        nvmtl_native_plan_builder_destroy(b);
    }

    /* Mapping negatives are rejected by the adapter before mutation. */
    nvmtl_native_plan_resource_map_t dup_map[2];
    dup_map[0] = g_map_c1[0];
    dup_map[1] = g_map_c1[0];
    CHECK_EQ(nvmtl_native_plan_adapter_add_compute_capture(
                 NULL, mf.c1, g_map_c1, 2u, err, sizeof err),
             NVMTL_NATIVE_PLAN_ERR_ARG);
    nvmtl_native_plan_builder_t *b2 = NULL;
    CHECK_EQ(nvmtl_native_plan_builder_create(NULL, NULL, &b2, err, sizeof err),
             NVMTL_NATIVE_PLAN_OK);
    if (b2) {
        CHECK_EQ(nvmtl_native_plan_adapter_add_compute_capture(
                     b2, mf.c1, dup_map, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH);
        CHECK_EQ(nvmtl_native_plan_adapter_add_compute_capture(
                     b2, mf.c1, NULL, 0u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH);
        nvmtl_native_plan_resource_map_t badhandle[2];
        memcpy(badhandle, g_map_c1, sizeof badhandle);
        badhandle[0].handle = nvmtl_native_resource_handle_make(1u, 0u);
        CHECK_EQ(nvmtl_native_plan_adapter_add_compute_capture(
                     b2, mf.c1, badhandle, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION);
        CHECK_EQ(nvmtl_native_plan_adapter_add_render_capture(
                     b2, mf.r1.capture, g_map_r1, 2u, err, sizeof err),
                 NVMTL_NATIVE_PLAN_OK);
        CHECK_EQ(nvmtl_native_plan_builder_pass_count(b2), 1u);
        nvmtl_native_plan_builder_destroy(b2);
    }
    free_multipass_fixture(&mf);
}

int main(void)
{
    init_maps();
    test_handles_and_limits();
    test_compute_adapter();
    test_render_adapter();
    test_multipass_order();
    test_budgets();
    test_builder_core();
    test_builder_render_core();
    test_3e_finalize_queries();
    test_submission_callbacks();
    test_submission_rejections();
    test_no_partial_build_and_rollback();
    printf("Item333 native plan: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
