/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * tests/test_native_argbuf_funcconst.c - Offline ASan + UBSan synthetic unit
 * test suite for Item 188 (P8-3):
 *   - Native Metal Argument Buffers (Bindless Tier 1 & Tier 2) layout engine,
 *     GFX11 V#/T#/S# SRD encoding, atomic array-range writes, fail-closed
 *     guards, and useResource:/useHeap: BO residency validator.
 *   - Function Constants (MTLFunctionConstantValues) specialization table,
 *     insertion-order-independent SHA-256 digest, GFX11 ISA cache-key
 *     integration, and offline dead-branch / resource-binding evaluator.
 *
 * Strictly offline, synthetic MIT fixtures only, zero live GPU / IOKit calls.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_argbuf.h"
#include "nvmtl_native_funcconst.h"
#include "nvmtl_native_isa_cache.h"

/* ---- Lightweight Check Harness ------------------------------------------- */

static uint64_t g_checks = 0;
static uint64_t g_fails = 0;

#define CHECK(cond) do {                                                        \
    g_checks++;                                                                 \
    if (!(cond)) {                                                              \
        g_fails++;                                                              \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                           \
} while (0)

#define CHECK_EQ_U64(a, b) do {                                                 \
    uint64_t _a = (uint64_t)(a);                                                \
    uint64_t _b = (uint64_t)(b);                                                \
    g_checks++;                                                                 \
    if (_a != _b) {                                                             \
        g_fails++;                                                              \
        fprintf(stderr, "FAIL %s:%d: %s (0x%llx) != %s (0x%llx)\n",             \
                __FILE__, __LINE__, #a, (unsigned long long)_a,                 \
                #b, (unsigned long long)_b);                                    \
    }                                                                           \
} while (0)

#define CHECK_EQ_INT(a, b) do {                                                 \
    int _a = (int)(a);                                                          \
    int _b = (int)(b);                                                          \
    g_checks++;                                                                 \
    if (_a != _b) {                                                             \
        g_fails++;                                                              \
        fprintf(stderr, "FAIL %s:%d: %s (%d) != %s (%d)\n",                     \
                __FILE__, __LINE__, #a, _a, #b, _b);                            \
    }                                                                           \
} while (0)

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i)
        v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static void *alloc_aligned_buf(size_t align, size_t size)
{
    void *p = NULL;
    if (posix_memalign(&p, align, size) != 0) return NULL;
    memset(p, 0xA5, size);
    return p;
}

static nvmtl_gfx11_tex2d_linear_desc make_valid_tex2d(uint64_t va, uint32_t w, uint32_t h)
{
    nvmtl_gfx11_tex2d_linear_desc t;
    memset(&t, 0, sizeof(t));
    t.gpu_va = va;
    t.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    t.width = w;
    t.height = h;
    t.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(w, t.format);
    t.size_bytes = (uint64_t)t.row_pitch_bytes * (uint64_t)h;
    return t;
}

static nvmtl_gfx11_tex2d_array_linear_desc make_valid_tex2d_array(uint64_t va, uint32_t w,
                                                                  uint32_t h, uint32_t layers)
{
    nvmtl_gfx11_tex2d_array_linear_desc t;
    memset(&t, 0, sizeof(t));
    t.gpu_va = va;
    t.format = NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT;
    t.width = w;
    t.height = h;
    t.array_len = layers;
    t.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(w, t.format);
    t.size_bytes = (uint64_t)t.row_pitch_bytes * (uint64_t)h * (uint64_t)layers;
    return t;
}

static nvmtl_gfx11_uav_tex_desc make_valid_uav(uint64_t va, uint32_t w, uint32_t h)
{
    nvmtl_gfx11_uav_tex_desc u;
    memset(&u, 0, sizeof(u));
    u.tex_type = NVMTL_GFX11_TEX_TYPE_2D;
    u.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    u.gpu_va = va;
    u.width = w;
    u.height = h;
    u.array_len = 1u;
    u.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(w, u.format);
    u.slice_stride_bytes = (uint64_t)u.row_pitch_bytes * (uint64_t)h;
    u.size_bytes = u.slice_stride_bytes;
    u.sample_count = 1u;
    u.mip_levels = 1u;
    u.writable = 1;
    return u;
}

static nvmtl_gfx11_sampler_desc make_valid_sampler(void)
{
    nvmtl_gfx11_sampler_desc s;
    memset(&s, 0, sizeof(s));
    s.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    s.address_v = NVMTL_GFX11_WRAP_REPEAT;
    s.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    s.mag_filter = NVMTL_GFX11_FILTER_LINEAR;
    s.min_filter = NVMTL_GFX11_FILTER_NEAREST;
    s.mip_filter = NVMTL_GFX11_MIP_LINEAR;
    s.border_color = NVMTL_GFX11_BORDER_OPAQUE_BLACK;
    s.unnormalized_coords = 0;
    s.compare_enable = 0;
    s.max_anisotropy = 1u;
    s.min_lod = 0.0f;
    s.max_lod = 8.0f;
    return s;
}

/* ========================================================================== */
/* PART 1: ARGUMENT BUFFERS (TIER 1 / TIER 2)                                 */
/* ========================================================================== */

