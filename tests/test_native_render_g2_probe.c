/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g2_probe.c - ASan+UBSan Offline Unit Test Suite for Native Render G2 3D
 * Standalone Probe (`tools/native_render_g2_probe.c`, Item 161).
 *
 * Covers:
 *   1. Stage 3 3D GFX11 Wave32 ISA blob integrity & G2 descriptor metadata pinning
 *      (`gfx_vs_3d_vbo_color`, `gfx_ps_3d_vertex_color`, `gfx_ps_3d_mrt2_color`).
 *   2. Scene builder & full PM4 IB encoding + `nvmtl_g2_validate_ib()` across all 3 render scenes:
 *      - `va_high_first = 0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE = 0x80000000`,
 *      - dynamic `GE_PC_ALLOC` (`late_alloc=0` -> `OVERSUB_EN=0`, value 0),
 *      - split PWS flush `RELEASE_MEM` (w2..w7 == 0) -> PWS `ACQUIRE_MEM` -> separate
 *        non-PWS 64-bit EOP fence `RELEASE_MEM` packet ordering,
 *      - indexed `PKT3_DRAW_INDEX_2` (UINT16 + base_vertex=1 -> `GE_INDX_OFFSET=1`) and
 *        non-indexed `DRAW_INDEX_AUTO` x3,
 *      - D32F depth with GFX11 `SW_64KB_Z_X` (24), `ITERATE_256=1`, `LESS` depth test/write,
 *      - 2-RT MRT (`CB_TARGET_MASK/CB_SHADER_MASK=0xFF`, `SPI_SHADER_COL_FORMAT=0x44`).
 *   3. Software golden 3D rasterizer + depth test/write + MRT complement verification,
 *      including negative/corruption detection in `nvmtl_g2_probe_check_golden()`.
 *   4. Hardware BGRA8 readback vs software RGBA comparison & tolerance diagnostics in
 *      `nvmtl_g2_probe_compare_bgra_to_rgba()`.
 *   5. Fail-closed rejection gates: MSAA 2x/4x, `SPI_PS_INPUT_ENA/ADDR = 0x0F00 / 0x1000 / 0x0880`,
 *      linear/256KB/misaligned DB targets, validator rejection of merged PWS+64-bit fence
 *      `RELEASE_MEM` and of GFX11 linear DB `SW_MODE=0`.
 *   6. Strict CLI safety gate (`--dry-run` default, `--suite`, `--scene`, `--live` without
 *      `--i-understand-live-gpu` MUST exit 3, invalid args exit 2, `--help` exits 0) and
 *      integrated offline dry-run scene runner.
 *
 * Strictly 100% offline: ZERO IOKit calls, ZERO GPU submissions, ZERO live system mutations.
 */
#define NVMTL_G2_PROBE_TEST_HELPERS_ONLY
#include "../tools/native_render_g2_probe.c"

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

/* Helper: locate a register write inside an emitted PM4 IB stream (including indexed uconfig). */
static int ib_find_reg_write_dw(const uint32_t *ib, size_t ndw, uint32_t target_reg,
                                uint32_t *val_out, size_t *dw_out, uint32_t *count_out)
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

        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG) {
            const uint32_t base = (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) ? NVMTL_GFX11_CONTEXT_REG_BASE
                                 : (op == NVMTL_GFX11_PKT3_SET_SH_REG) ? NVMTL_GFX11_SH_REG_BASE
                                 : NVMTL_GFX11_UCONFIG_REG_BASE;
            if (payload >= 2u) {
                const uint32_t idx = ib[pos + 1u] & 0xFFFFu;
                const uint32_t nvals = payload - 1u;
                const uint32_t reg0 = base + (idx << 2);
                for (uint32_t i = 0u; i < nvals; i++) {
                    if (reg0 + i * 4u == target_reg) {
                        found = 1;
                        cnt++;
                        if (val_out) *val_out = ib[pos + 2u + i];
                        if (dw_out) *dw_out = pos + 2u + i;
                    }
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && payload >= 2u) {
            const uint32_t raw = ib[pos + 1u];
            const uint32_t idx = raw & 0xFFFFu;
            const uint32_t reg = NVMTL_GFX11_UCONFIG_REG_BASE + (idx << 2);
            if (reg == target_reg) {
                found = 1;
                cnt++;
                if (val_out) *val_out = ib[pos + 2u];
                if (dw_out) *dw_out = pos + 2u;
            }
        }
        pos += 1u + (size_t)payload;
    }
    if (count_out) *count_out = cnt;
    return found;
}

typedef struct {
    uint32_t pws_count;
    uint32_t acq_count;
    uint32_t fence_count;
    size_t   pws_dw;
    size_t   acq_dw;
    size_t   fence_dw;
    uint32_t pws_w1;
    uint32_t pws_payload_nonzero;
    uint32_t acq_w1;
    uint32_t acq_w6;
    uint32_t fence_w1;
    uint32_t fence_w2;
    uint64_t fence_va;
    uint64_t fence_seq;
    uint32_t fence_w7;
    int      order_ok;
} flush_scan_t;

/* Walk the IB and verify the exact post-pass split Packet A (PWS RELEASE_MEM) -> PWS ACQUIRE_MEM ->
 * Packet B (non-PWS 64-bit EOP fence RELEASE_MEM) sequence after the final draw. (The preamble also
 * contains a pre-pass attr-ring PWS flush/ACQUIRE pair for cache invalidation, matching ac_cmdbuf_cp.c.) */
static int scan_split_flush_packets(const uint32_t *ib, size_t ndw, flush_scan_t *out)
{
    flush_scan_t s;
    memset(&s, 0, sizeof s);
    s.pws_dw = (size_t)-1;
    s.acq_dw = (size_t)-1;
    s.fence_dw = (size_t)-1;

    /* First pass: locate end of the final draw packet. */
    size_t last_draw_end = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3) { if (out) *out = s; return 0; }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (pos + 1u + (size_t)payload > ndw) { if (out) *out = s; return 0; }
        if (op == NVMTL_G2_PKT3_DRAW_INDEX_2 || op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO)
            last_draw_end = pos + 1u + (size_t)payload;
        pos += 1u + (size_t)payload;
    }
    if (last_draw_end == 0u) { if (out) *out = s; return 0; }

    /* Second pass: inspect only post-pass packets emitted after the final draw. */
    pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3) { if (out) *out = s; return 0; }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (pos + 1u + (size_t)payload > ndw) { if (out) *out = s; return 0; }
        if (pos < last_draw_end) {
            pos += 1u + (size_t)payload;
            continue;
        }
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload == 7u) {
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            if ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u) {
                s.pws_count++;
                s.pws_dw = pos;
                s.pws_w1 = w1;
                for (size_t k = 2u; k <= 7u; k++) {
                    if (ib[pos + k] != 0u) s.pws_payload_nonzero++;
                }
            } else if (((w2 >> 29) & 0x7u) == NVMTL_G2_V_492_DATA_64BIT) {
                s.fence_count++;
                s.fence_dw = pos;
                s.fence_w1 = w1;
                s.fence_w2 = w2;
                s.fence_va = (uint64_t)ib[pos + 3u] | ((uint64_t)ib[pos + 4u] << 32);
                s.fence_seq = (uint64_t)ib[pos + 5u] | ((uint64_t)ib[pos + 6u] << 32);
                s.fence_w7 = ib[pos + 7u];
            }
        } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM && payload == 7u) {
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            if ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u &&
                (w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u) {
                s.acq_count++;
                s.acq_dw = pos;
                s.acq_w1 = w1;
                s.acq_w6 = w6;
            }
        }
        pos += 1u + (size_t)payload;
    }
    s.order_ok = (s.pws_count == 1u && s.acq_count == 1u && s.fence_count == 1u &&
                  s.pws_dw < s.acq_dw && s.acq_dw < s.fence_dw) ? 1 : 0;
    if (out) *out = s;
    return s.order_ok;
}

/* ---- Test 1: Stage 3 3D GFX11 Wave32 ISA Blobs & G2 Descriptor Metadata ------------------------------------------- */

