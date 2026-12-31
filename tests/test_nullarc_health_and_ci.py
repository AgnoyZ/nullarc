#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""100% offline unit tests for tools/nullarc_health_check.py and tools/nullarc_offline_ci.py.

Uses synthetic mock JSON fixtures and temporary files only. Never executes
live GPU/Metal/Vulkan work and never mutates any host state.
"""

from __future__ import annotations

import copy
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[1]
HEALTH_TOOL = REPO_ROOT / "tools" / "nullarc_health_check.py"
CI_TOOL = REPO_ROOT / "tools" / "nullarc_offline_ci.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


health_mod = _load_module("nullarc_health_check", HEALTH_TOOL)
ci_mod = _load_module("nullarc_offline_ci", CI_TOOL)


VALID_NVRM_CONF = """# NullArc baseline runtime config
NVMTL_COMPUTE_WAVE_SIZE=32
RADV_PERFTEST=cswave32
NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService
NVMTL_SURFSHARE=1
"""

VALID_APP_PROFILES_CONF = """# Runtime-only profiles (empty shader cache tag)
profile strict_sync surface_commit_wait=1 schedule_after_surface_writes=1 surface_commit_wait_ms=250
profile compositor surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1
profile relaxed surface_commit_wait=0 schedule_after_surface_writes=0 ws_wait_internal=0
profile no_unroll unroll=0
app "QuickTime Player" strict_sync
app WindowServer compositor
deny LegacyCrashApp
app * relaxed
"""


def make_healthy_snapshot() -> dict:
    return {
        "source": "mock:healthy",
        "sysctls": {
            "debug.phx_pm_errors": 0,
            "debug.phx_hang_kills": 0,
            "debug.phx_soft_resets": 0,
            "debug.phx_uma_vram_faults": 0,
            "debug.phxfb_zc_faults": 0,
            "debug.phx_vcn_errors": 0,
            "debug.phx_vcn_resets": 0,
            "debug.phxfb_hwcur_errors": 0,
            "debug.phx_gfxoff_errors": 0,
            "debug.phx_ctx_fail_closed": 0,
            "debug.phxfb_zerocopy": 1,
            "debug.phxfb_zc_async": 0,
            "debug.phxfb_hwcursor": 1,
            "debug.phxfb_bl_gamma": 1,
            "debug.phx_surfshare": 1,
            "debug.nvaccel_iop_flip": 1,
            "debug.nmtrust_routed": 2,
            "debug.nmtrust_hashes": 34,
            "debug.nmtrust_elsewhere": 0,
            "debug.nmtrust_allowed": 120,
            "debug.nmtrust_passed": 120,
        },
        "ioreg": {
            "phx-build": 36,
            "phx-boot-state": 2,
            "phx-startup": 31,
            "phx-vcn-fw-loaded": True,
        },
        "nvrm610_conf": {
            "path": "/Library/GPUBundles/nvmtl/nvrm610.conf",
            "exists": True,
            "readable": True,
            "mode_octal": "0644",
            "group_or_world_writable": False,
            "content": VALID_NVRM_CONF,
            "error": None,
        },
        "app_profiles_conf": {
            "path": "/Library/GPUBundles/nvmtl/app-profiles.conf",
            "exists": True,
            "readable": True,
            "mode_octal": "0644",
            "group_or_world_writable": False,
            "content": VALID_APP_PROFILES_CONF,
            "error": None,
        },
        "bundle": {
            "path": "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle",
            "exists": True,
            "binary_exists": True,
            "codesign_ok": True,
            "codesign_detail": "valid",
            "otool_ok": True,
            "linked_lib_count": 12,
        },
    }


class HealthCheckOfflineTest(unittest.TestCase):
    def test_healthy_snapshot_passes_all_checks(self):
        snap = make_healthy_snapshot()
        report = health_mod.evaluate_health(snap)
        self.assertEqual(report["schema"], "nullarc-health-check/1")
        self.assertTrue(report["read_only"])
        self.assertEqual(report["overall"], "PASS")
        self.assertEqual(report["counts"]["FAIL"], 0)
        self.assertEqual(report["counts"]["WARN"], 0)
        self.assertEqual(health_mod.compute_exit_code(report, strict=True), 0)

        human = health_mod.format_human_report(report)
        self.assertIn("OVERALL: PASS", human)
        self.assertIn("All 7 fault counters are 0", human)
        md = health_mod.format_markdown_report(report)
        self.assertIn("| `fault_counters` |", md)
        self.assertIn("| `nmtrust_amfi` |", md)

    def test_each_of_the_7_fault_counters_fails_when_nonzero(self):
        self.assertEqual(len(health_mod.FAULT_COUNTERS), 7)
        for key in health_mod.FAULT_COUNTERS:
            with self.subTest(fault_counter=key):
                snap = make_healthy_snapshot()
                snap["sysctls"][key] = 1
                report = health_mod.evaluate_health(snap)
                self.assertEqual(report["overall"], "FAIL")
                self.assertEqual(health_mod.compute_exit_code(report), 1)
                chk = next(c for c in report["checks"] if c["id"] == "fault_counters")
                self.assertEqual(chk["status"], "FAIL")
                self.assertIn(key, chk["details"]["nonzero"])

    def test_missing_fault_counter_fails_closed(self):
        snap = make_healthy_snapshot()
        snap["sysctls"]["debug.phx_vcn_errors"] = None
        report = health_mod.evaluate_health(snap)
        self.assertEqual(report["overall"], "FAIL")
        chk = next(c for c in report["checks"] if c["id"] == "fault_counters")
        self.assertIn("debug.phx_vcn_errors", chk["details"]["missing"])

    def test_phx_build_must_equal_36(self):
        for bad_build in (35, 37, 41, None):
            with self.subTest(phx_build=bad_build):
                snap = make_healthy_snapshot()
                if bad_build is None:
                    snap["ioreg"].pop("phx-build", None)
                else:
                    snap["ioreg"]["phx-build"] = bad_build
                report = health_mod.evaluate_health(snap)
                self.assertEqual(report["overall"], "FAIL")
                chk = next(c for c in report["checks"] if c["id"] == "phx_build_identity")
                self.assertEqual(chk["status"], "FAIL")

    def test_nmtrust_invariants_fail_closed(self):
        cases = [
            ("elsewhere_nonzero", {"debug.nmtrust_elsewhere": 1}),
            ("hashes_zero", {"debug.nmtrust_hashes": 0}),
            ("routed_wrong", {"debug.nmtrust_routed": 1}),
            ("routed_missing", {"debug.nmtrust_routed": None}),
        ]
        for label, overrides in cases:
            with self.subTest(case=label):
                snap = make_healthy_snapshot()
                snap["sysctls"].update(overrides)
                report = health_mod.evaluate_health(snap)
                self.assertEqual(report["overall"], "FAIL")
                chk = next(c for c in report["checks"] if c["id"] == "nmtrust_amfi")
                self.assertEqual(chk["status"], "FAIL")

    def test_display_zerocopy_disabled_warns_and_hwcur_error_fails(self):
        snap = make_healthy_snapshot()
        snap["sysctls"]["debug.phxfb_zerocopy"] = 0
        report = health_mod.evaluate_health(snap)
        self.assertEqual(report["overall"], "WARN")
        self.assertEqual(health_mod.compute_exit_code(report, strict=False), 0)
        self.assertEqual(health_mod.compute_exit_code(report, strict=True), 2)

        snap2 = make_healthy_snapshot()
        snap2["sysctls"]["debug.phxfb_hwcur_errors"] = 2
        report2 = health_mod.evaluate_health(snap2)
        self.assertEqual(report2["overall"], "FAIL")

    def test_nvrm610_wave32_interlock_and_syntax_checks(self):
        # Unbounded NVMTL_ALLOW_NN must FAIL
        for bad_nn in ("1", "all", "*", "Preview,*"):
            with self.subTest(allow_nn=bad_nn):
                res = health_mod.validate_nvrm610_conf(
                    f"NVMTL_COMPUTE_WAVE_SIZE=32\nRADV_PERFTEST=cswave32\nNVMTL_ALLOW_NN={bad_nn}\n"
                )
                self.assertFalse(res["valid"])

        # Wrong wave size must FAIL
        res_wave = health_mod.validate_nvrm610_conf("NVMTL_COMPUTE_WAVE_SIZE=64\n")
        self.assertFalse(res_wave["valid"])

        # RADV_PERFTEST without cswave32 must FAIL
        res_radv = health_mod.validate_nvrm610_conf("NVMTL_COMPUTE_WAVE_SIZE=32\nRADV_PERFTEST=sam\n")
        self.assertFalse(res_radv["valid"])

        # Missing '=' must FAIL
        res_syn = health_mod.validate_nvrm610_conf("NVMTL_COMPUTE_WAVE_SIZE=32\nBROKEN_LINE\n")
        self.assertFalse(res_syn["valid"])

        # Group/world-writable nvrm610.conf must FAIL
        snap = make_healthy_snapshot()
        snap["nvrm610_conf"]["group_or_world_writable"] = True
        snap["nvrm610_conf"]["mode_octal"] = "0664"
        report = health_mod.evaluate_health(snap)
        self.assertEqual(report["overall"], "FAIL")

    def test_app_profiles_conf_validation(self):
        # Valid config
        res_ok = health_mod.validate_app_profiles_conf(VALID_APP_PROFILES_CONF)
        self.assertTrue(res_ok["valid"], res_ok["errors"])
        self.assertEqual(res_ok["profile_count"], 4)
        self.assertEqual(res_ok["rule_count"], 4)

        # Undefined profile reference -> FAIL
        res_undef = health_mod.validate_app_profiles_conf("profile p1 unroll=0\napp Safari missing_prof\n")
        self.assertFalse(res_undef["valid"])

        # Unterminated quote -> FAIL
        res_quote = health_mod.validate_app_profiles_conf('profile p1 unroll=0\napp "Google Chrome p1\n')
        self.assertFalse(res_quote["valid"])

        # Unknown directive -> FAIL
        res_dir = health_mod.validate_app_profiles_conf("bogus foo bar\n")
        self.assertFalse(res_dir["valid"])

        # Unknown option -> FAIL
        res_opt = health_mod.validate_app_profiles_conf("profile p1 bad_opt=1\n")
        self.assertFalse(res_opt["valid"])

        # Non-numeric wait_ms -> FAIL
        res_ms = health_mod.validate_app_profiles_conf("profile p1 surface_commit_wait_ms=abc\n")
        self.assertFalse(res_ms["valid"])

        # Absent app-profiles.conf is optional (PASS)
        snap = make_healthy_snapshot()
        snap["app_profiles_conf"]["exists"] = False
        report = health_mod.evaluate_health(snap)
        self.assertEqual(report["overall"], "PASS")

    def test_cli_mock_json_outputs_json_and_markdown(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fixture = td_path / "healthy.json"
            json_out = td_path / "report.json"
            md_out = td_path / "report.md"
            fixture.write_text(json.dumps(make_healthy_snapshot()), encoding="utf-8")

            proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(HEALTH_TOOL),
                    "--mock-json",
                    str(fixture),
                    "--json",
                    "--json-out",
                    str(json_out),
                    "--markdown-out",
                    str(md_out),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            parsed = json.loads(proc.stdout)
            self.assertEqual(parsed["overall"], "PASS")
            self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["overall"], "PASS")
            self.assertIn("NullArc Read-Only Health Check", md_out.read_text(encoding="utf-8"))

            # Fail fixture returns exit 1
            bad_snap = copy.deepcopy(make_healthy_snapshot())
            bad_snap["sysctls"]["debug.phx_hang_kills"] = 1
            bad_fixture = td_path / "bad.json"
            bad_fixture.write_text(json.dumps(bad_snap), encoding="utf-8")
            proc_bad = subprocess.run(
                [sys.executable, "-B", str(HEALTH_TOOL), "--mock-json", str(bad_fixture)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_bad.returncode, 1)
            self.assertIn("OVERALL: FAIL", proc_bad.stdout)

    def test_health_tool_source_is_strictly_read_only(self):
        import ast

        src = HEALTH_TOOL.read_text(encoding="utf-8")
        tree = ast.parse(src)
        # Collect every string literal that is NOT a standalone docstring
        docstring_ids = set()
        for node in ast.walk(tree):
            if isinstance(node, (ast.Module, ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                if (
                    node.body
                    and isinstance(node.body[0], ast.Expr)
                    and isinstance(node.body[0].value, ast.Constant)
                    and isinstance(node.body[0].value.value, str)
                ):
                    docstring_ids.add(id(node.body[0].value))

        code_strings = [
            node.value
            for node in ast.walk(tree)
            if isinstance(node, ast.Constant)
            and isinstance(node.value, str)
            and id(node) not in docstring_ids
        ]
        for s in code_strings:
            for forbidden in ("-w", "--force", "--sign", "kmutil", "renamex_np", "nvram", "launchctl", "--i-understand-live-gpu"):
                self.assertNotEqual(s.strip(), forbidden, f"Forbidden token literal {forbidden!r} in health tool")
                self.assertNotIn(f"{forbidden} ", s, f"Forbidden command fragment {forbidden!r} in health tool")


class OfflineCiRunnerTest(unittest.TestCase):
    def test_catalog_is_strictly_offline_and_covers_all_groups(self):
        catalog = ci_mod.build_suite_catalog()
        ci_mod.validate_catalog_offline_only(catalog)
        groups_present = {g for s in catalog for g in ci_mod.suite_groups(s)}
        self.assertEqual(groups_present, set(ci_mod.VALID_GROUPS))
        names = [s.name for s in catalog]
        self.assertEqual(len(names), len(set(names)), "Duplicate suite names in catalog")
        self.assertIn("nmplugin-compile", names)
        self.assertIn("privacy-audit", names)
        # PR #136-#149 offline suites must stay wired into the unified catalog.
        for expected in (
            "winsys-compile-and-resilience",
            "native-metal-compute-p3",
            "native-metal-render-multipass",
            "native-metal-isa-cache",
            "native-metal-scratch-heap-sync",
            "native-metal-device-cmdsched",
            "native-metal-render-ext",
            "native-metal-argbuf-funcconst",
            "native-metal-icb-query",
            "native-metal-core-runtime",
            "stage3-air-nir-phase12-13",
            "stage3-air-nir-loader",
            "security-wave6-staging",
        ):
            self.assertIn(expected, names)
        # Legacy groups must remain valid selection tags.
        for legacy in ("nmplugin", "render", "compute", "vcn", "security"):
            self.assertTrue(
                ci_mod.select_suites(catalog, [legacy]),
                f"legacy group {legacy!r} selected no suites",
            )

    def test_sanitized_env_clears_ambient_live_vars(self):
        dirty = {
            "PATH": "/usr/bin",
            "NVMTL_VCN_VT": "1",
            "NVMTL_VCNVT": "1",
            "PHXVCNVT_REAL": "1",
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_ALLOW_NN": "Preview",
        }
        clean = ci_mod.build_sanitized_env(dirty)
        for key in ("NVMTL_VCN_VT", "NVMTL_VCNVT", "PHXVCNVT_REAL", "NVMTL_COMPUTE_BACKEND", "NVMTL_ALLOW_NN"):
            self.assertNotIn(key, clean)
        self.assertEqual(clean["NULLARC_OFFLINE_CI"], "1")
        self.assertEqual(clean["PATH"], "/usr/bin")

    def test_wrap_with_nice_supports_direct_and_override(self):
        wrapped = ci_mod.wrap_with_nice(["python3", "-B", "foo.py"], nice_level=0)
        self.assertEqual(wrapped, ["python3", "-B", "foo.py"])
        elevated = ci_mod.wrap_with_nice(["python3", "-B", "foo.py"], nice_level=10)
        self.assertTrue(elevated[0].endswith("nice"))
        self.assertEqual(elevated[1:3], ["-n", "10"])
        self.assertEqual(elevated[3:], ["python3", "-B", "foo.py"])

    def test_forbidden_token_detection_rejects_live_gpu_suite(self):
        bad = [
            ci_mod.SuiteSpec(
                name="bad-live",
                group="render",
                command=("./build/native_render_g2_probe", "--live", "--i-understand-live-gpu"),
                description="forbidden live probe",
            )
        ]
        with self.assertRaises(ValueError):
            ci_mod.validate_catalog_offline_only(bad)

    def test_cli_dry_run_for_every_group_and_outputs(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            for grp in ci_mod.ALL_GROUP_CHOICES:
                with self.subTest(group=grp):
                    j_out = td_path / f"{grp}.json"
                    m_out = td_path / f"{grp}.md"
                    proc = subprocess.run(
                        [
                            sys.executable,
                            "-B",
                            str(CI_TOOL),
                            "--dry-run",
                            "--group",
                            grp,
                            "--jobs",
                            "2",
                            "--json-out",
                            str(j_out),
                            "--markdown-out",
                            str(m_out),
                            "--quiet",
                        ],
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(proc.returncode, 0, proc.stderr)
                    data = json.loads(j_out.read_text(encoding="utf-8"))
                    self.assertEqual(data["schema"], "nullarc-offline-ci/1")
                    self.assertTrue(data["offline_only"])
                    self.assertEqual(data["overall"], "DRY_RUN")
                    self.assertEqual(data["nice_level"], 0)
                    self.assertEqual(data["jobs"], 2)
                    self.assertGreater(len(data["suites"]), 0)
                    for suite in data["suites"]:
                        self.assertNotIn("nice", suite["command_str"])
                        self.assertNotIn("--i-understand-live-gpu", suite["command_str"])
                    md = m_out.read_text(encoding="utf-8")
                    self.assertIn("NullArc Offline CI Summary", md)

    def test_fail_fast_and_timeout_semantics_with_synthetic_suites(self):
        py = sys.executable
        suites = [
            ci_mod.SuiteSpec(
                name="ok-one",
                group="security",
                command=(py, "-c", "print('ok')"),
                description="passing synthetic check",
            ),
            ci_mod.SuiteSpec(
                name="fail-two",
                group="security",
                command=(py, "-c", "import sys; print('boom'); sys.exit(1)"),
                description="failing synthetic check",
            ),
            ci_mod.SuiteSpec(
                name="never-three",
                group="security",
                command=(py, "-c", "print('should skip')"),
                description="skipped under fail-fast",
            ),
        ]
        rep = ci_mod.run_ci(suites, jobs=2, timeout_s=15, fail_fast=True)
        self.assertEqual(rep["overall"], "FAIL")
        by_name = {s["name"]: s for s in rep["suites"]}
        self.assertEqual(by_name["ok-one"]["status"], "PASS")
        self.assertEqual(by_name["fail-two"]["status"], "FAIL")
        self.assertEqual(by_name["never-three"]["status"], "SKIPPED")

        # Per-suite timeout handling
        slow = [
            ci_mod.SuiteSpec(
                name="slow-one",
                group="security",
                command=(py, "-c", "import time; time.sleep(5)"),
                description="exceeds 1s timeout",
                timeout_s=1,
            )
        ]
        rep_to = ci_mod.run_ci(slow, jobs=1, timeout_s=10)
        self.assertEqual(rep_to["overall"], "FAIL")
        self.assertEqual(rep_to["counts"]["timed_out"], 1)
        self.assertEqual(rep_to["suites"][0]["status"], "TIMEOUT")

    def test_lpt_dispatch_and_resource_keys(self):
        suites = ci_mod.build_suite_catalog()
        ordered = ci_mod.suite_dispatch_order(suites)
        self.assertEqual(ordered[0].name, "wave18c-integration-cross-track")
        self.assertEqual(ordered[1].name, "vcn-vt-offline")
        self.assertEqual(ordered[2].name, "vcn-core-offline")
        self.assertEqual(ci_mod.suite_resource_keys(suites[0]), ("make:check-nmplugin-compile",))
        self.assertEqual(ci_mod.suite_resource_keys(suites[10]), ())

    def test_default_jobs_is_host_bounded(self):
        self.assertGreaterEqual(ci_mod.default_jobs(), 4)
        self.assertLessEqual(ci_mod.default_jobs(), 8)

    def test_no_personal_paths_in_new_tools(self):
        user_path_re = re.compile(r"/Users/(?!Shared(?:/|$|\s)|<user>)[A-Za-z0-9._-]+")
        for path in (HEALTH_TOOL, CI_TOOL, Path(__file__)):
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(
                user_path_re.search(text),
                f"Found personal /Users/<name> path in {path.name}",
            )


if __name__ == "__main__":
    unittest.main()
