#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline unit tests for tools/nullarc_compat_matrix.py (synthetic fixtures only)."""

from __future__ import annotations

import io
import json
import os
import pathlib
import plistlib
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from typing import Any, Sequence

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import nullarc_compat_matrix as cm  # noqa: E402


SAMPLE_APP_PROFILES = """\
# NullArc NVMTL per-process runtime sync profiles
profile strict_sync surface_commit_wait=1 schedule_after_surface_writes=1
profile compositor surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1
profile relaxed surface_commit_wait=0 schedule_after_surface_writes=0 ws_wait_internal=0

app FaceTime strict_sync
app "QuickTime Player" strict_sync
app UURemote strict_sync
app VTDecoderXPCService strict_sync
deny LegacyTestApp
app WindowServer compositor
app * relaxed
"""


def _make_fake_app(root: pathlib.Path, rel_path: str, *, version: str, executable: str) -> None:
    plist_dir = root / rel_path.lstrip("/") / "Contents"
    plist_dir.mkdir(parents=True, exist_ok=True)
    with open(plist_dir / "Info.plist", "wb") as fh:
        plistlib.dump(
            {
                "CFBundleShortVersionString": version,
                "CFBundleExecutable": executable,
                "CFBundleIdentifier": f"com.example.{executable.lower().replace(' ', '')}",
            },
            fh,
        )


class FakeSystem:
    """Deterministic synthetic macOS + NullArc state for offline tests."""

    def __init__(
        self,
        *,
        ws_pid: int | None = 204,
        phx_build: int = 36,
        phx_boot_state: int = 2,
        vram_source: str = "phx",
        vram_bytes: int = 512 * 1024 * 1024,
        faults: dict[str, int | None] | None = None,
        vcn_decodes: int = 10,
        vcn_encodes: int = 4,
        vcn_gpuvm_bos: int | None = 0,
        stapm_cur: int = 35,
        gfx_temp_centi: int = 4500,
        soc_temp_centi: int = 4600,
        cpu_temp_mc: int = 51250,
        cpu_pkg_mw: int = 18500,
        zc_enabled: int = 1,
        zc_flips: int = 10000,
        installed_clis: dict[str, str] | None = None,
        installed_py_mods: dict[str, str] | None = None,
        on_workload: Any = None,
    ) -> None:
        self.ws_pid = ws_pid
        self.phx_build = phx_build
        self.phx_boot_state = phx_boot_state
        self.vram_source = vram_source
        self.vram_bytes = vram_bytes
        self.faults: dict[str, int | None] = {k: 0 for k in cm.FAULT_SYSCTLS}
        if faults:
            self.faults.update(faults)
        self.vcn_decodes = vcn_decodes
        self.vcn_encodes = vcn_encodes
        self.vcn_gpuvm_bos = vcn_gpuvm_bos
        self.stapm_cur = stapm_cur
        self.gfx_temp_centi = gfx_temp_centi
        self.soc_temp_centi = soc_temp_centi
        self.cpu_temp_mc = cpu_temp_mc
        self.cpu_pkg_mw = cpu_pkg_mw
        self.zc_enabled = zc_enabled
        self.zc_flips = zc_flips
        self.installed_clis = installed_clis or {"python3": "Python 3.12.16", "xcrun": "xcrun version 72."}
        self.installed_py_mods = installed_py_mods or {}
        self.on_workload = on_workload
        self.invoked_workloads: list[tuple[tuple[str, ...], dict[str, str] | None]] = []

    def which(self, name: str) -> str | None:
        return f"/usr/local/bin/{name}" if name in self.installed_clis else None

    def exec_fn(
        self,
        argv: Sequence[str],
        *,
        env: dict[str, str] | None = None,
        timeout: float = 30.0,
        cwd: str | None = None,
    ) -> cm.CmdResult:
        argv_t = tuple(argv)
        if argv_t[:2] == ("/usr/bin/sw_vers", "-productVersion"):
            return cm.CmdResult(argv_t, 0, "26.7.2", "")
        if argv_t[:2] == ("/usr/bin/sw_vers", "-buildVersion"):
            return cm.CmdResult(argv_t, 0, "25G332", "")
        if argv_t[:2] == ("/usr/bin/uname", "-m"):
            return cm.CmdResult(argv_t, 0, "x86_64", "")
        if argv_t[:2] == ("/usr/bin/uname", "-r"):
            return cm.CmdResult(argv_t, 0, "25.6.0", "")
        if argv_t == ("/usr/bin/pgrep", "-x", "WindowServer"):
            if self.ws_pid is None:
                return cm.CmdResult(argv_t, 1, "", "")
            return cm.CmdResult(argv_t, 0, str(self.ws_pid), "")
        if argv_t[:2] == ("/usr/sbin/sysctl", "-n"):
            key = argv_t[2]
            if key in self.faults:
                v = self.faults[key]
                return cm.CmdResult(argv_t, 0, str(v), "") if v is not None else cm.CmdResult(argv_t, 1, "", "unknown oid")
            mapping: dict[str, int] = {
                "debug.phx_vcn_decodes": self.vcn_decodes,
                "debug.phx_vcn_encodes": self.vcn_encodes,
                "debug.phx_pm_stapm_cur_mw": self.stapm_cur,
                "debug.phx_pm_gfx_temp": self.gfx_temp_centi,
                "debug.phx_pm_soc_temp": self.soc_temp_centi,
                "debug.phx_smc_enabled": 1,
                "debug.phx_smc_temp_mc": self.cpu_temp_mc,
                "debug.phx_smc_pkg_mw": self.cpu_pkg_mw,
                "debug.phx_smc_gpu_temp_mc": -1,
                "debug.phxfb_zerocopy": self.zc_enabled,
                "debug.phxfb_zc_async": 1,
                "debug.phxfb_zc_flips": self.zc_flips,
                "debug.phxfb_hwcursor": 1,
            }
            if key == "debug.phx_vcn_gpuvm_bos":
                if self.vcn_gpuvm_bos is None:
                    return cm.CmdResult(argv_t, 1, "", "unknown oid")
                return cm.CmdResult(argv_t, 0, str(self.vcn_gpuvm_bos), "")
            if key in mapping:
                return cm.CmdResult(argv_t, 0, str(mapping[key]), "")
            return cm.CmdResult(argv_t, 1, "", "unknown oid")
        if argv_t == ("/usr/sbin/ioreg", "-r", "-c", "PhxBringup", "-d", "1"):
            extra = f'\n  "phx-vram-used-bytes" = {self.vram_bytes}' if self.vram_source == "phx" else ""
            out = (
                f'+-o PhxBringup\n  "phx-build" = {self.phx_build}\n'
                f'  "phx-boot-state" = {self.phx_boot_state}{extra}\n'
            )
            return cm.CmdResult(argv_t, 0, out, "")
        if argv_t == ("/usr/sbin/ioreg", "-r", "-c", "NMXAccel", "-d", "1"):
            out = f'+-o NMXAccel\n  "PerformanceStatistics" = {{"vramUsedBytes"={self.vram_bytes}}}\n'
            return cm.CmdResult(argv_t, 0, out, "")
        if argv_t == ("/usr/sbin/ioreg", "-rd1", "-c", "IOPlatformExpertDevice"):
            out = '"IOPlatformSerialNumber" = "C02FAKE99999"\n"IOPlatformUUID" = "11112222-3333-4444-5555-666677778888"\n'
            return cm.CmdResult(argv_t, 0, out, "")
        if argv_t[0] == "python3" and len(argv_t) == 3 and argv_t[1] == "-c" and "import_module" in argv_t[2]:
            for mod, ver in self.installed_py_mods.items():
                if repr(mod) in argv_t[2]:
                    return cm.CmdResult(argv_t, 0, ver, "")
            return cm.CmdResult(argv_t, 1, "", "ModuleNotFoundError")
        if argv_t[0].startswith("/usr/local/bin/"):
            cli_name = os.path.basename(argv_t[0])
            return cm.CmdResult(argv_t, 0, self.installed_clis.get(cli_name, "present"), "")

        self.invoked_workloads.append((argv_t, dict(env) if env else None))
        if self.on_workload is not None:
            return self.on_workload(self, argv_t, env)
        return cm.CmdResult(argv_t, 0, "PASS avg 1.25 ms 120.0 fps", "")


