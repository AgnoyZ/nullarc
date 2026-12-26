#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 302 offline contract: Item 301 PR1 native G2 dependency stage 1.

Pins the default-OFF NVMTL_RENDER_G2_STANDALONE contract and the CPU-only
dependency audit scaffolding without any runtime behavior change:
  - pure-C gate parser in src/nmplugin/nvmtl_g2_standalone_gate.h (exact "1",
    complete existing G2 opt-in, critical process refusal, no env reads);
  - no production caller yet (unwired; existing G2/RADV snapshots unchanged);
  - NVMTL_RENDER_G2_STANDALONE is not set by nvmtl_native_optin_apply();
  - tools/audit_native_g2_dependencies.py reports known dependency anchors,
    audits candidate standalone core TUs and build recipes, and self-tests;
  - Makefile / offline-CI wiring and documentation.

Strictly CPU-only: no GPU/Metal/IOKit calls, no live-state read/write.
"""
from __future__ import annotations

import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    failures: list[str] = []

    gate = read("src/nmplugin/nvmtl_g2_standalone_gate.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    optin_m = read("src/nmplugin/NVMTLLibraryLoad.m")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    doc = read("docs/item302-native-g2-dependency-stage1.md")

    # --- Pure-C standalone gate contract ---
    for tok in (
        "#define NVMTL_G2_ENV_STANDALONE \"NVMTL_RENDER_G2_STANDALONE\"",
        "typedef struct {",
        "nvmtl_g2_runtime_gate g2;",
        "int                   standalone_requested;",
        "int                   critical_process;",
        "int                   active;",
        "nvmtl_g2_standalone_exact_one(const char *value)",
        "return (value && value[0] == '1' && value[1] == '\\0') ? 1 : 0;",
        "nvmtl_g2_runtime_parse_gate(progname, backend_env, allow_proc_env,",
        "out->critical_process = nvmtl_native_optin_critical_process(has_identity ? out->process : \"\");",
        "out->active = (g2_active && out->standalone_requested && !out->critical_process) ? 1 : 0;",
        "if (!out) return 0;",
        "no runtime caller yet",
    ):
        if tok not in gate:
            failures.append(f"standalone gate header missing token: {tok!r}")
    for bad, pat in (
        ("getenv call", r"\bgetenv\s*\("),
        ("setenv call", r"\bsetenv\s*\("),
        ("unsetenv call", r"\bunsetenv\s*\("),
        ("dlopen call", r"\bdlopen\s*\("),
        ("vulkan include", r"#\s*include\s*[<\"]vulkan"),
        ("llvm include", r"#\s*include\s*[<\"]llvm"),
        ("iokit include", r"#\s*include\s*[<\"]IOKit"),
    ):
        if re.search(pat, gate):
            failures.append(f"standalone gate header must not contain {bad}")

    # --- No runtime wiring: production sources must not reference the gate yet ---
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.name == "nvmtl_g2_standalone_gate.h" or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "NVMTL_RENDER_G2_STANDALONE" in text or "nvmtl_g2_standalone_parse_gate" in text:
            failures.append(f"stage 1 must stay unwired; production file references standalone gate: {p.name}")
    if "NVMTL_RENDER_G2_STANDALONE" in optin_m:
        failures.append("nvmtl_native_optin_apply/NVMTLLibraryLoad.m must not auto-enable standalone gate")
    defaults_block = optin_m.split("static const struct { const char *key; const char *val; int use_progname; } defaults[] = {", 1)
    if len(defaults_block) != 2 or "NVMTL_RENDER_G2_STANDALONE" in defaults_block[1].split("};", 1)[0]:
        failures.append("nvmtl_native_optin_apply defaults table changed or gained standalone gate")

    # --- CPU model tests in tests/test_native_render_g2_runtime.c ---
    for tok in (
        '#include "nvmtl_g2_standalone_gate.h"',
        "static void test_item302_standalone_gate_contract(void)",
        "test_item302_standalone_gate_contract();",
        'strcmp(NVMTL_G2_ENV_STANDALONE, "NVMTL_RENDER_G2_STANDALONE") == 0',
        "Item302 default-OFF: unset env inactive with existing RADV/disabled G2 snapshot",
        "Item302 standalone unset preserves existing G2 opt-in snapshot unchanged",
        "Item302 standalone requires exact '1'",
        "Item302 full G2 opt-in + standalone=1 active",
        "Item302 standalone=1 respects NVMTL_NO_NATIVE_RENDER=1 kill switch",
        "Item302 critical processes must fail closed",
        "Item302 NULL progname fails closed with critical_process=1",
        "Item302 standalone off preserves existing G2 snapshot even for critical identity",
        '"WindowServer", "loginwindow", "CoreDisplay", "Dock", "WindowManager", "SystemUIServer"',
    ):
        if tok not in test_c:
            failures.append(f"runtime C model test missing Item 302 token: {tok!r}")
    if test_c.count("test_item302_standalone_gate_contract();") != 1:
        failures.append("Item 302 gate model test must be invoked exactly once in main()")

    # --- Offline CI env hygiene ---
    env_block = ci.split("STRIPPED_ENV_VARS: Tuple[str, ...] = (", 1)
    if len(env_block) != 2 or '"NVMTL_RENDER_G2_STANDALONE"' not in env_block[1].split(")\n", 1)[0]:
        failures.append("offline CI STRIPPED_ENV_VARS must include NVMTL_RENDER_G2_STANDALONE")

    # --- Audit tool self-test and source report ---
    if "ROOT = pathlib.Path(__file__).resolve().parents[1]" not in audit_tool:
        failures.append("audit tool must root itself at the repository")
    if '"/Volumes' in audit_tool or "os.walk(\"/\")" in audit_tool:
        failures.append("audit tool must not scan outside the repository")
    for tok in (
        "radv_vulkan_runtime",
        "translator_shared_lib",
        "llvm_cold_air_decode",
        "g2_compiler_dylib",
        "STANDALONE_CORE_FILES",
        "strip_c_comments",
        "mask_c_literals",
        "evaluate_otool_output",
        "evaluate_nm_output",
        "--artifact",
        "--self-test",
        "nullarc-native-g2-dependency-audit/1",
    ):
        if tok not in audit_tool:
            failures.append(f"audit tool missing token: {tok!r}")

    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": "/tmp"}
    st = subprocess.run(
        [sys.executable, "-B", str(ROOT / "tools" / "audit_native_g2_dependencies.py"), "--self-test"],
        capture_output=True, text=True, cwd=ROOT, env=env, timeout=60,
    )
    if st.returncode != 0 or "self-test OK" not in st.stdout:
        failures.append(f"audit self-test failed: rc={st.returncode} out={st.stdout!r} err={st.stderr!r}")

    rep = subprocess.run(
        [sys.executable, "-B", str(ROOT / "tools" / "audit_native_g2_dependencies.py"), "--format", "json"],
        capture_output=True, text=True, cwd=ROOT, env=env, timeout=60,
    )
    if rep.returncode != 0:
        failures.append(f"source audit failed: rc={rep.returncode} err={rep.stderr!r}")
    else:
        try:
            data = json.loads(rep.stdout)
        except json.JSONDecodeError as exc:
            failures.append(f"source audit JSON malformed: {exc}")
            data = {}
        if data.get("schema") != "nullarc-native-g2-dependency-audit/1" or data.get("ok") is not True:
            failures.append("source audit report not ok/schema mismatch")
        expected_dep_labels = {
            "radv_vulkan_runtime", "vulkan_header_include_only", "translator_shared_lib",
            "llvm_cold_air_decode", "g2_compiler_dylib", "release_packaging",
        }
        if set(data.get("known_dependencies", {})) != expected_dep_labels:
            failures.append(f"known dependency labels changed: {sorted(data.get('known_dependencies', {}))}")
        for label, rows in data.get("known_dependencies", {}).items():
            if not rows or any(row.get("line", 0) < 1 for row in rows):
                failures.append(f"known dependency {label} lacks valid source anchors")
        core = data.get("standalone_core", {})
        if not core or any(not info.get("ok") for info in core.values()):
            failures.append("standalone core audit reported violations")
        for required in (
            "src/nmplugin/nvmtl_native_render_g2.c",
            "src/nmplugin/nvmtl_native_render_g2_runtime.c",
            "src/nmplugin/nvmtl_native_async.c",
            "src/nmplugin/nvmtl_native_device.c",
            "src/nmplugin/nvmtl_native_core_runtime.c",
            "src/nmplugin/nvmtl_g2_standalone_gate.h",
        ):
            if required not in core or not core[required].get("ok"):
                failures.append(f"standalone core audit missing/clean check failed for {required}")
        if not data.get("standalone_gate", {}).get("ok"):
            failures.append("standalone gate audit not clean")
        for recipe, info in data.get("build_recipes", {}).items():
            if not info.get("ok"):
                failures.append(f"build recipe audit failed for {recipe}")

    # --- Frozen invariants (unchanged by stage 1) ---
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "opts.wave_size = 32u;" not in rt_c:
        failures.append("Wave32 compute interlock invariant missing")

    # --- Wiring: Makefile target + offline CI suite ---
    target = "test-item302-native-g2-dependency-stage1"
    if f"{target}:" not in makefile:
        failures.append("Makefile missing Item 302 target")
    else:
        block = makefile.split(f"{target}:", 1)[1].split("\n\n", 1)[0]
        for tok in (
            "python3 -B tools/audit_native_g2_dependencies.py --self-test",
            "python3 -B tools/audit_native_g2_dependencies.py",
            "python3 -B tests/test_item302_native_g2_dependency_stage1.py",
        ):
            if tok not in block:
                failures.append(f"Makefile Item 302 target missing command: {tok!r}")
    check_wave = makefile.split("check-wave18c:", 1)
    if len(check_wave) != 2 or target not in check_wave[1].split("\n", 1)[0]:
        failures.append("check-wave18c does not include the Item 302 target")
    if "item302-native-g2-dependency-stage1" not in ci:
        failures.append("tools/nullarc_offline_ci.py missing item302 suite entry")
    ci_entry = ci.split("item302-native-g2-dependency-stage1", 1)
    if len(ci_entry) != 2 or f'"make", "-j1", "{target}"' not in ci_entry[1][:600]:
        failures.append("offline CI item302 suite does not invoke the Item 302 make target")

    # --- Documentation contract ---
    for tok in (
        "Item 302",
        "23f05b551d9451afe14d150b9b54bead3e4b2559",
        "Item 301",
        "PR 1",
        "NVMTL_RENDER_G2_STANDALONE",
        "libvulkan_radeon.dylib",
        "libnvmtl_translate.dylib",
        "air-runtime/libLLVM.dylib",
        "air-opt",
        "libnullarc_air_nir.dylib",
        "nvmtl_g2_standalone_parse_gate",
        "nvmtl_native_optin_apply",
        "WindowServer",
        "No runtime caller yet",
        "Level 0",
        "No hardware",
        "PR 2",
        "PR 4",
        "tools/audit_native_g2_dependencies.py",
        "otool -L",
        "nm -u",
    ):
        if tok not in doc:
            failures.append(f"Item 302 doc missing token: {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"test_item302_native_g2_dependency_stage1: {len(failures)} failure(s)")
        return 1
    print("test_item302_native_g2_dependency_stage1: OK (stage 1 gate contract + dependency audit; strictly offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
