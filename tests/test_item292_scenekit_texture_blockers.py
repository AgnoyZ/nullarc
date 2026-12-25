#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 292 offline contract: SceneKit commonprofile sampled-texture blocker.

Verifies the source-level contract for the deferred sampled-texture shape verdict and unused-slot
pruning introduced on top of Item 273/285/287 without changing any default gate:
  * AIR/NIR texture-usage helper parses declared [[texture(N)]] / [[sampler(N)]] masks without
    compiled counts, rejects missing argument metadata fail-closed, and preserves unused arg skipping.
  * G2 runtime records a deferred sampled-texture shape rejection per slot (ineligible_mask stays
    untouched), resolves it at encode against the PS live texture mask before compilation, keeps
    live unsupported shapes fail-closed with UNSUPPORTED_TEXTURE + non2d_or_mip_tex, and prunes
    bound-but-undeclared texture/sampler slots before Set-0 table construction.
  * ObjC SceneKit capture calls the deferred API after admitting the texture; structural view
    rejection remains an eager latch.
  * Frozen invariants: exact-1 default-OFF GFX_TEX_EXT / G2 Private / G2 Managed gates, 4x MSAA
    fail-closed 0x400/0x800, 37 capture diag bits, 13 G2 fallback buckets, kKextBuild=36,
    Wave32 compute interlock, and no live/hardware claim.