static void test_argbuf_tier1_layout_and_srd_encoding(void)
{
    nvmtl_argbuf_telemetry_t tel;
    nvmtl_argbuf_telemetry_reset(&tel);

    /* Unsorted input indices to prove deterministic ascending sorting & alignment. */
    nvmtl_argbuf_field_desc_t fields[] = {
        { .index = 10u, .kind = NVMTL_ARGBUF_KIND_SAMPLER, .array_length = 2u, .required = 1u },
        { .index = 0u,  .kind = NVMTL_ARGBUF_KIND_BUFFER,  .array_length = 2u, .required = 1u },
        { .index = 5u,  .kind = NVMTL_ARGBUF_KIND_INLINE_CONSTANT, .array_length = 1u,
          .inline_size = 12u, .inline_align = 4u, .required = 1u },
        { .index = 6u,  .kind = NVMTL_ARGBUF_KIND_TEXTURE, .array_length = 3u, .required = 1u },
        { .index = 20u, .kind = NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER, .array_length = 1u,
          .required = 0u }
    };
    nvmtl_argbuf_layout_config_t cfg = {
        .tier = NVMTL_ARGBUF_TIER_1,
        .max_bytes = 0u,
        .max_slots = 0u
    };

    nvmtl_argbuf_layout_t *layout = NULL;
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&cfg, fields, 5u, &tel, &layout), NVMTL_ARGBUF_OK);
    CHECK(layout != NULL);
    CHECK_EQ_INT(nvmtl_argbuf_layout_tier(layout), NVMTL_ARGBUF_TIER_1);
    CHECK_EQ_U64(nvmtl_argbuf_layout_field_count(layout), 5u);
    CHECK_EQ_U64(nvmtl_argbuf_layout_total_slots(layout), 9u);
    CHECK_EQ_U64(nvmtl_argbuf_layout_alignment(layout), 32u); /* T# forces 32B align */
    CHECK_EQ_U64(tel.layouts_built, 1u);
    CHECK_EQ_U64(tel.layouts_tier1, 1u);
    CHECK_EQ_U64(tel.layouts_tier2, 0u);

    /* Check exact deterministic byte offsets:
     *   id 0..1  BUFFER[2]  : off 0,  size 32*2 = 64  -> cursor 64
     *   id 5     INLINE(12B): off 64, size 12, stride 12 -> cursor 76
     *   id 6..8  TEXTURE[3] : aligned to 32 -> off 96, size 32*3 = 96 -> cursor 192
     *   id 10..11 SAMPLER[2]: off 192, size 16*2 = 32 -> cursor 224
     *   id 20    ICB[1]     : off 224, size 16 -> cursor 240 -> aligned to 32 = 256 */
    const nvmtl_argbuf_field_layout_t *f0 = nvmtl_argbuf_layout_get_field(layout, 0u);
    const nvmtl_argbuf_field_layout_t *f1 = nvmtl_argbuf_layout_get_field(layout, 1u);
    const nvmtl_argbuf_field_layout_t *f2 = nvmtl_argbuf_layout_get_field(layout, 2u);
    const nvmtl_argbuf_field_layout_t *f3 = nvmtl_argbuf_layout_get_field(layout, 3u);
    const nvmtl_argbuf_field_layout_t *f4 = nvmtl_argbuf_layout_get_field(layout, 4u);
    CHECK(f0 && f1 && f2 && f3 && f4);
    CHECK_EQ_U64(f0->index, 0u);  CHECK_EQ_U64(f0->byte_offset, 0u);   CHECK_EQ_U64(f0->alignment, 16u);
    CHECK_EQ_U64(f1->index, 5u);  CHECK_EQ_U64(f1->byte_offset, 64u);  CHECK_EQ_U64(f1->alignment, 4u);
    CHECK_EQ_U64(f2->index, 6u);  CHECK_EQ_U64(f2->byte_offset, 96u);  CHECK_EQ_U64(f2->alignment, 32u);
    CHECK_EQ_U64(f3->index, 10u); CHECK_EQ_U64(f3->byte_offset, 192u); CHECK_EQ_U64(f3->alignment, 16u);
    CHECK_EQ_U64(f4->index, 20u); CHECK_EQ_U64(f4->byte_offset, 224u); CHECK_EQ_U64(f4->alignment, 16u);
    CHECK_EQ_U64(nvmtl_argbuf_layout_encoded_length(layout), 256u);

    uint8_t *storage = (uint8_t *)alloc_aligned_buf(64u, 512u);
    CHECK(storage != NULL);

    nvmtl_argbuf_encoder_t *enc = NULL;
    const uint64_t argbuf_va = 0xFFFF800010000000ull; /* High canonical 48-bit VA */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, 512u, 64u, argbuf_va, &tel, &enc),
                 NVMTL_ARGBUF_OK);
    CHECK(enc != NULL);

    /* Slice must be zeroed while surrounding guard bytes stay 0xA5. */
    CHECK_EQ_U64(storage[63], 0xA5u);
    CHECK_EQ_U64(storage[64], 0x00u);
    CHECK_EQ_U64(storage[64 + 255], 0x00u);
    CHECK_EQ_U64(storage[64 + 256], 0xA5u);

    /* Encode buffer[0] (low canonical VA) and buffer[1] (high canonical VA + offset). */
    nvmtl_argbuf_buffer_binding_t b0 = {
        .bo_handle = 0x1001ull, .heap_id = 0ull,
        .gpu_va = 0x0000000200001000ull, .offset = 16u, .size_bytes = 4096u, .stride_bytes = 4u
    };
    nvmtl_argbuf_buffer_binding_t b1 = {
        .bo_handle = 0x1002ull, .heap_id = 0xAA01ull,
        .gpu_va = 0xFFFF800020000000ull, .offset = 0u, .size_bytes = 1024u, .stride_bytes = 16u
    };
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 0u, &b0), NVMTL_ARGBUF_OK);
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 1u, &b1), NVMTL_ARGBUF_OK);

    /* Cross-check GFX11 V# bitfields against nvmtl_pm4_write_gfx11_buf_desc(). */
    nvmtl_pm4_buf_desc ref_b0 = { b0.gpu_va + b0.offset, b0.size_bytes - b0.offset, 4u };
    uint32_t ref_v0[4] = { 0 };
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_buf_desc(&ref_b0, ref_v0), NVMTL_PM4_OK);
    const uint8_t *s0 = storage + 64u + 0u;
    CHECK_EQ_U64(read_le32(s0 + 0u), ref_v0[0]);
    CHECK_EQ_U64(read_le32(s0 + 4u), ref_v0[1]);
    CHECK_EQ_U64(read_le32(s0 + 8u), ref_v0[2]);
    CHECK_EQ_U64(read_le32(s0 + 12u), NVMTL_GFX11_WORD3_UINT_BUF); /* 0x1003DFAC */
    CHECK_EQ_U64(read_le64(s0 + 16u), b0.gpu_va + b0.offset);
    CHECK_EQ_U64(read_le64(s0 + 24u), b0.size_bytes - b0.offset);

    /* Encode inline constant (3 x float32). */
    const float inline_vec[3] = { 1.5f, -2.25f, 42.0f };
    CHECK_EQ_INT(nvmtl_argbuf_set_inline_constant(enc, 5u, inline_vec, sizeof(inline_vec)),
                 NVMTL_ARGBUF_OK);
    float inline_rb[3] = { 0 };
    memcpy(inline_rb, storage + 64u + 64u, sizeof(inline_rb));
    CHECK(inline_rb[0] == 1.5f && inline_rb[1] == -2.25f && inline_rb[2] == 42.0f);

    /* Encode textures: 2D SRV at id 6, 2D-Array SRV at id 7, UAV at id 8. */
    nvmtl_argbuf_texture_binding_t t0;
    memset(&t0, 0, sizeof(t0));
    t0.bo_handle = 0x2001ull;
    t0.subkind = NVMTL_ARGBUF_TEX_SUBKIND_2D_SRV;
    t0.u.tex2d = make_valid_tex2d(0x0000000300000000ull, 128u, 64u);

    nvmtl_argbuf_texture_binding_t t1;
    memset(&t1, 0, sizeof(t1));
    t1.bo_handle = 0x2002ull;
    t1.heap_id = 0xAA01ull;
    t1.subkind = NVMTL_ARGBUF_TEX_SUBKIND_2D_ARRAY_SRV;
    t1.u.tex2d_array = make_valid_tex2d_array(0x0000000310000000ull, 64u, 32u, 4u);

    nvmtl_argbuf_texture_binding_t t2;
    memset(&t2, 0, sizeof(t2));
    t2.bo_handle = 0x2003ull;
    t2.subkind = NVMTL_ARGBUF_TEX_SUBKIND_UAV;
    t2.u.uav = make_valid_uav(0x0000000320000000ull, 64u, 64u);

    CHECK_EQ_INT(nvmtl_argbuf_set_texture(enc, 6u, &t0), NVMTL_ARGBUF_OK);
    CHECK_EQ_INT(nvmtl_argbuf_set_texture(enc, 7u, &t1), NVMTL_ARGBUF_OK);
    CHECK_EQ_INT(nvmtl_argbuf_set_texture(enc, 8u, &t2), NVMTL_ARGBUF_OK);

    /* Cross-check T# SRDs word-for-word against nvmtl_pm4_gfx11_tex builders. */
    uint32_t ref_t0[8] = { 0 }, ref_t1[8] = { 0 }, ref_t2[8] = { 0 };
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_tex2d_linear(&t0.u.tex2d, ref_t0), NVMTL_PM4_OK);
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_tex2d_array_linear(&t1.u.tex2d_array, ref_t1), NVMTL_PM4_OK);
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_uav_tex_srd(&t2.u.uav, ref_t2, NULL), NVMTL_PM4_OK);
    for (unsigned w = 0u; w < 8u; ++w) {
        CHECK_EQ_U64(read_le32(storage + 64u + 96u + 4u * w), ref_t0[w]);
        CHECK_EQ_U64(read_le32(storage + 64u + 128u + 4u * w), ref_t1[w]);
        CHECK_EQ_U64(read_le32(storage + 64u + 160u + 4u * w), ref_t2[w]);
    }

    /* Encode sampler array range [10..11]. */
    nvmtl_argbuf_array_elem_t samp_elems[2];
    memset(samp_elems, 0, sizeof(samp_elems));
    samp_elems[0].kind = NVMTL_ARGBUF_KIND_SAMPLER;
    samp_elems[0].u.sampler = make_valid_sampler();
    samp_elems[1].kind = NVMTL_ARGBUF_KIND_SAMPLER;
    samp_elems[1].u.sampler = make_valid_sampler();
    samp_elems[1].u.sampler.address_u = NVMTL_GFX11_WRAP_MIRRORED_REPEAT;
    CHECK_EQ_INT(nvmtl_argbuf_set_array_range(enc, 10u, 2u, samp_elems), NVMTL_ARGBUF_OK);

    uint32_t ref_s0[4] = { 0 }, ref_s1[4] = { 0 };
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_sampler(&samp_elems[0].u.sampler, ref_s0), NVMTL_PM4_OK);
    CHECK_EQ_INT(nvmtl_pm4_write_gfx11_sampler(&samp_elems[1].u.sampler, ref_s1), NVMTL_PM4_OK);
    for (unsigned w = 0u; w < 4u; ++w) {
        CHECK_EQ_U64(read_le32(storage + 64u + 192u + 4u * w), ref_s0[w]);
        CHECK_EQ_U64(read_le32(storage + 64u + 208u + 4u * w), ref_s1[w]);
    }

    /* Encode optional ICB at id 20. */
    nvmtl_argbuf_icb_binding_t icb = {
        .bo_handle = 0x3001ull, .heap_id = 0ull,
        .gpu_va = 0x0000000400000000ull, .icb_handle = 77u, .max_commands = 128u
    };
    CHECK_EQ_INT(nvmtl_argbuf_set_icb(enc, 20u, &icb), NVMTL_ARGBUF_OK);
    CHECK_EQ_U64(read_le64(storage + 64u + 224u), icb.gpu_va);
    CHECK_EQ_U64(read_le32(storage + 64u + 232u), 77u);
    CHECK_EQ_U64(read_le32(storage + 64u + 236u), 128u);

    /* Verify referenced BO set (6 unique BOs). */
    uint64_t bos[16] = { 0 };
    uint32_t n_bos = 0u;
    CHECK_EQ_INT(nvmtl_argbuf_get_referenced_bos(enc, bos, 16u, &n_bos), NVMTL_ARGBUF_OK);
    CHECK_EQ_U64(n_bos, 6u);

    /* Residency check: satisfy b1 & t1 via useHeap (0xAA01) and the rest via useResource. */
    const uint64_t res_bos[] = { 0x1001ull, 0x2001ull, 0x2003ull, 0x3001ull };
    const uint64_t res_heaps[] = { 0xAA01ull };
    nvmtl_argbuf_residency_set_t res_set = {
        .resident_bo_handles = res_bos, .n_resident_bos = 4u,
        .resident_heap_ids = res_heaps, .n_resident_heaps = 1u,
        .require_all_slots_initialized = 1u
    };
    nvmtl_argbuf_residency_report_t rep;
    CHECK_EQ_INT(nvmtl_argbuf_validate_residency(enc, &res_set, &rep), NVMTL_ARGBUF_OK);
    CHECK_EQ_U64(rep.total_slots, 9u);
    CHECK_EQ_U64(rep.initialized_slots, 9u);
    CHECK_EQ_U64(rep.missing_required_slots, 0u);
    CHECK_EQ_U64(rep.referenced_bos, 6u);
    CHECK_EQ_U64(rep.missing_bos, 0u);

    /* Drop heap 0xAA01 -> must fail closed with 2 missing BOs (0x1002 and 0x2002). */
    res_set.n_resident_heaps = 0u;
    CHECK_EQ_INT(nvmtl_argbuf_validate_residency(enc, &res_set, &rep), NVMTL_ARGBUF_ERR_RESIDENCY);
    CHECK_EQ_U64(rep.missing_bos, 2u);
    CHECK_EQ_U64(rep.first_missing_bo_handle, 0x1002ull);
    CHECK_EQ_U64(tel.rejects_residency_missing_bo, 1u);

    /* Verify telemetry counters. */
    CHECK_EQ_U64(tel.srds_buffer_encoded, 2u);
    CHECK_EQ_U64(tel.srds_texture_encoded, 3u);
    CHECK_EQ_U64(tel.srds_sampler_encoded, 2u);
    CHECK_EQ_U64(tel.srds_inline_encoded, 1u);
    CHECK_EQ_U64(tel.srds_icb_encoded, 1u);

    nvmtl_argbuf_encoder_destroy(enc);
    nvmtl_argbuf_layout_destroy(layout);
    free(storage);
}

