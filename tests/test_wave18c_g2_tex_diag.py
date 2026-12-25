#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 18C Track 2 (W18C-NM2, Item 273) offline G2 texture/T# & binding-count diagnostics contract.

Verifies the driver-side (pure userland, bundle-only) Wave 18C Track 2 diagnostics:
  * T# encode reject diagnostic prints exact descriptor fields:
    slot / ov_fmt / tiling / width x height / pitch / array / alloc / vmid_b (boolean, no raw VA) /
    stride_ok / tex_type / slice / mip.
  * Shader compile / meta / invariant failure strings carry binding counts
    (n_tex / n_samp / n_buf / n_inputs / user_sgprs) so the next post-1C cap hit in SceneKit M1 is visible.
  * Per-slot rejected texture shape logging under NVMTL_RENDER_G2_LOG=1 (bounded to 8 per capture) while
    keeping the structured first-shape latch and the frozen 37-bit diag mask intact.
  * _airFcHash 8-byte prefix is surfaced under NVMTL_RENDER_G2_LOG=1 (dead field hygiene).
  * Frozen invariants: 37 capture diag bits, 13 G2 fallback buckets, 4x MSAA fail-closed pins (0x400/0x800),
    kKextBuild = 36.

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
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
    objs = read("src/nmplugin/NVMTLObjects.m")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")

    # --- Expanded T# encode reject diagnostic (exact fields, no raw VA leak) ---
    for tok in (
        "fragment texture T# encode rejected slot=%u ov_fmt=%u tiling=%u %ux%u pitch=%u ",
        "array=%u alloc=%llu vmid_b=%d stride_ok=%d tex_type=%u slice=%u mip=%u",
        "ts->vmid_b_va != 0ull ? 1 : 0, stride_ok,",
        "static _Thread_local char g2_rt_tls_t_desc_err[512];",
        "mi, ov, (uint32_t)ts->tiling, ts->width, ts->height,",
        "ts->row_pitch_bytes, ts->array_length,",
        "(uint32_t)ts->tex_type, ts->slice, ts->mip_level);",
    ):
        if tok not in rt_c:
            failures.append(f"runtime.c missing expanded T# reject diagnostic token: {tok}")
    if "vmid_b=0x" in rt_c or "vmid_b=%llx" in rt_c or "vmid_b=%llu" in rt_c:
        failures.append("T# reject diagnostic leaks a raw VMID-B VA instead of a boolean")
    # The old generic message must be replaced.
    if "fragment texture T# encode rejected (unsupported format/tiling/mip/array/VMID-B VA)" in rt_c:
        failures.append("runtime.c still carries the old generic T# reject message")

    # --- Binding counts in compile / meta / invariant failure strings ---
    if rt_c.count("n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u") < 6:
        failures.append("runtime.c does not include binding counts in enough invariant failure strings")
    for tok in (
        "PS texture binding unsupported (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "VS textures/samplers unsupported (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "PS declares textures/samplers without has_textures (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 direct-layout user_sgprs mismatch (got %u want %u; n_tex=%u n_samp=%u n_buf=%u n_inputs=%u)",
        "G2 textured PS requires bound textures == compiled textures, <= samplers, and Set-0 user SGPRs ",
        "G2 textured PS requires a valid 64B-aligned Set-0 table BDA (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 PS binds textures/samplers without has_textures (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 per-draw PS texture flag disagrees with compiled metadata (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 supports at most 8 buffer BDAs and never exactly 1 user SGPR (ps: n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 requires direct argument layout with zero scalar arguments (ps: n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "G2 requires Wave32 VS/PS (vs=%u ps=%u; n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
        "VS attr-ring export requires buffer BDAs + 4 attr-ring user SGPRs (vs: n_buf=%u n_inputs=%u user_sgprs=%u; ps: n_tex=%u n_samp=%u)",
        "PS spi_ps_input_cntl_count=%u exceeds %u (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
    ):
        if tok not in rt_c:
            failures.append(f"runtime.c missing binding-count diagnostic: {tok}")
    if "g2_rt_inv_errf(" not in rt_c or "static _Thread_local char g2_rt_tls_inv_err[320];" not in rt_c:
        failures.append("runtime.c missing formatted invariant error buffer for hex/ENA/count diagnostics")

    # --- Bounded per-slot rejected texture shape logging (first-shape latch preserved) ---
    for tok in (
        "#define G2_RT_TEX_SHAPE_LOG_MAX 8u",
        "uint32_t tex_shape_logged;",
        "static void g2_rt_log_rejected_tex_shape(nvmtl_g2_runtime_capture *cap,",
        'nvmtl-g2: rejected texture slot=%u type=%u mips=%u array=%u samples=%u format=%u',
        "if (cap->tex_shape_logged >= G2_RT_TEX_SHAPE_LOG_MAX) return;",
        "g2_rt_log_rejected_tex_shape(cap, slot, mtl_tex_type, mip_levels, array_length,",
        "g2_rt_log_rejected_tex_shape(cap, slot, (uint32_t)surf->tex_type, surf->mip_count,",
        "if (cap->tex_shape_valid) return; /* bounded: keep the first offending shape */",
    ):
        if tok not in rt_c:
            failures.append(f"runtime.c missing per-slot rejected texture diagnostic token: {tok}")
    if "tex={slot=%u type=%u mips=%u array=%u samples=%u format=%u}" not in rt_c:
        failures.append("existing structured first-shape latch format changed")
    if "nvmtl-g2: capture latch mask=0x%llx %s" not in rt_c:
        failures.append("existing capture latch log line changed")

    # --- _airFcHash 8-byte prefix under NVMTL_RENDER_G2_LOG=1 ---
    for tok in (
        "nvmtl-g2: FC specs hash=%02x%02x%02x%02x%02x%02x%02x%02x n=%zu",
        "if (airFcHash && nvmtl_g2_runtime_log_enabled()) {",
        "nvmtl_g2_runtime_log_line(fline);",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing _airFcHash diagnostic token: {tok}")

    # --- Frozen invariants ---
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count/positions changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("frozen G2 fallback bucket count changed (must stay 13)")
    hist_block = re.search(r"kHistKeys\[NVMTL_G2_FB_REASON_COUNT\] = \{(.*?)\};", rt_c, re.S)
    if not hist_block or len(re.findall(r'"g2_fallback_[a-z0-9_]+"', hist_block.group(1))) != 13:
        failures.append("frozen 13 G2 fallback histogram keys changed")
    for tok in ("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
                "resolve action requires 4x MSAA source"):
        if tok not in rt_c:
            failures.append(f"4x MSAA fail-closed pin missing: {tok}")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave18c_g2_tex_diag: OK (expanded T# reject fields, binding counts in compile/meta diagnostics, "
          "bounded per-slot texture log, FC hash log, frozen invariants; offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
