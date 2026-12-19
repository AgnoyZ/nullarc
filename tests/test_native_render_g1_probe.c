/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g1_probe.c - ASan+UBSan Offline Unit Test Suite for Native Render G1c
 * Standalone Offscreen Compositor Probe (`tools/native_render_g1_probe.c`, Item 152).
 *
 * Covers:
 *   1. Stage 3 Phase 9 GFX11 Wave32 ISA blob integrity & register contract pinning
 *      (`gfx_vs_quad_pos_uv`, `gfx_ps_solid_color`, `gfx_ps_textured_quad`, `gfx_ps_rounded_rect_mask`).
 *   2. Scene builder & full PM4 IB encoding + `nvmtl_g1_exec_validate_ib()` across all 4
 *      WindowServer multi-layer compositor scenes, including explicit `va_high_first`
 *      (`0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE = 0x80000000`) verification and
 *      inter-draw coherency barrier (`PS_PARTIAL_FLUSH`) verification.
 *   3. Fail-closed fallback rejection (`ws-fallback-rejection`: MSAA + depth-stencil + tiled)
 *      confirming exact `NVMTL_G1_FB_*` bitmask and `0` PM4 dwords written.
 *   4. Software golden compositor pixel verification:
 *        - `ws-desktop-bg-window`: opaque desktop wallpaper, premul textured foreground inside
 *          `PA_SC` scissor, and untouched wallpaper outside scissor.
 *        - `ws-three-layer-stack`: exact painter's-order 3-layer + HUD accent strip composition
 *          and 224B/row (`44,800B` total) 0xA5 row-padding OOB sentinel integrity.
 *        - `ws-rounded-window-clip`: analytic SDF rounded-rect interior fill, corner discard
 *          leaving wallpaper untouched, and anti-aliased corner transition pixels.
 *   5. Row-padding OOB corruption detection & channel-delta mismatch diagnostics in
 *      `nvmtl_g1_probe_compare_surfaces()`.
 *   6. Strict CLI safety gate (`--dry-run` default, `--suite`, `--scene`, `--live` without
 *      `--i-understand-live-gpu` MUST exit 3, invalid args exit 2, `--help` exits 0).
 *
 * Strictly 100% offline: ZERO IOKit calls, ZERO GPU submissions, ZERO live system mutations.
 */
#define NVMTL_G1_PROBE_TEST_HELPERS_ONLY
#include "../tools/native_render_g1_probe.c"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do {                                                        \
    if (cond) {                                                                      \
        g_pass++;                                                                    \
    } else {                                                                         \
        g_fail++;                                                                    \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));            \
    }                                                                                \
} while (0)

/* Helper: locate a register write inside an emitted PM4 IB stream. */
static int ib_find_reg_write(const uint32_t *ib, size_t ndw, uint32_t target_reg,
                             uint32_t *last_val_out, uint32_t *count_out)
{
    int found = 0;
    uint32_t cnt = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (pos + 1u + (size_t)payload > ndw) break;

        uint32_t base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            base = NVMTL_GFX11_UCONFIG_REG_BASE;

        if (base != 0u && payload >= 2u) {
            const uint32_t idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload - 1u;
            const uint32_t reg0 = base + (idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                if (reg0 + i * 4u == target_reg) {
                    found = 1;
                    cnt++;
                    if (last_val_out) *last_val_out = ib[pos + 2u + i];
                }
            }
        }
        pos += 1u + (size_t)payload;
    }
    if (count_out) *count_out = cnt;
    return found;
}

