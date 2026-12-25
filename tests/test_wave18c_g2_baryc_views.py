#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 18C Track 2 (W18C-NM2, Item 273) offline BARYC whitelist & texture-view/upload hardening contract.

Verifies the driver-side (pure userland, bundle-only) Wave 18C Track 2 implementation:
  * GFX11 1x SPI_BARYC_CNTL whitelist {0x00020000 SAMPLE, 0x00000000 CENTER only with POS_FLOAT_ENA
    (0x00000F00)} shared across the G2 runtime compile/meta gates, the G2 raw IB and multipass validators,
    and the G1 runtime PS validator. The fallback header keeps every TU standalone on origin/main and binds
    to W18C-NM1's authoritative nvmtl_gfx11_spi_baryc.h when present.
  * Cold-state preamble reset stays at 0x00020000 (safe default before the PS pipeline emits its own value).
  * Texture-view fail-closed guard in NVMTLObjects.m setFragmentTexture:atIndex: (_g2Cap): a view with a
    nonzero base slice/level or a changed pixel format/texture type latches UNSUPPORTED_TEXTURE, logs exact
    slot/baseSlice/baseLevel/viewFmt/rootFmt/viewType/rootType under NVMTL_RENDER_G2_LOG=1, and is never
    admitted into _g2Cap. Defense-in-depth rejects nonzero slice/mip_level in the G1 T# encoders.
  * Multi-slice CPU upload for MTLTextureType2DArray in replaceRegion:mipmapLevel:slice:withBytes:
    bytesPerRow:bytesPerImage: (bytesPerImage default, arrayLength bounds, overflow guards, VkImage +
    _g2NativeBuf mirror stay strictly consistent).
  * Frozen invariants: kKextBuild = 36, 37 capture diagnostic bits, 13 G2 fallback buckets, 4x MSAA
    fail-closed pins (0x400/0x800), GFX_TEX_EXT stays exact-"1" opt-in.

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


BARYC_FALLBACK_TOKENS = (
    "#if defined(__has_include)",
    '#if __has_include("nvmtl_gfx11_spi_baryc.h")',
    '#include "nvmtl_gfx11_spi_baryc.h"',
    "#ifndef NVMTL_GFX11_SPI_BARYC_H",
    "#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u",
    "#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u",
    "#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u",
    "#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u",
    "nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl)",
    "nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)",
)