static void test_argbuf_tier2_bindless_and_limits(void)
{
    nvmtl_argbuf_telemetry_t tel;
    nvmtl_argbuf_telemetry_reset(&tel);

    /* Tier 1 rejects pipeline fields and >31 buffers / >128 textures / >16 samplers. */
    nvmtl_argbuf_layout_t *bad_layout = NULL;
    nvmtl_argbuf_layout_config_t t1_cfg = { .tier = NVMTL_ARGBUF_TIER_1 };
    nvmtl_argbuf_field_desc_t pipe_field = {
        .index = 0u, .kind = NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE, .array_length = 1u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t1_cfg, &pipe_field, 1u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_TIER_LIMIT);
    CHECK(bad_layout == NULL);

    nvmtl_argbuf_field_desc_t too_many_bufs = {
        .index = 0u, .kind = NVMTL_ARGBUF_KIND_BUFFER, .array_length = 32u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t1_cfg, &too_many_bufs, 1u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_TIER_LIMIT);

    nvmtl_argbuf_field_desc_t too_many_tex = {
        .index = 0u, .kind = NVMTL_ARGBUF_KIND_TEXTURE, .array_length = 129u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t1_cfg, &too_many_tex, 1u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_TIER_LIMIT);

    nvmtl_argbuf_field_desc_t too_many_samp = {
        .index = 0u, .kind = NVMTL_ARGBUF_KIND_SAMPLER, .array_length = 17u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t1_cfg, &too_many_samp, 1u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_TIER_LIMIT);

    /* Overlapping array ranges rejected. */
    nvmtl_argbuf_field_desc_t overlap_fields[2] = {
        { .index = 4u, .kind = NVMTL_ARGBUF_KIND_BUFFER, .array_length = 4u },
        { .index = 7u, .kind = NVMTL_ARGBUF_KIND_SAMPLER, .array_length = 1u }
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t1_cfg, overlap_fields, 2u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_DUPLICATE_ID);

    /* Tier 2 accepts large bindless arrays + compute/render pipeline IDs. */
    nvmtl_argbuf_layout_config_t t2_cfg = {
        .tier = NVMTL_ARGBUF_TIER_2,
        .max_bytes = 2u * 1024u * 1024u,
        .max_slots = 65536u
    };
    nvmtl_argbuf_field_desc_t t2_fields[4] = {
        { .index = 0u,     .kind = NVMTL_ARGBUF_KIND_TEXTURE,          .array_length = 2048u, .required = 0u },
        { .index = 4096u,  .kind = NVMTL_ARGBUF_KIND_BUFFER,           .array_length = 512u,  .required = 0u },
        { .index = 10000u, .kind = NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE, .array_length = 4u,    .required = 1u },
        { .index = 10010u, .kind = NVMTL_ARGBUF_KIND_RENDER_PIPELINE,  .array_length = 2u,    .required = 1u }
    };
    nvmtl_argbuf_layout_t *t2_layout = NULL;
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t2_cfg, t2_fields, 4u, &tel, &t2_layout),
                 NVMTL_ARGBUF_OK);
    CHECK(t2_layout != NULL);
    CHECK_EQ_INT(nvmtl_argbuf_layout_tier(t2_layout), NVMTL_ARGBUF_TIER_2);
    CHECK_EQ_U64(nvmtl_argbuf_layout_total_slots(t2_layout), 2048u + 512u + 4u + 2u);
    CHECK_EQ_U64(tel.layouts_tier2, 1u);

    /* Tier 2 overflow beyond explicit max_bytes rejected fail-closed. */
    nvmtl_argbuf_layout_config_t tight_cfg = {
        .tier = NVMTL_ARGBUF_TIER_2,
        .max_bytes = 1024u,
        .max_slots = 65536u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&tight_cfg, t2_fields, 4u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_OVERFLOW);

    /* Tier 2 > 65536 slots rejected fail-closed. */
    nvmtl_argbuf_field_desc_t huge_slots = {
        .index = 0u, .kind = NVMTL_ARGBUF_KIND_SAMPLER, .array_length = 65537u
    };
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&t2_cfg, &huge_slots, 1u, &tel, &bad_layout),
                 NVMTL_ARGBUF_ERR_TIER_LIMIT);

    /* Encode Tier 2 pipelines & sparse bindless slots. */
    const uint32_t enc_len = nvmtl_argbuf_layout_encoded_length(t2_layout);
    uint8_t *buf = (uint8_t *)alloc_aligned_buf(64u, enc_len);
    CHECK(buf != NULL);

    nvmtl_argbuf_encoder_t *enc = NULL;
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(t2_layout, buf, enc_len, 0u,
                                           0x0000001000000000ull, &tel, &enc),
                 NVMTL_ARGBUF_OK);

    /* Required pipelines not yet initialized -> residency check fails with UNINITIALIZED. */
    nvmtl_argbuf_residency_set_t empty_res = { NULL, 0u, NULL, 0u, 0u };
    nvmtl_argbuf_residency_report_t rep;
    CHECK_EQ_INT(nvmtl_argbuf_validate_residency(enc, &empty_res, &rep),
                 NVMTL_ARGBUF_ERR_UNINITIALIZED);
    CHECK_EQ_U64(rep.missing_required_slots, 6u);
    CHECK_EQ_U64(rep.first_uninit_index, 10000u);
    CHECK_EQ_U64(tel.rejects_residency_uninit, 1u);

    for (uint32_t i = 0u; i < 4u; ++i) {
        nvmtl_argbuf_pipeline_binding_t p = { .gpu_resource_id = 0x5000ull + i, .flags = i };
        CHECK_EQ_INT(nvmtl_argbuf_set_pipeline(enc, 10000u + i,
                                               NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE, &p),
                     NVMTL_ARGBUF_OK);
    }
    for (uint32_t i = 0u; i < 2u; ++i) {
        nvmtl_argbuf_pipeline_binding_t p = { .gpu_resource_id = 0x6000ull + i, .flags = 0x80u | i };
        CHECK_EQ_INT(nvmtl_argbuf_set_pipeline(enc, 10010u + i,
                                               NVMTL_ARGBUF_KIND_RENDER_PIPELINE, &p),
                     NVMTL_ARGBUF_OK);
    }
    CHECK_EQ_U64(tel.srds_pipeline_encoded, 6u);

    /* Bind sparse texture at index 2047 and buffer at index 4607. */
    nvmtl_argbuf_texture_binding_t sparse_tex;
    memset(&sparse_tex, 0, sizeof(sparse_tex));
    sparse_tex.bo_handle = 0x9999ull;
    sparse_tex.subkind = NVMTL_ARGBUF_TEX_SUBKIND_2D_SRV;
    sparse_tex.u.tex2d = make_valid_tex2d(0x0000002000000000ull, 32u, 32u);
    CHECK_EQ_INT(nvmtl_argbuf_set_texture(enc, 2047u, &sparse_tex), NVMTL_ARGBUF_OK);

    const uint64_t ok_bos[] = { 0x9999ull };
    nvmtl_argbuf_residency_set_t res_ok = { ok_bos, 1u, NULL, 0u, 0u };
    CHECK_EQ_INT(nvmtl_argbuf_validate_residency(enc, &res_ok, &rep), NVMTL_ARGBUF_OK);
    CHECK_EQ_U64(rep.initialized_slots, 7u);
    CHECK_EQ_U64(rep.referenced_bos, 1u);

    nvmtl_argbuf_encoder_destroy(enc);
    nvmtl_argbuf_layout_destroy(t2_layout);
    free(buf);
}