class TestAppProfileParser(unittest.TestCase):
    def test_first_match_quotes_deny_and_wildcard(self) -> None:
        cfg = cm.parse_app_profiles_text(SAMPLE_APP_PROFILES)
        self.assertTrue(cfg.present)
        self.assertEqual(cfg.parse_errors, ())
        self.assertEqual(cfg.resolve("FaceTime"), "strict_sync")
        self.assertEqual(cfg.resolve("QuickTime Player"), "strict_sync")
        self.assertEqual(cfg.resolve("UURemote"), "strict_sync")
        self.assertEqual(cfg.resolve("WindowServer"), "compositor")
        self.assertEqual(cfg.resolve("LegacyTestApp"), "default")
        self.assertEqual(cfg.resolve("Safari"), "relaxed")
        self.assertEqual(cfg.resolve("UnknownApp"), "relaxed")

    def test_malformed_file_falls_back_to_default(self) -> None:
        bad = 'profile broken foo=1\napp "Unterminated strict_sync\nunknown_directive x\n'
        cfg = cm.parse_app_profiles_text(bad)
        self.assertGreaterEqual(len(cfg.parse_errors), 2)
        self.assertEqual(cfg.resolve("Safari"), "default")


class TestWave32InterlockValidation(unittest.TestCase):
    def test_default_matrix_compute_cases_enforce_wave32(self) -> None:
        matrix = cm.build_default_matrix()
        compute_cases = [c for c in matrix if c.suite == "compute"]
        self.assertGreaterEqual(len(compute_cases), 4)
        for case in compute_cases:
            self.assertTrue(case.requires_wave32, case.case_id)
            ok, errs = cm.validate_wave32_env(
                case.env,
                require_wave32=case.requires_wave32,
                allow_nn_expected=case.allow_nn_process,
            )
            self.assertTrue(ok, f"{case.case_id}: {errs}")

    def test_rejects_missing_wave32_and_wildcard_allow_nn(self) -> None:
        ok, errs = cm.validate_wave32_env(
            {"NVMTL_COMPUTE_WAVE_SIZE": "64", "RADV_PERFTEST": "dccmsaa", "NVMTL_ALLOW_NN": "*"},
            require_wave32=True,
            allow_nn_expected="native_compute_mps_bench",
        )
        self.assertFalse(ok)
        joined = " | ".join(errs)
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE", joined)
        self.assertIn("cswave32", joined)
        self.assertIn("wildcard", joined)

        for forbidden in ("1", "all", "*", "foo,*"):
            ok2, _ = cm.validate_wave32_env(
                {"NVMTL_COMPUTE_WAVE_SIZE": "32", "RADV_PERFTEST": "cswave32", "NVMTL_ALLOW_NN": forbidden},
                require_wave32=True,
            )
            self.assertFalse(ok2, f"should reject NVMTL_ALLOW_NN={forbidden}")


