/*
 * NullArc - Item 325 CPU-only strict native NVSC constant VS/PS render
 * pipeline, stage-interface/binding validation, G1 native render package
 * preparation and offline pre-submission capture tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * All AIR fixtures are original hand-authored version-2 LLVM bitcode emitted
 * by the shared test-local writer (no LLVM tools, no real Apple AIR). Hermetic
 * synthetic NVSC tests always run; real Mesa NIR/ACO two-stage compile tests
 * run when the runner passes a built libnullarc_air_nir.dylib. Strictly offline:
 * no GPU, no device, no Vulkan/RADV, no submission.
 */
#include "item325_air_fixture.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_loader.h"

#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) p[i] = (uint8_t)(v >> (8u * i));
}

typedef struct {
    uint8_t data[4096];
    size_t len;
} nvsc_fixture_t;

/* Synthetic valid NVSC v2 graphics container mirroring the guarded metadata. */
static void make_synth_nvsc(nvsc_fixture_t *fx, uint32_t stage, int with_buffer,
                            const char *entry)
{
    memset(fx, 0, sizeof *fx);
    uint8_t *b = fx->data;
    const size_t entry_len = strlen(entry);
    const char *text = "x";
    const size_t text_len = strlen(text);
    const uint32_t isa[2] = { 0xBF800000u, 0xBFB00000u }; /* s_nop 0; s_endpgm */
    const size_t isa_len = sizeof isa;
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + isa_len;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    put32(b + NVMTL_AIR_NVSC_OFF_STAGE, stage);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, (uint64_t)isa_len);
    put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, (uint64_t)text_len);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x082C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0x00000000u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x003FFFFFu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x01800001u);
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x002C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, with_buffer ? 0x00000004u : 0x00000000u);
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
    put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT,
          (stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT && with_buffer) ? 2u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS,
          (stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT && with_buffer) ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS,
          (stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT && with_buffer) ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 4u);
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, 0x00008000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 4u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, 0xFu);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0x00020000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL, 0x00000010u);
        if (with_buffer) {
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 2u);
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
    }
    size_t off = NVMTL_AIR_NVSC_HEADER_BYTES;
    memcpy(b + off, entry, entry_len); off += entry_len;
    memcpy(b + off, text, text_len); off += text_len;
    memcpy(b + off, isa, isa_len); off += isa_len;
    fx->len = total;
}

static void make_synth_pair(nvsc_fixture_t *vs, nvsc_fixture_t *ps, int ps_buf)
{
    make_synth_nvsc(vs, NVMTL_AIR_NVSC_STAGE_VERTEX, 0, "vs_const");
    make_synth_nvsc(ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, ps_buf ? 1 : 0,
                    ps_buf ? "ps_buf" : "ps_const");
}

static nvmtl_air_render_pipeline_t *create_synth_pipeline(int ps_buf, char *err, size_t err_len)
{
    nvsc_fixture_t vs, ps;
    make_synth_pair(&vs, &ps, ps_buf);
    nvmtl_air_render_pipeline_t *p = NULL;
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len,
                                              &p, err, err_len), NVMTL_AIR_RENDER_OK);
    if (!p) fprintf(stderr, "DEBUG synth pipeline create failed: %s\n", err ? err : "(null)");
    return p;
}

static int setup_nodraw_capture(nvmtl_air_render_capture_t **out,
                                nvmtl_air_render_pipeline_t **pipe)
{
    *out = NULL; *pipe = NULL;
    nvmtl_air_render_capture_t *c = NULL;
    char e[256]; e[0] = 0;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(0, e, sizeof e);
    CHECK(p != NULL);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    *out = c; *pipe = p;
    return 0;
}