static void test_stage3_3d_isa_and_metadata(void)
{
    const nvmtl_g2_probe_isa_blob vs = nvmtl_g2_probe_get_3d_vs_vbo_color_isa();
    const nvmtl_g2_probe_isa_blob pv = nvmtl_g2_probe_get_3d_ps_vertex_color_isa();
    const nvmtl_g2_probe_isa_blob pm = nvmtl_g2_probe_get_3d_ps_mrt2_color_isa();

    CHECK(vs.dwords != NULL && strcmp(vs.name, "gfx_vs_3d_vbo_color") == 0,
          "3D VBO VS ISA blob pointer/name pinned");
    CHECK(vs.ndw == 156u && vs.exec_bytes == 624u && vs.wave_size == 32u && vs.user_sgprs == 6u,
          "gfx_vs_3d_vbo_color: 156dw / 624B / Wave32 / 6 user SGPRs");
    CHECK(vs.dwords[vs.ndw - 1u] == NVMTL_G2_PROBE_ENDPGM_OPCODE,
          "gfx_vs_3d_vbo_color terminates with GFX11 s_endpgm (0xBFB00000)");
    /* NGG-VS prologue: shifts attr-ring V# s[10:13] -> s[12:15] to free s[10:11] for scratch. */
    CHECK(vs.dwords[0] == 0xBE8E010Cu && vs.dwords[1] == 0xBE8C010Au,
          "gfx_vs_3d_vbo_color shifts attr-ring V# s[10:13] -> s[12:15]");
    CHECK(vs.dwords[12] == 0xBEFE0000u && vs.dwords[13] == 0xBFA50073u,
          "gfx_vs_3d_vbo_color has scratch-enabled prologue marker");

    CHECK(pv.dwords != NULL && strcmp(pv.name, "gfx_ps_3d_vertex_color") == 0,
          "3D vertex-color PS ISA blob pointer/name pinned");
    CHECK(pv.ndw == 30u && pv.exec_bytes == 120u && pv.wave_size == 32u && pv.user_sgprs == 0u,
          "gfx_ps_3d_vertex_color: 30dw / 120B / Wave32 / 0 user SGPRs");
    CHECK(pv.dwords[pv.ndw - 1u] == NVMTL_G2_PROBE_ENDPGM_OPCODE,
          "gfx_ps_3d_vertex_color terminates with s_endpgm");
    int pv_mrt0_export = 0;
    for (uint32_t i = 0u; i < pv.ndw; i++) {
        if (pv.dwords[i] == 0xF8000803u) pv_mrt0_export = 1;
    }
    CHECK(pv_mrt0_export, "gfx_ps_3d_vertex_color contains MRT0 export instruction");

    CHECK(pm.dwords != NULL && strcmp(pm.name, "gfx_ps_3d_mrt2_color") == 0,
          "3D MRT2 PS ISA blob pointer/name pinned");
    CHECK(pm.ndw == 152u && pm.exec_bytes == 608u && pm.wave_size == 32u && pm.user_sgprs == 0u,
          "gfx_ps_3d_mrt2_color: 152dw / 608B / Wave32 / 0 user SGPRs");
    CHECK(pm.dwords[pm.ndw - 1u] == NVMTL_G2_PROBE_ENDPGM_OPCODE,
          "gfx_ps_3d_mrt2_color terminates with s_endpgm");
    int pm_mrt0_export = 0, pm_mrt1_export = 0;
    for (uint32_t i = 0u; i < pm.ndw; i++) {
        if (pm.dwords[i] == 0xF8000003u) pm_mrt0_export = 1;
        if (pm.dwords[i] == 0xF8000813u) pm_mrt1_export = 1;
    }
    CHECK(pm_mrt0_export && pm_mrt1_export,
          "gfx_ps_3d_mrt2_color contains both MRT0 and MRT1 export instructions");

    CHECK(NVMTL_G2_PROBE_VS3D_OFFSET == 0x000u &&
          NVMTL_G2_PROBE_PS_VERTEX_OFFSET == 0x400u &&
          NVMTL_G2_PROBE_PS_MRT2_OFFSET == 0x800u &&
          NVMTL_G2_PROBE_PS_MRT2_OFFSET + pm.exec_bytes <= 8192u,
          "3D ISA blob offsets fit inside 8 KiB ISA BO with 256B alignment");

    /* Descriptor metadata pinning. */
    const uint64_t fake_isa = 0x0000000100010000ull;
    const uint64_t fake_vbo = 0x0000000100020000ull;
    const nvmtl_g2_vs_desc_t v = nvmtl_g2_probe_vs3d_desc(fake_isa, fake_vbo);
    CHECK(v.isa_va == fake_isa && v.ubo_va == fake_vbo && v.wave_size == 32u,
          "VS descriptor binds ISA VA + VBO BDA in USER_DATA_GS[0:1]");
    CHECK(v.rsrc1 == 0x082C0003u && v.rsrc2 == 0x0000000Du &&
          v.rsrc3 == 0x003FFFFFu && v.rsrc4 == 0x03800001u,
          "gfx_vs_3d_vbo_color RSRC1..4 pinned (082C0003/0000000D/003FFFFF/03800001)");
    CHECK(((v.rsrc4 >> 16) & 0x7Fu) == 0u,
          "gfx_vs_3d_vbo_color LATE_ALLOC_GS=0 (must derive GE_PC_ALLOC OVERSUB_EN=0)");
    CHECK((v.rsrc2 & 1u) != 0u && v.user_sgpr_count == 6u && v.vs_param_exports == 1u,
          "gfx_vs_3d_vbo_color SCRATCH_EN=1, 6 user SGPRs, 1 param export");

    const nvmtl_g2_ps_desc_t pv_d = nvmtl_g2_probe_ps_vertex_color_desc(fake_isa + 0x400u);
    CHECK(pv_d.isa_va == fake_isa + 0x400u && pv_d.wave_size == 32u && pv_d.user_sgpr_count == 0u,
          "vertex-color PS descriptor pins ISA VA + Wave32 + 0 user SGPRs");
    CHECK(pv_d.rsrc1 == 0x002CC001u && pv_d.rsrc2 == 0x00000000u &&
          pv_d.rsrc3 == 0x007F003Fu && pv_d.rsrc4 == 0x00030000u,
          "gfx_ps_3d_vertex_color RSRC1..4 pinned (002CC001/00000000/007F003F/00030000)");
    CHECK(pv_d.spi_ps_input_ena == 0x00000002u && pv_d.spi_ps_input_addr == 0x00000002u &&
          pv_d.num_interp == 1u && pv_d.n_ps_input_cntl == 1u && pv_d.ps_input_cntl[0] == 0u,
          "gfx_ps_3d_vertex_color PS input contract pinned (PERSP_CENTER attr0)");
    CHECK(pv_d.spi_shader_col_format == 0x00000004u && pv_d.cb_shader_mask == 0x0000000Fu,
          "gfx_ps_3d_vertex_color col_format=0x04 (MRT0 FP16_ABGR), cb_shader_mask=0x0F");
    CHECK(pv_d.db_shader_control == 0x00000010u &&
          pv_d.spi_baryc_cntl == NVMTL_G2_S_0286E0_POS_FLOAT_LOCATION(NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_SAMPLE) &&
          pv_d.spi_baryc_cntl == 0x00020000u,
          "gfx_ps_3d_vertex_color DB_SHADER_CONTROL=0x10, SPI_BARYC_CNTL=0x00020000");
    CHECK((pv_d.rsrc2 & 1u) == 0u, "gfx_ps_3d_vertex_color has no scratch");

    const nvmtl_g2_ps_desc_t pm_d = nvmtl_g2_probe_ps_mrt2_color_desc(fake_isa + 0x800u);
    CHECK(pm_d.rsrc1 == 0x002C0003u && pm_d.rsrc2 == 0x00000001u &&
          pm_d.rsrc3 == 0x007F003Fu && pm_d.rsrc4 == 0x00070000u,
          "gfx_ps_3d_mrt2_color RSRC1..4 pinned (002C0003/00000001/007F003F/00070000)");
    CHECK(pm_d.spi_shader_col_format == 0x00000044u && pm_d.cb_shader_mask == 0x000000FFu,
          "gfx_ps_3d_mrt2_color col_format=0x44 (FP16_ABGR MRT0+MRT1), cb_shader_mask=0xFF");
    CHECK(((pm_d.spi_shader_col_format >> 0) & 0xFu) == 4u &&
          ((pm_d.spi_shader_col_format >> 4) & 0xFu) == 4u &&
          ((pm_d.cb_shader_mask >> 0) & 0xFu) == 0xFu &&
          ((pm_d.cb_shader_mask >> 4) & 0xFu) == 0xFu,
          "gfx_ps_3d_mrt2_color exposes both MRT0/MRT1 nibbles (0x44 / 0xFF)");
    CHECK(pm_d.spi_ps_input_ena == 2u && pm_d.spi_ps_input_addr == 2u &&
          pm_d.db_shader_control == 0x10u && pm_d.spi_baryc_cntl == 0x00020000u,
          "gfx_ps_3d_mrt2_color shares PS input/baryc/DB shader contract");
    CHECK((pm_d.rsrc2 & 1u) != 0u, "gfx_ps_3d_mrt2_color SCRATCH_EN=1 (struct-return scratch 3072B)");
}

/* ---- Test 2: All 3 Render Scenes PM4 Encoding, Validator & GFX11 Hardware Invariants ----------------------------- */