class TestWatchdogEvaluation(unittest.TestCase):
    def _snap(self, **overrides: Any) -> cm.TelemetrySnapshot:
        base: dict[str, Any] = {
            "timestamp_utc": "2026-12-18T00:00:00Z",
            "windowserver_pid": 204,
            "faults": {k: 0 for k in cm.FAULT_SYSCTLS},
            "vram_used_bytes": 500 * 1024 * 1024,
            "vram_used_source": "PhxBringup:phx-vram-used-bytes",
            "vcn_decodes": 10,
            "vcn_encodes": 5,
            "stapm_cur_mw_raw": 35,
            "gfx_temp_c": 45.0,
            "soc_temp_c": 46.0,
            "smc_enabled": 1,
            "cpu_temp_c": 52.0,
            "cpu_pkg_mw": 18000,
            "smc_gpu_temp_c": None,
            "zc_enabled": 1,
            "zc_flips": 1000,
            "phx_build": 36,
            "phx_boot_state": 2,
        }
        base.update(overrides)
        return cm.TelemetrySnapshot(**base)

    def test_clean_delta_passes(self) -> None:
        pre = self._snap()
        post = self._snap(
            vram_used_bytes=504 * 1024 * 1024,
            vcn_decodes=15,
            vcn_encodes=7,
            zc_flips=1240,
        )
        v = cm.evaluate_watchdog(pre, post)
        self.assertTrue(v.passed)
        self.assertFalse(v.abort_remaining)
        self.assertFalse(v.windowserver_pid_changed)
        self.assertEqual(v.vcn_decodes_delta, 5)
        self.assertEqual(v.vcn_encodes_delta, 2)
        self.assertEqual(v.zc_flips_delta, 240)
        self.assertEqual(v.vram_delta_bytes, 4 * 1024 * 1024)

    def test_every_individual_fault_sysctl_trips_abort(self) -> None:
        self.assertEqual(len(cm.FAULT_SYSCTLS), 7)
        for fault_key in cm.FAULT_SYSCTLS:
            pre = self._snap()
            bad_faults = dict(pre.faults)
            bad_faults[fault_key] = 1
            post = self._snap(faults=bad_faults)
            v = cm.evaluate_watchdog(pre, post)
            self.assertFalse(v.passed, fault_key)
            self.assertTrue(v.abort_remaining, fault_key)
            self.assertEqual(v.fault_deltas[fault_key], 1)
            self.assertTrue(any(fault_key in r for r in v.reasons))

    def test_windowserver_pid_change_trips_abort(self) -> None:
        pre = self._snap(windowserver_pid=204)
        post = self._snap(windowserver_pid=999)
        v = cm.evaluate_watchdog(pre, post)
        self.assertFalse(v.passed)
        self.assertTrue(v.abort_remaining)
        self.assertTrue(v.windowserver_pid_changed)


class TestZcFlipLiveness(unittest.TestCase):
    """Wave 8A / W8-E1 / Item 220: window-normalized zero-copy liveness checks."""

    def test_browser_observers_use_rate_floor_and_segmented_freeze_guard(self) -> None:
        matrix = {c.case_id: c for c in cm.build_default_matrix()}
        for case_id in (
            "browser_safari_webgl_vt_observer",
            "browser_chrome_webgl_webgpu_observer",
        ):
            thresholds = matrix[case_id].thresholds
            self.assertNotIn("min_zc_flips_delta", thresholds, case_id)
            self.assertEqual(
                thresholds["min_zc_flip_rate_hz"],
                cm.BROWSER_OBSERVER_MIN_ZC_FLIP_RATE_HZ,
            )
            self.assertGreaterEqual(thresholds["zc_flip_liveness_segments"], 3)
            self.assertGreaterEqual(
                thresholds["min_zc_flip_final_segment_delta"], 1
            )
            # 5 Hz stays comfortably below the observed ~10.4 Hz idle cadence
            # while remaining far above a 0-flip regression / hard freeze.
            self.assertGreaterEqual(thresholds["min_zc_flip_rate_hz"], 4.0)
            self.assertLessEqual(thresholds["min_zc_flip_rate_hz"], 6.0)

    def test_52_flips_over_5s_passes_but_old_fixed_60_threshold_would_fail(self) -> None:
        samples = [(0.0, 1000), (1.666667, 1017), (3.333333, 1034), (5.0, 1052)]
        ok, errs, detail = cm.evaluate_zc_flip_liveness(
            samples,
            min_rate_hz=5.0,
            min_final_segment_delta=1,
        )
        self.assertTrue(ok, errs)
        self.assertEqual(detail["zc_flips_delta"], 52)
        self.assertAlmostEqual(detail["zc_flip_rate_hz"], 10.4, places=2)
        self.assertGreaterEqual(detail["final_segment_delta"], 1)

        # The legacy absolute threshold still rejects the same 52-flip sample;
        # this documents why the fixed 5 s count was replaced by a rate floor.
        legacy_ok, legacy_errs, _ = cm.evaluate_zc_flip_liveness(
            samples, min_delta=60
        )
        self.assertFalse(legacy_ok)
        self.assertTrue(any("zc_flips_delta=52 < 60" in e for e in legacy_errs))

    def test_zero_flip_regression_and_low_rate_fail(self) -> None:
        samples = [(0.0, 1000), (1.666, 1000), (3.333, 1000), (5.0, 1000)]
        ok, errs, detail = cm.evaluate_zc_flip_liveness(
            samples, min_rate_hz=5.0, min_final_segment_delta=1
        )
        self.assertFalse(ok)
        self.assertEqual(detail["zc_flips_delta"], 0)
        self.assertTrue(any("zc_flip_rate_hz=0.00 < 5.00" in e for e in errs))
        self.assertTrue(any("stalled in final segment" in e for e in errs))

        slow = [(0.0, 1000), (5.0, 1004)]
        ok2, errs2, _ = cm.evaluate_zc_flip_liveness(slow, min_rate_hz=5.0)
        self.assertFalse(ok2)
        self.assertTrue(any("zc_flip_rate_hz=0.80 < 5.00" in e for e in errs2))

    def test_freeze_after_early_activity_fails_final_segment_guard(self) -> None:
        # 40 flips happen early (8 Hz average, above the 5 Hz floor), then a
        # complete stall in the final third must still fail.
        samples = [(0.0, 2000), (1.667, 2020), (3.333, 2040), (5.0, 2040)]
        ok, errs, detail = cm.evaluate_zc_flip_liveness(
            samples, min_rate_hz=5.0, min_final_segment_delta=1
        )
        self.assertFalse(ok)
        self.assertEqual(detail["zc_flips_delta"], 40)
        self.assertAlmostEqual(detail["zc_flip_rate_hz"], 8.0, places=2)
        self.assertEqual(detail["final_segment_delta"], 0)
        self.assertTrue(any("stalled in final segment" in e for e in errs))

    def test_rate_threshold_is_window_length_adaptive(self) -> None:
        # 20 flips over a 2 s window (~10 Hz) passes despite delta < 60.
        ok, errs, detail = cm.evaluate_zc_flip_liveness(
            [(0.0, 500), (2.0, 520)],
            min_rate_hz=5.0,
            min_final_segment_delta=1,
        )
        self.assertTrue(ok, errs)
        self.assertAlmostEqual(detail["zc_flip_rate_hz"], 10.0, places=2)

    def test_counter_regression_and_unreadable_fail(self) -> None:
        ok, errs, _ = cm.evaluate_zc_flip_liveness(
            [(0.0, 1000), (2.5, 980), (5.0, 1010)],
            min_rate_hz=5.0,
        )
        self.assertFalse(ok)
        self.assertTrue(any("counter regressed" in e for e in errs))

        ok_none, errs_none, _ = cm.evaluate_zc_flip_liveness(
            [(0.0, 1000), (2.5, None), (5.0, 1050)],
            min_rate_hz=5.0,
        )
        self.assertFalse(ok_none)
        self.assertTrue(any("unreadable" in e for e in errs_none))

        ok_empty, errs_empty, _ = cm.evaluate_zc_flip_liveness([], min_rate_hz=5.0)
        self.assertFalse(ok_empty)
        self.assertTrue(any("no samples" in e for e in errs_empty))