static void test_accepted_synthetic(void)
{
    char e[256]; e[0] = 0;
    /* Constant VS + constant PS: no buffers. */
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(0, e, sizeof e);
    CHECK(p != NULL);
    nvmtl_air_render_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    CHECK_EQ(nvmtl_air_render_pipeline_info(p, &info), NVMTL_AIR_RENDER_OK);
    CHECK_STR(info.vs.entry_name, "vs_const");
    CHECK_STR(info.ps.entry_name, "ps_const");
    CHECK_EQ(info.vs.stage, NVMTL_AIR_NVSC_STAGE_VERTEX);
    CHECK_EQ(info.ps.stage, NVMTL_AIR_NVSC_STAGE_FRAGMENT);
    CHECK_EQ(info.has_fragment_buffer, 0u);
    CHECK_EQ(info.vs.num_outputs, 1u);
    CHECK_EQ(info.ps.num_outputs, 1u);
    CHECK_EQ(info.ps.spi_shader_col_format, 4u);
    CHECK_EQ(info.ps.cb_shader_mask, 0xFu);
    CHECK_EQ(info.color_write_mask, 0xFu);
    CHECK_EQ(info.vs.user_sgprs, 0u);
    CHECK_EQ(info.ps.user_sgprs, 0u);
    CHECK(info.vs.isa_fnv1a64 != 0u && info.ps.isa_fnv1a64 != 0u);

    /* Valid capture with DONT_CARE/STORE. */
    nvmtl_air_render_capture_t *c = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_RGBA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw_count(c), 1u);
    nvmtl_air_render_draw_record_t rec;
    memset(&rec, 0, sizeof rec);
    CHECK_EQ(nvmtl_air_render_capture_draw_record(c, 0u, &rec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(rec.primitive_type, NVMTL_AIR_RENDER_PRIM_TRIANGLE);
    CHECK_EQ(rec.vertex_start, 0u);
    CHECK_EQ(rec.vertex_count, 3u);
    CHECK_EQ(rec.instance_count, 1u);
    CHECK_EQ(rec.base_instance, 0u);
    CHECK_EQ(rec.target_width, 64u);
    CHECK_EQ(rec.target_height, 32u);
    CHECK_EQ(rec.target_pitch, 256u);
    CHECK_EQ(rec.target_format, NVMTL_AIR_RENDER_FMT_RGBA8_UNORM);
    CHECK_EQ(rec.load_action, NVMTL_AIR_RENDER_LOAD_DONT_CARE);
    CHECK_EQ(rec.store_action, NVMTL_AIR_RENDER_STORE_STORE);
    CHECK_EQ(rec.fragment_buffer_count, 0u);
    CHECK_EQ(rec.g1_fallback_mask, 0u);
    CHECK_EQ(rec.g1_draws_emitted, 1u);
    CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
    CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
    CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
    CHECK_EQ(rec.pm4_first, rec.pm4_ib[0]);
    if (rec.pm4_dwords > 0u) CHECK_EQ(rec.pm4_last, rec.pm4_ib[rec.pm4_dwords - 1u]);
    CHECK_EQ(rec.pipeline.vs.isa_fnv1a64, info.vs.isa_fnv1a64);
    CHECK_EQ(rec.pipeline.ps.isa_fnv1a64, info.ps.isa_fnv1a64);

    /* CLEAR load action exercises the clear-quad package path too. */
    nvmtl_air_render_capture_t *cc = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cc, 0x20u, 0x610000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    float cl[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(cc, 0x20u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_CLEAR,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 cl, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(cc, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    float vp[6] = { 0.0f, 0.0f, 64.0f, 32.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(cc, vp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    uint32_t sc[4] = { 1u, 2u, 32u, 16u };
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(cc, sc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(cc, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t crec;
    CHECK_EQ(nvmtl_air_render_capture_draw_record(cc, 0u, &crec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(crec.g1_emitted_clear_quad, 1u);
    CHECK(crec.pm4_dwords > rec.pm4_dwords);
    CHECK_EQ(crec.has_viewport, 1u);
    CHECK_EQ(crec.has_scissor, 1u);
    CHECK_EQ(crec.scissor[0], 1u);
    CHECK_EQ(crec.scissor[2], 32u);
    nvmtl_air_render_capture_destroy(cc);

    /* Fragment buffer ABI: binding 2, 16-byte required float4 window. */
    nvmtl_air_render_pipeline_t *pb = create_synth_pipeline(1, e, sizeof e);
    CHECK(pb != NULL);
    nvmtl_air_render_pipeline_info_t binfo;
    CHECK_EQ(nvmtl_air_render_pipeline_info(pb, &binfo), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(binfo.has_fragment_buffer, 1u);
    CHECK_EQ(binfo.fragment_buffer_binding, 2u);
    CHECK_EQ(binfo.fragment_buffer_type_size, 16u);
    CHECK_EQ(binfo.fragment_buffer_type_align, 16u);
    CHECK_EQ(binfo.ps.n_buffers, 1u);
    CHECK_EQ(binfo.ps.user_sgprs, 2u);
    CHECK_EQ(binfo.ps.buffer_binding[0], 2u);
    CHECK_EQ(binfo.ps.arg_slot_kind[0], NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(binfo.ps.arg_slot_offset[0], 0u);
    CHECK_EQ(binfo.ps.arg_slot_size[0], 2u);

    nvmtl_air_render_capture_t *cb2 = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&cb2, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cb2, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cb2, 0x30u, 0x620000000000ull, 256u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(cb2, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(cb2, pb, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb2, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x30u, 16u, 256u, e, sizeof e),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(cb2, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(cb2, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(cb2, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t brec;
    CHECK_EQ(nvmtl_air_render_capture_draw_record(cb2, 0u, &brec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(brec.fragment_buffer_count, 1u);
    CHECK_EQ(brec.fragment_binding[0], 2u);
    CHECK_EQ(brec.fragment_resource_id[0], 0x30u);
    CHECK_EQ(brec.fragment_base[0], 0x620000000000ull);
    CHECK_EQ(brec.fragment_offset[0], 16u);
    CHECK_EQ(brec.fragment_length[0], 256u);
    CHECK_EQ(brec.fragment_required[0], 16u);
    /* The capture-only fragment binding BDA is visible in the PS user data PM4. */
    int found_lo = 0, found_hi = 0;
    const uint32_t va_lo = (uint32_t)((0x620000000000ull + 16u) & 0xFFFFFFFFu);
    const uint32_t va_hi = (uint32_t)((0x620000000000ull + 16u) >> 32);
    for (uint32_t i = 0; i < brec.pm4_dwords; i++) {
        if (brec.pm4_ib[i] == va_lo) found_lo++;
        if (brec.pm4_ib[i] == va_hi) found_hi++;
    }
    CHECK(found_lo >= 1 && found_hi >= 1);
    nvmtl_air_render_capture_destroy(cb2);
    nvmtl_air_render_pipeline_destroy(pb);

    /* Resource lifetime refs + pipeline held by capture after external release. */
    uint32_t refs = 0u;
    CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, 0x10u, &refs), NVMTL_AIR_RENDER_OK);
    CHECK(refs >= 2u);
    CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x10u), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_capture_destroy(c);
    /* Only pipeline external ref remains; destroy drops it. */
    nvmtl_air_render_pipeline_destroy(p);
}

static void test_pipeline_negatives(void)
{
    char e[256]; e[0] = 0;
    nvsc_fixture_t vs, ps, bad;
    nvmtl_air_render_pipeline_t *p = NULL;
    make_synth_pair(&vs, &ps, 0);
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_pipeline_destroy(p);
    p = NULL;

    make_synth_nvsc(&bad, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 0, "ps_const");
    CHECK_EQ(nvmtl_air_render_pipeline_create(bad.data, bad.len, bad.data, bad.len,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_STAGE);
    CHECK(p == NULL);
    /* Swapped VS/PS pair. */
    CHECK_EQ(nvmtl_air_render_pipeline_create(ps.data, ps.len, ps.data, ps.len,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_STAGE);
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, vs.data, vs.len,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_STAGE);

    struct { size_t off; uint32_t val; } muts[] = {
        { NVMTL_AIR_NVSC_OFF_MAGIC, 0x58585858u },
        { NVMTL_AIR_NVSC_OFF_VERSION, 99u },
        { NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_COMPUTE },
        { NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_COMPUTE },
        { NVMTL_AIR_NVSC_OFF_NATIVE_STATUS, 1u },
        { NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 0u },
        { NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 0u },
        { NVMTL_AIR_NVSC_OFF_PARAM_COUNT, 1u },
        { NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, 1u },
        { NVMTL_AIR_NVSC_OFF_TG0, 64u },
        { NVMTL_AIR_NVSC_OFF_RESERVED0, 1u },
        { NVMTL_AIR_NVSC_OFF_GFX_RESERVED1, 1u },
        { NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 2u },
        { NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 0u },
    };
    for (size_t i = 0; i < sizeof muts / sizeof muts[0]; i++) {
        nvsc_fixture_t m = ps;
        put32(m.data + muts[i].off, muts[i].val);
        if (muts[i].off == NVMTL_AIR_NVSC_OFF_MAGIC) m.data[3] = 'X';
        int rc = nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e);
        CHECK(rc != NVMTL_AIR_RENDER_OK);
        CHECK(p == NULL);
    }
    /* Wrong endpgm ISA dword. */
    {
        nvsc_fixture_t m = ps;
        uint32_t bad_last = 0x12345678u;
        memcpy(m.data + m.len - 4u, &bad_last, 4u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_ISA);
    }
    /* Truncated / trailing byte. */
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len - 1u,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_SIZE);
    {
        uint8_t extra[4096];
        memcpy(extra, ps.data, ps.len);
        extra[ps.len] = 0u;
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, extra, ps.len + 1u,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_SIZE);
    }
    /* Wrong stage interface: PS declares interpolated input. */
    {
        nvsc_fixture_t m = ps;
        put32(m.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,
              1u << NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    }
    /* Wrong PS color format / mask. */
    {
        nvsc_fixture_t m = ps;
        put32(m.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 0u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    }
    /* Bad PS SPI input ENA invariant (caught by shared gfx layout gate). */
    {
        nvsc_fixture_t m = ps;
        put32(m.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    }
    /* Fragment buffer binding 31 is out of the Metal 0..30 range. */
    {
        nvsc_fixture_t pb;
        make_synth_nvsc(&pb, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 1, "ps_buf");
        put32(pb.data + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 31u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, pb.data, pb.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
        nvsc_fixture_t okbuf;
        make_synth_nvsc(&okbuf, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 1, "ps_buf");
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, okbuf.data, okbuf.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_pipeline_destroy(p);
        put32(okbuf.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 8u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, okbuf.data, okbuf.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
        make_synth_nvsc(&okbuf, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 1, "ps_buf");
        put32(okbuf.data + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 1u);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, okbuf.data, okbuf.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    }
    /* Unsupported features: discard, textures, attr ring. */
    {
        nvsc_fixture_t m = ps;
        put32(m.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD);
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
        make_synth_nvsc(&m, NVMTL_AIR_NVSC_STAGE_VERTEX, 0, "vs_const");
        put32(m.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,
              NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING);
        CHECK_EQ(nvmtl_air_render_pipeline_create(m.data, m.len, ps.data, ps.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
        put32(m.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,
              NVMTL_AIR_NVSC_GFX_FEATURE_HAS_TEXTURES);
        CHECK_EQ(nvmtl_air_render_pipeline_create(m.data, m.len, ps.data, ps.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    }
    /* Entry name not a bare identifier. */
    {
        nvsc_fixture_t m;
        make_synth_nvsc(&m, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 0, "ps_const");
        m.data[NVMTL_AIR_NVSC_HEADER_BYTES] = '!';
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, m.data, m.len,
                                                  &p, e, sizeof e), NVMTL_AIR_RENDER_ERR_NVSC_FIELD);
    }
}

static void test_capture_negatives(void)
{
    char e[256]; e[0] = 0;
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    nvmtl_air_render_capture_t *c = NULL;
    nvmtl_air_render_pipeline_t *p = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK(c != NULL);

    /* Order: draw / viewport / scissor / end before a pass. */
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_NO_PIPELINE);
    float vp0[6] = { 0, 0, 64, 32, 0, 1 };
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, vp0, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_INVALID);
    uint32_t sc0[4] = { 0, 0, 64, 32 };
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, sc0, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_INVALID);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_ERR_PASS_INVALID);

    /* Target validation. */
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x99u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x11u, 0x610000000000ull, 64u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x12u, 0x620000000001ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 123u, NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_TARGET_FORMAT);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 0u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_TARGET_DIM);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 300u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_TARGET_PITCH);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x11u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x12u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 9u, NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_INVALID);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_CLEAR,
                                                 9u, clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_INVALID);
    float nan_clear[4] = { 0.0f, NAN, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_CLEAR,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 nan_clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_INVALID);

    /* Valid pass, then ordering/target second pass/state negatives. */
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_PASS_STATE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_NO_PIPELINE);
    p = create_synth_pipeline(0, e, sizeof e);
    CHECK(p != NULL);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    float bad_vp[6] = { 0.0f, 0.0f, 65.0f, 32.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, bad_vp, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_VIEWPORT);
    float nan_vp[6] = { 0.0f, 0.0f, NAN, 32.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, nan_vp, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_VIEWPORT);
    uint32_t bad_sc[4] = { 60u, 0u, 8u, 32u };
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, bad_sc, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_SCISSOR);
    uint32_t zero_sc[4] = { 0u, 0u, 0u, 32u };
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, zero_sc, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_SCISSOR);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, 1u, 0u, 3u, 1u, 0u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_DRAW_TYPE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 0u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_DRAW_RANGE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE_STRIP, 0u, 2u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_DRAW_RANGE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, UINT32_MAX - 2u, 3u,
                                          1u, 0u, e, sizeof e), NVMTL_AIR_RENDER_ERR_DRAW_RANGE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 0u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 1u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE);

    /* Binding errors. */
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u, 0x630000000000ull, 64u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  32u, 0x20u, 0u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_INDEX);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x99u, 0u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_LIFETIME);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x20u, 1u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x20u, 64u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x20u, 0u, 32u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, 99u, 2u, 0x20u, 0u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_INDEX);
    /* Released resource cannot be bound. */
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x21u, 0x640000000000ull, 64u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x21u), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x21u, 0u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_BIND_LIFETIME);

    /* Valid draw, then switching pipeline / changing state is refused. */
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_pipeline_t *p2 = create_synth_pipeline(0, e, sizeof e);
    CHECK(p2 != NULL);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p2, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_ORDER);
    nvmtl_air_render_pipeline_destroy(p2);
    /* Validate before end is an order refusal. */
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_ERR_ORDER);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x20u, 0u, 64u, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, vp0, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, sc0, e, sizeof e),
             NVMTL_AIR_RENDER_ERR_ENDED);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_capture_destroy(c);
    nvmtl_air_render_pipeline_destroy(p);

    /* PS-buffer capture negatives: missing, misaligned, out-of-bounds. */
    nvmtl_air_render_pipeline_t *pb = create_synth_pipeline(1, e, sizeof e);
    CHECK(pb != NULL);
    for (int which = 0; which < 5; which++) {
        nvmtl_air_render_capture_t *cb = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&cb, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(cb, 0x10u, 0x600000000000ull, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        const uint64_t rlen = (which == 3) ? 60u : 64u;
        CHECK_EQ(nvmtl_air_render_capture_resource_add(cb, 0x30u, 0x620000000000ull, rlen),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(cb, 0x10u, 64u, 32u, 256u,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(cb, pb, e, sizeof e), NVMTL_AIR_RENDER_OK);
        int want = NVMTL_AIR_RENDER_OK;
        if (which == 0) { /* missing binding */ want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND; }
        else if (which == 1) { /* wrong binding index (only 2 is declared) */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                          3u, 0x30u, 0u, rlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        } else if (which == 2) { /* 16-byte alignment required */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                          2u, 0x30u, 8u, rlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
        } else if (which == 3) { /* offset+16 past length */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                          2u, 0x30u, 48u, rlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        } else { /* wrong stage: vertex binding does not satisfy fragment */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          2u, 0x30u, 0u, rlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        int rc = nvmtl_air_render_capture_draw(cb, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e);
        CHECK_EQ(rc, want);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(cb), 0u);
        CHECK_EQ(nvmtl_air_render_capture_end(cb, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(cb, e, sizeof e),
                 NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY);
        nvmtl_air_render_capture_destroy(cb);
    }
    nvmtl_air_render_pipeline_destroy(pb);
}

static void test_retention_lifetime(void)
{
    char e[256]; e[0] = 0;
    nvmtl_air_render_capture_t *c = NULL;
    nvmtl_air_render_pipeline_t *p = NULL;
    setup_nodraw_capture(&c, &p);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    /* Release the target app reference after drawing: capture keeps refs alive. */
    CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x10u), NVMTL_AIR_RENDER_OK);
    uint32_t refs = 0u;
    CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, 0x10u, &refs), NVMTL_AIR_RENDER_OK);
    CHECK(refs >= 2u);
    /* Destroy the external pipeline while the capture still holds its reference. */
    nvmtl_air_render_pipeline_destroy(p);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_capture_destroy(c);
}