static void test_argbuf_fail_closed_guards(void)
{
    nvmtl_argbuf_telemetry_t tel;
    nvmtl_argbuf_telemetry_reset(&tel);

    nvmtl_argbuf_layout_config_t cfg = { .tier = NVMTL_ARGBUF_TIER_1 };
    nvmtl_argbuf_field_desc_t fields[3] = {
        { .index = 0u, .kind = NVMTL_ARGBUF_KIND_BUFFER,  .array_length = 2u, .required = 1u },
        { .index = 2u, .kind = NVMTL_ARGBUF_KIND_TEXTURE, .array_length = 1u, .required = 1u },
        { .index = 3u, .kind = NVMTL_ARGBUF_KIND_INLINE_CONSTANT, .array_length = 1u,
          .inline_size = 8u, .inline_align = 8u, .required = 1u }
    };
    nvmtl_argbuf_layout_t *layout = NULL;
    CHECK_EQ_INT(nvmtl_argbuf_layout_create(&cfg, fields, 3u, &tel, &layout), NVMTL_ARGBUF_OK);

    const uint32_t len = nvmtl_argbuf_layout_encoded_length(layout);
    uint8_t *storage = (uint8_t *)alloc_aligned_buf(64u, len + 128u);
    CHECK(storage != NULL);

    nvmtl_argbuf_encoder_t *enc = NULL;
    /* Misaligned offset */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len + 128u, 16u,
                                           0x0000000100000000ull, &tel, &enc),
                 NVMTL_ARGBUF_ERR_ALIGNMENT);
    /* Truncated dst buffer */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len - 1u, 0u,
                                           0x0000000100000000ull, &tel, &enc),
                 NVMTL_ARGBUF_ERR_BOUNDS);
    /* Non-canonical 48-bit GPUVA (bit 47 set without sign extension) */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len + 128u, 0u,
                                           0x0000800000000000ull, &tel, &enc),
                 NVMTL_ARGBUF_ERR_VA_INVALID);
    /* Zero GPUVA */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len + 128u, 0u,
                                           0ull, &tel, &enc),
                 NVMTL_ARGBUF_ERR_VA_INVALID);
    /* Misaligned GPUVA */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len + 128u, 0u,
                                           0x0000000100000010ull, &tel, &enc),
                 NVMTL_ARGBUF_ERR_ALIGNMENT);

    /* Valid init */
    CHECK_EQ_INT(nvmtl_argbuf_encoder_init(layout, storage, len + 128u, 0u,
                                           0x0000000100000000ull, &tel, &enc),
                 NVMTL_ARGBUF_OK);

    /* OOB slot index */
    nvmtl_argbuf_buffer_binding_t good_b = {
        .bo_handle = 1u, .gpu_va = 0x0000000200000000ull, .offset = 0u, .size_bytes = 256u, .stride_bytes = 4u
    };
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 99u, &good_b), NVMTL_ARGBUF_ERR_OOB_INDEX);

    /* Wrong descriptor kind (writing buffer into texture slot) */
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 2u, &good_b), NVMTL_ARGBUF_ERR_TYPE_MISMATCH);

    /* Unaligned buffer GPUVA */
    nvmtl_argbuf_buffer_binding_t bad_align_b = good_b;
    bad_align_b.offset = 2u;
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 0u, &bad_align_b), NVMTL_ARGBUF_ERR_ALIGNMENT);
    CHECK_EQ_INT(nvmtl_argbuf_is_slot_initialized(enc, 0u), 0);

    /* Non-canonical buffer VA */
    nvmtl_argbuf_buffer_binding_t bad_va_b = good_b;
    bad_va_b.gpu_va = 0x1234000000000000ull;
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 0u, &bad_va_b), NVMTL_ARGBUF_ERR_VA_INVALID);

    /* Wrong inline constant byte size */
    uint32_t small_const = 7u;
    CHECK_EQ_INT(nvmtl_argbuf_set_inline_constant(enc, 3u, &small_const, 4u),
                 NVMTL_ARGBUF_ERR_BOUNDS);

    /* Atomic array-range rollback: element 0 valid, element 1 invalid -> neither written! */
    nvmtl_argbuf_array_elem_t elems[2];
    memset(elems, 0, sizeof(elems));
    elems[0].kind = NVMTL_ARGBUF_KIND_BUFFER;
    elems[0].u.buffer = good_b;
    elems[1].kind = NVMTL_ARGBUF_KIND_BUFFER;
    elems[1].u.buffer = bad_align_b;
    CHECK_EQ_INT(nvmtl_argbuf_set_array_range(enc, 0u, 2u, elems), NVMTL_ARGBUF_ERR_ALIGNMENT);
    CHECK_EQ_INT(nvmtl_argbuf_is_slot_initialized(enc, 0u), 0);
    CHECK_EQ_INT(nvmtl_argbuf_is_slot_initialized(enc, 1u), 0);
    CHECK_EQ_U64(read_le32(storage), 0u);

    /* Reject sRGB UAV texture SRD fail-closed. */
    nvmtl_argbuf_texture_binding_t srgb_uav;
    memset(&srgb_uav, 0, sizeof(srgb_uav));
    srgb_uav.bo_handle = 55u;
    srgb_uav.subkind = NVMTL_ARGBUF_TEX_SUBKIND_UAV;
    srgb_uav.u.uav = make_valid_uav(0x0000000300000000ull, 64u, 64u);
    srgb_uav.u.uav.format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
    CHECK_EQ_INT(nvmtl_argbuf_set_texture(enc, 2u, &srgb_uav), NVMTL_ARGBUF_ERR_SRD_INVALID);

    /* Check telemetry recorded all reject classes. */
    CHECK(tel.rejects_oob >= 3u);
    CHECK(tel.rejects_type_mismatch >= 1u);
    CHECK(tel.rejects_unaligned >= 4u);
    CHECK(tel.rejects_va_invalid >= 3u);
    CHECK(tel.rejects_srd_invalid >= 1u);

    /* Encoder reset clears bitmap, BO references, and zero-fills target slice. */
    CHECK_EQ_INT(nvmtl_argbuf_set_buffer(enc, 0u, &good_b), NVMTL_ARGBUF_OK);
    CHECK_EQ_INT(nvmtl_argbuf_is_slot_initialized(enc, 0u), 1);
    CHECK_EQ_INT(nvmtl_argbuf_encoder_reset(enc), NVMTL_ARGBUF_OK);
    CHECK_EQ_INT(nvmtl_argbuf_is_slot_initialized(enc, 0u), 0);
    CHECK_EQ_U64(read_le32(storage), 0u);
    uint32_t reset_bos = 99u;
    CHECK_EQ_INT(nvmtl_argbuf_get_referenced_bos(enc, NULL, 0u, &reset_bos), NVMTL_ARGBUF_OK);
    CHECK_EQ_U64(reset_bos, 0u);

    /* Status name strings are never NULL. */
    for (int s = 0; s >= (int)NVMTL_ARGBUF_ERR_UNINITIALIZED; --s) {
        CHECK(nvmtl_argbuf_status_name((nvmtl_argbuf_status_t)s) != NULL);
    }

    nvmtl_argbuf_encoder_destroy(enc);
    nvmtl_argbuf_layout_destroy(layout);
    free(storage);
}

