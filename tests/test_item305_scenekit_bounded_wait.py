#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 305 offline contract: bounded SceneKit 1x snapshot wait, callback lifetime and timeout abort.

Verifies tools/metal_realapp_scenekit_probe.m without ever executing the probe binary:
  * --live snapshots run on a background worker with a retained SCNPSnapshotJob, a bounded
    dispatch_semaphore wait, timeout abandonment (late callback result dropped), and fail-closed
    exit 5 before any further submission, PNG readback/write or next frame;
  * --timeout-ms strict 1..10000 parser (default 2000 ms), offline dry-run plan and CPU-only
    self-test coverage;
  * offline modes, --live refusal (exit 3, gpu_calls=0), --snapshot-out live-only gate, 4x MSAA
    fail-closed (0x400/0x800) and frozen gate defaults are unchanged;
  * a dedicated isolated CPU-only mock test (tests/test_item305_scenekit_wait_mock.m) compiles the
    probe helpers with its program main renamed and exercises success/nil/empty-TIFF/exception,
    hangs, late-callback lifetime (ASan/UBSan) and timeout bounds with no GPU/Metal call.

The probe is compiled only (never run) here; only the dedicated mock test binary is executed, and it
never calls MTLCreateSystemDefaultDevice() or run_live(). Strictly offline CPU-only checks.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "tests" / "item305_scenekit_bounded_wait"
PROBE = ROOT / "tools" / "metal_realapp_scenekit_probe.m"
MOCK = ROOT / "tests" / "test_item305_scenekit_wait_mock.m"
DOC = ROOT / "docs" / "item305-scenekit-bounded-wait.md"
XCRUN = shutil.which("xcrun")
CLANG = shutil.which("clang") or "clang"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def compile_only_and_mock(after: list[str]) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    prefix = [XCRUN, "clang"] if XCRUN else [CLANG]
    frameworks = ["-framework", "Metal", "-framework", "SceneKit", "-framework", "AppKit",
                  "-framework", "QuartzCore", "-framework", "Foundation"]

    # Compile the probe (no execution, not even offline modes; probe binaries must not be run here).
    probe_out = OUT / "metal_realapp_scenekit_probe_compiled_only"
    cmd = prefix + ["-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror"] + frameworks
    cmd += [str(PROBE), "-o", str(probe_out)]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=240)
    if comp.returncode != 0:
        after.append(f"scenekit probe compile-only failed: {comp.stderr.strip()[:1200]}")

    # Compile and run the isolated CPU-only mock test (ASan/UBSan; no GPU/Metal device).
    mock_out = OUT / "item305_scenekit_wait_mock"
    cmd = prefix + ["-fobjc-arc", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined"] + frameworks
    cmd += [str(MOCK), "-o", str(mock_out)]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=240)
    if comp.returncode != 0:
        after.append(f"Item 305 wait mock compile failed: {comp.stderr.strip()[:1200]}")
        return
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1"
    run = subprocess.run([str(mock_out)], capture_output=True, text=True, timeout=120,
                         cwd=str(ROOT), env=env)
    if run.returncode != 0 or "item305_scenekit_wait_mock: PASS" not in run.stdout or \
            "failed=0" not in run.stdout or "gpu_calls=0" not in run.stdout:
        after.append(f"Item 305 wait mock failed rc={run.returncode} "
                     f"out={run.stdout!r} err={run.stderr[:1200]!r}")