static void test_scene_builder_and_pm4_validation(void)
{
    uint32_t ib_words[4096];
    /* Wave 13 W13-NM1: +1 packet (+3 dw) per 1x scene for the RADV-parity PA_SC_MODE_CNTL_0=0x22 write.
     * Wave 17B (Item 269): +3 packets (+9 dw) per emit-all draw for SPI_INTERP_CONTROL_0, PA_SU_POINT_SIZE
     * and PA_SU_POINT_MINMAX (point-sprite coordinate + [[point_size]] defaults; the 3-draw depth-occlusion
     * scene re-emits the legacy full state per draw: +9 packets / +27 dw). */
    static const size_t k_expected_ndw[NVMTL_G2_SCENE_COUNT] = { 588u, 858u, 603u, 0u };
    static const uint32_t k_expected_pkts[NVMTL_G2_SCENE_COUNT] = { 166u, 244u, 171u, 0u };
    static const uint32_t k_expected_attr_base[3] = { 0x80000000u, 0x8000000Cu, 0x80000018u };

    for (uint32_t id = 0u; id < 3u; id++) {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec((nvmtl_g2_scene_id)id, &spec);
        CHECK(spec.id == (nvmtl_g2_scene_id)id && spec.name != NULL && spec.cli_key != NULL &&
              spec.rt_width == 256u && spec.rt_height == 256u && !spec.expect_fallback,
              "Render scene spec is valid 256x256 non-fallback scene");

        nvmtl_g2_probe_vas vas;
        nvmtl_g2_probe_make_fake_vas(&spec, &vas);
        CHECK((vas.attr_ring_va >> 47) == 0x1FFFFull &&
              vas.attr_ring_bytes == NVMTL_G2_ATTR_RING_DEFAULT_BYTES &&
              (vas.attr_ring_va & (NVMTL_G2_ATTR_RING_ALIGN - 1u)) == 0ull,
              "Fake attribute ring uses 64KiB-aligned high-window VA (0xFFFF8000...)");
        CHECK((vas.depth_va & (NVMTL_G2_DEPTH_BASE_ALIGN - 1u)) == 0ull &&
              vas.scratch_bytes_per_wave == 3072u && vas.scratch_waves == 384u &&
              (uint64_t)vas.scratch_waves * vas.scratch_bytes_per_wave <= NVMTL_G2_PROBE_SCRATCH_BO_BYTES,
              "Fake depth VA 64KiB aligned; scratch ring 384 waves x 3072B fits 2MiB BO");
        CHECK(vas.fence_va == 0x0000000100500000ull &&
              vas.fence_seq == 0x0000016100000001ull + (uint64_t)id,
              "Fake fence VA/seq pinned");

        nvmtl_g2_probe_bundle bundle;
        CHECK(nvmtl_g2_probe_build_scene(&spec, &vas, &bundle) == 1,
              "G2 3D scene bundle builds cleanly");
        CHECK(bundle.pass.color_target_count == spec.rt_count &&
              bundle.rt_count == spec.rt_count &&
              bundle.pass.draw_count == (spec.has_depth ? 3u : 1u),
              "Scene PASS attaches expected RT count and draw count");

        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
        nvmtl_g2_eligibility_t elig;
        memset(&elig, 0, sizeof elig);
        const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&ib, &bundle.pass, &elig);
        CHECK(st == NVMTL_G2_OK && elig.eligible && elig.reject_mask == NVMTL_G2_REJECT_NONE,
              "G2 3D scene pass is eligible and emits NVMTL_G2_OK");
        CHECK(elig.needs_attr_ring && elig.needs_scratch && elig.needs_depth == spec.has_depth &&
              elig.active_mrt_mask == ((spec.rt_count == 2u) ? 0x3u : 0x1u),
              "Eligibility reports attr-ring, scratch, depth, and active MRT mask");
        CHECK(ib.ndw == k_expected_ndw[id],
              "Emitted PM4 IB length matches pinned dual-tree offline baseline");

        nvmtl_g2_validate_info_t vinfo;
        const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo);
        CHECK(vst == NVMTL_G2_OK, "Emitted 3D scene IB passes strict nvmtl_g2_validate_ib");
        CHECK(vinfo.packet_count == k_expected_pkts[id],
              "Validator packet count matches pinned offline baseline");

        char why[192];
        memset(why, 0, sizeof why);
        CHECK(nvmtl_g2_probe_check_vinfo(&spec, &vinfo, vas.attr_ring_va, why, sizeof why) == 1,
              "nvmtl_g2_probe_check_vinfo accepts scene IB metadata");
        CHECK(why[0] == '\0', "check_vinfo leaves empty reason on success");

        CHECK(vinfo.attr_ring_base_val == k_expected_attr_base[id] &&
              vinfo.attr_ring_base_val == NVMTL_G2_ATTR_RING_BASE_ENCODE(vas.attr_ring_va),
              "SPI_ATTRIBUTE_RING_BASE encodes (va >> 16) & 0xFFFFFFFF (high window 0x80000000+)");
        if (id == 0u)
            CHECK(vinfo.attr_ring_base_val == 0x80000000u,
                  "Scene 0 va_high_first=0xFFFF800000000000 -> SPI_ATTRIBUTE_RING_BASE=0x80000000");

        CHECK(vinfo.saw_spi_baryc_cntl && vinfo.spi_baryc_cntl_val == 0x00020000u,
              "GFX11 SPI_BARYC_CNTL = POS_FLOAT_LOCATION_SAMPLE (0x00020000) emitted");
        CHECK(vinfo.saw_ge_pc_alloc && vinfo.ge_pc_alloc_val == 0u,
              "Dynamic GE_PC_ALLOC: late_alloc=0 emits OVERSUB_EN=0 (value 0)");
        CHECK(vinfo.saw_spi_ps_input &&
              vinfo.last_ps_input_ena == 0x00000002u && vinfo.last_ps_input_addr == 0x00000002u,
              "SPI_PS_INPUT_ENA/ADDR=0x2 (PERSP_CENTER) satisfies GFX11 invariant");
        CHECK(vinfo.saw_vrs_override_1x1 && vinfo.saw_ge_vrs_rate_1x1 && vinfo.saw_sample_locs_reset,
              "GFX11 VRS 1x1 + sample-loc reset emitted before draws");
        CHECK(vinfo.saw_vgt_flush && vinfo.saw_eop_after_last_draw &&
              vinfo.saw_acq_after_last_draw && vinfo.saw_fence_after_last_draw &&
              vinfo.saw_eop_fence_write,
              "Post-pass split ordering: VGT_FLUSH -> PWS RELEASE_MEM -> ACQUIRE_MEM -> 64-bit fence");

        /* Direct full-packet scan of Packet A / ACQUIRE_MEM / Packet B. */
        flush_scan_t fs;
        CHECK(scan_split_flush_packets(ib.buf, ib.ndw, &fs) == 1 && fs.order_ok,
              "IB contains exactly one PWS RELEASE_MEM, one PWS ACQUIRE_MEM, one 64-bit fence in order");
        CHECK(fs.pws_payload_nonzero == 0u &&
              (fs.pws_w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u &&
              (fs.pws_w1 & 0x3Fu) == ((spec.has_depth) ? NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS
                                                       : NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS) &&
              ((fs.pws_w1 >> 8) & 0xFu) == NVMTL_GFX11_V_491_END_OF_PIPE &&
              (fs.pws_w1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u &&
              (fs.pws_w1 & NVMTL_GFX11_S_491_GL2_INV(1u)) != 0u,
              "Packet A PWS flush has PWS_ENABLE=1, w2..w7=0, EOP event, GL2 WB+INV");
        CHECK((fs.acq_w1 & NVMTL_GFX11_S_581B_PWS_STAGE_SEL(7u)) ==
                  NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) &&
              (fs.acq_w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u &&
              (fs.acq_w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u,
              "PWS ACQUIRE_MEM waits on CP_ME with PWS_ENA2/PWS_ENA set");
        CHECK((fs.fence_w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) == 0u &&
              (fs.fence_w1 & 0x3Fu) == NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS &&
              ((fs.fence_w1 >> 8) & 0xFu) == NVMTL_GFX11_V_491_END_OF_PIPE &&
              fs.fence_w2 == NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT) &&
              fs.fence_va == vas.fence_va && fs.fence_seq == vas.fence_seq && fs.fence_w7 == 0u,
              "Packet B non-PWS 64-bit EOP fence writes 8B-aligned VA + 64-bit seq (PWS_ENABLE=0)");

        if (id == 0u) {
            /* Indexed UINT16 draw with base_vertex=1. */
            CHECK(vinfo.draw_indexed_count == 1u && vinfo.draw_auto_count == 0u &&
                  vinfo.last_vgt_index_type == NVMTL_G2_V_03090C_VGT_INDEX_16,
                  "Scene 1 emits one indexed draw with VGT_INDEX_16");
            uint32_t vgt_val = 0xFFFFFFFFu, vgt_cnt = 0u;
            CHECK(ib_find_reg_write_dw(ib.buf, ib.ndw, NVMTL_G2_R_03090C_VGT_INDEX_TYPE,
                                       &vgt_val, NULL, &vgt_cnt) &&
                  vgt_val == NVMTL_G2_V_03090C_VGT_INDEX_16 && vgt_cnt >= 1u,
                  "SET_UCONFIG_REG_INDEX writes VGT_INDEX_TYPE=UINT16 before DRAW_INDEX_2");
            uint32_t base_vtx = 0u, base_cnt = 0u;
            CHECK(ib_find_reg_write_dw(ib.buf, ib.ndw, NVMTL_R_030928_GE_INDX_OFFSET,
                                       &base_vtx, NULL, &base_cnt) &&
                  base_vtx == 1u && base_cnt >= 1u,
                  "GE_INDX_OFFSET carries base_vertex=1");
            /* Scan PKT3_DRAW_INDEX_2 payload. */
            uint32_t draw2_cnt = 0u, draw_auto = 0u;
            uint32_t draw2_max = 0u, draw2_count = 0u, draw2_init = 0u;
            uint64_t draw2_va = 0ull;
            size_t pos = 0u;
            while (pos < ib.ndw) {
                const uint32_t hdr = ib.buf[pos];
                const uint32_t op = (hdr >> 8) & 0xFFu;
                const uint32_t cf = (hdr >> 16) & 0x3FFFu;
                const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
                if (op == NVMTL_G2_PKT3_DRAW_INDEX_2 && payload == 5u) {
                    draw2_cnt++;
                    draw2_max = ib.buf[pos + 1u];
                    draw2_va = (uint64_t)ib.buf[pos + 2u] | ((uint64_t)ib.buf[pos + 3u] << 32);
                    draw2_count = ib.buf[pos + 4u];
                    draw2_init = ib.buf[pos + 5u];
                } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
                    draw_auto++;
                }
                pos += 1u + (size_t)payload;
            }
            CHECK(draw2_cnt == 1u && draw_auto == 0u && draw2_max == 6u &&
                  draw2_va == vas.ibo_va && draw2_count == 6u &&
                  draw2_init == NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA,
                  "PKT3_DRAW_INDEX_2 carries max=6, IBO VA, count=6, DI_SRC_SEL_DMA");
            CHECK(vinfo.cb_target_mask_val == 0xFu && vinfo.cb_shader_mask_val == 0xFu,
                  "Scene 1 single RT CB masks = 0x0F/0x0F");
        } else if (id == 1u) {
            /* Depth occlusion scene. */
            CHECK(vinfo.draw_auto_count == 3u && vinfo.draw_indexed_count == 0u,
                  "Scene 2 emits 3 non-indexed DRAW_INDEX_AUTO draws");
            CHECK((vinfo.db_z_info_val & 0x3u) == NVMTL_G2_V_028040_Z_32_FLOAT &&
                  (vinfo.db_z_info_val & NVMTL_G2_S_028040_ITERATE_256(1u)) != 0u &&
                  ((vinfo.db_z_info_val >> 4) & 0x1Fu) == NVMTL_G2_ADDR_SW_64KB_Z_X,
                  "Scene 2 DB_Z_INFO = D32F, ITERATE_256=1, SW_MODE=24 (SW_64KB_Z_X)");
            uint32_t zinfo = 0u, zcnt = 0u;
            CHECK(ib_find_reg_write_dw(ib.buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO,
                                       &zinfo, NULL, &zcnt) &&
                  zinfo == vinfo.db_z_info_val && zcnt >= 1u,
                  "DB_Z_INFO register write matches validator capture");
            CHECK((vinfo.db_stencil_info_val & 0x1u) == NVMTL_G2_V_028044_STENCIL_INVALID,
                  "Scene 2 leaves DB_STENCIL_INFO invalid");
            CHECK((vinfo.db_depth_control_val & (NVMTL_G2_S_028800_Z_ENABLE(1u) |
                                                 NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u))) ==
                      (NVMTL_G2_S_028800_Z_ENABLE(1u) | NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u)) &&
                  (vinfo.db_depth_control_val & NVMTL_G2_S_028800_ZFUNC(7u)) ==
                      NVMTL_G2_S_028800_ZFUNC(NVMTL_G2_CMP_LESS),
                  "Scene 2 DB_DEPTH_CONTROL enables Z test+write with LESS");
            CHECK(vinfo.saw_db_flush_ts, "Scene 2 emits GFX11 DB flush timestamp event");
            CHECK(vinfo.cb_target_mask_val == 0xFu && vinfo.cb_shader_mask_val == 0xFu,
                  "Scene 2 single RT CB masks = 0x0F/0x0F");

            /* Negative: GFX11 linear DB SW_MODE=0 MUST be rejected by validator. */
            {
                uint32_t val = 0u;
                size_t dw = 0u;
                CHECK(ib_find_reg_write_dw(ib.buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO,
                                           &val, &dw, NULL) == 1,
                      "DB_Z_INFO write located for SW_MODE=0 negative test");
                const uint32_t saved = ib.buf[dw];
                ib.buf[dw] = val & ~NVMTL_G2_S_028040_SW_MODE(0x1Fu); /* zero SW_MODE -> linear */
                nvmtl_g2_validate_info_t bad_vi;
                const nvmtl_g2_status_t bst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &bad_vi);
                CHECK(bst == NVMTL_G2_ERR_VALIDATE && bad_vi.first_bad_dw >= (uint32_t)dw &&
                      bad_vi.error_reason != NULL &&
                      strstr(bad_vi.error_reason, "SW_MODE=0") != NULL,
                      "Validator rejects GFX11 DB_Z_INFO SW_MODE=0 (SW_LINEAR)");
                ib.buf[dw] = saved;
            }
        } else {
            /* MRT2 dual target scene. */
            CHECK(vinfo.cb_target_mask_val == 0xFFu && vinfo.cb_shader_mask_val == 0xFFu &&
                  (vinfo.cb_base_mask & 0x3u) == 0x3u,
                  "Scene 3 MRT2 CB_TARGET_MASK/CB_SHADER_MASK=0xFF and both CB bases written");
            CHECK(vinfo.draw_auto_count == 1u && vinfo.draw_indexed_count == 0u,
                  "Scene 3 emits one non-indexed draw");
        }

        /* Negative: validator must reject merged PWS_ENABLE=1 + DATA_SEL=64BIT RELEASE_MEM. */
        {
            uint32_t patch_dw = 0u;
            const nvmtl_g2_status_t pst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, NULL);
            CHECK(pst == NVMTL_G2_OK, "Baseline IB remains valid before merged PWS patch");
            CHECK(nvmtl_g2_probe_patch_merged_pws_fence(ib.buf, ib.ndw, &patch_dw) == 1 &&
                  patch_dw == (uint32_t)fs.pws_dw,
                  "Merged PWS+fence patcher targets the Packet A PWS RELEASE_MEM");
            nvmtl_g2_validate_info_t merged_vi;
            const nvmtl_g2_status_t mst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &merged_vi);
            CHECK(mst == NVMTL_G2_ERR_VALIDATE && merged_vi.first_bad_dw == patch_dw &&
                  merged_vi.error_reason != NULL &&
                  strstr(merged_vi.error_reason, "never combine PWS_ENABLE=1") != NULL,
                  "Validator rejects merged PWS_ENABLE=1 + 64-bit fence RELEASE_MEM at exact dw");
        }
    }

    /* Direct rejection tests for invalid depth attachment shapes and PS input invariants. */
    {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR, &spec);
        nvmtl_g2_probe_vas vas;
        nvmtl_g2_probe_make_fake_vas(&spec, &vas);
        nvmtl_g2_probe_bundle b0;
        CHECK(nvmtl_g2_probe_build_scene(&spec, &vas, &b0) == 1, "Scene 1 builds for negative tests");

        /* Unsupported MSAA 2x and 4x rejected fail-closed (Wave 14C: G2 is 1x SW_LINEAR only;
         * GFX11 MSAA requires tiled addrlib geometry SW_64KB_R_X + SQ_RSRC_IMG_2D_MSAA). */
        for (uint32_t sc = 2u; sc <= 4u; sc += 2u) {
            nvmtl_g2_pass_desc_t p = b0.pass;
            p.sample_count = sc;
            p.color_targets[0].sample_count = sc;
            nvmtl_g2_status_t st = NVMTL_G2_OK;
            uint32_t mask = 0u;
            size_t ndw = 1u;
            CHECK(nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_MSAA_UNSUPPORTED,
                                                   &st, &mask, &ndw) == 1 &&
                  st == NVMTL_G2_ERR_INELIGIBLE && (mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u &&
                  ndw == 0u,
                  sc == 2u ? "MSAA 2x rejected fail-closed with 0 PM4 dwords"
                           : "MSAA 4x rejected fail-closed with 0 PM4 dwords");
        }
        /* SPI_PS_INPUT_ENA/ADDR invariant negatives: 0x0F00, 0x1000, 0x0880 (POS_W w/o PERSP). */
        static const uint32_t k_bad_ps_inputs[3] = { 0x00000F00u, 0x00001000u, 0x00000880u };
        for (int i = 0; i < 3; i++) {
            nvmtl_g2_draw_t bad_draw = b0.draws[0];
            nvmtl_g2_pass_desc_t p = b0.pass;
            bad_draw.ps.spi_ps_input_ena = k_bad_ps_inputs[i];
            bad_draw.ps.spi_ps_input_addr = k_bad_ps_inputs[i];
            p.draws = &bad_draw;
            p.draw_count = 1u;
            nvmtl_g2_status_t st = NVMTL_G2_OK;
            uint32_t mask = 0u;
            size_t ndw = 1u;
            CHECK(nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_SHADER_META,
                                                   &st, &mask, &ndw) == 1 &&
                  st == NVMTL_G2_ERR_INELIGIBLE && (mask & NVMTL_G2_REJECT_SHADER_META) != 0u &&
                  ndw == 0u,
                  "Invalid SPI_PS_INPUT_ENA/ADDR (0x0F00/0x1000/0x0880) rejected with 0 dwords");
        }
        /* Position W float enable with PERSP_CENTER is valid. */
        {
            nvmtl_g2_draw_t ok_draw = b0.draws[0];
            nvmtl_g2_pass_desc_t p = b0.pass;
            ok_draw.ps.spi_ps_input_ena = 0x00000802u;
            ok_draw.ps.spi_ps_input_addr = 0x00000802u;
            p.draws = &ok_draw;
            p.draw_count = 1u;
            nvmtl_g2_eligibility_t e = nvmtl_g2_classify_pass(&p);
            CHECK(e.eligible && (e.reject_mask & NVMTL_G2_REJECT_SHADER_META) == 0u,
                  "SPI_PS_INPUT POS_W_FLOAT_ENA + PERSP_CENTER accepted by classifier");
        }
    }
    {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_DEPTH_OCCLUSION, &spec);
        nvmtl_g2_probe_vas vas;
        nvmtl_g2_probe_make_fake_vas(&spec, &vas);
        nvmtl_g2_probe_bundle b1;
        CHECK(nvmtl_g2_probe_build_scene(&spec, &vas, &b1) == 1, "Scene 2 builds for depth-reject tests");

        /* Linear SW_MODE=0 rejected fail-closed (Mesa gfx11addrlib Gfx11ZSwModeMask has no linear). */
        {
            nvmtl_g2_pass_desc_t p = b1.pass;
            p.depth_target.z_sw_mode = 0u;
            nvmtl_g2_status_t st = NVMTL_G2_OK;
            uint32_t mask = 0u;
            size_t ndw = 1u;
            CHECK(nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_DEPTH_GEOMETRY,
                                                   &st, &mask, &ndw) == 1 && ndw == 0u,
                  "GFX11 linear depth SW_MODE=0 rejected fail-closed with 0 dwords");
        }
        /* 256KB_Z_X (28) not emitted by G2 (requires 64KB_Z_X 24). */
        {
            nvmtl_g2_pass_desc_t p = b1.pass;
            p.depth_target.z_sw_mode = 28u;
            nvmtl_g2_status_t st = NVMTL_G2_OK;
            uint32_t mask = 0u;
            size_t ndw = 1u;
            CHECK(nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_DEPTH_GEOMETRY,
                                                   &st, &mask, &ndw) == 1 && ndw == 0u,
                  "GFX11 depth SW_MODE=28 rejected fail-closed with 0 dwords");
        }
        /* Unaligned (not 64KiB) D32F depth base rejected fail-closed. */
        {
            nvmtl_g2_pass_desc_t p = b1.pass;
            p.depth_target.z_gpu_va = 0x0000000100300100ull;
            nvmtl_g2_status_t st = NVMTL_G2_OK;
            uint32_t mask = 0u;
            size_t ndw = 1u;
            CHECK(nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_DEPTH_GEOMETRY,
                                                   &st, &mask, &ndw) == 1 && ndw == 0u,
                  "Non-64KiB-aligned D32F depth base rejected fail-closed with 0 dwords");
        }
    }
}

