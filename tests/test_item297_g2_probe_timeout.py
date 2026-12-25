#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item 297 offline contract: bounded fail-closed timeout for the native-render G2 Metal probe.

Item 289/290 documented that tools/metal_native_render_g2_probe.m had no internal timeout:
commit_and_wait() called [cb waitUntilCompleted] unstoppably, so any live run depended on an
external wall-clock watchdog. This contract pins the bounded --timeout-ms wait, the fail-closed
exit-5 abort (no remaining scenes/readbacks), the unchanged offline/refusal/gate invariants and the
offline audit of the sibling native G2 probe. Strictly CPU-only; never invokes --live with ack.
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

    probe = read("tools/metal_native_render_g2_probe.m")
    probe_test = read("tests/test_metal_native_render_g2_probe.py")
    native_c_probe = read("tools/native_render_g2_probe.c")
    doc = read("docs/item297-g2-probe-timeout.md")
    optin_doc = read("docs/NATIVE-RENDER-G2-METAL-OPTIN.md")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")

    # --- Bounded timeout contract in the Metal G2 probe ---
    for tok in (
        "#include <dispatch/dispatch.h>",
        "#define PROBE_DEFAULT_WAIT_TIMEOUT_MS 2000u",
        "#define PROBE_MAX_WAIT_TIMEOUT_MS     10000u",
        "#define PROBE_EXIT_TIMEOUT            5",
        "--timeout-ms",
        "--timeout-ms=",
        "--timeout-ms must be an integer in 1..%u",
        "probe_parse_timeout_ms",
        "if (!s || !s[0]) return 0;",
        "if (v > PROBE_MAX_WAIT_TIMEOUT_MS) return 0;",
        "probe_wait_semaphore_bounded",
        "if (!sem || timeout_ms < 1u || timeout_ms > PROBE_MAX_WAIT_TIMEOUT_MS) return 0;",
        "dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_ms * (int64_t)NSEC_PER_MSEC)",
        "dispatch_semaphore_wait(sem, deadline)",
        "[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {",
        "dispatch_semaphore_signal(sem);",
        "error=command_buffer_timeout",
        "state=timeout",
        "g_probe_timed_out = 1;",
        "return PROBE_EXIT_TIMEOUT;",
        "remaining_scenes_skipped=1",
        "plan: timeout_ms=%u timeout_max_ms=%u timeout_fail_closed=1",
        "5 --live command-buffer completion timeout (fail-closed termination).",
    ):
        if tok not in probe:
            failures.append(f"probe missing Item 297 timeout token: {tok!r}")
    if "waitUntilCompleted" in probe:
        failures.append("probe still contains unbounded waitUntilCompleted")
    if "if (commit_and_wait(" in probe:
        failures.append("probe collapses a commit_and_wait return code instead of propagating it")
    # The timeout must stop further scene execution (both PROBE_RUN_SCENE and indexed_quad).
    for tok in (
        "if (!g_probe_timed_out && probe_scene_filter_run(filter, (scene_name))) {",
        "if (!g_probe_timed_out && probe_scene_filter_run(filter, kSceneIndexedQuad)) {",
        "if (!g_probe_timed_out) {",
        "if (g_probe_timed_out) {\n        printf(\"metal_native_render_g2_probe: FAIL state=timeout",
    ):
        if tok not in probe:
            failures.append(f"probe timeout abort wiring missing: {tok!r}")
    if probe.count("const int crc = commit_and_wait(") + probe.count("const int crc1 = commit_and_wait(") < 22:
        failures.append("not all Metal scene commit_and_wait call sites propagate the timeout code")
    if probe.count("commit_and_wait(") < 23:
        failures.append("unexpectedly few commit_and_wait call sites; audit coverage incomplete")

    # --- CPU-only self-test coverage of parser and bounded semaphore wait ---
    for tok in (
        "probe_parse_timeout_ms(\"1\", &v) == 1 && v == 1u",
        "probe_parse_timeout_ms(\"10000\", &v) == 1 && v == 10000u",
        "probe_parse_timeout_ms(\"0\", &v) == 0",
        "probe_parse_timeout_ms(\"10001\", &v) == 0",
        "probe_parse_timeout_ms(\"999999999999999999999999\", &v) == 0",
        "probe_wait_semaphore_bounded(sem_to, 1u)",
        "probe_wait_semaphore_bounded(sem_ok, 100u) == 1",
        "probe_wait_semaphore_bounded(sem_bad, 0u) == 0",
        "probe_wait_semaphore_bounded(NULL, 1u) == 0",
    ):
        if tok not in probe:
            failures.append(f"probe self-test missing CPU-only timeout check: {tok!r}")

    # --- Offline modes and explicit live acknowledgement remain unchanged ---
    for tok in (
        "MODE=dry-run gpu_calls=0 state=skipped",
        "MODE=self-test gpu_calls=0",
        "MODE=validate-source gpu_calls=0",
        "MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu",
        "if (!ack_live) {",
        "return live_main(&filter);",
    ):
        if tok not in probe:
            failures.append(f"probe lost offline/refusal gate token: {tok!r}")
    if probe.index("if (!ack_live) {") > probe.index("return live_main(&filter);"):
        failures.append("live acknowledgement refusal is no longer before live_main()")
    if "id<MTLDevice> device = MTLCreateSystemDefaultDevice();" not in probe:
        failures.append("probe live device creation marker missing")
    if probe.count("MTLCreateSystemDefaultDevice();") != 1:
        failures.append("probe must call MTLCreateSystemDefaultDevice() exactly once (live_main)")

    # --- Existing Metal probe test coverage tokens ---
    for tok in (
        "test_timeout_option_bounds_and_fail_closed_usage",
        "self.assertNotIn(\"waitUntilCompleted\", src)",
        "plan: timeout_ms=2000 timeout_max_ms=10000 timeout_fail_closed=1",
        "--timeout-ms must be an integer in 1..10000",
        "state=refused",
    ):
        if tok not in probe_test:
            failures.append(f"test_metal_native_render_g2_probe.py missing Item 297 test token: {tok!r}")

    # --- Audit: sibling native C G2 probe is already bounded; no waitUntilCompleted ---
    for tok in (
        "--timeout-ms",
        "out->timeout_ms = 2000u;",
        "ms == 0ul || ms > 10000ul",
        "nvmtl_phxn_c_wait_seq(conn, seqno, (uint64_t)timeout_ms * 1000000ull, &retired)",
        "NVMTL_G2_PROBE_EXIT_SUBMIT_WAIT",
    ):
        if tok not in native_c_probe:
            failures.append(f"native_render_g2_probe.c lost existing bounded wait token: {tok!r}")
    if "waitUntilCompleted" in native_c_probe:
        failures.append("native_render_g2_probe.c unexpectedly gained waitUntilCompleted")

    # --- Frozen gate/invariant policy ---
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
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA fail-closed invariant missing: {tok!r}")
    if "opts.wave_size = 32u;" not in rt_c:
        failures.append("Wave32 compute interlock invariant missing")
    for tok in ("NVMTL_COMPUTE_P3", "nvmtl_vk_native_p3_optin_process"):
        if tok in rt_c:
            failures.append(f"g2_runtime.c must not consult compute P3 gate: {tok!r}")

    # --- Wiring: Makefile target + offline CI suite ---
    if "test-item297-g2-probe-timeout:" not in makefile:
        failures.append("Makefile missing test-item297-g2-probe-timeout target")
    if "tests/test_item297_g2_probe_timeout.py" not in makefile:
        failures.append("Makefile target does not run tests/test_item297_g2_probe_timeout.py")
    if "tests/test_metal_native_render_g2_probe.py" not in makefile.split("test-item297-g2-probe-timeout:", 1)[-1].split("\n\n", 1)[0]:
        failures.append("Makefile target does not run the Metal G2 probe offline test")
    if "item297-g2-probe-timeout" not in ci:
        failures.append("tools/nullarc_offline_ci.py missing item297 suite entry")
    check_wave18c_deps = makefile.split("check-wave18c:", 1)[-1].split("\n", 1)[0]
    if "test-item297-g2-probe-timeout" not in check_wave18c_deps:
        failures.append("check-wave18c does not include test-item297-g2-probe-timeout")

    # --- Docs contract ---
    for tok in (
        "Item 297",
        "eb51b23b44aacf2ca6ac13f2d888118fd1bff946",
        "Item 289",
        "Item 290",
        "waitUntilCompleted",
        "No internal timeout",
        "--timeout-ms",
        "2000",
        "10000",
        "PROBE_EXIT_TIMEOUT",
        "exits `5`",
        "fail-closed",
        "command_buffer_timeout",
        "remaining_scenes_skipped=1",
        "dispatch_semaphore_wait",
        "native_render_g2_probe",
        "already bounded",
        "metal_realapp_scenekit_probe",
        "Out of scope",
        "GPU",
        "No live",
        "hardware claim",
        "NVMTL_RENDER_G2_PRIVATE_BUF",
        "NVMTL_RENDER_G2_MANAGED_BUF",
        "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        "kKextBuild=36",
        "owner-approved",
        "strictly offline",
    ):
        if tok not in doc:
            failures.append(f"docs/item297-g2-probe-timeout.md missing {tok!r}")
    for tok in ("--timeout-ms", "`5`", "item297-g2-probe-timeout.md"):
        if tok not in optin_doc:
            failures.append(f"docs/NATIVE-RENDER-G2-METAL-OPTIN.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item297_g2_probe_timeout: OK (bounded --timeout-ms wait, no waitUntilCompleted, "
          "fail-closed exit-5 abort, CPU-only bounded-wait self-tests, unchanged offline/refusal/gates, "
          "sibling native G2 probe already bounded; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
