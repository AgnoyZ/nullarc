#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 293 offline contract: unused sampled textures are not acquired or tracked at G2 commit.

Verifies the source-level contract for excluding bound-but-unused fragment texture native buffers from
G2 commit coherency acquisition and sampled-surface usage, fail-closed when AIR texture metadata is
unknown, without changing any gate defaults or hardware behavior.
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

    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    doc = read("docs/item293-unused-sampled-texture-native-buf.md")

    for tok in (
        "uint32_t ps_tex_usage_valid;",
        "uint32_t ps_live_tex_mask;",
        "static void g2_rt_pipeline_parse_texture_usage(const char *air, uint32_t stage,",
        "nvmtl_air_nir_parse_graphics_texture_usage(air, stage, &tm, &sm, err, sizeof err)",
        "g2_rt_pipeline_parse_texture_usage(pcopy, NULLARC_AIR_NIR_STAGE_FRAGMENT,",
        "static uint32_t g2_rt_draw_live_texture_mask(const nvmtl_g2_runtime_capture *cap, uint32_t draw_idx)",
        "static int g2_rt_native_buf_is_attachment_or_ibo(const nvmtl_g2_runtime_capture *cap, void *nb)",
        "static int g2_rt_native_buf_needed_by_live_texture_slots(const nvmtl_g2_runtime_capture *cap, void *nb,",
        "return g2_rt_native_buf_needed_by_live_texture_slots(cap, r->nb, r->va, r->size);",
        "if (g2_rt_native_buf_is_attachment_or_ibo(cap, r->nb)) return 1;",
        "tmask &= g2_rt_draw_live_texture_mask(cap, di);",
        "pl->ps_tex_usage_valid ? pl->ps_live_tex_mask : 0xFFFFFFFFu",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing Item 293 token: {tok}")

    # Unknown texture metadata must stay valid==0 => all live; no-draw capture must keep acquisition.
    i = rt_c.find("static void g2_rt_pipeline_parse_texture_usage(")
    j = rt_c.find("\n}\n", i) if i >= 0 else -1
    if i < 0 or j < 0:
        failures.append("g2_runtime.c texture usage parser not found")
    else:
        body = rt_c[i:j]
        if "*valid_out = 0u;" not in body or "*valid_out = 1u;" not in body:
            failures.append("texture usage parser must fail closed (valid=0) then set valid=1 on success")
    i = rt_c.find("static int g2_rt_native_buf_needed_by_live_texture_slots(")
    j = rt_c.find("\n}\n", i) if i >= 0 else -1
    if i < 0 or j < 0:
        failures.append("g2_runtime.c texture native-buf liveness helper not found")
    else:
        body = rt_c[i:j]
        if "if (nd == 0u) return 1;" not in body or "if (!referenced) return 1;" not in body:
            failures.append("texture native-buf liveness must fail closed for no-draw / non-texture references")

    # Loader helper from Item 292 is reused (no private duplicate parser).
    for tok in (
        "int nvmtl_air_nir_parse_graphics_texture_usage(const char *ll, uint32_t stage,",
        "air_gfx_args_list_present",
        "graphics texture usage metadata is unavailable",
    ):
        if tok not in loader_c:
            failures.append(f"loader.c missing reused texture usage token: {tok}")
    if "nvmtl_air_nir_parse_graphics_texture_usage" not in read("src/nmplugin/nvmtl_air_nir_loader.h"):
        failures.append("loader.h missing texture usage API declaration")

    for tok in (
        "test_item293_unused_texture_commit_liveness",
        "Item293: unused bound 2DArray texture native buffer is excluded from commit acquisition",
        "Item293: attachment native buffer remains in commit acquisition",
        "Item293: unused bound texture is excluded from sampled-surface usage",
        "Item293: live declared texture native buffer remains in commit acquisition",
        "Item293: unknown AIR texture metadata keeps the texture native buffer live (fail closed)",
        "Item293: no-draw capture keeps the texture native buffer live (fail closed)",
        "Item293: unused texture native buffer excluded while the G2 pass encodes natively",
    ):
        if tok not in test_c:
            failures.append(f"runtime test missing Item 293 coverage token: {tok}")
    if "test_item293_unused_texture_commit_liveness();" not in test_c:
        failures.append("runtime test main does not invoke test_item293_unused_texture_commit_liveness")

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

    for tok in (
        "Item 293", "Item 292", "commonprofile_frag", "air.arg_unused",
        "g2_rt_pipeline_parse_texture_usage", "g2_rt_commit_native_buf_needed",
        "g2_rt_native_buf_needed_by_live_texture_slots", "nvmtl_g2_runtime_capture_surface_usage",
        "GFX_TEX_EXT", "kKextBuild", "36", "offline",
        "No SceneKit hardware success claim", "stage/slot/metal_index/offset/size/storage",
    ):
        if tok not in doc:
            failures.append(f"docs/item293-unused-sampled-texture-native-buf.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item293_unused_texture_commit_liveness: OK (unused sampled-texture commit/surface liveness "
          "exclusion, live/unknown fail-closed; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