/* ========================================================================== */
/* PART 2: FUNCTION CONSTANTS SPECIALIZATION & ISA CACHE INTEGRATION          */
/* ========================================================================== */

static void test_funcconst_all_types_and_order_independence(void)
{
    /* Verify every scalar & 2/3/4-component vector type metadata & set/get. */
    nvmtl_funcconst_table_t *t_fwd = NULL;
    nvmtl_funcconst_table_t *t_rev = NULL;
    CHECK_EQ_INT(nvmtl_funcconst_table_create(NULL, 0u, &t_fwd), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_table_create(NULL, 0u, &t_rev), NVMTL_FUNCCONST_OK);

    const uint32_t total_types = (uint32_t)NVMTL_FC_TYPE_COUNT - 1u;
    CHECK_EQ_U64(total_types, 36u); /* 9 base types * 4 widths */

    /* Insert all 36 types in ascending index order in t_fwd, descending in t_rev. */
    for (uint32_t i = 1u; i < (uint32_t)NVMTL_FC_TYPE_COUNT; ++i) {
        const nvmtl_funcconst_type_t ty = (nvmtl_funcconst_type_t)i;
        const uint32_t sz = nvmtl_funcconst_type_size(ty);
        const uint32_t comp = nvmtl_funcconst_type_components(ty);
        CHECK(sz >= 1u && sz <= NVMTL_FUNCCONST_MAX_VALUE_BYTES);
        CHECK(comp >= 1u && comp <= 4u);
        CHECK(nvmtl_funcconst_type_name(ty) != NULL);

        uint8_t val[NVMTL_FUNCCONST_MAX_VALUE_BYTES];
        memset(val, 0, sizeof(val));
        for (uint32_t b = 0u; b < sz; ++b) val[b] = (uint8_t)(0x10u + i + b);

        /* Set via non-1 truthy bytes for bools in t_rev to verify canonical 0/1 normalization. */
        CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t_fwd, i * 10u, ty, val, sz),
                     NVMTL_FUNCCONST_OK);
    }

    for (uint32_t i = (uint32_t)NVMTL_FC_TYPE_COUNT - 1u; i >= 1u; --i) {
        const nvmtl_funcconst_type_t ty = (nvmtl_funcconst_type_t)i;
        const uint32_t sz = nvmtl_funcconst_type_size(ty);
        uint8_t val[NVMTL_FUNCCONST_MAX_VALUE_BYTES];
        memset(val, 0, sizeof(val));
        for (uint32_t b = 0u; b < sz; ++b) {
            if (ty == NVMTL_FC_TYPE_BOOL || ty == NVMTL_FC_TYPE_BOOL2 ||
                ty == NVMTL_FC_TYPE_BOOL3 || ty == NVMTL_FC_TYPE_BOOL4) {
                val[b] = 0xFFu; /* different non-zero byte -> must normalize to 1 */
            } else {
                val[b] = (uint8_t)(0x10u + i + b);
            }
        }
        CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t_rev, i * 10u, ty, val, sz),
                     NVMTL_FUNCCONST_OK);
    }

    CHECK_EQ_U64(nvmtl_funcconst_count(t_fwd), total_types);
    CHECK_EQ_U64(nvmtl_funcconst_count(t_rev), total_types);

    /* Canonical serialized bytes and SHA-256 digests MUST be identical. */
    size_t len_fwd = 0u, len_rev = 0u;
    CHECK_EQ_INT(nvmtl_funcconst_serialize_canonical(t_fwd, NULL, 0u, &len_fwd), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_serialize_canonical(t_rev, NULL, 0u, &len_rev), NVMTL_FUNCCONST_OK);
    CHECK_EQ_U64(len_fwd, len_rev);

    uint8_t *buf_fwd = (uint8_t *)malloc(len_fwd);
    uint8_t *buf_rev = (uint8_t *)malloc(len_rev);
    CHECK(buf_fwd && buf_rev);
    CHECK_EQ_INT(nvmtl_funcconst_serialize_canonical(t_fwd, buf_fwd, len_fwd, &len_fwd),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_serialize_canonical(t_rev, buf_rev, len_rev, &len_rev),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(memcmp(buf_fwd, buf_rev, len_fwd), 0);

    uint8_t dig_fwd[32], dig_rev[32];
    CHECK_EQ_INT(nvmtl_funcconst_compute_digest(t_fwd, dig_fwd), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_compute_digest(t_rev, dig_rev), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(memcmp(dig_fwd, dig_rev, 32u), 0);

    /* Mutate a single bit in one entry -> digest MUST change. */
    uint32_t mutated_u32 = 0xDEADBEEFu;
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t_rev, (uint32_t)NVMTL_FC_TYPE_UINT32 * 10u,
                                              NVMTL_FC_TYPE_UINT32, &mutated_u32, 4u),
                 NVMTL_FUNCCONST_OK);
    uint8_t dig_mut[32];
    CHECK_EQ_INT(nvmtl_funcconst_compute_digest(t_rev, dig_mut), NVMTL_FUNCCONST_OK);
    CHECK(memcmp(dig_fwd, dig_mut, 32u) != 0);

    /* IEEE-754 NaN payload canonicalization for FLOAT32 and FLOAT16. */
    nvmtl_funcconst_table_t *tn1 = NULL, *tn2 = NULL;
    CHECK_EQ_INT(nvmtl_funcconst_table_create(NULL, 0u, &tn1), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_table_create(NULL, 0u, &tn2), NVMTL_FUNCCONST_OK);
    const uint32_t f32_nan_a = 0x7FC00001u;
    const uint32_t f32_nan_b = 0x7FFFFFFFu;
    const uint16_t f16_nan_a = 0x7E01u;
    const uint16_t f16_nan_b = 0x7FFFu;
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(tn1, 0u, NVMTL_FC_TYPE_FLOAT32, &f32_nan_a, 4u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(tn1, 1u, NVMTL_FC_TYPE_FLOAT16, &f16_nan_a, 2u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(tn2, 0u, NVMTL_FC_TYPE_FLOAT32, &f32_nan_b, 4u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(tn2, 1u, NVMTL_FC_TYPE_FLOAT16, &f16_nan_b, 2u), NVMTL_FUNCCONST_OK);
    uint8_t dn1[32], dn2[32];
    CHECK_EQ_INT(nvmtl_funcconst_compute_digest(tn1, dn1), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_compute_digest(tn2, dn2), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(memcmp(dn1, dn2, 32u), 0);
    nvmtl_funcconst_table_destroy(tn1);
    nvmtl_funcconst_table_destroy(tn2);

    /* Status name strings are never NULL. */
    for (int s = 0; s >= (int)NVMTL_FUNCCONST_ERR_PREDICATE; --s) {
        CHECK(nvmtl_funcconst_status_name((nvmtl_funcconst_status_t)s) != NULL);
    }

    free(buf_fwd);
    free(buf_rev);
    nvmtl_funcconst_table_destroy(t_fwd);
    nvmtl_funcconst_table_destroy(t_rev);
}

static void test_funcconst_schema_required_and_isa_cache_key(void)
{
    nvmtl_funcconst_decl_t decls[4] = {
        { .index = 0u,  .type = NVMTL_FC_TYPE_BOOL,     .required = 1u, .name = "use_albedo_tex" },
        { .index = 1u,  .type = NVMTL_FC_TYPE_UINT32,   .required = 1u, .name = "light_count"    },
        { .index = 2u,  .type = NVMTL_FC_TYPE_FLOAT32,  .required = 0u, .name = "alpha_cutoff"   },
        { .index = 10u, .type = NVMTL_FC_TYPE_INT32X2,  .required = 0u, .name = "tile_dims"      }
    };

    nvmtl_funcconst_table_t *t1 = NULL, *t2 = NULL, *t3 = NULL;
    CHECK_EQ_INT(nvmtl_funcconst_table_create(decls, 4u, &t1), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_table_create(decls, 4u, &t2), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_table_create(decls, 4u, &t3), NVMTL_FUNCCONST_OK);

    /* Duplicate index or name in schema rejected. */
    nvmtl_funcconst_decl_t dup_idx[2] = { decls[0], decls[0] };
    nvmtl_funcconst_table_t *bad_t = NULL;
    CHECK_EQ_INT(nvmtl_funcconst_table_create(dup_idx, 2u, &bad_t), NVMTL_FUNCCONST_ERR_DUPLICATE);
    CHECK(bad_t == NULL);

    /* Type mismatch, size mismatch, undeclared index, and unknown name rejected. */
    uint32_t u32_val = 4u;
    uint8_t b_true = 1u;
    uint8_t b_false = 0u;
    float cutoff = 0.5f;
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t1, 0u, NVMTL_FC_TYPE_UINT32, &u32_val, 4u),
                 NVMTL_FUNCCONST_ERR_TYPE_MISMATCH);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t1, 1u, NVMTL_FC_TYPE_UINT32, &u32_val, 2u),
                 NVMTL_FUNCCONST_ERR_SIZE_MISMATCH);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t1, 99u, NVMTL_FC_TYPE_BOOL, &b_true, 1u),
                 NVMTL_FUNCCONST_ERR_NOT_FOUND);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t1, "no_such_const", NVMTL_FC_TYPE_BOOL, &b_true, 1u),
                 NVMTL_FUNCCONST_ERR_NOT_FOUND);

    /* Missing required constant fails validation and digest/ISA-key computation. */
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t1, "use_albedo_tex", NVMTL_FC_TYPE_BOOL, &b_true, 1u),
                 NVMTL_FUNCCONST_OK);
    uint32_t bad_idx = 0xFFFFu;
    CHECK_EQ_INT(nvmtl_funcconst_validate_required(t1, NULL, 0u, &bad_idx),
                 NVMTL_FUNCCONST_ERR_MISSING_REQ);
    CHECK_EQ_U64(bad_idx, 1u);

    nvmtl_isa_entry_meta_t base_meta;
    memset(&base_meta, 0, sizeof(base_meta));
    base_meta.air_nir_abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    base_meta.stage = NVMTL_ISA_STAGE_PS;
    base_meta.gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    base_meta.wave_size = 32u;
    snprintf(base_meta.entry_name, sizeof(base_meta.entry_name), "pbr_fragment_main");
    memset(base_meta.input_ir_sha256, 0x33, sizeof(base_meta.input_ir_sha256));
    memset(base_meta.compiler_build_fingerprint, 0x77, sizeof(base_meta.compiler_build_fingerprint));

    nvmtl_isa_cache_key_t k1, k2, k3;
    CHECK_EQ_INT(nvmtl_funcconst_compute_isa_key(t1, &base_meta, NULL, &k1),
                 NVMTL_FUNCCONST_ERR_MISSING_REQ);

    /* Complete t1 in order (0, 1, 2); complete t2 in reverse order (2, 1, 0). */
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t1, "light_count", NVMTL_FC_TYPE_UINT32, &u32_val, 4u),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t1, "alpha_cutoff", NVMTL_FC_TYPE_FLOAT32, &cutoff, 4u),
                 NVMTL_FUNCCONST_OK);

    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t2, 2u, NVMTL_FC_TYPE_FLOAT32, &cutoff, 4u),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t2, 1u, NVMTL_FC_TYPE_UINT32, &u32_val, 4u),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t2, 0u, NVMTL_FC_TYPE_BOOL, &b_true, 1u),
                 NVMTL_FUNCCONST_OK);

    /* Distinct specialization t3: use_albedo_tex = false. */
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t3, "use_albedo_tex", NVMTL_FC_TYPE_BOOL, &b_false, 1u),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t3, "light_count", NVMTL_FC_TYPE_UINT32, &u32_val, 4u),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_name(t3, "alpha_cutoff", NVMTL_FC_TYPE_FLOAT32, &cutoff, 4u),
                 NVMTL_FUNCCONST_OK);

    nvmtl_isa_entry_meta_t spec_meta1;
    CHECK_EQ_INT(nvmtl_funcconst_compute_isa_key(t1, &base_meta, &spec_meta1, &k1),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_compute_isa_key(t2, &base_meta, NULL, &k2),
                 NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_compute_isa_key(t3, &base_meta, NULL, &k3),
                 NVMTL_FUNCCONST_OK);

    /* Reordered identical sets produce exact same ISA cache key; distinct value never collides. */
    CHECK_EQ_INT(memcmp(k1.bytes, k2.bytes, sizeof(k1.bytes)), 0);
    CHECK(memcmp(k1.bytes, k3.bytes, sizeof(k1.bytes)) != 0);

    /* Verify direct recomputation through nvmtl_isa_cache_compute_key matches k1. */
    nvmtl_isa_cache_key_t k_direct;
    CHECK_EQ_INT(nvmtl_isa_cache_compute_key(&spec_meta1, &k_direct), NVMTL_ISA_OK);
    CHECK_EQ_INT(memcmp(k1.bytes, k_direct.bytes, sizeof(k1.bytes)), 0);

    /* Check pairwise collision-freedom across 64 distinct light_count specializations. */
    nvmtl_isa_cache_key_t keys[64];
    for (uint32_t lc = 0u; lc < 64u; ++lc) {
        CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t1, 1u, NVMTL_FC_TYPE_UINT32, &lc, 4u),
                     NVMTL_FUNCCONST_OK);
        CHECK_EQ_INT(nvmtl_funcconst_compute_isa_key(t1, &base_meta, NULL, &keys[lc]),
                     NVMTL_FUNCCONST_OK);
    }
    for (uint32_t a = 0u; a < 64u; ++a) {
        for (uint32_t b = a + 1u; b < 64u; ++b) {
            CHECK(memcmp(keys[a].bytes, keys[b].bytes, 32u) != 0);
        }
    }

    nvmtl_funcconst_table_destroy(t1);
    nvmtl_funcconst_table_destroy(t2);
    nvmtl_funcconst_table_destroy(t3);
}

