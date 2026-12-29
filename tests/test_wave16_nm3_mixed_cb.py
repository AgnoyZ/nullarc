#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 16 W16-NM3 (Item 266) offline mixed-CB / exact-mask / coherency wiring tests.

1. Compiles and runs tests/test_wave16_nm3_mixed_cb.c under ASan/UBSan: every G2 refusal mask bit
   0x1..0x1000 maps to its own 13-bucket histogram entry, combined masks are preserved bit-for-bit,
   the CB-level fallback classifier + telemetry counters behave, and the FC wrapper fails closed.
2. Static wiring checks for the NVMTLObjects.m commit sites (mixed-encoder / uncommitted-enqueue /
   event-overflow telemetry, exact mask propagation in single-pass G2 and multipass), the mixed
   native/RADV coherency hooks (NVMTLEventSync.m + nvmtl_vk.c + nvmtl_native_driver.h), the color
   surface backing planner call (NVMTLDevice.m) and the capture guards (attachment subresources,
   sampled-texture metadata).
3. Opt-in safety invariants: critical-process guard set + kill switch intact, Wave32 interlock
   defaults intact, and FC/TEX/P2 opt-in defaults stay operator-set until W16-NM1/NM2 land.

Strictly offline: no Metal/IOKit/GPU, no system changes.
"""
from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "tests"
CC = shutil.which("clang") or shutil.which("cc") or "clang"

MIXED_CB_DEPS = [
    "src/nmplugin/nvmtl_native_telemetry.c",
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_native_render_g2.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render_ext.c",
    "src/nmplugin/nvmtl_native_render_g1_runtime.c",
    "src/nmplugin/nvmtl_native_iosurface_vmidb.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_async.c",
    "src/nmplugin/nvmtl_native_runtime.c",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
]


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run_c_suite(failures: list[str]) -> None:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / "test_wave16_nm3_mixed_cb"
    cmd = [
        CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{ROOT / 'src' / 'nmplugin'}",
        str(ROOT / "tests" / "test_wave16_nm3_mixed_cb.c"),
        *[str(ROOT / d) for d in MIXED_CB_DEPS],
        "-lm", "-o", str(out),
    ]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if comp.returncode != 0:
        failures.append(f"mixed_cb C compile failed: {comp.stderr.strip()[:1200]}")
        return
    res = subprocess.run([str(out)], capture_output=True, text=True, timeout=60,
                         env={"ASAN_OPTIONS": "detect_leaks=0"})
    if res.returncode != 0 or " 0 failed" not in res.stdout:
        failures.append(f"mixed_cb C suite failed rc={res.returncode} out={res.stdout!r} err={res.stderr!r}")


def main() -> int:
    failures: list[str] = []

    run_c_suite(failures)

    objs = _read("src/nmplugin/NVMTLObjects.m")
    objs_h = _read("src/nmplugin/NVMTLObjects.h")
    device = _read("src/nmplugin/NVMTLDevice.m")
    evsync = _read("src/nmplugin/NVMTLEventSync.m")
    vk = _read("src/nmplugin/nvmtl_vk.c") + _read("src/nmplugin/nvmtl_native_vk_runtime.c")
    driver_h = _read("src/nmplugin/nvmtl_native_driver.h")
    optin = _read("src/nmplugin/nvmtl_native_optin.h")
    libload = _read("src/nmplugin/NVMTLLibraryLoad.m")
    mp_h = _read("src/nmplugin/nvmtl_native_render_multipass.h")
    mp_c = _read("src/nmplugin/nvmtl_native_render_multipass.c")
    g1_runtime = _read("src/nmplugin/nvmtl_native_render_g1_runtime.c")
    g1_runtime_h = _read("src/nmplugin/nvmtl_native_render_g1_runtime.h")

    # --- Commit-site exact refusal mask + CB telemetry ---
    commit_start = objs.index("- (BOOL)nvmtlTryNativeCommit {")
    commit_end = objs.index("/* ============================================================================================", commit_start)
    commit = objs[commit_start:commit_end]
    for needle in (
        "nvmtl_g2_runtime_capture_ineligible_mask(g2cap)",
        "nvmtl_mp_cb_capture_g2_ineligible_mask(mpcap)",
        "nvmtl_native_g2_cb_fallback_reasons(",
        "nvmtl_native_telemetry_note_g2_cb_fallback(",
        "nvmtl_native_telemetry_note_g2_cb(",
        "nvmtl_native_telemetry_note_g2_passes(",
        "NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW",
    ):
        if needle not in commit:
            failures.append(f"nvmtlTryNativeCommit missing: {needle}")

    ovf = re.search(r"if \(g2ovf\) \{(.*?)\n\s*\}", commit, re.S)
    if not ovf or "nvmtl_g2_runtime_capture_ineligible_mask(g2cap)" not in ovf.group(1):
        failures.append("event-overflow branch does not propagate the exact capture refusal mask")
    if "if (g2ovf) {\n                    nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);" in commit:
        failures.append("event-overflow branch still collapses to UNSUPPORTED_STATE")

    # The single-pass refusal else-branch must use the exact mask expression.
    if "const uint64_t why = (!g2cap) ? NVMTL_G2_FB_NULL_OR_MALFORMED\n" not in commit or \
       "g2_cm ? g2_cm : NVMTL_G2_FB_UNSUPPORTED_STATE" not in commit:
        failures.append("single-pass refusal branch does not preserve the exact capture mask")

    # Multipass G2 refusal must not collapse to 0x10.
    if "nvmtl_mp_cb_capture_has_g2_pass(mpcap))\n                nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);" in commit:
        failures.append("multipass G2 refusal still collapses to UNSUPPORTED_STATE")

    # Wave 18B (Item 272): commit-site multipass failure attribution maps to the exact frozen 13 G2 buckets.
    for needle in ("#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK", "nvmtl_mp_last_fail_mask()",
                   "nvmtl_g2_fb_from_mp_mask(", "nvmtl_g2_runtime_log_line(mp_line);",
                   "nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s"):
        if needle not in commit and needle not in objs:
            failures.append(f"multipass refusal attribution missing: {needle}")
    for bucket in ("NVMTL_G2_FB_INVARIANT_REJECT", "NVMTL_G2_FB_IO_OR_SUBMIT",
                   "NVMTL_G2_FB_GATE_OFF", "NVMTL_G2_FB_NULL_OR_MALFORMED"):
        if bucket not in objs:
            failures.append(f"multipass failure mapping missing frozen G2 bucket: {bucket}")
    # The frozen 13-bucket contract must not grow a 14th key.
    rt_h = _read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("frozen G2 fallback bucket count changed (must stay 13)")
    rt_c = _read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    hist_block = re.search(r"kHistKeys\[NVMTL_G2_FB_REASON_COUNT\] = \{(.*?)\};", rt_c, re.S)
    if not hist_block or len(re.findall(r'"g2_fallback_[a-z0-9_]+"', hist_block.group(1))) != 13:
        failures.append("frozen 13 G2 fallback histogram keys changed")

    # --- Multipass exact-mask accessors ---
    for needle in ("nvmtl_mp_cb_capture_g2_pass_count", "nvmtl_mp_cb_capture_g1_pass_count",
                   "nvmtl_mp_cb_capture_g2_ineligible_mask"):
        if needle not in mp_h or needle not in mp_c:
            failures.append(f"multipass accessor missing: {needle}")

    # --- Capture guards: attachment subresources + sampled texture metadata ---
    for needle in ("nvmtl_g2_attachment_subresource_supported(", "nvmtl_g2_sampled_texture_supported("):
        if needle not in objs:
            failures.append(f"NVMTLObjects.m missing capture guard call: {needle}")
        if needle not in driver_h:
            failures.append(f"nvmtl_native_driver.h missing guard definition: {needle}")
    if "NVMTL_G2_FB_UNSUPPORTED_TEXTURE);" not in objs:
        failures.append("sampled texture guard does not latch UNSUPPORTED_TEXTURE")
    if "NVMTL_G1_FB_UNSUPPORTED_LAYOUT);" not in objs:
        failures.append("G1 sampled texture guard does not latch UNSUPPORTED_LAYOUT")

    # --- Plain color/sampled _g2NativeBuf wiring ---
    if "NVMTL_G1_TILING_LINEAR_BUFFER;" not in objs:
        failures.append("nvmtl_g1_shadow_fill_surface missing _g2NativeBuf LINEAR_BUFFER branch")
    if "_g2NativeBuf" not in objs or "_g2NativePitch" not in objs:
        failures.append("NVMTLObjects.m missing _g2NativeBuf color attachment wiring")
    if "span == 0ull || span > t->_g2NativeSize" not in objs:
        failures.append("_g2NativeBuf color attachment missing pitch*height span fail-closed check")
    if "nvmtl_g2_maybe_attach_surface_backing(t, d)" not in device:
        failures.append("NVMTLDevice.m missing color planner call")
    # The planner call must be in the non-multisample color branch too.
    if device.count("nvmtl_g2_maybe_attach_surface_backing(t, d);") < 3:
        failures.append("NVMTLDevice.m color branch does not call the surface backing planner")

    # --- Coherency: RADV boundaries track _g2NativeBuf / _g2StencilNativeBuf ---
    for fn in ("nvmtl_native_radv_before", "nvmtl_native_radv_after", "nvmtl_native_radv_abort"):
        start = evsync.index(f"static void {fn}(")
        end = evsync.index("\n}", start)
        body = evsync[start:end]
        if "root->_g2NativeBuf" not in body:
            failures.append(f"{fn} does not track NVMTLTexture._g2NativeBuf")
        if "root->_g2StencilNativeBuf" not in body:
            failures.append(f"{fn} does not track NVMTLTexture._g2StencilNativeBuf")

    if "nb->is_g2_surface = 1;" not in vk:
        failures.append("nvmtl_vk.c create_g2_surface does not mark is_g2_surface")
    for needle in ("nvmtl_g2_coh_native_acquire(&nb->coh", "nvmtl_g2_coh_radv_before(&nb->coh",
                   "nvmtl_g2_coh_radv_after(&nb->coh", "nvmtl_g2_coh_native_usable",
                   "nvmtl_vk_native_coh_note_desync_reject"):
        if needle not in vk:
            failures.append(f"nvmtl_vk.c missing coherency hook: {needle}")
    if vk.count("nvmtl_vk_native_buf_is_coherent(") < 5:
        failures.append("nvmtl_vk.c native commit paths do not all verify VMID-B coherence")
    if "nvmtl_vk_native_resilience_stats" not in vk:
        failures.append("nvmtl_vk.c missing resilience stats accessor")
    if "void nvmtl_vk_native_resilience_stats" not in driver_h:
        failures.append("nvmtl_native_driver.h missing resilience stats declaration")

    # --- Driver header policy helpers ---
    for needle in ("nvmtl_g2_surface_coh_action", "nvmtl_native_g2_cb_fallback_reasons",
                   "NVMTL_NATIVE_CB_FB_MIXED_ENCODER",
                   "NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE",
                   "NVMTL_NATIVE_CB_FB_EVENT_OVERFLOW"):
        if needle not in driver_h:
            failures.append(f"nvmtl_native_driver.h missing policy helper: {needle}")

    # --- FC forwarding wrapper (I-1) ---
    for needle in ("nvmtl_g1_runtime_compile_graphics_air_fc", "nvmtl_g1_runtime_fc_optin_enabled"):
        if needle not in g1_runtime or needle not in g1_runtime_h:
            failures.append(f"FC forwarding wrapper missing: {needle}")
    for needle in ("nvmtl_air_nir_compile_graphics_g2_ex", "nvmtl_air_nir_compile_graphics_ex("):
        if needle not in g1_runtime:
            failures.append(f"FC forwarding wrapper does not call {needle}")
    if "nvmtl_g2_pipeline_fc_specs" not in objs or "nvmtl_g2_pipeline_fc_specs" not in objs_h:
        failures.append("NVMTLObjects.m missing nvmtl_g2_pipeline_fc_specs FC hand-off")
    # Wave 16 integration: the hand-off must populate W16-NM2's per-stage FC pipeline fields end-to-end.
    if "nvmtl_g2_pipeline_fc_specs(p, 0," not in objs or "nvmtl_g2_pipeline_fc_specs(p, 1," not in objs:
        failures.append("NVMTLObjects.m does not query both VS/PS FC specs from nvmtl_g2_pipeline_fc_specs")
    if "g2pd.fc_specs_vs" not in objs or "g2pd.fc_specs_ps" not in objs:
        failures.append("NVMTLObjects.m does not populate per-stage W16-NM2 FC pipeline fields")
    # Wave 16 integration: commit sites consume W16-NM2 I-3 last_fail_mask() in addition to capture masks.
    if "nvmtl_g2_runtime_last_fail_mask(" not in commit:
        failures.append("nvmtlTryNativeCommit does not consume nvmtl_g2_runtime_last_fail_mask()")
    if "nvmtl_g2_runtime_reset_last_fail_mask();" not in commit:
        failures.append("nvmtlTryNativeCommit does not clear the thread-local last_fail_mask")

    # --- Opt-in safety invariants ---
    for crit in ("WindowServer", "loginwindow", "CoreDisplay", "Dock", "WindowManager", "SystemUIServer"):
        if f'"{crit}"' not in optin:
            failures.append(f"critical-process guard missing {crit}")
    if 'NVMTL_NATIVE_OPTIN_ENV_KILL           "NVMTL_NO_NATIVE_OPTIN"' not in optin:
        failures.append("NVMTL_NO_NATIVE_OPTIN kill switch missing")
    if "kill_env && kill_env[0] == '1' && kill_env[1] == '\\0'" not in optin:
        failures.append("kill switch is not exact '1' fail-closed")

    defaults_m = re.search(r"defaults\[\] = \{(.*?)\};", libload, re.S)
    defaults = defaults_m.group(1) if defaults_m else ""
    for keep in ('{ "NVMTL_COMPUTE_WAVE_SIZE", "32", 0 }',
                 '{ "NVMTL_RENDER_G2", "1", 0 }',
                 '{ "NVMTL_AIR_GRAPHICS_COMPILER", "nir", 0 }'):
        if keep not in defaults:
            failures.append(f"opt-in default knob missing: {keep}")
    # FC / TEX / P2 stay operator-set until W16-NM1/NM2 land (documented fail-closed contract).
    for held in ("NVMTL_AIR_COMPILER_FC", "NVMTL_AIR_COMPILER_TEX", "NVMTL_COMPUTE_P2"):
        if f'"{held}"' in defaults:
            failures.append(f"{held} must stay operator-set until W16-NM1/NM2 checks are green")

    # --- Driver bundle compile-shape: no new dependency on modified files outside ownership ---
    # (checked separately in the PR; here we assert the driver header compiles standalone via the C suite)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave16_nm3_mixed_cb: OK (exact refusal masks, CB fallback classification, coherency hooks, "
          "color bank planner call, capture guards, opt-in invariants)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