/* ---- Test 3: Software Golden 3D Rasterizer, Depth Test/Write & MRT2 Complement ----------------------------------- */

static void test_software_golden_scenes(void)
{
    const size_t img_bytes = (size_t)NVMTL_G2_PROBE_RT_WIDTH * NVMTL_G2_PROBE_RT_HEIGHT * 4u;
    const size_t depth_elems = (size_t)NVMTL_G2_PROBE_RT_WIDTH * NVMTL_G2_PROBE_RT_HEIGHT;
    uint8_t *rt0 = NULL, *rt1 = NULL, *tmp = NULL;
    float *depth = NULL, *tmpd = NULL;

    for (uint32_t id = 0u; id < 3u; id++) {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec((nvmtl_g2_scene_id)id, &spec);
        nvmtl_g2_probe_vas vas;
        nvmtl_g2_probe_make_fake_vas(&spec, &vas);
        nvmtl_g2_probe_bundle b;
        CHECK(nvmtl_g2_probe_build_scene(&spec, &vas, &b) == 1, "Golden scene bundle builds");

        rt0 = (uint8_t *)malloc(img_bytes);
        rt1 = (b.rt_count > 1u) ? (uint8_t *)malloc(img_bytes) : NULL;
        tmp = (uint8_t *)malloc(img_bytes);
        depth = spec.has_depth ? (float *)malloc(depth_elems * sizeof(float)) : NULL;
        tmpd = spec.has_depth ? (float *)malloc(depth_elems * sizeof(float)) : NULL;
        CHECK(rt0 && tmp && (b.rt_count <= 1u || rt1) && (!spec.has_depth || (depth && tmpd)),
              "Golden scene buffers allocated");
        if (!rt0 || !tmp) goto next_scene;

        CHECK(nvmtl_g2_probe_render_golden(&b, rt0, rt1, depth) == NVMTL_G2_OK,
              "Software golden rasterizer returns NVMTL_G2_OK");
        char why[192];
        memset(why, 0, sizeof why);
        CHECK(nvmtl_g2_probe_check_golden(&b, rt0, rt1, depth, why, sizeof why) == 1,
              "Golden render passes nvmtl_g2_probe_check_golden");
        CHECK(why[0] == '\0', "Golden checker leaves empty reason on success");

        const uint8_t clear[4] = { 0u, 0u, 0u, 255u };

        if (id == 0u) {
            /* Scene 1: front CW triangle (interpolated RGB), CCW backface culled, base_vertex=1. */
            const uint8_t *front = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 60u, 60u);
            const uint8_t *culled = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 205u, 160u);
            const uint8_t *near_red = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 35u, 35u);
            const uint8_t *near_green = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 140u, 35u);
            const uint8_t *near_blue = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 35u, 140u);
            CHECK(!(front[0] == clear[0] && front[1] == clear[1] && front[2] == clear[2]) &&
                  front[3] == 255u,
                  "Scene 1 front triangle renders opaque interpolated color at (60,60)");
            CHECK(culled[0] == 0u && culled[1] == 0u && culled[2] == 0u && culled[3] == 255u,
                  "Scene 1 CCW backface triangle culled at (205,160)");
            CHECK(near_red[0] > near_red[1] && near_red[0] > near_red[2] && near_red[3] == 255u,
                  "Scene 1 vertex color gradient near red vertex is red-dominant");
            CHECK(near_green[1] > near_green[0] && near_green[1] > near_green[2] &&
                  near_green[3] == 255u,
                  "Scene 1 vertex color gradient near green vertex is green-dominant");
            CHECK(near_blue[2] > near_blue[0] && near_blue[2] > near_blue[1] && near_blue[3] == 255u,
                  "Scene 1 vertex color gradient near blue vertex is blue-dominant");

            /* Golden checker negative diagnostics. */
            memcpy(tmp, rt0, img_bytes);
            ((uint8_t *)nvmtl_g2_probe_px_rgba(tmp, NVMTL_G2_PROBE_RT_WIDTH, 60u, 60u))[1] = 0u;
            tmp[((size_t)60u * 256u + 60u) * 4u + 2u] = 0u;
            tmp[((size_t)60u * 256u + 60u) * 4u + 0u] = 0u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, NULL, why, sizeof why) == 0 &&
                  strstr(why, "front pixel") != NULL,
                  "Golden checker detects wiped front pixel");
            memcpy(tmp, rt0, img_bytes);
            tmp[((size_t)160u * 256u + 205u) * 4u + 0u] = 0x40u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, NULL, why, sizeof why) == 0 &&
                  strstr(why, "culled backface") != NULL,
                  "Golden checker detects culled backface corruption");
            memcpy(tmp, rt0, img_bytes);
            tmp[((size_t)60u * 256u + 60u) * 4u + 3u] = 250u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, NULL, why, sizeof why) == 0 &&
                  strstr(why, "alpha") != NULL,
                  "Golden checker detects front alpha != 255");

            /* base_vertex=1 must actually shift the index lookup in the golden rasterizer. */
            b.sw_meshes[0].base_vertex = 0;
            CHECK(nvmtl_g2_probe_render_golden(&b, tmp, NULL, NULL) == NVMTL_G2_OK,
                  "Golden rasterizer renders with mutated base_vertex");
            CHECK(memcmp(tmp, rt0, img_bytes) != 0,
                  "Software golden indexed draw honors base_vertex=1");
            b.sw_meshes[0].base_vertex = 1;
        } else if (id == 1u) {
            /* Scene 2: depth test & write (z_far=0.8 blue, z_near=0.2 red, z_behind=0.9 green). */
            const uint8_t *center = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 128u, 128u);
            const uint8_t *ring = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 60u, 50u);
            const uint8_t *corner = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 10u, 10u);
            CHECK(center[0] == 255u && center[1] == 0u && center[2] == 0u && center[3] == 255u,
                  "Scene 2 near red triangle (z=0.2) passes depth test over far blue (z=0.8)");
            CHECK(ring[0] == 0u && ring[1] == 0u && ring[2] == 255u && ring[3] == 255u,
                  "Scene 2 far blue triangle (z=0.8) survives behind green (z=0.9) occlusion");
            CHECK(corner[0] == 0u && corner[1] == 0u && corner[2] == 0u && corner[3] == 255u,
                  "Scene 2 background remains clear outside geometry");
            CHECK(depth && fabsf(depth[(size_t)128u * 256u + 128u] - 0.2f) < 0.005f &&
                  fabsf(depth[(size_t)50u * 256u + 60u] - 0.8f) < 0.005f &&
                  fabsf(depth[(size_t)10u * 256u + 10u] - 1.0f) < 1e-6f,
                  "Scene 2 golden depth buffer = 0.2 center / 0.8 ring / 1.0 background");

            /* Disable depth test/write: behind green (drawn last) must overwrite center & ring. */
            b.sw_scene.depth_stencil.depth_test_enable = 0;
            b.sw_scene.depth_stencil.depth_write_enable = 0;
            CHECK(nvmtl_g2_probe_render_golden(&b, tmp, NULL, tmpd) == NVMTL_G2_OK,
                  "Golden depth-disabled control render succeeds");
            const uint8_t *center_nodepth = nvmtl_g2_probe_px_rgba(tmp, NVMTL_G2_PROBE_RT_WIDTH, 128u, 128u);
            const uint8_t *ring_nodepth = nvmtl_g2_probe_px_rgba(tmp, NVMTL_G2_PROBE_RT_WIDTH, 60u, 50u);
            CHECK(center_nodepth[0] == 0u && center_nodepth[1] == 255u && center_nodepth[2] == 0u &&
                  ring_nodepth[0] == 0u && ring_nodepth[1] == 255u && ring_nodepth[2] == 0u,
                  "Without depth test last green triangle overwrites center/ring (proves depth logic)");
            b.sw_scene.depth_stencil.depth_test_enable = 1;
            b.sw_scene.depth_stencil.depth_write_enable = 1;

            /* Golden checker negative diagnostics. */
            memcpy(tmpd, depth, depth_elems * sizeof(float));
            tmpd[(size_t)128u * 256u + 128u] = 0.5f;
            CHECK(nvmtl_g2_probe_check_golden(&b, rt0, NULL, tmpd, why, sizeof why) == 0 &&
                  strstr(why, "scene2 depth") != NULL,
                  "Golden checker detects bad depth value at center");
            memcpy(tmp, rt0, img_bytes);
            tmp[((size_t)128u * 256u + 128u) * 4u + 0u] = 0u;
            tmp[((size_t)128u * 256u + 128u) * 4u + 1u] = 255u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, depth, why, sizeof why) == 0 &&
                  strstr(why, "scene2 center not near red") != NULL,
                  "Golden checker detects wrong center color");
            tmp[((size_t)128u * 256u + 128u) * 4u + 0u] = 255u;
            tmp[((size_t)128u * 256u + 128u) * 4u + 1u] = 0u;
            tmp[((size_t)50u * 256u + 60u) * 4u + 2u] = 0u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, depth, why, sizeof why) == 0 &&
                  strstr(why, "scene2 ring not far blue") != NULL,
                  "Golden checker detects wrong ring color");
            tmp[((size_t)50u * 256u + 60u) * 4u + 2u] = 255u;
            tmp[((size_t)10u * 256u + 10u) * 4u + 3u] = 0u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, NULL, depth, why, sizeof why) == 0 &&
                  strstr(why, "scene2 background") != NULL,
                  "Golden checker detects altered background pixel");
        } else {
            /* Scene 3: MRT2 dual target complement. */
            const uint8_t *c0 = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 128u, 128u);
            const uint8_t *c1 = nvmtl_g2_probe_px_rgba(rt1, NVMTL_G2_PROBE_RT_WIDTH, 128u, 128u);
            const uint8_t *bg0 = nvmtl_g2_probe_px_rgba(rt0, NVMTL_G2_PROBE_RT_WIDTH, 10u, 10u);
            const uint8_t *bg1 = nvmtl_g2_probe_px_rgba(rt1, NVMTL_G2_PROBE_RT_WIDTH, 10u, 10u);
            CHECK(!(c0[0] == 0u && c0[1] == 0u && c0[2] == 0u) && c0[3] == 255u,
                  "Scene 3 MRT0 center renders opaque interpolated color");
            CHECK(c1[3] == 255u && !(c1[0] == 0u && c1[1] == 0u && c1[2] == 0u),
                  "Scene 3 MRT1 center renders opaque auxiliary color");
            CHECK((int)c0[0] + (int)c1[0] == 255 && (int)c0[1] + (int)c1[1] == 255 &&
                  (int)c0[2] + (int)c1[2] == 255,
                  "Scene 3 MRT0 + MRT1 complementary channels sum to 255");
            CHECK(bg0[0] == 0u && bg0[1] == 0u && bg0[2] == 0u && bg0[3] == 255u &&
                  bg1[0] == 0u && bg1[1] == 0u && bg1[2] == 0u && bg1[3] == 255u,
                  "Scene 3 both MRT targets retain clear color outside triangle");

            memcpy(tmp, rt1, img_bytes);
            tmp[((size_t)128u * 256u + 128u) * 4u + 3u] = 0u;
            tmp[((size_t)128u * 256u + 128u) * 4u + 0u] = 0u;
            tmp[((size_t)128u * 256u + 128u) * 4u + 1u] = 0u;
            tmp[((size_t)128u * 256u + 128u) * 4u + 2u] = 0u;
            CHECK(nvmtl_g2_probe_check_golden(&b, rt0, tmp, NULL, why, sizeof why) == 0 &&
                  strstr(why, "scene3 MRT1 center all zero") != NULL,
                  "Golden checker detects zero MRT1 center");
            memcpy(tmp, rt1, img_bytes);
            tmp[((size_t)128u * 256u + 128u) * 4u + 0u] =
                (uint8_t)((c1[0] + 4u <= 255u) ? c1[0] + 4u : c1[0] - 4u);
            CHECK(nvmtl_g2_probe_check_golden(&b, rt0, tmp, NULL, why, sizeof why) == 0 &&
                  strstr(why, "complement") != NULL,
                  "Golden checker detects MRT0/MRT1 complement mismatch");
            memcpy(tmp, rt0, img_bytes);
            tmp[((size_t)128u * 256u + 128u) * 4u + 3u] = 128u;
            CHECK(nvmtl_g2_probe_check_golden(&b, tmp, rt1, NULL, why, sizeof why) == 0 &&
                  strstr(why, "alphas") != NULL,
                  "Golden checker detects MRT alpha != 255");
            memcpy(tmp, rt1, img_bytes);
            tmp[((size_t)10u * 256u + 10u) * 4u + 0u] = 0x22u;
            CHECK(nvmtl_g2_probe_check_golden(&b, rt0, tmp, NULL, why, sizeof why) == 0 &&
                  strstr(why, "scene3 MRT background") != NULL,
                  "Golden checker detects altered MRT1 background pixel");
        }