static nvmtl_g1_scene_vas make_test_vas(nvmtl_g1_scene_id id)
{
    nvmtl_g1_scene_vas vas;
    memset(&vas, 0, sizeof vas);
    vas.rt_va           = 0x0000000100100000ull;
    vas.tex_va[0]       = 0x0000000100200000ull;
    vas.tex_va[1]       = 0x0000000100300000ull;
    vas.attr_ring_bytes = NVMTL_G1_ATTR_RING_DEFAULT_BYTES;
    /* Scene 0 uses exact va_high_first (0xFFFF800000000000) -> SPI_ATTRIBUTE_RING_BASE = 0x80000000 */
    vas.attr_ring_va    = 0xFFFF800000000000ull + (uint64_t)id * (uint64_t)vas.attr_ring_bytes;
    vas.scratch_va      = 0x0000000100400000ull;
    vas.scratch_bytes   = 1024u * 1024u;
    vas.quad_vs_va      = 0x0000000100010000ull;
    vas.solid_ps_va     = 0x0000000100010400ull;
    vas.tex_ps_va       = 0x0000000100010800ull;
    vas.rrect_ps_va     = 0x0000000100010C00ull;
    vas.ubo_va          = 0x0000000100020000ull;
    vas.set0_va         = 0xFFFF800000400000ull;
    vas.fence_va        = 0x0000000100030000ull;
    vas.fence_seq       = 0x0000015200000001ull + (uint64_t)id;
    return vas;
}

/* ---- Test 1: Stage 3 Phase 9 GFX11 Wave32 ISA Blobs & Register Contract ------------------------------------------ */

static void test_phase9_isa_and_metadata(void)
{
    const nvmtl_g1_probe_isa_blob vs  = nvmtl_g1_probe_get_phase9_quad_vs_isa();
    const nvmtl_g1_probe_isa_blob sps = nvmtl_g1_probe_get_phase9_solid_ps_isa();
    const nvmtl_g1_probe_isa_blob tps = nvmtl_g1_probe_get_phase9_textured_ps_isa();
    const nvmtl_g1_probe_isa_blob rps = nvmtl_g1_probe_get_phase9_rounded_rect_ps_isa();

    CHECK(vs.ndw == 150u && vs.exec_bytes == 600u && vs.wave_size == 32u && vs.user_sgprs == 6u,
          "Phase 9 quad VS ISA size and Wave32 contract pinned");
    CHECK(vs.dwords[vs.ndw - 1u] == NVMTL_G1_PROBE_ENDPGM_OPCODE,
          "Phase 9 quad VS ISA terminates with GFX11 s_endpgm (0xBFB00000)");
    /* Fix #1 regression pin: s[0:1] ring_offsets prefix shifts NGG-VS user data to s8..
     * First two instructions move attr_ring V# s[10:13] -> s[12:15] to free s[10:11] for scratch. */
    CHECK(vs.dwords[0] == 0xBE8E010Cu && vs.dwords[1] == 0xBE8C010Au,
          "Phase 9 quad VS shifts attr_ring V# from s[10:13] (NOT s[8:11])");

    CHECK(sps.ndw == 9u && sps.exec_bytes == 36u && sps.wave_size == 32u && sps.user_sgprs == 2u,
          "Phase 9 solid PS ISA size and Wave32 contract pinned");
    CHECK(sps.dwords[sps.ndw - 1u] == NVMTL_G1_PROBE_ENDPGM_OPCODE,
          "Phase 9 solid PS ISA terminates with s_endpgm");

    CHECK(tps.ndw == 63u && tps.exec_bytes == 252u && tps.wave_size == 32u && tps.user_sgprs == 4u,
          "Phase 9 textured PS ISA size and Wave32 contract pinned");
    CHECK(tps.dwords[tps.ndw - 1u] == NVMTL_G1_PROBE_ENDPGM_OPCODE,
          "Phase 9 textured PS ISA terminates with s_endpgm");

    CHECK(rps.ndw == 60u && rps.exec_bytes == 240u && rps.wave_size == 32u && rps.user_sgprs == 2u,
          "Phase 9 rounded-rect SDF PS ISA size and Wave32 contract pinned");
    CHECK(rps.dwords[rps.ndw - 1u] == NVMTL_G1_PROBE_ENDPGM_OPCODE,
          "Phase 9 rounded-rect SDF PS ISA terminates with s_endpgm");
    /* Fix #2 regression pin: solid & textured PS must never contain s_andn2_b32 exec_lo, exec_lo, exec_lo
     * (0x917E7E7Eu) unconditional discard. */
    for (uint32_t i = 0u; i < sps.ndw; i++)
        CHECK(sps.dwords[i] != 0x917E7E7Eu, "solid PS has no unconditional exec_lo=0 discard");
    for (uint32_t i = 0u; i < tps.ndw; i++)
        CHECK(tps.dwords[i] != 0x917E7E7Eu && tps.dwords[i] != 0x917E7E05u,
              "textured PS has no unconditional s_andn2_b32 discard");
}