#ifndef ITEM325_NO_FRONTEND
static int g_dlopen_calls, g_dlopen_forbidden, g_forbidden_calls;
static char g_last_dlopen[PATH_MAX];
void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);
void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (path) {
        size_t n = strlen(path);
        if (n >= sizeof g_last_dlopen) n = sizeof g_last_dlopen - 1u;
        memcpy(g_last_dlopen, path, n); g_last_dlopen[n] = 0;
        static const char *const bad[] = { "libLLVM", "air-runtime", "air-opt",
            "libnvmtl_translate", "translate", "libvulkan", "vulkan", "libnvk",
            "radeon", "Radeon", "turnip", "Turnip" };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            if (strstr(path, bad[i])) { g_dlopen_forbidden++; g_forbidden_calls++; }
    }
    return dlopen(path, flags);
}
void *test_dlsym(void *handle, const char *sym) { return dlsym(handle, sym); }

static void set_frontend_env(const char *dylib)
{
    unsetenv("NVMTL_AIR_COMPILER_TEX"); unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF"); unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT"); unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    unsetenv("NVMTL_COMPUTE_BACKEND"); unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1); else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset(); nvmtl_air_nir_telemetry_reset();
    g_dlopen_calls = 0; g_dlopen_forbidden = 0; g_last_dlopen[0] = 0;
}