next_scene:
        free(rt0); rt0 = NULL;
        free(rt1); rt1 = NULL;
        free(tmp); tmp = NULL;
        free(depth); depth = NULL;
        free(tmpd); tmpd = NULL;
    }

    CHECK(nvmtl_g2_probe_render_golden(NULL, NULL, NULL, NULL) == NVMTL_G2_ERR_ARG,
          "render_golden rejects NULL bundle");
}

/* ---- Test 4: Hardware BGRA8 vs Software RGBA Readback Comparison & Tolerance Diagnostics ------------------------- */

static void test_bgra_readback_compare(void)
{
    const uint32_t w = 4u, h = 4u;
    uint8_t sw[64];
    uint8_t hw[64];
    nvmtl_g2_probe_compare_report rep;

    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            const size_t i = ((size_t)y * w + x) * 4u;
            sw[i + 0u] = (uint8_t)(10u + x * 20u);      /* R */
            sw[i + 1u] = (uint8_t)(30u + y * 15u);      /* G */
            sw[i + 2u] = (uint8_t)(50u + x * 7u + y);   /* B */
            sw[i + 3u] = 255u;                          /* A */
            hw[i + 0u] = sw[i + 2u];                    /* hardware BGRA: B */
            hw[i + 1u] = sw[i + 1u];                    /* G */
            hw[i + 2u] = sw[i + 0u];                    /* R */
            hw[i + 3u] = sw[i + 3u];                    /* A */
        }
    }

    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 0u, &rep) == 1,
          "Exact BGRA8 hardware vs RGBA8 golden comparison passes");
    CHECK(rep.total_pixels == 16u && rep.exact_matches == 16u &&
          rep.within_tol_matches == 16u && rep.mismatches == 0u &&
          rep.max_channel_delta == 0u && !rep.has_mismatch,
          "Exact comparison reports 16/16 exact pixels and zero delta");

    /* Corrupt one hardware red channel (sw R stored in hw[2]) by +2 at pixel (2,1). */
    const size_t bad_i = ((size_t)1u * w + 2u) * 4u;
    hw[bad_i + 2u] = (uint8_t)(sw[bad_i + 0u] + 2u);
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 0u, &rep) == 0,
          "+2 LSB drift rejected with tol_lsb=0");
    CHECK(rep.mismatches == 1u && rep.exact_matches == 15u && rep.within_tol_matches == 15u &&
          rep.max_channel_delta == 2u && rep.has_mismatch &&
          rep.first_bad_x == 2u && rep.first_bad_y == 1u,
          "Mismatch report pinpoints exact (x,y) and max_channel_delta=2");
    const uint8_t got_rgba[4] = { hw[bad_i + 2u], hw[bad_i + 1u], hw[bad_i + 0u], hw[bad_i + 3u] };
    CHECK(rep.first_bad_got == nvmtl_g2_probe_pack_rgba(got_rgba) &&
          rep.first_bad_want == nvmtl_g2_probe_pack_rgba(&sw[bad_i]),
          "Mismatch report decodes BGRA memory to RGBA got/want words");
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 2u, &rep) == 1,
          "+2 LSB drift accepted with tol_lsb=2");
    CHECK(rep.mismatches == 0u && rep.exact_matches == 15u && rep.within_tol_matches == 16u &&
          rep.max_channel_delta == 2u && !rep.has_mismatch,
          "Tolerance=2 comparison counts 15 exact + 1 within-tol, zero mismatches");

    /* Second pixel with delta 7; tolerance=2 must now see 2 mismatches with max delta 7. */
    const size_t bad2_i = ((size_t)3u * w + 0u) * 4u;
    hw[bad2_i + 1u] = (uint8_t)(sw[bad2_i + 1u] + 7u);
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 2u, &rep) == 0,
          "Delta 7 rejected with tol_lsb=2");
    CHECK(rep.mismatches == 1u && rep.max_channel_delta == 7u && rep.has_mismatch &&
          rep.first_bad_x == 0u && rep.first_bad_y == 3u,
          "Within-tol +2 pixel skipped; delta=7 mismatch pinpoints (0,3) with max delta=7");
    /* Add a third +5 delta on pixel (2,1) -> two mismatches at tol 2, first remains (0,3). */
    hw[bad_i + 2u] = (uint8_t)(sw[bad_i + 0u] + 5u);
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 2u, &rep) == 0 &&
          rep.mismatches == 2u && rep.max_channel_delta == 7u &&
          rep.first_bad_x == 2u && rep.first_bad_y == 1u,
          "Two out-of-tolerance mismatches tracked with max delta=7 and first bad (2,1)");
    hw[bad_i + 2u] = (uint8_t)(sw[bad_i + 0u] + 2u);
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, h, 7u, &rep) == 1 && rep.mismatches == 0u,
          "Delta 7 accepted with tol_lsb=7");

    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(NULL, sw, w, h, 2u, &rep) == 0 &&
          rep.total_pixels == 0u,
          "compare rejects NULL hardware buffer cleanly");
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, NULL, w, h, 2u, &rep) == 0,
          "compare rejects NULL golden buffer cleanly");
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, 0u, h, 2u, &rep) == 0,
          "compare rejects zero width cleanly");
    CHECK(nvmtl_g2_probe_compare_bgra_to_rgba(hw, sw, w, 0u, 2u, NULL) == 0,
          "compare rejects zero height with NULL report");
}