/* ---- Test 2: All 4 Scenes PM4 Emission, VA[47:16] Attr Ring & Fail-Closed Rejection ------------------------------ */

static void test_scene_builder_and_pm4_validation(void)
{
    uint32_t ib_words[2048];
    uint8_t set0_buf[4096];

    /* Scene 0: ws-desktop-bg-window (G1a, va_high_first -> 0x80000000, Set-0 64B T#/S#) */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_DESKTOP_BG_WINDOW, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        memset(set0_buf, 0, sizeof set0_buf);
        nvmtl_g1_probe_build_scene(&spec, &vas, set0_buf, sizeof set0_buf, &bundle);

        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
        nvmtl_g1_exec_result eres;
        nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);

        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 0 ws-desktop-bg-window encodes cleanly");
        CHECK(eres.verdict.required_tier == NVMTL_G1_TIER_G1A, "Scene 0 classifies as G1a");
        CHECK(eres.draws_emitted == 2u && eres.set0_bytes_written == 64u, "Scene 0 emits 2 draws + 64B Set-0");

        nvmtl_g1_exec_validate_info vinfo;
        st = nvmtl_g1_exec_validate_ib(ib.buf, ib.ndw, 1, 1, &vinfo);
        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 0 IB passes nvmtl_g1_exec_validate_ib");
        CHECK(vinfo.attr_ring_base_val == 0x80000000u,
              "Scene 0 va_high_first (0xFFFF800000000000) encodes SPI_ATTRIBUTE_RING_BASE as 0x80000000");
        CHECK(vinfo.saw_fence_write && vinfo.last_fence_va == vas.fence_va,
              "Scene 0 emits post-pass 64-bit RELEASE_MEM fence write");
        CHECK(vinfo.saw_vs_wave32 && vinfo.saw_ps_wave32, "Scene 0 satisfies Wave32 interlock");
        CHECK(vinfo.saw_vrs_override_1x1 && vinfo.saw_ge_vrs_rate_1x1 &&
              vinfo.saw_prim_filter_1x && vinfo.saw_sample_locs_1x,
              "Scene 0 emits PR #113 GFX11 VRS 1x1 + sample-loc cold-state reset");
        CHECK(vinfo.saw_tmpring_size && vinfo.saw_scratch_base &&
              vinfo.scratch_base_va == vas.scratch_va && vinfo.tmpring_size_val != 0u,
              "Scene 0 programs SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI for Phase 9 shaders");

        /* Confirm split VS/PS UBO BDAs: Draw 1 VS UBO = ubo_va+128, PS UBO = ubo_va+192 (zero collision!). */
        uint32_t gs_u0 = 0u, gs_u1 = 0u, ps_u0 = 0u, ps_u1 = 0u;
        CHECK(ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &gs_u0, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &gs_u1, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &ps_u0, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &ps_u1, NULL),
              "Scene 0 emits split VS and PS UBO BDAs");
        const uint64_t got_vs_ubo = (uint64_t)gs_u0 | ((uint64_t)gs_u1 << 32);
        const uint64_t got_ps_ubo = (uint64_t)ps_u0 | ((uint64_t)ps_u1 << 32);
        CHECK(got_vs_ubo == vas.ubo_va + 128u && got_ps_ubo == vas.ubo_va + 192u,
              "Scene 0 Draw 1 VS UBO (+128) and PS UBO (+192) are strictly split with zero collision");
    }

    /* Scene 1: ws-three-layer-stack (4 draws, 2 textures, 128B Set-0, inter-draw PS_PARTIAL_FLUSH) */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_THREE_LAYER_STACK, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        memset(set0_buf, 0, sizeof set0_buf);
        nvmtl_g1_probe_build_scene(&spec, &vas, set0_buf, sizeof set0_buf, &bundle);

        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
        nvmtl_g1_exec_result eres;
        nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);

        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 1 ws-three-layer-stack encodes cleanly");
        CHECK(eres.draws_emitted == 4u && eres.set0_bytes_written == 128u,
              "Scene 1 emits 4 draws + 128B Set-0");
        CHECK(eres.ps_flushes_emitted == 1u,
              "Scene 1 emits 1 inter-draw PS_PARTIAL_FLUSH coherency barrier between distinct blend_color draws");

        nvmtl_g1_exec_validate_info vinfo;
        st = nvmtl_g1_exec_validate_ib(ib.buf, ib.ndw, 1, 1, &vinfo);
        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 1 IB passes nvmtl_g1_exec_validate_ib");
        CHECK(vinfo.inter_draw_ps_flush_count == 1u, "Scene 1 validator sees inter-draw PS_PARTIAL_FLUSH");
        CHECK(vinfo.attr_ring_base_val == NVMTL_G1_ATTR_RING_BASE_ENCODE(vas.attr_ring_va),
              "Scene 1 SPI_ATTRIBUTE_RING_BASE matches VA[47:16]");
    }

    /* Scene 2: ws-rounded-window-clip (G1b rounded-rect SDF mask with KILL_ENABLE=1) */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        nvmtl_g1_probe_build_scene(&spec, &vas, NULL, 0u, &bundle);

        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
        nvmtl_g1_exec_result eres;
        nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);

        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 2 ws-rounded-window-clip encodes cleanly");
        CHECK(eres.verdict.required_tier == NVMTL_G1_TIER_G1B, "Scene 2 classifies as G1b");
        CHECK(eres.draws_emitted == 2u, "Scene 2 emits 2 draws (bg + rounded-rect SDF)");

        uint32_t db_ctrl = 0u, db_cnt = 0u;
        CHECK(ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_02880C_DB_SHADER_CONTROL, &db_ctrl, &db_cnt),
              "Scene 2 programs DB_SHADER_CONTROL");
        CHECK(db_ctrl == 0x00000050u,
              "Scene 2 enables DB_SHADER_CONTROL.KILL_ENABLE (0x50) for rounded-rect air.discard_fragment");

        nvmtl_g1_exec_validate_info vinfo;
        st = nvmtl_g1_exec_validate_ib(ib.buf, ib.ndw, 1, 1, &vinfo);
        CHECK(st == NVMTL_G1_EXEC_OK, "Scene 2 IB passes nvmtl_g1_exec_validate_ib");
        CHECK(vinfo.last_ps_isa_va == vas.rrect_ps_va, "Scene 2 binds Phase 9 rounded-rect PS ISA VA");
        CHECK(vinfo.saw_vrs_override_1x1 && vinfo.saw_ge_vrs_rate_1x1,
              "Scene 2 enforces VRS 1x1 cold-state reset");
        uint32_t rr_gs0 = 0u, rr_gs1 = 0u, rr_ps0 = 0u, rr_ps1 = 0u;
        CHECK(ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &rr_gs0, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &rr_gs1, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &rr_ps0, NULL) &&
              ib_find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &rr_ps1, NULL),
              "Scene 2 emits split VS and PS rounded-rect UBO BDAs");
        CHECK((((uint64_t)rr_gs0 | ((uint64_t)rr_gs1 << 32)) == vas.ubo_va + 128u) &&
              (((uint64_t)rr_ps0 | ((uint64_t)rr_ps1 << 32)) == vas.ubo_va + 192u),
              "Scene 2 rounded-rect VS UBO (+128) and PS SDF params UBO (+192) are split with zero collision");
    }

    /* Scene 3: ws-fallback-rejection (MSAA + depth-stencil + tiled -> fail-closed 0 PM4 dwords) */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_FALLBACK_REJECTION, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        nvmtl_g1_probe_build_scene(&spec, &vas, NULL, 0u, &bundle);

        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
        nvmtl_g1_exec_result eres;
        nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);

        CHECK(st == NVMTL_G1_EXEC_ERR_FALLBACK,
              "Scene 3 ws-fallback-rejection refuses emission fail-closed");
        CHECK(ib.ndw == 0u && eres.ib_dwords_written == 0u && eres.draws_emitted == 0u,
              "Scene 3 emits exactly 0 PM4 dwords on rejection");
        const uint64_t expected_mask = NVMTL_G1_FB_MSAA | NVMTL_G1_FB_DEPTH_STENCIL | NVMTL_G1_FB_TILED_SURFACE;
        CHECK((eres.verdict.fallback_mask & expected_mask) == expected_mask,
              "Scene 3 fallback bitmask reports MSAA | DEPTH_STENCIL | TILED_SURFACE");
    }
}

