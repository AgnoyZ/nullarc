#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 18B Track B (W18B-NM2, Item 272) offline SceneKit capture/remap breadth & diagnostics contract.

Verifies the driver-side (pure userland, bundle-only) Wave 18B Track B implementation:
  * Sparse Metal buffer capture breadth: vertex/fragment capture tables sized to NVMTL_NBUFAT (32 slots),
    vbuf_slot_oob/fbuf_slot_oob latch only for slot >= 32 with the exact offending slot recorded; pipeline
    vertex_layouts capture accepts Metal bufferIndex 0..30 and remaps active layouts to compact G2 slots 0..7.
  * Sparse Metal [[buffer(N)]] indices 0..30 (<= 8 declared per stage) are accepted by the G2 compile validator
    and nvmtl_air_nir_gfx_layout (compact BDA remap); > 8 declared buffers / index >= 31 fail closed.
  * Bound-but-undeclared buffer slots are pruned at draw encode while every declared slot must be bound/valid.
  * Per-draw fragment texture/sampler snapshots and per-draw 64B-aligned Set-0 descriptor tables, wired to
    nvmtl_g2_draw_t.ps_desc_table_va under the shared #ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE contract.
  * NVMTL_RENDER_G2_LOG=1 refusal/shape diagnostics: pass-level nvmtl-g2: refuse even under telemetry
    suppression, exact texture-shape / buffer-slot / attachment-subresource detail, bounded read-only shadow
    compile diagnostic behind capture rejection (zero overhead when the log is unset).
  * Commit-site multipass failure attribution maps to the frozen 13 G2 buckets under
    #ifdef NVMTL_MP_HAS_LAST_FAIL_MASK (standalone fallback preserved), keeping exactly 13 bucket keys.
  * Frozen invariants: kKextBuild = 36, Wave32 interlock, FC/GFX_TEX_EXT exact-"1" default-OFF, 4x MSAA
    fail-closed (0x400/0x800), and the SceneKit probe offline modes (gpu_calls=0; never --live).

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
"""
from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "nmplugin"
OUT = ROOT / "build" / "tests" / "wave18b_nm2"
XCRUN = shutil.which("xcrun")
CLANG = shutil.which("clang") or "clang"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def check_probe_offline(failures: list[str]) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "metal_realapp_scenekit_probe"
    prefix = [XCRUN, "clang"] if XCRUN else [CLANG]
    cmd = prefix + ["-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror"]
    for fw in ("Metal", "SceneKit", "AppKit", "QuartzCore", "Foundation"):
        cmd += ["-framework", fw]
    cmd += [str(ROOT / "tools" / "metal_realapp_scenekit_probe.m"), "-o", str(exe)]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=240)
    if comp.returncode != 0:
        failures.append(f"scenekit probe compile failed: {comp.stderr.strip()[:1200]}")
        return
    for args, must in (
        (("--self-test",), ["failed=0", "gpu_calls=0"]),
        (("--validate-source",), ["failed=0", "gpu_calls=0"]),
        (("--dry-run",), ["gpu_calls=0", "g2_breadth: capture_buffer_slots=32",
                          "metal_max_buffer_index=30", "compact_bda_slots=8",
                          "set0_table_stride=64", "per_draw_texture_snapshot=1"]),
    ):
        r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=60, cwd=str(ROOT))
        if r.returncode != 0 or any(tok not in r.stdout for tok in must):
            failures.append(f"scenekit probe {args} failed rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
    # --live without the explicit acknowledgement must refuse with gpu_calls=0.
    live = subprocess.run([str(exe), "--live"], capture_output=True, text=True, timeout=60, cwd=str(ROOT))
    if live.returncode != 3 or "gpu_calls=0" not in live.stdout:
        failures.append(f"scenekit probe --live refusal failed rc={live.returncode} out={live.stdout!r}")


def main() -> int:
    failures: list[str] = []

    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    g2_h = read("src/nmplugin/nvmtl_native_render_g2.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    driver_h = read("src/nmplugin/nvmtl_native_driver.h")
    layout_h = read("src/nmplugin/nvmtl_air_nir_gfx_layout.h")
    layout_c = read("src/nmplugin/nvmtl_air_nir_gfx_layout.c")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    probe = read("tools/metal_realapp_scenekit_probe.m")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")

    # --- Sparse Metal buffer capture breadth (32 slots) ---
    for tok in ("#define NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS   32u",
                "#define NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS 32u",
                "#define NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS   31u",
                "nvmtl_g2_runtime_vertex_layout vertex_layouts[NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS];"):
        if tok not in rt_h:
            failures.append(f"runtime.h missing sparse-buffer breadth token: {tok}")
    # The compact G2 BDA slot cap and fragment texture/sampler caps must stay unchanged.
    if "#define NVMTL_G2_MAX_BUFFER_SLOTS               8u" not in g2_h:
        failures.append("NVMTL_G2_MAX_BUFFER_SLOTS compact cap changed (must stay 8)")
    for tok in ("#define NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES    8u",
                "#define NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS    8u"):
        if tok not in rt_h:
            failures.append(f"runtime.h fragment texture/sampler cap changed: {tok}")
    if "if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) {" not in rt_c or \
       "if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) {" not in rt_c:
        failures.append("buffer OOB latch does not use the 32-slot capture breadth")
    if "bound vertex buffer slot exceeds" in rt_c or "bound fragment buffer slot exceeds" in rt_c:
        failures.append("bound-but-undeclared buffer slots are still rejected instead of pruned")
    for tok in ("missing declared VS buffer BDA", "missing declared PS buffer BDA",
                "vertex descriptor + VS buffer bindings exceed 8 distinct Metal buffer slots"):
        if tok not in rt_c:
            failures.append(f"runtime.c missing declared-slot/compact-remap guard: {tok}")
    if "NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS" not in objs:
        failures.append("NVMTLObjects.m pipeline vertex_layouts capture is not widened to Metal 0..30")

    # --- Sparse buffer_binding validation (layout helper + runtime compile validator) ---
    for tok in ("nvmtl_air_nir_gfx_layout_validate_sparse_buffers",
                "compact G2 BDA slot limit (max 8)", "sparse Metal buffer binding index exceeds 30",
                "duplicate sparse Metal buffer binding index"):
        if tok not in layout_c and tok not in layout_h:
            failures.append(f"nvmtl_air_nir_gfx_layout missing sparse binding contract: {tok}")
    if "nvmtl_air_nir_gfx_layout_validate_sparse_buffers(out->buffer_binding, out->n_buffers," not in rt_c:
        failures.append("G2 compile validator does not use the sparse buffer binding contract")
    if "declared buffer bindings (%u) exceed the compact G2 BDA slot limit %u" not in rt_c:
        failures.append("G2 compile validator missing explicit >8 declared-buffer diagnostic")

    # --- Per-draw fragment texture/sampler snapshot + per-draw Set-0 tables ---
    for tok in ("draw_frag_tex[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES]",
                "draw_frag_tex_fmt[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES]",
                "draw_frag_samp[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS]",
                "draw_frag_samp_compare[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS]",
                "draw_frag_tex_mask[idx] = cap->frag_tex_mask;",
                "static int g2_rt_build_set0_table(",
                "Set-0 staging capacity exceeded by per-draw descriptor tables",
                "#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE",
                "d->ps_desc_table_va = draw_set0_va ? draw_set0_va[i] : 0ull;",
                "d->ps_desc_table_dirty =",
                "nvmtl_g1_tex_slot_binding slot_map[NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS]",
                "requires 1..8 textures + 0..8 samplers"):
        if tok not in rt_c:
            failures.append(f"runtime.c missing per-draw texture/table contract: {tok}")
    for tok in ("draw_ps_desc_table_count", "draw_ps_desc_table_va[NVMTL_G2_MAX_DRAWS]"):
        if tok not in rt_h:
            failures.append(f"runtime.h missing per-draw Set-0 plan field: {tok}")

    # --- Refusal / shape / shadow-compile diagnostics ---
    for tok in ("void nvmtl_g2_runtime_log_line(const char *line);",
                "void nvmtl_g2_runtime_capture_note_texture_shape(",
                "void nvmtl_g2_runtime_capture_note_attachment_subresource("):
        if tok not in rt_h:
            failures.append(f"runtime.h missing diagnostics API: {tok}")
    for tok in ("void nvmtl_g2_runtime_log_line(const char *line)",
                "nvmtl_g2_runtime_capture_note_texture_shape(nvmtl_g2_runtime_capture *cap,",
                "nvmtl_g2_runtime_capture_note_attachment_subresource(nvmtl_g2_runtime_capture *cap,",
                "tex={slot=%u type=%u mips=%u array=%u samples=%u format=%u}",
                "buf_oob={stage=%s slot=%u}",
                "subres={kind=%s index=%u level=%u slice=%u plane=%u}",
                "g2_rt_shadow_compile_diagnose",
                'nvmtl-g2: shadow-compile pipe=%u vs=%s ps=%s vs_err=\\"%s\\" ps_err=\\"%s\\"',
                'nvmtl-g2: capture latch mask=0x%llx %s',
                'capture marked ineligible %s'):
        if tok not in rt_c:
            failures.append(f"runtime.c missing diagnostics token: {tok}")
    if rt_c.count("if (!g2_rt_suppress_telemetry || nvmtl_g2_runtime_log_enabled())") < 2:
        failures.append("pass-level refusal log is not emitted under telemetry suppression")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count/positions changed (must stay 37)")
    if "nvmtl_g2_runtime_capture_note_texture_shape(_g2Cap, (uint32_t)i," not in objs:
        failures.append("NVMTLObjects.m does not record the rejected sampled texture shape")
    if "nvmtl_g2_runtime_capture_note_attachment_subresource(cap, 0u, i," not in objs or \
       "nvmtl_g2_runtime_capture_note_attachment_subresource(\n                        cap, 1u, 0u," not in objs:
        failures.append("NVMTLObjects.m does not record the offending attachment subresource")

    # --- Commit-site multipass attribution (shared contract + frozen 13 buckets) ---
    for tok in ("#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK", "nvmtl_mp_last_fail_mask()",
                "nvmtl_g2_fb_from_mp_mask(", "nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s",
                "nvmtl_g2_runtime_log_line(mp_line);"):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing multipass attribution contract: {tok}")
    for mp_bit, g2_bit in (("NVMTL_MP_FB_INVARIANT_REJECT", "NVMTL_G2_FB_INVARIANT_REJECT"),
                           ("NVMTL_MP_FB_IO_OR_SUBMIT", "NVMTL_G2_FB_IO_OR_SUBMIT"),
                           ("NVMTL_MP_FB_GATE_OFF", "NVMTL_G2_FB_GATE_OFF"),
                           ("NVMTL_MP_FB_NULL_OR_MALFORMED", "NVMTL_G2_FB_NULL_OR_MALFORMED")):
        if not re.search(rf"\(mp_mask & {mp_bit}\) != 0ull\) g2 \|= {g2_bit};", objs):
            failures.append(f"multipass failure mapping missing {mp_bit} -> {g2_bit}")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("frozen G2 fallback bucket count changed (must stay 13)")
    hist_block = re.search(r"kHistKeys\[NVMTL_G2_FB_REASON_COUNT\] = \{(.*?)\};", rt_c, re.S)
    if not hist_block or len(re.findall(r'"g2_fallback_[a-z0-9_]+"', hist_block.group(1))) != 13:
        failures.append("frozen 13 G2 fallback histogram keys changed")

    # --- Frozen safety invariants ---
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    if "opts.wave_size = 32u;" not in rt_c:
        failures.append("Wave32 interlock missing in G2 graphics compile opts")
    for tok in ("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'",
                "return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
                "return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_FC));"):
        if tok not in loader_c:
            failures.append(f"FC/GFX_TEX_EXT exact-\"1\" default-OFF pin missing: {tok}")
    for tok in ("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
                "resolve action requires 4x MSAA source"):
        if tok not in rt_c:
            failures.append(f"4x MSAA fail-closed pin missing: {tok}")
    # The probe must stay offline-only (no live ack auto-added).
    if "g2_breadth: capture_buffer_slots=%u" not in probe:
        failures.append("SceneKit probe missing offline g2_breadth telemetry")

    check_probe_offline(failures)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave18b_scenekit_contract: OK (sparse 32-slot buffer breadth + compact remap, per-draw texture "
          "tables, refusal/shape/shadow-compile diagnostics, multipass attribution, frozen invariants; offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