/* ---- Test 5: Fail-Closed Fallback Suite & Validator Negative Patch Utilities ------------------------------------- */

static void test_fallback_and_validator_negative(void)
{
    nvmtl_g2_scene_spec spec;
    nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_FALLBACK_REJECTION, &spec);
    CHECK(spec.expect_fallback == 1 && strcmp(spec.name, "3d-fallback-rejection") == 0 &&
          strcmp(spec.cli_key, "fallback") == 0,
          "Fallback scene spec pinned");

    nvmtl_g2_probe_vas vas;
    nvmtl_g2_probe_make_fake_vas(&spec, &vas);

    nvmtl_g2_probe_fallback_result fr;
    CHECK(nvmtl_g2_probe_run_fallback_checks(&vas, &fr) == 1,
          "All 4 fail-closed gate checks pass (MSAA, SPI 0x0F00, SPI 0x1000, merged PWS+fence)");
    CHECK(fr.msaa_ok && fr.spi_0f00_ok && fr.spi_1000_ok && fr.merged_pws_ok &&
          fr.merged_reason_ok == 1u,
          "Fallback suite records individual pass flags and clean merged-PWS rejection reason");
    CHECK((fr.msaa_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u &&
          (fr.spi_0f00_mask & NVMTL_G2_REJECT_SHADER_META) != 0u &&
          (fr.spi_1000_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Fallback rejection bitmasks match exact reject reasons");
    CHECK(fr.merged_dw > 0u && fr.merged_dw < 4096u,
          "Merged PWS+fence patch reports exact offending post-pass dword offset");

    /* Patch helper edge cases. */
    {
        uint32_t small[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
        uint32_t dw = 0u;
        CHECK(nvmtl_g2_probe_patch_merged_pws_fence(NULL, 4u, &dw) == 0,
              "patch_merged_pws_fence rejects NULL IB");
        CHECK(nvmtl_g2_probe_patch_merged_pws_fence(small, 0u, &dw) == 0,
              "patch_merged_pws_fence rejects zero ndw");
        /* Valid type-3 NOP packet only (no PWS RELEASE_MEM). */
        uint32_t nop_ib[2] = { NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NOP, 1u), 0u };
        CHECK(nvmtl_g2_probe_patch_merged_pws_fence(nop_ib, 2u, &dw) == 0,
              "patch_merged_pws_fence returns 0 when no PWS RELEASE_MEM exists");
    }

    /* Direct validator merged-PWS test: patch PWS w2 to DATA_SEL=64BIT (w1 stays PWS_ENABLE=1). */
    {
        nvmtl_g2_scene_spec s1;
        nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR, &s1);
        nvmtl_g2_probe_vas v1;
        nvmtl_g2_probe_make_fake_vas(&s1, &v1);
        nvmtl_g2_probe_bundle b1;
        uint32_t words[2048];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, words, sizeof(words) / sizeof(words[0]));
        CHECK(nvmtl_g2_probe_build_scene(&s1, &v1, &b1) == 1 &&
              nvmtl_g2_emit_pass(&ib, &b1.pass, NULL) == NVMTL_G2_OK,
              "Scene 1 emits IB for direct merged-PWS validator test");
        uint32_t patch_dw = 0u;
        CHECK(nvmtl_g2_probe_patch_merged_pws_fence(ib.buf, ib.ndw, &patch_dw) == 1,
              "Merged PWS+fence patch applies to Scene 1 IB");
        /* Corrupt PWS payload w2 to DATA_SEL=64BIT while keeping PWS_ENABLE=1. */
        nvmtl_g2_validate_info_t vi;
        const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vi);
        CHECK(vst == NVMTL_G2_ERR_VALIDATE && vi.first_bad_dw == patch_dw &&
              vi.error_reason != NULL &&
              strstr(vi.error_reason, "never combine PWS_ENABLE=1") != NULL,
              "Direct merged PWS+64BIT fence packet rejected at exact w2 offset");

        /* Also reject PWS flush followed by fence BEFORE PWS ACQUIRE_MEM: swap fence earlier by
         * zeroing the ACQUIRE_MEM packet into a NOP and verifying fence is now un-preceded by ACQ. */
        nvmtl_gfx11_ib_init(&ib, words, sizeof(words) / sizeof(words[0]));
        CHECK(nvmtl_g2_probe_build_scene(&s1, &v1, &b1) == 1 &&
              nvmtl_g2_emit_pass(&ib, &b1.pass, NULL) == NVMTL_G2_OK,
              "Scene 1 re-emits clean IB for fence-before-ACQUIRE negative test");
        flush_scan_t fs;
        CHECK(scan_split_flush_packets(ib.buf, ib.ndw, &fs) == 1 && fs.acq_dw != (size_t)-1,
              "Clean split flush scan locates PWS ACQUIRE_MEM");
        /* Turn the PWS ACQUIRE_MEM header into a 1-payload NOP (header + next dword) and null its
         * second dword to avoid looking like a valid packet; then the fence is preceded by no ACQ.
         * Since packet framing length changes, instead replace its PWS_ENA2/PWS_ENA bits with 0 so
         * the packet remains a valid ACQUIRE_MEM but is no longer a PWS ACQUIRE_MEM. */
        ib.buf[fs.acq_dw + 1u] &= ~NVMTL_GFX11_S_581B_PWS_ENA2(1u);
        ib.buf[fs.acq_dw + 6u] &= ~NVMTL_GFX11_S_586B_PWS_ENA(1u);
        memset(&vi, 0, sizeof vi);
        const nvmtl_g2_status_t fst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vi);
        CHECK(fst == NVMTL_G2_ERR_VALIDATE && vi.first_bad_dw == (uint32_t)fs.fence_dw &&
              vi.error_reason != NULL &&
              strstr(vi.error_reason, "must follow PWS flush RELEASE_MEM + PWS ACQUIRE_MEM") != NULL,
              "Validator rejects 64-bit fence RELEASE_MEM not preceded by PWS ACQUIRE_MEM");
    }
}