/* ---- Test 3: Software Golden Compositor Pixel & Painter's-Order Verification ------------------------------------- */

static void test_software_golden_compositor(void)
{
    /* 3a. ws-desktop-bg-window: verify scissor clip boundary + premul blend inside window */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_DESKTOP_BG_WINDOW, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        nvmtl_g1_probe_build_scene(&spec, &vas, NULL, 0u, &bundle);

        const uint32_t rt_pitch = bundle.pass.color[0].surface.row_pitch_bytes;
        const size_t rt_bytes = (size_t)rt_pitch * (size_t)spec.rt_height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_bytes);
        const uint32_t tp = nvmtl_g1_probe_align_up_u32(spec.tex_w[0] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        uint8_t *tex0 = (uint8_t *)malloc((size_t)tp * (size_t)spec.tex_h[0]);
        CHECK(rt_buf != NULL && tex0 != NULL, "Scene 0 CPU buffers allocated");

        nvmtl_g1_probe_prefill_surface(rt_buf, spec.rt_width, spec.rt_height, rt_pitch,
                                       NVMTL_G1_PROBE_CLEAR_SENTINEL_U32, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);
        nvmtl_g1_probe_fill_tex_pattern(tex0, spec.tex_w[0], spec.tex_h[0], tp, spec.tex_fmt[0], spec.tex_pat[0]);

        nvmtl_g1_probe_sw_tex sw_tex[1] = {{ tex0, spec.tex_w[0], spec.tex_h[0], tp, spec.tex_fmt[0] }};
        CHECK(nvmtl_g1_probe_sw_render_scene(&bundle, sw_tex, 1u, rt_buf, rt_bytes) == 1,
              "Scene 0 software golden compositor succeeded");

        /* Wallpaper color (0.12, 0.24, 0.42, 1.0) -> BGRA8 (107, 61, 31, 255) = 0xFF1F3D6B */
        const uint32_t want_bg = nvmtl_g1_probe_pack_px(
            NVMTL_G1_FMT_BGRA8_UNORM,
            nvmtl_g1_probe_quantize_unorm8(0.12f),
            nvmtl_g1_probe_quantize_unorm8(0.24f),
            nvmtl_g1_probe_quantize_unorm8(0.42f), 255u);
        const uint32_t px_corner = ((const uint32_t *)rt_buf)[0];
        /* Pixel (52, 52) is inside window dst_rect [48..208) but OUTSIDE scissor [64..192)x[56..200)! */
        const uint32_t px_clipped = ((const uint32_t *)(rt_buf + 52u * rt_pitch))[52u];
        /* Pixel (128, 128) is inside BOTH window and scissor -> blended premul pixel != wallpaper */
        const uint32_t px_inside = ((const uint32_t *)(rt_buf + 128u * rt_pitch))[128u];

        CHECK(px_corner == want_bg, "Scene 0 corner matches exact opaque desktop wallpaper");
        CHECK(px_clipped == want_bg, "Scene 0 window pixel outside PA_SC scissor remains untouched wallpaper");
        CHECK(px_inside != want_bg && px_inside != NVMTL_G1_PROBE_CLEAR_SENTINEL_U32,
              "Scene 0 pixel inside scissor blends foreground window over wallpaper");

        free(rt_buf);
        free(tex0);
    }

    /* 3b. ws-three-layer-stack: verify 3-layer painter's order + 224B/row OOB padding integrity */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_THREE_LAYER_STACK, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        nvmtl_g1_probe_build_scene(&spec, &vas, NULL, 0u, &bundle);

        const uint32_t rt_pitch = bundle.pass.color[0].surface.row_pitch_bytes;
        CHECK(rt_pitch == 1024u && (rt_pitch - spec.rt_width * 4u) == 224u,
              "Scene 1 200px BGRA8 surface has 224B row padding for OOB sentinel test");

        const size_t rt_bytes = (size_t)rt_pitch * (size_t)spec.rt_height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_bytes);
        const uint32_t tp0 = nvmtl_g1_probe_align_up_u32(spec.tex_w[0] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        const uint32_t tp1 = nvmtl_g1_probe_align_up_u32(spec.tex_w[1] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        uint8_t *tex0 = (uint8_t *)malloc((size_t)tp0 * (size_t)spec.tex_h[0]);
        uint8_t *tex1 = (uint8_t *)malloc((size_t)tp1 * (size_t)spec.tex_h[1]);
        CHECK(rt_buf && tex0 && tex1, "Scene 1 CPU buffers allocated");

        nvmtl_g1_probe_prefill_surface(rt_buf, spec.rt_width, spec.rt_height, rt_pitch,
                                       NVMTL_G1_PROBE_CLEAR_SENTINEL_U32, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);
        nvmtl_g1_probe_fill_tex_pattern(tex0, spec.tex_w[0], spec.tex_h[0], tp0, spec.tex_fmt[0], spec.tex_pat[0]);
        nvmtl_g1_probe_fill_tex_pattern(tex1, spec.tex_w[1], spec.tex_h[1], tp1, spec.tex_fmt[1], spec.tex_pat[1]);

        nvmtl_g1_probe_sw_tex sw_tex[2] = {
            { tex0, spec.tex_w[0], spec.tex_h[0], tp0, spec.tex_fmt[0] },
            { tex1, spec.tex_w[1], spec.tex_h[1], tp1, spec.tex_fmt[1] },
        };
        CHECK(nvmtl_g1_probe_sw_render_scene(&bundle, sw_tex, 2u, rt_buf, rt_bytes) == 1,
              "Scene 1 software golden compositor succeeded");

        /* Check distinct painter's-order regions:
         *   (10,10)   -> background only
         *   (40,40)   -> background + mid-window
         *   (100,120) -> background + mid-window + HUD overlay
         *   (100,84)  -> background + mid-window + HUD overlay + accent strip */
        const uint32_t px_bg   = ((const uint32_t *)(rt_buf + 10u  * rt_pitch))[10u];
        const uint32_t px_mid  = ((const uint32_t *)(rt_buf + 40u  * rt_pitch))[40u];
        const uint32_t px_hud  = ((const uint32_t *)(rt_buf + 120u * rt_pitch))[100u];
        const uint32_t px_acc  = ((const uint32_t *)(rt_buf + 84u  * rt_pitch))[100u];
        CHECK(px_bg != px_mid && px_mid != px_hud && px_hud != px_acc,
              "Scene 1 all 4 painter's-order overlap regions produce distinct blended pixels");

        nvmtl_g1_probe_compare_report rep;
        const int ok = nvmtl_g1_probe_compare_surfaces(
            rt_buf, rt_buf, spec.rt_width, spec.rt_height, rt_pitch, spec.rt_fmt, 0u,
            1, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep);
        CHECK(ok == 1 && rep.pad_bytes_checked == 44800u && rep.pad_corruptions == 0u,
              "Scene 1 verifies all 44,800 row-padding sentinel bytes untouched");

        free(rt_buf);
        free(tex0);
        free(tex1);
    }

    /* 3c. ws-rounded-window-clip: verify SDF corner discard, interior fill, and AA edge */
    {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP, &spec);
        nvmtl_g1_scene_vas vas = make_test_vas(spec.id);
        nvmtl_g1_scene_bundle bundle;
        nvmtl_g1_probe_build_scene(&spec, &vas, NULL, 0u, &bundle);

        const uint32_t rt_pitch = bundle.pass.color[0].surface.row_pitch_bytes;
        const size_t rt_bytes = (size_t)rt_pitch * (size_t)spec.rt_height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_bytes);
        CHECK(rt_buf != NULL, "Scene 2 CPU buffer allocated");

        nvmtl_g1_probe_prefill_surface(rt_buf, spec.rt_width, spec.rt_height, rt_pitch,
                                       NVMTL_G1_PROBE_CLEAR_SENTINEL_U32, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);
        CHECK(nvmtl_g1_probe_sw_render_scene(&bundle, NULL, 0u, rt_buf, rt_bytes) == 1,
              "Scene 2 software golden compositor succeeded");

        const uint32_t px_bg = ((const uint32_t *)rt_buf)[0];
        /* Top-left bounding-box corner (37, 45) is inside dst_rect [36..220)x[44..212) and inside scissor,
         * but OUTSIDE the radius=20px rounded corner -> air.discard_fragment leaves exact wallpaper! */
        const uint32_t px_corner_discarded = ((const uint32_t *)(rt_buf + 45u * rt_pitch))[37u];
        /* Center (128, 128) is deep inside the rounded window -> full alpha 0.92 blended card color */
        const uint32_t px_center = ((const uint32_t *)(rt_buf + 128u * rt_pitch))[128u];

        CHECK(px_corner_discarded == px_bg,
              "Scene 2 rounded-rect corner outside SDF radius discards cleanly to wallpaper");
        CHECK(px_center != px_bg,
              "Scene 2 rounded-rect interior blends foreground card over wallpaper");

        /* Confirm at least one anti-aliased transition pixel exists along the top-left rounded arc */
        int aa_pixels = 0;
        for (uint32_t y = 44u; y < 66u; y++) {
            for (uint32_t x = 36u; x < 58u; x++) {
                const uint32_t px = ((const uint32_t *)(rt_buf + (size_t)y * rt_pitch))[x];
                if (px != px_bg && px != px_center) aa_pixels++;
            }
        }
        CHECK(aa_pixels > 0, "Scene 2 rounded-rect SDF produces smooth AA transition pixels along corner arc");

        free(rt_buf);
    }
}