class TestInventoryDryRunAndGatedRun(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._tmp.name) / "fakeroot"
        self.repo = pathlib.Path(self._tmp.name) / "fakerepo"
        self.root.mkdir()
        self.repo.mkdir()

        # Populate synthetic apps and app-profiles.conf
        _make_fake_app(self.root, "/System/Applications/QuickTime Player.app", version="10.5", executable="QuickTime Player")
        _make_fake_app(self.root, "/Applications/Safari.app", version="27.2", executable="Safari")
        _make_fake_app(self.root, "/Applications/UURemote.app", version="4.49.1", executable="UURemote")
        _make_fake_app(self.root, "/Applications/IINA.app", version="1.3.5", executable="IINA")

        prof_path = self.root / "Library/GPUBundles/nvmtl/app-profiles.conf"
        prof_path.parent.mkdir(parents=True, exist_ok=True)
        prof_path.write_text(SAMPLE_APP_PROFILES, encoding="utf-8")

        # Populate fake repo probe binaries
        for rel in (
            "build/tools/native_compute_metal_e2e",
            "build/tools/native_compute_mps_bench",
            "build/native_render_g0_probe",
            "build/native_render_g05_probe",
            "tools/vcn/vcn_media_e2e.sh",
            "tools/vcn/vcn_media_probe.mm",
        ):
            p = self.repo / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _runner(self, sys_fake: FakeSystem) -> cm.CommandRunner:
        return cm.CommandRunner(
            root=str(self.root),
            repo_root=str(self.repo),
            exec_fn=sys_fake.exec_fn,
            which_fn=sys_fake.which,
        )

    def test_inventory_and_dry_run_submit_zero_gpu_workloads(self) -> None:
        fake = FakeSystem(vram_source="nmxaccel")
        runner = self._runner(fake)

        inv = cm.collect_inventory(runner)
        self.assertEqual(inv["mode"], "inventory")
        self.assertEqual(inv["telemetry_snapshot"]["vram_used_source"], "NMXAccel:vramUsedBytes")
        self.assertEqual(inv["telemetry_snapshot"]["phx_build"], 36)
        gui_by_id = {a["id"]: a for a in inv["gui_apps"]}
        self.assertTrue(gui_by_id["uuremote"]["installed"])
        self.assertEqual(gui_by_id["uuremote"]["nvmtl_profile"], "strict_sync")
        self.assertEqual(gui_by_id["safari"]["nvmtl_profile"], "relaxed")
        self.assertEqual(gui_by_id["iina"]["version"], "1.3.5")
        self.assertFalse(gui_by_id["chrome"]["installed"])
        self.assertEqual(fake.invoked_workloads, [])

        dry = cm.build_dry_run_report(runner, suite="all")
        self.assertEqual(dry["mode"], "dry-run")
        self.assertEqual(dry["live_gpu_submissions"], 0)
        self.assertTrue(dry["wave32_interlock_valid"])
        self.assertEqual(len(dry["cases"]), 20)
        self.assertEqual(fake.invoked_workloads, [])

    def test_run_refuses_without_live_gpu_flag(self) -> None:
        fake = FakeSystem()
        runner = self._runner(fake)
        out = io.StringIO()
        err = io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            rc = cm.main(["--run", "--suite", "compute", "--format", "json"], runner=runner)
        self.assertEqual(rc, 2)
        payload = json.loads(out.getvalue())
        self.assertTrue(payload["refused"])
        self.assertEqual(fake.invoked_workloads, [])

    def test_run_refuses_wrong_kext_build(self) -> None:
        fake = FakeSystem(phx_build=37)
        runner = self._runner(fake)
        res = cm.run_live_suite(runner, suite="compute", i_understand_live_gpu=True)
        self.assertTrue(res["refused"])
        self.assertIn("phx-build=37", res["reason"])
        self.assertEqual(fake.invoked_workloads, [])

    def test_run_aborts_remaining_cases_on_fault_increment(self) -> None:
        call_count = {"n": 0}

        def fault_on_second(fs: FakeSystem, argv: tuple[str, ...], env: dict[str, str] | None) -> cm.CmdResult:
            call_count["n"] += 1
            if call_count["n"] == 2:
                fs.faults["debug.phx_hang_kills"] = 1
            return cm.CmdResult(argv, 0, "avg 2.1 ms", "")

        fake = FakeSystem(on_workload=fault_on_second)
        runner = self._runner(fake)

        res = cm.run_live_suite(
            runner,
            suite="compute",
            i_understand_live_gpu=True,
            case_ids=[
                "compute_metal_e2e_radv",
                "compute_metal_e2e_native",
                "compute_metal_e2e_air_nir",
                "compute_mps_wave32_microbench",
            ],
        )
        self.assertFalse(res["refused"])
        self.assertFalse(res["passed"])
        self.assertTrue(res["aborted"])
        self.assertIn("debug.phx_hang_kills", res["abort_reason"])
        statuses = [c["status"] for c in res["cases"]]
        self.assertEqual(statuses, ["PASS", "FAIL", "ABORTED", "ABORTED"])
        # Only 2 commands actually executed; 3rd and 4th never launched.
        self.assertEqual(len(fake.invoked_workloads), 2)
        # Verify Wave32 env was passed to executed workloads.
        for _, invoked_env in fake.invoked_workloads:
            assert invoked_env is not None
            self.assertEqual(invoked_env["NVMTL_COMPUTE_WAVE_SIZE"], "32")
            self.assertEqual(invoked_env["RADV_PERFTEST"], "cswave32")

    def test_run_aborts_remaining_cases_on_windowserver_pid_change(self) -> None:
        def crash_ws(fs: FakeSystem, argv: tuple[str, ...], env: dict[str, str] | None) -> cm.CmdResult:
            fs.ws_pid = 888
            return cm.CmdResult(argv, 0, "OK", "")

        fake = FakeSystem(on_workload=crash_ws)
        runner = self._runner(fake)
        res = cm.run_live_suite(
            runner,
            suite="render",
            i_understand_live_gpu=True,
            case_ids=["render_native_g0_probe", "render_native_g05_probe"],
        )
        self.assertTrue(res["aborted"])
        self.assertEqual([c["status"] for c in res["cases"]], ["FAIL", "ABORTED"])
        self.assertEqual(len(fake.invoked_workloads), 1)

    def test_run_clean_pass_and_sanitized_report_outputs(self) -> None:
        def happy_vcn(fs: FakeSystem, argv: tuple[str, ...], env: dict[str, str] | None) -> cm.CmdResult:
            fs.vcn_decodes += 30
            return cm.CmdResult(argv, 0, "decoded 30 frames 120.5 fps", "")

        fake = FakeSystem(on_workload=happy_vcn)
        runner = self._runner(fake)
        res = cm.run_live_suite(
            runner,
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_vcn_probe_1080p", "video_ffmpeg_iina_vt_decode"],
        )
        self.assertTrue(res["passed"])
        self.assertEqual(res["counts"]["PASS"], 1)
        self.assertEqual(res["counts"]["SKIPPED"], 1)

        # Inject synthetic PII into report and verify both JSON and Markdown outputs scrub it.
        res["synthetic_pii_test"] = (
            "path=/Users/alice_dev/secret host=alice-macbook.local "
            "serial=C02FAKE99999 mac=aa:bb:cc:dd:ee:ff ip=192.168.1.42 mail=alice@example.com"
        )
        json_out = str(self.repo / "out/report.json")
        md_out = str(self.repo / "out/report.md")
        sanitized, json_text, md_text = cm.write_sanitized_outputs(
            res,
            runner=runner,
            json_out=json_out,
            md_out=md_out,
            extra_usernames=("alice_dev",),
            extra_hostnames=("alice-macbook.local",),
        )
        for blob in (json_text, md_text, json.dumps(sanitized)):
            self.assertNotIn("alice_dev", blob)
            self.assertNotIn("alice-macbook.local", blob)
            self.assertNotIn("C02FAKE99999", blob)
            self.assertNotIn("aa:bb:cc:dd:ee:ff", blob)
            self.assertNotIn("192.168.1.42", blob)
            self.assertNotIn("alice@example.com", blob)
        self.assertTrue(os.path.isfile(json_out))
        self.assertTrue(os.path.isfile(md_out))

    def test_threshold_failures_for_vram_leak_temp_and_observer_deltas(self) -> None:
        # VRAM leak + over-temp on soak observer fails without tripping fault abort.
        fake = FakeSystem(
            vram_bytes=500 * 1024 * 1024,
            gfx_temp_centi=9200,  # 92.0 C > 90.0 C threshold
            zc_enabled=0,         # expected 1
        )

        def grow_vram(_sec: float) -> None:
            fake.vram_bytes += 64 * 1024 * 1024  # +64 MiB > 32 MiB threshold

        runner = self._runner(fake)
        res = cm.run_live_suite(
            runner,
            suite="render",
            i_understand_live_gpu=True,
            case_ids=["render_windowserver_120hz_soak"],
            observe_sec=0.1,
            sleep_fn=grow_vram,
        )
        self.assertFalse(res["passed"])
        self.assertFalse(res["aborted"])
        fails = " | ".join(res["cases"][0]["failures"])
        self.assertIn("VRAM delta", fails)
        self.assertIn("gfx_temp_c=92.0", fails)
        self.assertIn("debug.phxfb_zerocopy=0", fails)

    def test_cli_inventory_and_dry_run_json_and_markdown(self) -> None:
        fake = FakeSystem()
        runner = self._runner(fake)

        out_inv = io.StringIO()
        with redirect_stdout(out_inv):
            rc1 = cm.main(["--inventory", "--format", "json"], runner=runner)
        self.assertEqual(rc1, 0)
        inv_json = json.loads(out_inv.getvalue())
        self.assertEqual(inv_json["schema"], cm.SCHEMA_VERSION)
        self.assertEqual(inv_json["mode"], "inventory")

        out_dry = io.StringIO()
        with redirect_stdout(out_dry):
            rc2 = cm.main(["--dry-run", "--suite", "compute", "--format", "markdown"], runner=runner)
        self.assertEqual(rc2, 0)
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=32", out_dry.getvalue())
        self.assertIn("RADV_PERFTEST=cswave32", out_dry.getvalue())
        self.assertEqual(fake.invoked_workloads, [])

        out_dry_json = io.StringIO()
        with redirect_stdout(out_dry_json):
            rc3 = cm.main(["--dry-run", "--json"], runner=runner)
        self.assertEqual(rc3, 0)
        dry_payload = json.loads(out_dry_json.getvalue())
        self.assertEqual(dry_payload["mode"], "dry-run")
        self.assertEqual(fake.invoked_workloads, [])

    def test_4k_vcn_probe_self_contained_without_skip_encode_and_bo_drain_settle(self) -> None:
        sleeps: list[float] = []

        def vcn_4k_self_contained(fs: FakeSystem, argv: tuple[str, ...], env: dict[str, str] | None) -> cm.CmdResult:
            fs.vcn_decodes += 96
            fs.vcn_encodes += 51
            # Simulate transient BO in-flight that drains during post_settle_sec.
            fs.vcn_gpuvm_bos = 2
            return cm.CmdResult(argv, 0, "vcn_media_probe: live OK (0 failures)", "")

        def drain_on_settle(sec: float) -> None:
            sleeps.append(sec)
            fake.vcn_gpuvm_bos = 0

        fake = FakeSystem(on_workload=vcn_4k_self_contained, vcn_gpuvm_bos=0)
        runner = self._runner(fake)

        # Dry-run without --media-file must NOT pass --skip-encode.
        dry = cm.build_dry_run_report(runner, suite="video", case_ids=["video_vcn_probe_4k_hevc_main10"])
        self.assertEqual(len(dry["cases"]), 1)
        dry_cmd = dry["cases"][0]["command"]
        self.assertNotIn("--skip-encode", dry_cmd)
        self.assertIn("--width", dry_cmd)
        self.assertIn("3840", dry_cmd)
        self.assertIn("--height", dry_cmd)
        self.assertIn("2160", dry_cmd)
        self.assertIn("--expect-pool-mib", dry_cmd)
        self.assertIn("128", dry_cmd)

        res = cm.run_live_suite(
            runner,
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_vcn_probe_4k_hevc_main10"],
            sleep_fn=drain_on_settle,
        )
        self.assertTrue(res["passed"])
        self.assertEqual(res["counts"]["PASS"], 1)
        self.assertEqual(len(fake.invoked_workloads), 1)
        invoked_argv = fake.invoked_workloads[0][0]
        self.assertNotIn("--skip-encode", invoked_argv)
        self.assertIn("3840", invoked_argv)
        self.assertIn("2160", invoked_argv)
        self.assertGreaterEqual(len(sleeps), 1)
        self.assertGreater(sleeps[0], 0.0)
        self.assertEqual(res["cases"][0]["watchdog"]["vcn_decodes_delta"], 96)
        self.assertEqual(res["cases"][0]["watchdog"]["vcn_encodes_delta"], 51)
        self.assertEqual(res["cases"][0]["watchdog"]["vcn_gpuvm_bos_delta"], 0)

    def test_4k_vcn_probe_keeps_skip_encode_only_with_media_file_and_detects_bo_leak(self) -> None:
        clip = self.repo / "sample_4k.mov"
        clip.write_bytes(b"fake-mov")

        def vcn_4k_with_bo_leak(fs: FakeSystem, argv: tuple[str, ...], env: dict[str, str] | None) -> cm.CmdResult:
            fs.vcn_decodes += 15
            fs.vcn_gpuvm_bos = 3  # Never drains
            return cm.CmdResult(argv, 0, "vcn_media_probe: live OK (0 failures)", "")

        fake = FakeSystem(on_workload=vcn_4k_with_bo_leak, vcn_gpuvm_bos=0)
        runner = self._runner(fake)

        dry = cm.build_dry_run_report(
            runner,
            suite="video",
            case_ids=["video_vcn_probe_4k_hevc_main10"],
            media_file=str(clip),
        )
        dry_cmd = dry["cases"][0]["command"]
        self.assertIn("--skip-encode", dry_cmd)
        self.assertIn("--input", dry_cmd)
        self.assertIn(str(clip), dry_cmd)

        res = cm.run_live_suite(
            runner,
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_vcn_probe_4k_hevc_main10"],
            media_file=str(clip),
            sleep_fn=lambda _s: None,
        )
        self.assertFalse(res["passed"])
        self.assertEqual(res["cases"][0]["status"], "FAIL")
        self.assertIn("--skip-encode", fake.invoked_workloads[0][0])
        self.assertIn("--input", fake.invoked_workloads[0][0])
        self.assertIn(str(clip), fake.invoked_workloads[0][0])
        self.assertTrue(any("vcn_gpuvm_bos_delta" in f for f in res["cases"][0]["failures"]))

    def test_uuremote_observer_idle_skips_cleanly_fault_fails_active_passes(self) -> None:
        # 1. Idle UURemote (0 VCN delta, 0 faults) -> SKIPPED (interactive_stream_required), suite still passes.
        fake_idle = FakeSystem()
        runner_idle = self._runner(fake_idle)
        res_idle = cm.run_live_suite(
            runner_idle,
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_uuremote_vcn_observer"],
            observe_sec=0.0,
        )
        self.assertTrue(res_idle["passed"])
        self.assertFalse(res_idle["aborted"])
        self.assertEqual(res_idle["counts"]["SKIPPED"], 1)
        self.assertEqual(res_idle["counts"]["FAIL"], 0)
        self.assertEqual(res_idle["cases"][0]["status"], "SKIPPED")
        self.assertEqual(res_idle["cases"][0]["skip_code"], "interactive_stream_required")
        self.assertIn("interactive_stream_required", res_idle["cases"][0]["reason"])

        # 2. Idle UURemote WITH --require-interactive -> FAIL (explicit enforcement).
        res_req = cm.run_live_suite(
            runner_idle,
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_uuremote_vcn_observer"],
            observe_sec=0.0,
            require_interactive=True,
        )
        self.assertFalse(res_req["passed"])
        self.assertEqual(res_req["cases"][0]["status"], "FAIL")
        self.assertTrue(any("vcn_decodes+encodes_delta=0" in f for f in res_req["cases"][0]["failures"]))

        # 3. Idle UURemote WITH a VCN error/fault -> FAIL + abort immediately (never masked as SKIPPED).
        fake_fault = FakeSystem()

        def inject_vcn_err(_sec: float) -> None:
            fake_fault.faults["debug.phx_vcn_errors"] = 1

        res_fault = cm.run_live_suite(
            self._runner(fake_fault),
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_uuremote_vcn_observer"],
            observe_sec=0.1,
            sleep_fn=inject_vcn_err,
        )
        self.assertFalse(res_fault["passed"])
        self.assertTrue(res_fault["aborted"])
        self.assertEqual(res_fault["cases"][0]["status"], "FAIL")
        self.assertTrue(any("debug.phx_vcn_errors" in f for f in res_fault["cases"][0]["failures"]))

        # 4. Active UURemote stream (VCN decodes increment, 0 faults) -> PASS.
        fake_active = FakeSystem()

        def simulate_stream(_sec: float) -> None:
            fake_active.vcn_decodes += 60

        res_active = cm.run_live_suite(
            self._runner(fake_active),
            suite="video",
            i_understand_live_gpu=True,
            case_ids=["video_uuremote_vcn_observer"],
            observe_sec=0.1,
            sleep_fn=simulate_stream,
        )
        self.assertTrue(res_active["passed"])
        self.assertEqual(res_active["counts"]["PASS"], 1)
        self.assertEqual(res_active["cases"][0]["status"], "PASS")
        self.assertEqual(res_active["cases"][0]["watchdog"]["vcn_decodes_delta"], 60)

    def test_safari_observer_cadence_52_flips_passes_zero_and_freeze_fail(self) -> None:
        # Wave 8A / W8-E1 / Item 220: reproduce the observed ~10.4 Hz idle/panel
        # cadence (52 flips / 5 s, 0 faults) across the 3 segmented samples.
        fake = FakeSystem(zc_flips=10000)
        increments = [17, 17, 18]

        def cadence(_sec: float) -> None:
            if increments:
                fake.zc_flips += increments.pop(0)

        res = cm.run_live_suite(
            self._runner(fake),
            suite="browser",
            i_understand_live_gpu=True,
            case_ids=["browser_safari_webgl_vt_observer"],
            observe_sec=5.0,
            sleep_fn=cadence,
        )
        self.assertTrue(res["passed"], res)
        self.assertEqual(res["cases"][0]["status"], "PASS")
        liveness = res["cases"][0]["zc_liveness"]
        self.assertEqual(liveness["sample_count"], 4)
        self.assertEqual(liveness["zc_flips_delta"], 52)
        self.assertAlmostEqual(liveness["zc_flip_rate_hz"], 10.4, places=2)
        self.assertGreaterEqual(liveness["final_segment_delta"], 1)

        # 0-flip regression still fails.
        fake_zero = FakeSystem(zc_flips=10000)
        res_zero = cm.run_live_suite(
            self._runner(fake_zero),
            suite="browser",
            i_understand_live_gpu=True,
            case_ids=["browser_safari_webgl_vt_observer"],
            observe_sec=5.0,
            sleep_fn=lambda _s: None,
        )
        self.assertFalse(res_zero["passed"])
        self.assertEqual(res_zero["cases"][0]["status"], "FAIL")
        self.assertTrue(
            any(
                "zc_flip_rate_hz=0.00 < 5.00" in f
                for f in res_zero["cases"][0]["failures"]
            ),
            res_zero["cases"][0]["failures"],
        )

        # Freeze after early activity fails the final-segment guard.
        fake_freeze = FakeSystem(zc_flips=10000)
        freeze_steps = [20, 20, 0]

        def freeze(_sec: float) -> None:
            if freeze_steps:
                fake_freeze.zc_flips += freeze_steps.pop(0)

        res_freeze = cm.run_live_suite(
            self._runner(fake_freeze),
            suite="browser",
            i_understand_live_gpu=True,
            case_ids=["browser_safari_webgl_vt_observer"],
            observe_sec=5.0,
            sleep_fn=freeze,
        )
        self.assertFalse(res_freeze["passed"])
        self.assertEqual(res_freeze["cases"][0]["status"], "FAIL")
        self.assertTrue(
            any(
                "stalled in final segment" in f
                for f in res_freeze["cases"][0]["failures"]
            ),
            res_freeze["cases"][0]["failures"],
        )
        self.assertEqual(
            res_freeze["cases"][0]["zc_liveness"]["final_segment_delta"], 0
        )

    def test_probe_dir_and_staged_build_discovery(self) -> None:
        # Remove probes from repo/build and stage them in an explicit --probe-dir + build-wave5.
        for rel in (
            "build/tools/native_compute_metal_e2e",
            "build/native_render_g0_probe",
        ):
            (self.repo / rel).unlink()

        staged_dir = pathlib.Path(self._tmp.name) / "staged_probes"
        staged_dir.mkdir()
        staged_e2e = staged_dir / "native_compute_metal_e2e"
        staged_e2e.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        staged_vcn = staged_dir / "vcn_media_probe"
        staged_vcn.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")

        wave5_dir = self.repo / "build-wave5"
        wave5_dir.mkdir()
        wave5_g0 = wave5_dir / "native_render_g0_probe"
        wave5_g0.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")

        discovered = cm.discover_default_probe_dirs(str(self.repo))
        self.assertIn(str(wave5_dir.resolve()), discovered)

        fake = FakeSystem()
        runner = cm.CommandRunner(
            root=str(self.root),
            repo_root=str(self.repo),
            probe_dirs=(str(staged_dir),) + discovered,
            exec_fn=fake.exec_fn,
            which_fn=fake.which,
        )

        dry = cm.build_dry_run_report(
            runner,
            suite="all",
            case_ids=["compute_metal_e2e_radv", "render_native_g0_probe", "video_vcn_probe_4k_hevc_main10"],
        )
        by_id = {c["case_id"]: c for c in dry["cases"]}
        self.assertTrue(by_id["compute_metal_e2e_radv"]["available"])
        self.assertIn(str(staged_e2e.resolve()), by_id["compute_metal_e2e_radv"]["command"])
        self.assertTrue(by_id["render_native_g0_probe"]["available"])
        self.assertIn(str(wave5_g0.resolve()), by_id["render_native_g0_probe"]["command"])
        self.assertEqual(
            by_id["video_vcn_probe_4k_hevc_main10"]["env"].get("VCN_MEDIA_PROBE_BIN"),
            str(staged_vcn.resolve()),
        )
        self.assertIn("--no-build", by_id["video_vcn_probe_4k_hevc_main10"]["command"])

    def test_wave6_final_cases_dry_run_and_mocked_live_gates(self) -> None:
        # Stage the 4 new Wave 6 Final probes and tessellation wiring marker inside the fake repo.
        for rel in (
            "build/tools/metal_air_tex_probe",
            "build/tools/metal_native_render_g1_probe",
            "build/native_render_g2_probe",
            "build/tools/metal_native_render_g2_probe",
            "tests/test_nmplugin_tess_wiring.py",
        ):
            p = self.repo / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")

        fake = FakeSystem()
        runner = self._runner(fake)
        wave6_ids = [
            "compute_air_nir_tex_probe",
            "render_native_g1_metal_probe",
            "render_native_g2_probe",
            "render_native_g2_metal_probe",
            "render_tessellation_safety_gate",
        ]
        dry = cm.build_dry_run_report(runner, suite="all", case_ids=wave6_ids)
        self.assertEqual(dry["live_gpu_submissions"], 0)
        by_id = {c["case_id"]: c for c in dry["cases"]}
        self.assertEqual(set(by_id.keys()), set(wave6_ids))
        self.assertTrue(all(by_id[k]["available"] for k in wave6_ids))
        # Verify Wave32 interlock + opt-in envs on AIR-NIR 2D tex, G1 Metal, and G2 Metal probes.
        self.assertEqual(by_id["compute_air_nir_tex_probe"]["env"].get("NVMTL_AIR_COMPILER_TEX"), "1")
        self.assertEqual(by_id["compute_air_nir_tex_probe"]["env"].get("NVMTL_COMPUTE_WAVE_SIZE"), "32")
        self.assertEqual(by_id["render_native_g1_metal_probe"]["env"].get("NVMTL_RENDER_BACKEND"), "native")
        self.assertEqual(
            by_id["render_native_g1_metal_probe"]["env"].get("NVMTL_RENDER_ALLOW_PROC"),
            "metal_native_render_g1_probe",
        )
        self.assertEqual(by_id["render_native_g2_metal_probe"]["env"].get("NVMTL_RENDER_G2"), "1")
        self.assertEqual(
            by_id["render_native_g2_metal_probe"]["env"].get("NVMTL_RENDER_ALLOW_PROC"),
            "metal_native_render_g2_probe",
        )
        # Verify tessellation safety gate observer aborts cleanly if hang_kills drifts.
        fake_hang = FakeSystem()

        def inject_hang(_sec: float) -> None:
            fake_hang.faults["debug.phx_hang_kills"] += 1

        res = cm.run_live_suite(
            self._runner(fake_hang),
            suite="render",
            i_understand_live_gpu=True,
            case_ids=["render_tessellation_safety_gate"],
            observe_sec=0.05,
            sleep_fn=inject_hang,
        )
        self.assertFalse(res["passed"])
        self.assertTrue(res["aborted"])
        self.assertTrue(any("debug.phx_hang_kills" in f for f in res["cases"][0]["failures"]))


if __name__ == "__main__":
    unittest.main()