Strictly offline: no Metal/GPU call, no live probe, no system change.
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    failures: list[str] = []

    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    loader_h = read("src/nmplugin/nvmtl_air_nir_loader.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    doc = read("docs/item292-scenekit-sampled-texture-blockers.md")

    # --- Loader texture-usage helper ---
    for tok in (
        "int nvmtl_air_nir_parse_graphics_texture_usage(const char *ll, uint32_t stage,",
        "uint32_t *tex_mask_out,",
        "uint32_t *samp_mask_out,",
        "static int air_gfx_args_list_present(const char *ll, const char *stage_key)",
        "graphics texture usage metadata is unavailable",
        "bm.tex_slots[k].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER",
        "*tex_mask_out = tm;",
        "*samp_mask_out = sm;",
        "air_parse_graphics_bindings_impl(ll, stage, 0, 0u, 0u, 0u, 0, &bm, sub, sizeof sub)",
    ):
        if tok not in loader_c:
            failures.append(f"loader.c missing texture usage token: {tok}")
    for tok in (
        "int nvmtl_air_nir_parse_graphics_texture_usage(const char *ll, uint32_t stage,",
        "uint32_t *tex_mask_out,",
        "uint32_t *samp_mask_out,",
        "usage unknown => every bound slot is live",
    ):
        if tok not in loader_h:
            failures.append(f"loader.h missing texture usage declaration/doc: {tok}")

    # --- Runtime deferred shape + pruning ---
    for tok in (
        "void nvmtl_g2_runtime_capture_note_texture_shape_deferred(nvmtl_g2_runtime_capture *cap,",
        "uint32_t nvmtl_g2_runtime_capture_deferred_texture_mask(const nvmtl_g2_runtime_capture *cap)",
        "uint32_t tex_shape_deferred_mask;",
        "uint32_t tex_shape_deferred_type[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];",
        "cap->tex_shape_deferred_mask &= ~(1u << slot);",
        "static uint32_t g2_rt_compiled_live_slot_mask(const nvmtl_g1_runtime_compiled_shader *psc, int want_sampler)",
        "nvmtl_air_nir_parse_graphics_texture_usage(lpl->ps_air,",
        "const uint32_t bad_live = cap->tex_shape_deferred_mask &",
        "sampled texture shape rejected on live PS slot: %s",
        "g2_rt_capture_latch(mcap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX);",
        "const uint32_t eff_tex_mask = cap->draw_frag_tex_mask[i] &",
        "const uint32_t eff_samp_mask = cap->draw_frag_samp_mask[i] &",
        "g2_rt_build_set0_table(psc, cap->draw_frag_tex[i], cap->draw_frag_tex_fmt[i],",
        "eff_tex_mask, cap->draw_frag_samp[i],",
        "cap->draw_frag_samp_compare[i], eff_samp_mask,",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing Item 292 token: {tok}")
    for tok in (
        "void nvmtl_g2_runtime_capture_note_texture_shape_deferred(nvmtl_g2_runtime_capture *cap,",
        "uint32_t nvmtl_g2_runtime_capture_deferred_texture_mask(const nvmtl_g2_runtime_capture *cap);",
        "Never changes the frozen ineligible_mask at capture time.",
    ):
        if tok not in rt_h:
            failures.append(f"g2_runtime.h missing deferred shape API/doc: {tok}")

    # The deferred API must not latch ineligible_mask itself; only the encode resolution may latch.
    i_def = rt_c.find("void nvmtl_g2_runtime_capture_note_texture_shape_deferred(")
    i_end = rt_c.find("\n}\n", i_def) if i_def >= 0 else -1
    if i_def < 0 or i_end < 0:
        failures.append("g2_runtime.c deferred shape implementation not found")
    else:
        body = rt_c[i_def:i_end]
        if "ineligible_mask" in body or "g2_rt_capture_latch" in body:
            failures.append("deferred shape recorder must not latch ineligible_mask at capture time")

    # --- ObjC capture call site ---
    for tok in (
        "const int tex_shape_ok = nvmtl_g2_sampled_texture_supported_ex((uint32_t)[nt textureType],",
        "if (!tex_shape_ok)",
        "nvmtl_g2_runtime_capture_note_texture_shape_deferred(_g2Cap, (uint32_t)i,",
        "nvmtl_g2_runtime_capture_note_ineligible(_g2Cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);",
        "nvmtl-g2: texture view rejected slot=%u baseSlice=%u baseLevel=%u viewFmt=%u rootFmt=%u viewType=%u rootType=%u",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing Item 292 capture token: {tok}")
    # Shape guard no longer eagerly latches; verify the shape block around tex_shape_ok has no note_ineligible.
    i_shape = objs.find("const int tex_shape_ok = nvmtl_g2_sampled_texture_supported_ex(")
    i_set = objs.find("nvmtl_g2_runtime_capture_set_frag_texture_ex(_g2Cap, (uint32_t)i, &gsurf, g2_fmt);", i_shape)
    if i_shape < 0 or i_set < 0 or i_set < i_shape:
        failures.append("ObjC shape guard/set_frag_texture_ex ordering not found")
    else:
        block = objs[i_shape:i_set]
        if "note_ineligible(_g2Cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);" in block:
            failures.append("ObjC sampled-texture shape guard still eagerly latches ineligible")
        if "note_texture_shape_deferred" in block:
            failures.append("ObjC must defer after set_frag_texture_ex (rebind clears pending state)")

    # --- Bounded model tests are present and invoked ---
    for tok in (
        "test_item292_deferred_texture_shape_guard",
        "Item292: bound unused 2DArray texture is inert; live-texture-free PS encodes natively",
        "Item292: live 2DArray slot 0 deferred rejection fails closed before compile/submit",
        "Item292: bound unused cube slot 0 pruned; live 2DArray slot 1 builds a 2-slot Set-0 table",
        "Item292: rebinding the texture slot clears its deferred shape rejection",
        "Item292: live shape rejection keeps non2d_or_mip_tex and exact texture shape detail",
        "kItem292PsUnusedTextures",
        "kItem292PsLive2dArray",
        "kItem292PsUnusedCubeLive2dArray",
    ):
        if tok not in test_c:
            failures.append(f"runtime test missing Item 292 coverage token: {tok}")
    if "test_item292_deferred_texture_shape_guard();" not in test_c:
        failures.append("runtime test main does not invoke test_item292_deferred_texture_shape_guard")

    # --- Frozen invariants ---
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    for tok in (
        "int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)",
        "gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'",
        "return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
    ):
        if tok not in loader_c:
            failures.append(f"GFX_TEX_EXT exact-1 default-OFF invariant missing: {tok}")
    for tok in (
        "NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
        "resolve action requires 4x MSAA source",
        "opts.wave_size = 32u;",
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA / Wave32 invariant missing: {tok}")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    for name in ("NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_RENDER_G2_MANAGED_BUF"):
        if name not in read("src/nmplugin/nvmtl_native_driver.h"):
            failures.append(f"frozen gate missing in driver header: {name}")

    # --- Doc contract ---
    for tok in (
        "Item 292", "SceneKit", "commonprofile_frag", "non2d_or_mip_tex", "GFX_TEX_EXT",
        "nvmtl_air_nir_parse_graphics_texture_usage", "note_texture_shape_deferred",
        "g2_rt_build_set0_table", "air.arg_unused", "SPI_BARYC_CNTL", "Item 286",
        "kKextBuild", "36", "offline", "No SceneKit hardware success claim",
    ):
        if tok not in doc:
            failures.append(f"docs/item292-scenekit-sampled-texture-blockers.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item292_scenekit_texture_blockers: OK (deferred unused sampled-texture pruning, "
          "live-slot fail-closed shape gate, frozen gates/invariants; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