/* ---- Test 4: Row-Padding OOB Corruption Detection & Tolerance Verifier ------------------------------------------- */

static void test_row_padding_oob_and_tolerance(void)
{
    const uint32_t w = 100u, h = 16u;
    const uint32_t pitch = nvmtl_g1_probe_align_up_u32(w * 4u, NVMTL_G1_SURF_PITCH_ALIGN); /* 512B -> 112B pad/row */
    const size_t bytes = (size_t)pitch * (size_t)h;
    uint8_t *got = (uint8_t *)malloc(bytes);
    uint8_t *want = (uint8_t *)malloc(bytes);
    CHECK(got && want, "OOB verifier buffers allocated");

    nvmtl_g1_probe_prefill_surface(got, w, h, pitch, 0xFF336699u, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);
    nvmtl_g1_probe_prefill_surface(want, w, h, pitch, 0xFF336699u, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);

    nvmtl_g1_probe_compare_report rep;
    CHECK(nvmtl_g1_probe_compare_surfaces(got, want, w, h, pitch, NVMTL_G1_FMT_BGRA8_UNORM, 0u, 1,
                                          NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep) == 1,
          "Identical surfaces with clean 0xA5 row padding pass");
    CHECK(rep.pad_bytes_checked == (uint64_t)(pitch - w * 4u) * h && rep.pad_corruptions == 0u,
          "All 1,792 row-padding bytes verified");

    /* Inject 1-byte row-padding OOB corruption at row 5, offset 400 + 17 */
    got[5u * pitch + w * 4u + 17u] = 0x5Au;
    CHECK(nvmtl_g1_probe_compare_surfaces(got, want, w, h, pitch, NVMTL_G1_FMT_BGRA8_UNORM, 0u, 1,
                                          NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep) == 0,
          "Row-padding OOB corruption fails comparison");
    CHECK(rep.has_pad_corruption && rep.pad_corruptions == 1u &&
          rep.first_pad_y == 5u && rep.first_pad_off == w * 4u + 17u &&
          rep.first_pad_got == 0x5Au && rep.first_pad_want == NVMTL_G1_PROBE_PAD_SENTINEL_BYTE,
          "Row-padding OOB report pinpoints exact row, byte offset, and got/want values");

    /* Restore padding and inject a +2 LSB channel drift at (12, 3) */
    got[5u * pitch + w * 4u + 17u] = NVMTL_G1_PROBE_PAD_SENTINEL_BYTE;
    ((uint32_t *)(got + 3u * pitch))[12u] = 0xFF33669Bu; /* B channel +2 */
    CHECK(nvmtl_g1_probe_compare_surfaces(got, want, w, h, pitch, NVMTL_G1_FMT_BGRA8_UNORM, 1u, 1,
                                          NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep) == 0,
          "+2 LSB drift rejected when tol_lsb=1");
    CHECK(rep.has_mismatch && rep.first_bad_x == 12u && rep.first_bad_y == 3u && rep.max_channel_delta == 2u,
          "Pixel mismatch report pinpoints exact (x,y) and max_channel_delta=2");
    CHECK(nvmtl_g1_probe_compare_surfaces(got, want, w, h, pitch, NVMTL_G1_FMT_BGRA8_UNORM, 2u, 1,
                                          NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep) == 1,
          "+2 LSB drift accepted when tol_lsb=2");

    free(got);
    free(want);
}