static void test_funcconst_dead_branch_evaluator(void)
{
    nvmtl_funcconst_decl_t decls[5] = {
        { .index = 0u, .type = NVMTL_FC_TYPE_BOOL,    .required = 1u, .name = "enable_shadows" },
        { .index = 1u, .type = NVMTL_FC_TYPE_INT32,   .required = 1u, .name = "quality_tier"   },
        { .index = 2u, .type = NVMTL_FC_TYPE_UINT32,  .required = 1u, .name = "num_cascades"   },
        { .index = 3u, .type = NVMTL_FC_TYPE_FLOAT32, .required = 0u, .name = "lod_bias"       },
        { .index = 4u, .type = NVMTL_FC_TYPE_INT32X2, .required = 0u, .name = "vec_const"      }
    };
    nvmtl_funcconst_table_t *t = NULL;
    CHECK_EQ_INT(nvmtl_funcconst_table_create(decls, 5u, &t), NVMTL_FUNCCONST_OK);

    uint8_t shadows = 1u;
    int32_t quality = 2;
    uint32_t cascades = 4u;
    float lod_bias = 1.25f;
    int32_t vec2[2] = { 8, 16 };

    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t, 0u, NVMTL_FC_TYPE_BOOL, &shadows, 1u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t, 1u, NVMTL_FC_TYPE_INT32, &quality, 4u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t, 2u, NVMTL_FC_TYPE_UINT32, &cascades, 4u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t, 3u, NVMTL_FC_TYPE_FLOAT32, &lod_bias, 4u), NVMTL_FUNCCONST_OK);
    CHECK_EQ_INT(nvmtl_funcconst_set_by_index(t, 4u, NVMTL_FC_TYPE_INT32X2, vec2, 8u), NVMTL_FUNCCONST_OK);

    nvmtl_funcconst_predicate_t preds[6] = {
        /* bit 0: enable_shadows == true -> ACTIVE, activates tex 2 + samp 1 */
        { .const_index = 0u, .op = NVMTL_FC_PRED_BOOL_TRUE, .branch_bit = 0u,
          .texture_bind_mask = (1ull << 2), .sampler_bind_mask = (1ull << 1) },
        /* bit 1: enable_shadows == false -> DEAD, would activate tex 5 */
        { .const_index = 0u, .op = NVMTL_FC_PRED_BOOL_FALSE, .branch_bit = 1u,
          .texture_bind_mask = (1ull << 5) },
        /* bit 2: quality_tier in [2, 3] -> ACTIVE, activates buf 3 */
        { .const_index = 1u, .op = NVMTL_FC_PRED_RANGE_I64, .cmp_a = 2, .cmp_b = 3,
          .branch_bit = 2u, .buffer_bind_mask = (1ull << 3) },
        /* bit 3: num_cascades == 8 -> DEAD, would activate buf 9 */
        { .const_index = 2u, .op = NVMTL_FC_PRED_EQ_U64, .cmp_a = 8,
          .branch_bit = 3u, .buffer_bind_mask = (1ull << 9) },
        /* bit 4: lod_bias in [0.5f, 2.0f] -> ACTIVE, activates samp 4 */
        { .const_index = 3u, .op = NVMTL_FC_PRED_RANGE_F32, .cmp_f32_a = 0.5f, .cmp_f32_b = 2.0f,
          .branch_bit = 4u, .sampler_bind_mask = (1ull << 4) },
        /* bit 5: const 99 is defined -> DEAD */
        { .const_index = 99u, .op = NVMTL_FC_PRED_IS_DEFINED, .branch_bit = 5u,
          .buffer_bind_mask = (1ull << 12) }
    };

    nvmtl_funcconst_eval_result_t res;
    CHECK_EQ_INT(nvmtl_funcconst_eval_predicates(t, preds, 6u, &res), NVMTL_FUNCCONST_OK);
    CHECK_EQ_U64(res.evaluated_count, 6u);
    CHECK_EQ_U64(res.active_count, 3u);
    CHECK_EQ_U64(res.dead_count, 3u);
    CHECK_EQ_U64(res.active_branch_mask, (1ull << 0) | (1ull << 2) | (1ull << 4));
    CHECK_EQ_U64(res.dead_branch_mask,   (1ull << 1) | (1ull << 3) | (1ull << 5));
    CHECK_EQ_U64(res.active_buffer_mask, (1ull << 3));
    CHECK_EQ_U64(res.active_texture_mask,(1ull << 2));
    CHECK_EQ_U64(res.active_sampler_mask,(1ull << 1) | (1ull << 4));

    /* Fail-closed predicate checks: vector type with scalar op, float with int op, branch_bit >= 64. */
    nvmtl_funcconst_predicate_t bad_vec_pred = {
        .const_index = 4u, .op = NVMTL_FC_PRED_EQ_I64, .cmp_a = 8, .branch_bit = 0u
    };
    CHECK_EQ_INT(nvmtl_funcconst_eval_predicates(t, &bad_vec_pred, 1u, &res),
                 NVMTL_FUNCCONST_ERR_PREDICATE);

    nvmtl_funcconst_predicate_t bad_float_pred = {
        .const_index = 3u, .op = NVMTL_FC_PRED_EQ_I64, .cmp_a = 1, .branch_bit = 0u
    };
    CHECK_EQ_INT(nvmtl_funcconst_eval_predicates(t, &bad_float_pred, 1u, &res),
                 NVMTL_FUNCCONST_ERR_PREDICATE);

    nvmtl_funcconst_predicate_t bad_bit_pred = {
        .const_index = 0u, .op = NVMTL_FC_PRED_BOOL_TRUE, .branch_bit = 64u
    };
    CHECK_EQ_INT(nvmtl_funcconst_eval_predicates(t, &bad_bit_pred, 1u, &res),
                 NVMTL_FUNCCONST_ERR_PREDICATE);

    nvmtl_funcconst_table_destroy(t);
}

int main(void)
{
    test_argbuf_tier1_layout_and_srd_encoding();
    test_argbuf_tier2_bindless_and_limits();
    test_argbuf_fail_closed_guards();
    test_funcconst_all_types_and_order_independence();
    test_funcconst_schema_required_and_isa_cache_key();
    test_funcconst_dead_branch_evaluator();

    if (g_fails != 0u) {
        fprintf(stderr, "test_native_argbuf_funcconst: FAILED (%llu failures / %llu checks)\n",
                (unsigned long long)g_fails, (unsigned long long)g_checks);
        return 1;
    }

    printf("test_native_argbuf_funcconst: PASS (%llu checks, 0 failures, 0 live GPU submits)\n",
           (unsigned long long)g_checks);
    return 0;
}