def main() -> int:
    failures: list[str] = []

    probe = read("tools/metal_realapp_scenekit_probe.m")
    doc = read("docs/item305-scenekit-bounded-wait.md")
    mock = read("tests/test_item305_scenekit_wait_mock.m")

    # --- Bounded timeout / worker / callback-lifetime contract in the probe ---
    for tok in (
        "#include <dispatch/dispatch.h>",
        "#define SCNP_DEFAULT_WAIT_TIMEOUT_MS 2000u",
        "#define SCNP_MAX_WAIT_TIMEOUT_MS     10000u",
        "#define SCNP_EXIT_TIMEOUT            5",
        "#define SCNP_SNAPSHOT_TIMEOUT      (-1)",
        "--timeout-ms",
        "--timeout-ms=",
        "--timeout-ms must be an integer in 1..%u",
        "scn_parse_timeout_ms",
        "if (!s || !s[0]) return 0;",
        "if (v > SCNP_MAX_WAIT_TIMEOUT_MS) return 0;",
        "scn_wait_semaphore_bounded",
        "if (!sem || timeout_ms < 1u || timeout_ms > SCNP_MAX_WAIT_TIMEOUT_MS) return 0;",
        "dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_ms * (int64_t)NSEC_PER_MSEC)",
        "dispatch_semaphore_wait(sem, deadline)",
        "@interface SCNPSnapshotJob : NSObject",
        "job->renderer = renderer;",
        "job->scene = scene;",
        "dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{",
        "@autoreleasepool {",
        "@try {",
        "@catch (NSException *ex)",
        "@synchronized (job) {",
        "if (!job->abandoned) {",
        "job->abandoned = 1;",
        "dispatch_semaphore_signal(sem);",
        "if (!signaled) {",
        "const int rc_1x = scn_snapshot_bounded(",
        "const int rc_4x = scn_snapshot_bounded(",
        "snapshot 1x: FAIL error=snapshot_timeout",
        "snapshot 4x: FAIL error=snapshot_timeout",
        "state=timeout",
        "remaining_snapshots_skipped=1",
        "return SCNP_EXIT_TIMEOUT;",
        "plan: timeout_ms=%u timeout_max_ms=%u timeout_fail_closed=1",
        "per-snapshot --live wait bound, 1..%u (default %u)",
        "5 live snapshot wait timeout (fail-closed termination).",
    ):
        if tok not in probe:
            failures.append(f"probe missing Item 305 bounded-wait token: {tok!r}")
    if "scn_snapshot_ok" in probe:
        failures.append("probe still contains the unbounded scn_snapshot_ok helper")
    if "waitUntilCompleted" in probe:
        failures.append("probe unexpectedly contains waitUntilCompleted")
    if probe.count("snapshotAtTime:") != 1:
        failures.append("probe must submit snapshotAtTime: from exactly one bounded worker call")
    if probe.count("@synchronized (job)") < 2:
        failures.append("probe job state is not protected on both waiter and callback paths")

    # Timeout must abort before the 4x submission / PNG readback and before the normal summary.
    live = probe[probe.index("static int run_live("):probe.index("/* ---- CLI")]
    i_rc1 = live.index("const int rc_1x = scn_snapshot_bounded(")
    i_to1 = live.index("if (rc_1x == SCNP_SNAPSHOT_TIMEOUT)")
    i_break1 = live.index("break;", i_to1)
    i_png = live.index("scn_snapshot_write_png(")
    i_rc4 = live.index("const int rc_4x = scn_snapshot_bounded(")
    i_to4 = live.index("if (rc_4x == SCNP_SNAPSHOT_TIMEOUT)")
    i_break4 = live.index("break;", i_to4)
    i_timeout_summary = live.index("if (timed_out)")
    i_done_summary = live.index("const int snapshot_req_ok")
    if not (i_rc1 < i_to1 < i_break1 < i_png < i_rc4 < i_to4 < i_break4 < i_timeout_summary < i_done_summary):
        failures.append("bounded timeout abort ordering is not before 4x/PNG/normal summary")
    if live.count("scn_snapshot_bounded(") != 2:
        failures.append("run_live must call scn_snapshot_bounded exactly twice (1x and 4x)")
    if live.index("return SCNP_EXIT_TIMEOUT;") > i_done_summary:
        failures.append("timeout exit 5 must occur before normal done summary")
    if "for (uint32_t f = 0u; f < runs && !timed_out; f++)" not in live:
        failures.append("live snapshot loop does not stop on timeout")

    # --- CPU-only self-test coverage of parser and bounded semaphore wait ---
    for tok in (
        'scn_parse_timeout_ms("1", &v) == 1 && v == 1u',
        'scn_parse_timeout_ms("10000", &v) == 1 && v == 10000u',
        'scn_parse_timeout_ms("0", &v) == 0',
        'scn_parse_timeout_ms("10001", &v) == 0',
        'scn_parse_timeout_ms("999999999999999999999999", &v) == 0',
        "scn_wait_semaphore_bounded(sem_to, 1u)",
        "scn_wait_semaphore_bounded(sem_ok, 100u) == 1",
        "scn_wait_semaphore_bounded(sem_bad, 0u) == 0",
        "scn_wait_semaphore_bounded(NULL, 1u) == 0",
        "SCNP_EXIT_TIMEOUT == 5",
    ):
        if tok not in probe:
            failures.append(f"probe self-test missing Item 305 CPU-only check: {tok!r}")

    # --- Existing offline / refusal / snapshot / 4x MSAA contracts must stay intact ---
    for tok in (
        "MODE=dry-run gpu_calls=0",
        "g2_breadth: capture_buffer_slots=%u metal_max_buffer_index=%u compact_bda_slots=%u ",
        "vertex_layout_max_index=%u set0_table_stride=%u per_draw_texture_snapshot=1 ",
        "MODE=self-test",
        "MODE=validate-source",
        "MODE=live gpu_calls=0 state=refused",
        "--snapshot-out requires --live",
        "--snapshot-out",
        "snapshot_out && f == 0u",
        "snapshot_saved_1x=%d",
        "snapshot_width=%u snapshot_height=%u snapshot_samples=%u",
        "msaa4x_policy=fail_closed_0x400 RADV_fallback",
        "SCNP_G2_FB_UNSUPPORTED_MSAA    (1ull << 10) /* 0x400 */",
        "SCNP_G2_FB_UNSUPPORTED_RESOLVE (1ull << 11) /* 0x800 */",
        'SCN_CHECK(scn_classify_msaa_refusal(4u, 0) == SCNP_G2_FB_UNSUPPORTED_MSAA, "4x MSAA classifies 0x400");',
        'SCN_CHECK(scn_classify_msaa_refusal(4u, 1) == SCNP_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA resolve classifies 0x800");',
        "if (live) {",
        "if (!ack) {",
        "return 3;",
        "return run_live(frames, snapshot_out);",
    ):
        if tok not in probe:
            failures.append(f"probe lost existing offline/refusal/MSAA token: {tok!r}")
    if probe.count("scn_snapshot_write_png(") != 2:
        failures.append("snapshot writer definition/call count changed (must remain 2)")
    if probe.count("MTLCreateSystemDefaultDevice();") != 1:
        failures.append("probe must call MTLCreateSystemDefaultDevice() exactly once (run_live)")
    if probe.index("if (!ack) {") > probe.index("return run_live(frames, snapshot_out);"):
        failures.append("live acknowledgement refusal is no longer before run_live()")
    if probe.index("if (snapshot_out && !live)") > probe.index("if (live) {"):
        failures.append("--snapshot-out live-only gate ordering changed")
    for gate in ("NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_RENDER_G2_MANAGED_BUF",
                 "NVMTL_AIR_COMPILER_GFX_TEX_EXT", "MTLStorageModeManaged"):
        if gate in probe:
            failures.append(f"SceneKit probe unexpectedly references frozen gate/storage token: {gate}")

    # --- Frozen repository invariants ---
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    for tok in (
        "resolve action requires 4x MSAA source",
        "wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
        "opts.wave_size = 32u;",
    ):
        if tok not in rt_c:
            failures.append(f"runtime invariant missing: {tok!r}")

    # --- Dedicated CPU-only mock test source contract ---
    for tok in (
        "#define main scnp_probe_program_main_disabled",
        '#include "../tools/metal_realapp_scenekit_probe.m"',
        '@interface SCNOSMockRenderer : NSObject',
        "- (NSImage *)snapshotAtTime:(NSTimeInterval)time withSize:(CGSize)size",
        "@interface SCNOSMockImage : NSImage",
        "mock.behavior = 2;",
        "run_hanging_call",
        "SCNP_SNAPSHOT_TIMEOUT",
        "job retains renderer after caller scope exit while worker is hung",
        "late callback cannot write caller outputs after timeout",
        "gpu_calls=0",
        "-fsanitize=address,undefined",
        "mode=cpu-only",
    ):
        if tok not in mock:
            failures.append(f"Item 305 mock test missing token: {tok!r}")

    # --- Documentation contract ---
    for tok in (
        "Item 305",
        "3a7cdda845e429e7e3ce4d15bb7c84697c0d566f",
        "offline",
        "bounded wait",
        "SCNPSnapshotJob",
        "callback lifetime",
        "dispatch_semaphore_wait",
        "--timeout-ms",
        "2000",
        "10000",
        "exit code 5",
        "snapshot_timeout",
        "remaining_snapshots_skipped=1",
        "abandoned",
        "4x MSAA",
        "0x400",
        "0x800",
        "kKextBuild=36",
        "CPU-only",
        "mock",
        "ASan",
        "not executed",
        "No live",
        "hardware claim",
        "owner-approved",
    ):
        if tok not in doc:
            failures.append(f"docs/item305-scenekit-bounded-wait.md missing {tok!r}")

    compile_only_and_mock(failures)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item305_scenekit_bounded_wait: OK (bounded SceneKit snapshot wait, retained job / "
          "late-callback abandonment, timeout exit 5 before further submissions/readbacks, offline/"
          "refusal/MSAA/gates preserved, CPU-only mock test passed; probe compiled only, never run)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