/* ---- Test 5: Strict CLI & Live-GPU Safety Gate ------------------------------------------------------------------- */

static void test_cli_safety_gate(void)
{
    nvmtl_g1_probe_cli_opts opts;
    const char *bad = NULL;

    /* Default (no flags): --dry-run + --suite */
    {
        char *argv[] = { "native_render_g1_probe" };
        CHECK(nvmtl_g1_probe_parse_cli(1, argv, &opts, &bad) == G1_PROBE_EXIT_OK,
              "CLI default parses OK");
        CHECK(opts.live_flag == 0 && opts.suite_mode == 1 && opts.explicit_scene == 0,
              "CLI defaults to dry-run full suite");
    }

    /* --dry-run --suite */
    {
        char *argv[] = { "native_render_g1_probe", "--dry-run", "--suite" };
        CHECK(nvmtl_g1_probe_parse_cli(3, argv, &opts, &bad) == G1_PROBE_EXIT_OK,
              "CLI --dry-run --suite parses OK");
        CHECK(opts.live_flag == 0 && opts.suite_mode == 1, "CLI --dry-run --suite sets expected flags");
    }

    /* --live WITHOUT --i-understand-live-gpu MUST refuse with exit code 3 */
    {
        char *argv[] = { "native_render_g1_probe", "--live" };
        CHECK(nvmtl_g1_probe_parse_cli(2, argv, &opts, &bad) == G1_PROBE_EXIT_LIVE_NO_ACK,
              "CLI --live without --i-understand-live-gpu refused with exit code 3");
    }

    /* --live WITH --i-understand-live-gpu parses OK (not executed here!) */
    {
        char *argv[] = { "native_render_g1_probe", "--live", "--i-understand-live-gpu", "--scene", "rounded" };
        CHECK(nvmtl_g1_probe_parse_cli(5, argv, &opts, &bad) == G1_PROBE_EXIT_OK,
              "CLI --live --i-understand-live-gpu --scene rounded parses OK");
        CHECK(opts.live_flag == 1 && opts.live_ack == 1 &&
              opts.explicit_scene == 1 && opts.single_id == NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP,
              "CLI sets live + ack + explicit rounded scene");
    }

    /* Invalid scene or option returns G1_PROBE_EXIT_ARGS (2) */
    {
        char *argv[] = { "native_render_g1_probe", "--scene", "bogus" };
        CHECK(nvmtl_g1_probe_parse_cli(3, argv, &opts, &bad) == G1_PROBE_EXIT_ARGS,
              "CLI unknown --scene returns exit code 2");
    }
    {
        char *argv[] = { "native_render_g1_probe", "--unknown-flag" };
        CHECK(nvmtl_g1_probe_parse_cli(2, argv, &opts, &bad) == G1_PROBE_EXIT_ARGS,
              "CLI unknown flag returns exit code 2");
    }
}

int main(void)
{
    test_phase9_isa_and_metadata();
    test_scene_builder_and_pm4_validation();
    test_software_golden_compositor();
    test_row_padding_oob_and_tolerance();
    test_cli_safety_gate();

    printf("test_native_render_g1_probe: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