/* ---- Test 6: Strict CLI Safety Gate & Integrated Offline Dry-Run Runner ------------------------------------------ */

static void test_cli_and_dry_run_runner(void)
{
    nvmtl_g2_probe_cli_opts opts;
    const char *bad = NULL;

    {
        char *argv[] = { "native_render_g2_probe" };
        CHECK(nvmtl_g2_probe_parse_cli(1, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK,
              "CLI default parses OK");
        CHECK(opts.live_flag == 0 && opts.live_ack == 0 && opts.suite_mode == 1 &&
              opts.explicit_scene == 0 && opts.verbose == 0 && opts.check_padding == 1 &&
              opts.tol_override == -1 && opts.timeout_ms == 2000u &&
              opts.single_id == NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR,
              "CLI defaults to dry-run full suite with 2000ms timeout and tol auto");
    }
    {
        char *argv[] = { "native_render_g2_probe", "--dry-run", "--suite", "--verbose" };
        CHECK(nvmtl_g2_probe_parse_cli(4, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK &&
              opts.live_flag == 0 && opts.suite_mode == 1 && opts.verbose == 1,
              "CLI --dry-run --suite --verbose parses OK");
    }
    {
        char *argv[] = { "native_render_g2_probe", "-v", "--scene", "depth", "--tol", "5",
                         "--no-pad-check", "--timeout-ms", "500" };
        CHECK(nvmtl_g2_probe_parse_cli(9, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK,
              "CLI short/alias flags parse OK");
        CHECK(opts.verbose == 1 && opts.explicit_scene == 1 && opts.suite_mode == 0 &&
              opts.single_id == NVMTL_G2_SCENE_DEPTH_OCCLUSION &&
              opts.tol_override == 5 && opts.check_padding == 0 && opts.timeout_ms == 500u,
              "CLI --scene depth --tol 5 --no-pad-check --timeout-ms 500 set fields");
    }
    /* All scene aliases and full names. */
    {
        struct { const char *arg; nvmtl_g2_scene_id id; } cases[] = {
            { "indexed", NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR },
            { "tri", NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR },
            { "3d-indexed-triangle-color", NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR },
            { "depth", NVMTL_G2_SCENE_DEPTH_OCCLUSION },
            { "occlusion", NVMTL_G2_SCENE_DEPTH_OCCLUSION },
            { "3d-depth-occlusion", NVMTL_G2_SCENE_DEPTH_OCCLUSION },
            { "mrt2", NVMTL_G2_SCENE_MRT2_DUAL_TARGET },
            { "mrt", NVMTL_G2_SCENE_MRT2_DUAL_TARGET },
            { "dual", NVMTL_G2_SCENE_MRT2_DUAL_TARGET },
            { "3d-mrt2-dual-target", NVMTL_G2_SCENE_MRT2_DUAL_TARGET },
            { "fallback", NVMTL_G2_SCENE_FALLBACK_REJECTION },
            { "reject", NVMTL_G2_SCENE_FALLBACK_REJECTION },
            { "3d-fallback-rejection", NVMTL_G2_SCENE_FALLBACK_REJECTION },
        };
        int all_ok = 1;
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char *argv[] = { "native_render_g2_probe", "--case", (char *)cases[i].arg };
            if (nvmtl_g2_probe_parse_cli(3, argv, &opts, &bad) != NVMTL_G2_PROBE_EXIT_OK ||
                !opts.explicit_scene || opts.suite_mode || opts.single_id != cases[i].id)
                all_ok = 0;
        }
        CHECK(all_ok, "All --scene/--case aliases and full scene names resolve correctly");
    }
    /* --live WITHOUT --i-understand-live-gpu MUST refuse with exit code 3. */
    {
        char *argv[] = { "native_render_g2_probe", "--live", "--suite" };
        CHECK(nvmtl_g2_probe_parse_cli(3, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_LIVE_NO_ACK,
              "CLI --live --suite without ack refuses with exit code 3");
        CHECK(opts.live_flag == 1 && opts.live_ack == 0,
              "CLI records live flag but no ack before refusal");
    }
    /* --live WITH ack parses OK (NOT executed here). */
    {
        char *argv[] = { "native_render_g2_probe", "--live", "--i-understand-live-gpu", "--suite" };
        CHECK(nvmtl_g2_probe_parse_cli(4, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK &&
              opts.live_flag == 1 && opts.live_ack == 1 && opts.suite_mode == 1,
              "CLI --live --i-understand-live-gpu --suite parses OK");
    }
    /* Help exits 0. */
    {
        char *argv[] = { "native_render_g2_probe", "--help" };
        CHECK(nvmtl_g2_probe_parse_cli(2, argv, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK &&
              opts.show_help == 1,
              "CLI --help exits 0 with show_help flag");
        char *argv2[] = { "native_render_g2_probe", "-h" };
        CHECK(nvmtl_g2_probe_parse_cli(2, argv2, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK &&
              opts.show_help == 1,
              "CLI -h exits 0 with show_help flag");
    }
    /* Invalid args/scenes/tol/timeout return exit code 2. */
    {
        char *a1[] = { "native_render_g2_probe", "--scene", "bogus" };
        bad = NULL;
        CHECK(nvmtl_g2_probe_parse_cli(3, a1, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS &&
              bad != NULL && strcmp(bad, "bogus") == 0,
              "CLI unknown --scene returns exit code 2 and reports bad arg");
        char *a2[] = { "native_render_g2_probe", "--unknown-flag" };
        bad = NULL;
        CHECK(nvmtl_g2_probe_parse_cli(2, a2, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS &&
              bad != NULL && strcmp(bad, "--unknown-flag") == 0,
              "CLI unknown flag returns exit code 2 and reports bad arg");
        char *a3[] = { "native_render_g2_probe", "--tol", "256" };
        CHECK(nvmtl_g2_probe_parse_cli(3, a3, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI --tol 256 out of range returns exit code 2");
        char *a4[] = { "native_render_g2_probe", "--tol", "-1" };
        CHECK(nvmtl_g2_probe_parse_cli(3, a4, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI --tol -1 out of range returns exit code 2");
        char *a5[] = { "native_render_g2_probe", "--tol" };
        CHECK(nvmtl_g2_probe_parse_cli(2, a5, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI missing --tol value returns exit code 2");
        char *a6[] = { "native_render_g2_probe", "--timeout-ms", "0" };
        CHECK(nvmtl_g2_probe_parse_cli(3, a6, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI --timeout-ms 0 out of range returns exit code 2");
        char *a7[] = { "native_render_g2_probe", "--timeout-ms", "10001" };
        CHECK(nvmtl_g2_probe_parse_cli(3, a7, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI --timeout-ms 10001 out of range returns exit code 2");
        char *a8[] = { "native_render_g2_probe", "--timeout-ms" };
        CHECK(nvmtl_g2_probe_parse_cli(2, a8, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI missing --timeout-ms value returns exit code 2");
        char *a9[] = { "native_render_g2_probe", "--tol", "255", "--timeout-ms", "10000" };
        CHECK(nvmtl_g2_probe_parse_cli(5, a9, &opts, &bad) == NVMTL_G2_PROBE_EXIT_OK &&
              opts.tol_override == 255 && opts.timeout_ms == 10000u,
              "CLI boundary --tol 255 and --timeout-ms 10000 accepted");
        char *a10[] = { "native_render_g2_probe", "--scene" };
        CHECK(nvmtl_g2_probe_parse_cli(2, a10, &opts, &bad) == NVMTL_G2_PROBE_EXIT_ARGS,
              "CLI missing --scene value returns exit code 2");
    }

    /* Integrated offline dry-run runner across all 4 scenes (0 IOKit, 0 GPU submissions). */
    for (uint32_t id = 0u; id < NVMTL_G2_SCENE_COUNT; id++) {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec((nvmtl_g2_scene_id)id, &spec);
        CHECK(nvmtl_g2_probe_run_dry_scene(&spec, 1, 0) == NVMTL_G2_PROBE_EXIT_OK,
              "Dry-run scene runner returns PASS (exit 0) for all 4 scenes");
    }
    /* Padding-check disabled path and verbose path also pass. */
    {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR, &spec);
        CHECK(nvmtl_g2_probe_run_dry_scene(&spec, 0, 1) == NVMTL_G2_PROBE_EXIT_OK,
              "Dry-run scene runner works with verbose=1 and padding check disabled");
        nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_FALLBACK_REJECTION, &spec);
        CHECK(nvmtl_g2_probe_run_dry_scene(&spec, 1, 1) == NVMTL_G2_PROBE_EXIT_OK,
              "Dry-run fallback scene works with verbose=1");
    }
}

int main(void)
{
    test_stage3_3d_isa_and_metadata();
    test_scene_builder_and_pm4_validation();
    test_software_golden_scenes();
    test_bgra_readback_compare();
    test_fallback_and_validator_negative();
    test_cli_and_dry_run_runner();

    printf("test_native_render_g2_probe: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