static void case_dir(const char *root, const char *tag, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", root, tag);
    (void)mkdir(out, 0700);
}

static unsigned long long fnv1a(const uint8_t *p, size_t n)
{
    unsigned long long h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static int compile_real(const char *root, const char *dylib, const char *tag,
                        fixture_t *fx, uint32_t stage, const char *entry,
                        nvmtl_air_strict_compile_result_t *cr,
                        nvsc_fixture_t *blob)
{
    char d[PATH_MAX];
    case_dir(root, tag, d, sizeof d);
    set_frontend_env(dylib);
    memset(cr, 0, sizeof *cr);
    int rc = nvmtl_air_strict_compile_expected(fx->data, fx->size, stage, entry,
                                               d, 0u, cr);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr->status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr->native_kind, NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK_EQ(cr->native_status, NULLARC_AIR_NIR_OK);
    CHECK_STR(cr->native_error, "");
    CHECK_EQ(g_forbidden_calls, 0);
    CHECK_EQ(g_dlopen_forbidden, 0);
    CHECK(g_dlopen_calls >= 1);
    CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
    uint8_t *raw = NULL; size_t raw_len = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(cr, &raw, &raw_len), 0);
    CHECK(raw != NULL && raw_len > NVMTL_AIR_NVSC_HEADER_BYTES &&
          raw_len <= sizeof blob->data);
    if (raw && raw_len <= sizeof blob->data) {
        memcpy(blob->data, raw, raw_len);
        blob->len = raw_len;
    }
    free(raw);
    return rc;
}

