#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 16 W16-NM3 (Item 266) offline telemetry tests.

1. Compiles and runs tests/test_wave16_nm3_telemetry.c under ASan/UBSan (KV/JSON exact keys,
   13-bucket refusal histogram, hit-rate ppm, legacy 1024-byte consumer compatibility, 0 PII).
2. Static wiring checks:
   - NVMTLObjects.m wires nvmtl_g2_runtime_stats_get() + all 13 fallback_reason_hist buckets,
     multipass/blit/AIR-NIR/resilience counters and the sanitized app identity;
   - the telemetry 13-bucket key list agrees exactly with nvmtl_native_render_g2_runtime.c;
   - the legacy Wave 14 keys and mode parser are preserved;
   - the app sanitizer strips path separators and emits only [A-Za-z0-9_.-];
   - the summary line buffer is large enough for the extended KV line.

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


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def parse_hist_keys(text: str, marker: str) -> list[str]:
    start = text.index(marker)
    end = text.index("};", start)
    return re.findall(r'"([a-z0-9_]+)"', text[start:end])


def run_c_suite(failures: list[str]) -> None:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / "test_wave16_nm3_telemetry"
    cmd = [
        CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{ROOT / 'src' / 'nmplugin'}",
        str(ROOT / "tests" / "test_wave16_nm3_telemetry.c"),
        str(ROOT / "src" / "nmplugin" / "nvmtl_native_telemetry.c"),
        "-o", str(out),
    ]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    if comp.returncode != 0:
        failures.append(f"telemetry C compile failed: {comp.stderr.strip()[:800]}")
        return
    env = {"ASAN_OPTIONS": "detect_leaks=0"}
    res = subprocess.run([str(out)], capture_output=True, text=True, timeout=60, env=env)
    if res.returncode != 0 or " 0 failed" not in res.stdout:
        failures.append(f"telemetry C suite failed rc={res.returncode} out={res.stdout!r} err={res.stderr!r}")


def main() -> int:
    failures: list[str] = []

    run_c_suite(failures)

    hdr = _read("src/nmplugin/nvmtl_native_telemetry.h")
    src = _read("src/nmplugin/nvmtl_native_telemetry.c")
    objs = _read("src/nmplugin/NVMTLObjects.m")
    rt = _read("src/nmplugin/nvmtl_native_render_g2_runtime.c")

    # --- Exact 13-bucket key agreement with the G2 runtime formatter ---
    tel_keys = parse_hist_keys(src, "kG2HistKeys[NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT] =")
    rt_keys = parse_hist_keys(rt, "kHistKeys[NVMTL_G2_FB_REASON_COUNT] =")
    if len(tel_keys) != 13:
        failures.append(f"telemetry histogram key count is {len(tel_keys)}, expected 13")
    if tel_keys != rt_keys:
        failures.append(f"telemetry histogram keys disagree with G2 runtime: {tel_keys} != {rt_keys}")
    for mask_bit in {"gate_off", "depth_unaligned_or_linear", "unsupported_mrt",
                     "unsupported_format", "unsupported_state", "shader_compile_reject",
                     "invariant_reject", "null_or_malformed", "io_or_submit",
                     "unsupported_texture", "unsupported_msaa", "unsupported_resolve",
                     "unsupported_clear"}:
        if f"g2_fallback_{mask_bit}" not in tel_keys:
            failures.append(f"missing 13-bucket histogram key g2_fallback_{mask_bit}")

    # --- Required counter fields in the public struct ---
    for field in (
        "g2_attempts;", "g2_submits;", "g2_pass_attempts;", "g2_passes_native;",
        "g2_cb_total;", "g2_cb_native;", "g2_compile_rejects;",
        "g2_fallback_hist[NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT];",
        "g2_cb_mixed_encoder_fallbacks;", "g2_cb_uncommitted_enqueue_fallbacks;",
        "g2_cb_event_overflow_fallbacks;", "multipass_attempts;", "multipass_submits;",
        "multipass_fallbacks;", "blit_native_ok;", "blit_native_fallbacks;",
        "blit_native_cb_submitted;", "blit_native_bytes;",
        "air_nir_graphics_unsupported_fallbacks;", "air_nir_graphics_compile_failures;",
        "native_fallback_forced;", "native_transport_failures;",
        "char     app[NVMTL_NATIVE_TELEMETRY_APP_MAX];",
    ):
        if field not in hdr:
            failures.append(f"nvmtl_native_telemetry_counters missing {field}")

    # --- Legacy keys preserved ---
    for legacy in (
        "g2_native_draws", "g2_radv_fallbacks", "air_nir_compute_hits", "air_nir_graphics_hits",
        "bus_takeover_commits", "bus_takeover_fallbacks", "present_native_attempts",
        "present_native_ok", "present_headless_rejects", "present_radv_fallbacks",
        "surfshare_exports", "surfshare_releases", "surfshare_live_end", "surfshare_peak_live",
    ):
        if legacy not in hdr or legacy not in src:
            failures.append(f"legacy telemetry key {legacy} missing")
        if f"\\\"{legacy}\\\":" not in src:
            failures.append(f"legacy JSON key {legacy} missing from formatter")

    # --- Formatter sanitization: no path separators in app or tag ---
    if "nvmtl_native_telemetry_sanitize_app" not in src:
        failures.append("app sanitizer missing")
    if "if (*p == '/' || *p == '\\\\') base = p + 1;" not in src:
        failures.append("app sanitizer does not strip directory prefixes")
    if "c == '_' || c == '-' || c == '.'" not in src:
        failures.append("app sanitizer allowed charset missing")
    if "strchr" in src:
        failures.append("formatter should not inject host-path APIs")

    # --- NVMTLObjects.m collection wiring ---
    collect_start = objs.index("static void nvmtl_native_telemetry_collect")
    collect_end = objs.index("static void nvmtl_surface_keep_reclaim_dead_shared", collect_start)
    collect = objs[collect_start:collect_end]
    for needle in (
        "nvmtl_g2_runtime_stats_get(&g2);",
        "g2.g2_attempts",
        "g2.g2_submits",
        "g2.g2_compile_rejects",
        "g2.fallback_reason_hist[i]",
        "nvmtl_native_telemetry_cb_stats_get(&cb);",
        "nvmtl_vk_native_coh_stats",
        "nvmtl_vk_native_resilience_stats",
        "nvmtl_mp_stats_get(&mp);",
        "nvmtl_vk_native_blit_stats(&blit);",
        "an.graphics_unsupported_fallbacks",
        "an.graphics_compile_failures",
        "nvmtl_native_telemetry_sanitize_app(getprogname(), c->app, sizeof c->app);",
    ):
        if needle not in collect:
            failures.append(f"telemetry_collect missing wiring: {needle}")
    m = re.search(r"char line\[(\d+)\];", objs[collect_end : collect_end + 2500])
    if not m or int(m.group(1)) < 2048:
        failures.append("telemetry emit line buffer is too small for the extended KV summary")

    # --- Mode parse contract unchanged ---
    for needle in ('NVMTL_TELEMETRY_MODE_OFF', 'NVMTL_TELEMETRY_MODE_KV', 'NVMTL_TELEMETRY_MODE_JSON'):
        if needle not in hdr:
            failures.append(f"telemetry mode {needle} missing")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave16_nm3_telemetry: OK (KV/JSON exact keys, 13-bucket histogram, hit-rate ppm, "
          "legacy compatibility, sanitized app identity, 0 PII)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