def main() -> int:
    failures: list[str] = []

    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    g2_c = read("src/nmplugin/nvmtl_native_render_g2.c")
    g1_rt_c = read("src/nmplugin/nvmtl_native_render_g1_runtime.c")
    g1_exec_c = read("src/nmplugin/nvmtl_native_render_g1_exec.c")
    g1_exec_h = read("src/nmplugin/nvmtl_native_render_g1_exec.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")

    # --- Shared BARYC whitelist fallback/binding in every G2/G1 TU ---
    for name, src in (("g2_runtime.c", rt_c), ("g2.c", g2_c), ("g1_runtime.c", g1_rt_c)):
        for tok in BARYC_FALLBACK_TOKENS:
            if tok not in src:
                failures.append(f"{name} missing shared SPI_BARYC_CNTL whitelist token: {tok}")

    # --- G2 runtime compile / meta gates use the whitelist + exact hex/ENA ---
    for tok in (
        "nvmtl_gfx11_spi_baryc_valid(sh->spi_baryc_cntl, sh->spi_ps_input_ena)",
        "nvmtl_gfx11_spi_baryc_valid(out->spi_baryc_cntl, out->spi_ps_input_ena)",
        "nvmtl_gfx11_spi_baryc_valid(ps->spi_baryc_cntl, ps->spi_ps_input_ena)",
        "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing BARYC whitelist gate: {tok}")
    if "NVMTL_G2_RUNTIME_SPI_BARYC_CNTL" in rt_c:
        failures.append("g2_runtime.c still hard-requires NVMTL_G2_RUNTIME_SPI_BARYC_CNTL")
    if rt_c.count("PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid") < 3:
        failures.append("g2_runtime.c BARYC diagnostics do not cover all three validation sites")

    # --- G2 raw IB validator + multipass validator whitelist + cold reset preserved ---
    for tok in (
        "if (!nvmtl_gfx11_spi_baryc_valid_1x_raw(v))",
        "if (!saw_baryc_write || !nvmtl_gfx11_spi_baryc_valid_1x_raw(cur_baryc_cntl))",
        "SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
        "g2_emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0x00020000u)",
    ):
        if tok not in g2_c:
            failures.append(f"g2.c missing BARYC whitelist/cold-reset token: {tok}")
    if g2_c.count("SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)") < 2:
        failures.append("g2.c raw IB + multipass validators must both carry the new BARYC message")
    if "SPI_BARYC_CNTL != 0x00020000 (GFX11 sample invariant)" in g2_c:
        failures.append("g2.c still carries the old single-value BARYC invariant message")

    # --- G1 runtime PS parity ---
    for tok in (
        "if (!nvmtl_gfx11_spi_baryc_valid(ps->spi_baryc_cntl, ps->spi_ps_input_ena))",
        "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA",
    ):
        if tok not in g1_rt_c:
            failures.append(f"g1_runtime.c missing BARYC whitelist parity token: {tok}")

    # --- Texture-view fail-closed guard in NVMTLObjects.m (_g2Cap) ---
    for tok in (
        "const uint32_t view_base_slice = nt ? nt->_baseSlice : 0u;",
        "const uint32_t view_base_level = nt ? nt->_baseLevel : 0u;",
        "const uint32_t view_fmt = (uint32_t)[nt pixelFormat];",
        "const uint32_t root_fmt = (uint32_t)[fRoot pixelFormat];",
        "const uint32_t view_type = (uint32_t)[nt textureType];",
        "const uint32_t root_type = (uint32_t)[fRoot textureType];",
        "const int view_rejected = (view_base_slice != 0u || view_base_level != 0u ||",
        "view_fmt != root_fmt || view_type != root_type);",
        'nvmtl-g2: texture view rejected slot=%u baseSlice=%u baseLevel=%u viewFmt=%u rootFmt=%u viewType=%u rootType=%u',
        "nvmtl_g2_runtime_log_line(vline);",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing texture-view fail-closed guard token: {tok}")
    # Wave 19 / Item 292 moved the sampled-texture shape verdict to a deferred runtime resolution; the
    # structural texture-view rejection remains an eager capture latch.
    if objs.count("nvmtl_g2_runtime_capture_note_ineligible(_g2Cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);") < 1:
        failures.append("NVMTLObjects.m view rejection must latch UNSUPPORTED_TEXTURE on _g2Cap")
    # Rejected views must not be admitted into _g2Cap: set_frag_texture_ex lives in the else branch.
    i_rej = objs.find("if (view_rejected) {")
    i_else = objs.find("} else {", i_rej if i_rej >= 0 else 0)
    i_set = objs.find("nvmtl_g2_runtime_capture_set_frag_texture_ex(_g2Cap, (uint32_t)i, &gsurf, g2_fmt);")
    if i_rej < 0 or i_else < 0 or i_set < 0 or not (i_rej < i_else < i_set):
        failures.append("NVMTLObjects.m admits a rejected texture view into _g2Cap (set_frag_texture_ex outside else)")

    # --- G1 T# encoder defense-in-depth: nonzero slice/mip_level rejected fail-closed ---
    for tok in (
        "if (t->mip_level != 0u || t->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;",
        "if (surf->mip_level != 0u || surf->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;",
    ):
        if tok not in g1_exec_c:
            failures.append(f"g1_exec.c missing view slice/mip fail-closed guard: {tok}")
    if g1_exec_c.count("if (t->mip_level != 0u || t->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;") < 2:
        failures.append("g1_exec.c must guard both linear and tiled-depth T# encoders against slice/mip offsets")
    for tok in (
        "uint32_t               mip_level;      /* must be 0 */",
        "uint32_t               slice;          /* must be 0 */",
        "uint32_t                        mip_level;      /* must be 0 (Wave 18C W18C-NM2 view guard) */",
        "uint32_t                        slice;          /* must be 0 (Wave 18C W18C-NM2 view guard) */",
    ):
        if tok not in g1_exec_h:
            failures.append(f"g1_exec.h missing explicit view offset fields: {tok}")
    for tok in (
        "ex.mip_level = ts->mip_level;",
        "ex.slice = ts->slice;",
        "td.mip_level = ts->mip_level;",
        "td.slice = ts->slice;",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c does not forward view slice/mip offsets to the T# encoder: {tok}")

    # --- Multi-slice 2DArray CPU upload (depth > 1) ---
    for tok in (
        "const BOOL arr2d = im->mtl_type == 3;",
        "else if (arr2d && region.size.depth > 1) nz = region.size.depth;",
        "if (nz == 0 || start > arr_len || nz > arr_len - start)",
        "array slice range %lu+%lu exceeds arrayLength %lu — REFUSED",
        "if (__builtin_mul_overflow(row, region.size.height, &per))",
        "if (nz > 1 && per > NSUIntegerMax / nz)",
        "const uint32_t layer = (uint32_t)(vol ? region.origin.z + zi",
        "const uint32_t dst_slice = (uint32_t)((arr2d ? start + zi : slice) + _baseSlice);",
        # Wave 18C integration: the mirror call threads the full-plane proof (NM3 hook).
        "slice_region, (const uint8_t *)bytes + zi * per, row,",
        "slice_full))",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing 2DArray multi-slice upload token: {tok}")
    if objs.count("for (NSUInteger zi = 0; zi < nz") < 2:
        failures.append("NVMTLObjects.m multi-slice upload must loop both VkImage and _g2NativeBuf mirror")

    # --- Frozen invariants ---
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count/positions changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("frozen G2 fallback bucket count changed (must stay 13)")
    for tok in ("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
                "resolve action requires 4x MSAA source"):
        if tok not in rt_c:
            failures.append(f"4x MSAA fail-closed pin missing: {tok}")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    if "gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'" not in loader_c:
        failures.append("GFX_TEX_EXT exact-\"1\" opt-in pin missing (must stay default-OFF)")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave18c_g2_baryc_views: OK (BARYC whitelist across G2/G1, texture-view fail-closed guard, "
          "G1 T# slice/mip rejection, 2DArray multi-slice upload, frozen invariants; offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