static void test_real_mesa(const char *root, const char *dylib)
{
    set_frontend_env(dylib);
    fixture_t vs, ps, psb;
    spec_t s;
    memset(&s, 0, sizeof s);
    make_item325_vs(&s, "item325_vs_const"); build_fixture(&s, &vs);
    memset(&s, 0, sizeof s);
    make_item325_ps(&s, "item325_ps_const"); build_fixture(&s, &ps);
    memset(&s, 0, sizeof s);
    make_item325_ps_buf(&s, "item325_ps_buf"); build_fixture(&s, &psb);

    nvmtl_air_strict_compile_result_t cvs, cps, cpsb;
    nvsc_fixture_t bvs, bps, bpsb;
    memset(&bvs, 0, sizeof bvs); memset(&bps, 0, sizeof bps); memset(&bpsb, 0, sizeof bpsb);
    compile_real(root, dylib, "real_vs", &vs, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                 "item325_vs_const", &cvs, &bvs);
    compile_real(root, dylib, "real_ps", &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                 "item325_ps_const", &cps, &bps);
    compile_real(root, dylib, "real_psb", &psb, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                 "item325_ps_buf", &cpsb, &bpsb);

    /* Check serialized graphics NVSC fields and strict metadata parity. */
    CHECK_EQ(cvs.graphics.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(cvs.graphics.wave_size, 32u);
    CHECK_EQ(cvs.graphics.num_outputs, 1u);
    CHECK_EQ(cvs.graphics.num_inputs, 0u);
    CHECK_EQ(cvs.graphics.n_buffers, 0u);
    CHECK_EQ(cvs.graphics.user_sgprs, 0u);
    CHECK_EQ(cvs.graphics.vs_param_exports, 0u);
    CHECK_EQ(cvs.graphics.vs_has_attr_ring, 0u);
    CHECK(cvs.graphics.spi_shader_pos_format != 0u);
    CHECK(sizeof bvs.data > 0u);
    CHECK_EQ(bvs.data[NVMTL_AIR_NVSC_OFF_LAYOUT_VALID], 1u);
    CHECK_EQ(bps.data[NVMTL_AIR_NVSC_OFF_LAYOUT_VALID], 1u);
    CHECK_EQ(bvs.data[NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS], 1u);
    CHECK_EQ(cps.graphics.stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(cps.graphics.num_outputs, 1u);
    CHECK_EQ(cps.graphics.n_buffers, 0u);
    CHECK_EQ(cps.graphics.user_sgprs, 0u);
    CHECK_EQ(cps.graphics.spi_shader_col_format, 4u);
    CHECK_EQ(cps.graphics.cb_shader_mask, 0xFu);
    CHECK_EQ(cps.graphics.db_shader_control & 0x30u, 0x10u);
    CHECK_EQ(cpsb.graphics.n_buffers, 1u);
    CHECK_EQ(cpsb.graphics.user_sgprs, 2u);
    CHECK_EQ(cpsb.graphics.n_arg_slots, 1u);
    CHECK_EQ(cpsb.graphics.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(cpsb.graphics.arg_slots[0].index, 0u);
    CHECK_EQ(cpsb.graphics.arg_slots[0].offset, 0u);
    CHECK_EQ(cpsb.graphics.arg_slots[0].size, 2u);
    /* Serialized buffer binding resolved from stage metadata is Metal index 2. */
    uint32_t bind0 = 0u;
    memcpy(&bind0, bpsb.data + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 4u);
    CHECK_EQ(bind0, 2u);
    uint32_t bsize = 0u, balign = 0u, baccess = 0u, bflags = 0u;
    memcpy(&baccess, bpsb.data + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 4u);
    memcpy(&bsize, bpsb.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 4u);
    memcpy(&balign, bpsb.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 4u);
    memcpy(&bflags, bpsb.data + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, 4u);
    CHECK_EQ(baccess, NVMTL_AIR_NVSC_ACCESS_READ);
    CHECK_EQ(bsize, 16u);
    CHECK_EQ(balign, 16u);
    CHECK_EQ(bflags, NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);

    /* Parse real compiled VS/PS pair into strict render pipeline. */
    nvmtl_air_render_pipeline_t *rp = NULL;
    char e[256]; e[0] = 0;
    CHECK_EQ(nvmtl_air_render_pipeline_create(bvs.data, bvs.len, bps.data, bps.len,
                                              &rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK(rp != NULL);
    nvmtl_air_render_pipeline_info_t rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    CHECK_EQ(nvmtl_air_render_pipeline_info(rp, &rinfo), NVMTL_AIR_RENDER_OK);
    CHECK_STR(rinfo.vs.entry_name, "item325_vs_const");
    CHECK_STR(rinfo.ps.entry_name, "item325_ps_const");
    CHECK_EQ(rinfo.vs.isa_bytes, cvs.graphics.isa_bytes);
    CHECK_EQ(rinfo.ps.isa_bytes, cps.graphics.isa_bytes);
    CHECK_EQ(rinfo.vs.isa_fnv1a64, fnv1a(cvs.graphics.isa, cvs.graphics.isa_bytes));
    CHECK_EQ(rinfo.ps.isa_fnv1a64, fnv1a(cps.graphics.isa, cps.graphics.isa_bytes));
    CHECK_EQ(rinfo.vs.rsrc1, cvs.graphics.rsrc1);
    CHECK_EQ(rinfo.vs.rsrc2, cvs.graphics.rsrc2);
    CHECK_EQ(rinfo.vs.rsrc3, cvs.graphics.rsrc3);
    CHECK_EQ(rinfo.vs.rsrc4, cvs.graphics.rsrc4);
    CHECK_EQ(rinfo.ps.rsrc1, cps.graphics.rsrc1);
    CHECK_EQ(rinfo.ps.rsrc2, cps.graphics.rsrc2);
    CHECK_EQ(rinfo.ps.rsrc3, cps.graphics.rsrc3);
    CHECK_EQ(rinfo.ps.rsrc4, cps.graphics.rsrc4);
    CHECK_EQ(rinfo.has_fragment_buffer, 0u);

    /* Capture constant VS/PS pair, DONT_CARE target, and validate PM4 package. */
    nvmtl_air_render_capture_t *c = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t rec;
    CHECK_EQ(nvmtl_air_render_capture_draw_record(c, 0u, &rec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(rec.g1_draws_emitted, 1u);
    CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
    CHECK(rec.pm4_dwords > 0u);
    CHECK_EQ(rec.pipeline.vs.isa_fnv1a64, rinfo.vs.isa_fnv1a64);
    CHECK_EQ(rec.pipeline.ps.isa_fnv1a64, rinfo.ps.isa_fnv1a64);
    printf("EVIDENCE item325_const vs_isa=%u vs_fnv=%016llx ps_isa=%u ps_fnv=%016llx "
           "vs_rsrc1=%08x ps_rsrc1=%08x pos_fmt=%u col_fmt=%u cb_mask=%u "
           "user_sgprs=%u binding=%u pm4_dwords=%u attr_ring=%u clear_quad=%u\n",
           rinfo.vs.isa_bytes, (unsigned long long)rinfo.vs.isa_fnv1a64,
           rinfo.ps.isa_bytes, (unsigned long long)rinfo.ps.isa_fnv1a64,
           rinfo.vs.rsrc1, rinfo.ps.rsrc1, rinfo.vs.spi_shader_pos_format,
           rinfo.ps.spi_shader_col_format, rinfo.ps.cb_shader_mask,
           rinfo.ps.user_sgprs, 0u, rec.pm4_dwords,
           rec.g1_emitted_attr_ring, rec.g1_emitted_clear_quad);
    /* Clear action package prep with the real shaders as well. */
    nvmtl_air_render_capture_t *cc = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cc, 0x11u, 0x610000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    float cl[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(cc, 0x11u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_RGBA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_CLEAR,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 cl, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(cc, rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(cc, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(cc, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t crec;
    CHECK_EQ(nvmtl_air_render_capture_draw_record(cc, 0u, &crec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(crec.g1_emitted_clear_quad, 1u);
    CHECK(crec.pm4_dwords > rec.pm4_dwords);
    printf("EVIDENCE item325_clear pm4_dwords=%u attr_ring=%u clear_quad=%u draws=%u\n",
           crec.pm4_dwords, crec.g1_emitted_attr_ring, crec.g1_emitted_clear_quad,
           crec.g1_draws_emitted);
    nvmtl_air_render_capture_destroy(cc);
    nvmtl_air_render_capture_destroy(c);
    nvmtl_air_render_pipeline_destroy(rp);

    /* Real PS buffer binding: Metal binding 2, USER_DATA[0:1] BDA = base+offset. */
    CHECK_EQ(nvmtl_air_render_pipeline_create(bvs.data, bvs.len, bpsb.data, bpsb.len,
                                              &rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK(rp != NULL);
    CHECK_EQ(nvmtl_air_render_pipeline_info(rp, &rinfo), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(rinfo.has_fragment_buffer, 1u);
    CHECK_EQ(rinfo.fragment_buffer_binding, 2u);
    CHECK_EQ(rinfo.ps.isa_fnv1a64, fnv1a(cpsb.graphics.isa, cpsb.graphics.isa_bytes));
    nvmtl_air_render_capture_t *cb = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&cb, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cb, 0x10u, 0x600000000000ull, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(cb, 0x30u, 0x620000000000ull, 256u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(cb, 0x10u, 64u, 32u, 256u,
                                                 NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                 NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                 NVMTL_AIR_RENDER_STORE_STORE,
                                                 clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(cb, rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(cb, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                  2u, 0x30u, 16u, 256u, e, sizeof e),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_draw(cb, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                          e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_end(cb, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(cb, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t brec;
    CHECK_EQ(nvmtl_air_render_capture_draw_record(cb, 0u, &brec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(brec.fragment_buffer_count, 1u);
    CHECK_EQ(brec.fragment_binding[0], 2u);
    CHECK_EQ(brec.fragment_base[0], 0x620000000000ull);
    CHECK_EQ(brec.fragment_offset[0], 16u);
    CHECK_EQ(brec.fragment_required[0], 16u);
    printf("EVIDENCE item325_psbuf ps_isa=%u ps_fnv=%016llx user_sgprs=%u "
           "binding=%u size=%u align=%u pm4_dwords=%u\n",
           rinfo.ps.isa_bytes, (unsigned long long)rinfo.ps.isa_fnv1a64,
           rinfo.ps.user_sgprs, rinfo.fragment_buffer_binding,
           rinfo.fragment_buffer_type_size, rinfo.fragment_buffer_type_align,
           brec.pm4_dwords);
    nvmtl_air_render_capture_destroy(cb);
    nvmtl_air_render_pipeline_destroy(rp);

    /* Negative stage/entry compile at the real frontend/gateway boundary. */
    {
        nvmtl_air_strict_compile_result_t badcr;
        char d[PATH_MAX];
        case_dir(root, "real_wrong_stage", d, sizeof d);
        set_frontend_env(dylib);
        int rc = nvmtl_air_strict_compile_expected(ps.data, ps.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                   "item325_ps_const", d, 0u, &badcr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
        rc = nvmtl_air_strict_compile_expected(vs.data, vs.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "wrong_entry", d, 0u, &badcr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
    }
    nvmtl_air_strict_compile_result_free(&cvs);
    nvmtl_air_strict_compile_result_free(&cps);
    nvmtl_air_strict_compile_result_free(&cpsb);
    nvmtl_air_nir_loader_reset();
    (void)root;
}
#endif /* !ITEM325_NO_FRONTEND */

int main(int argc, char **argv)
{
    const char *root = argc > 1 ? argv[1] : "/tmp/item325-root";
    const char *dylib = argc > 2 ? argv[2] : NULL;
    (void)root;
    test_accepted_synthetic();
    test_pipeline_negatives();
    test_capture_negatives();
    test_retention_lifetime();
#ifndef ITEM325_NO_FRONTEND
    if (!dylib || !dylib[0]) {
        printf("test_item325_air_render_capture: SKIP real Mesa frontend compile "
               "(no built libnullarc_air_nir.dylib passed; hermetic NVSC tests still ran)\n");
    } else {
        test_real_mesa(root, dylib);
    }
#else
    (void)dylib;
#endif
    if (g_failures) {
        fprintf(stderr, "test_item325_air_render_capture: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item325_air_render_capture: OK (%d checks; strictly CPU-only, hand-authored bitcode fixtures)\n",
           g_checks);
    return 0;
}
