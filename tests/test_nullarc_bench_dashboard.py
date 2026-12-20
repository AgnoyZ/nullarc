#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline unit tests for tools/nullarc_bench_dashboard.py.

100% offline: uses synthetic multi-release, RADV-vs-Native, VCN 4.0.2,
120 Hz WindowServer, compat-matrix, and nullarc_bench JSON fixtures.
Zero GPU submissions, zero live system calls, zero external dependencies.
"""

from __future__ import annotations

import io
import json
import pathlib
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import nullarc_bench_dashboard as dash  # noqa: E402


def _clean_faults() -> dict[str, int]:
    return {k: 0 for k in dash.FAULT_SYSCTLS}


def _make_snapshot_v070() -> dict:
    return {
        "schema": dash.SNAPSHOT_SCHEMA_VERSION,
        "release": "v0.7.0",
        "timestamp_utc": "2026-12-17T12:00:00Z",
        "git_commit": "abc1234",
        "hardware": "Radeon 780M (gfx1103)",
        "macos_version": "26.7.2 (25G332)",
        "kext_build": 36,
        "wave32_interlock": True,
        "backends": [
            {
                "workload": "async_16cb_16kib",
                "category": "compute",
                "backend": "radv",
                "latency_ms": 0.907,
                "us_per_cb": 56.7,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "async_16cb_16kib",
                "category": "compute",
                "backend": "native_compute_spirv",
                "latency_ms": 0.407,
                "us_per_cb": 25.4,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "vecadd_f32",
                "category": "compute",
                "backend": "radv",
                "latency_ms": 0.157,
                "us_per_cb": 157.0,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "vecadd_f32",
                "category": "compute",
                "backend": "native_compute_air_nir",
                "latency_ms": 0.129,
                "us_per_cb": 129.0,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "blit_copy_4mib",
                "category": "blit",
                "backend": "radv",
                "latency_ms": 0.420,
                "us_per_cb": 420.0,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "blit_copy_4mib",
                "category": "blit",
                "backend": "native_blit",
                "latency_ms": 0.210,
                "us_per_cb": 210.0,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "offscreen_quad_256",
                "category": "render",
                "backend": "radv",
                "latency_ms": 0.600,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "offscreen_quad_256",
                "category": "render",
                "backend": "native_render_g0",
                "latency_ms": 0.240,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "offscreen_quad_256",
                "category": "render",
                "backend": "native_render_g05",
                "latency_ms": 0.300,
                "bit_exact": True,
                "status": "PASS",
            },
        ],
        "media": [
            {
                "workload": "vcn_hevc_main10_4k",
                "codec": "HEVC Main10",
                "resolution": "4K",
                "decode_fps": 120.5,
                "cpu_pct_hw": 11.2,
                "cpu_pct_sw": 68.4,
                "stapm_watts": 19.2,
                "gfx_temp_c": 44.5,
                "soc_temp_c": 46.0,
                "cpu_temp_c": 52.3,
                "vcn_decodes_delta": 120,
                "bit_exact": True,
                "status": "PASS",
            },
            {
                "workload": "vcn_av1_1080p",
                "codec": "AV1 10-bit",
                "resolution": "1080p",
                "decode_fps": 240.0,
                "cpu_pct_hw": 8.0,
                "cpu_pct_sw": 55.0,
                "stapm_watts": 16.5,
                "gfx_temp_c": 41.0,
                "soc_temp_c": 43.2,
                "cpu_temp_c": 49.0,
                "vcn_decodes_delta": 60,
                "bit_exact": True,
                "status": "PASS",
            },
        ],
        "desktop": {
            "refresh_hz": 120.3,
            "p50_frame_ms": 3.20,
            "p95_frame_ms": 6.40,
            "p99_frame_ms": 7.80,
            "zc_flips": 1430,
            "zc_fallbacks": 0,
            "vbl_late_avg_us": 127.0,
            "windowserver_pid_stable": True,
            "fault_deltas": _clean_faults(),
        },
    }


def _make_snapshot_v080_improved() -> dict:
    snap = _make_snapshot_v070()
    snap["release"] = "v0.8.0"
    snap["timestamp_utc"] = "2026-12-18T12:00:00Z"
    # Slightly faster native compute & VCN decode, clean faults.
    snap["backends"][1]["latency_ms"] = 0.390
    snap["backends"][1]["us_per_cb"] = 24.4
    snap["backends"][3]["latency_ms"] = 0.118
    snap["backends"][3]["us_per_cb"] = 118.0
    snap["media"][0]["decode_fps"] = 128.0
    snap["desktop"]["p99_frame_ms"] = 7.40
    return snap


def _make_compat_matrix_run_json() -> dict:
    return {
        "schema": "nullarc-compat-matrix/1",
        "mode": "run",
        "timestamp_utc": "2026-12-18T14:00:00Z",
        "suite": "all",
        "refused": False,
        "passed": True,
        "aborted": False,
        "os": {
            "macos_version": "26.7.2",
            "macos_build": "25G332",
            "darwin_release": "25.6.0",
            "arch": "x86_64",
        },
        "counts": {"PASS": 5, "FAIL": 0, "SKIPPED": 0, "ABORTED": 0},
        "cases": [
            {
                "case_id": "compute_metal_e2e_radv",
                "suite": "compute",
                "title": "Metal Compute E2E (RADV baseline, Wave32)",
                "kind": "automated",
                "status": "PASS",
                "exit_code": 0,
                "metrics": {"latency_ms": 0.950, "wall_sec": 1.2},
                "watchdog": {
                    "passed": True,
                    "abort_remaining": False,
                    "reasons": [],
                    "fault_deltas": _clean_faults(),
                    "vram_delta_bytes": 0,
                    "vcn_decodes_delta": 0,
                    "vcn_encodes_delta": 0,
                    "zc_flips_delta": 12,
                    "windowserver_pid_changed": False,
                },
                "pre": {"phx_build": 36, "zc_enabled": 1},
                "post": {"phx_build": 36, "zc_enabled": 1},
            },
            {
                "case_id": "compute_metal_e2e_native",
                "suite": "compute",
                "title": "Metal Compute E2E (Native MEC backend, Wave32)",
                "kind": "automated",
                "status": "PASS",
                "exit_code": 0,
                "metrics": {"latency_ms": 0.645, "wall_sec": 0.9},
                "watchdog": {
                    "passed": True,
                    "abort_remaining": False,
                    "reasons": [],
                    "fault_deltas": _clean_faults(),
                    "vram_delta_bytes": 0,
                    "vcn_decodes_delta": 0,
                    "vcn_encodes_delta": 0,
                    "zc_flips_delta": 10,
                    "windowserver_pid_changed": False,
                },
                "pre": {"phx_build": 36, "zc_enabled": 1},
                "post": {"phx_build": 36, "zc_enabled": 1},
            },
            {
                "case_id": "compute_metal_e2e_air_nir",
                "suite": "compute",
                "title": "Metal Compute E2E (Native + AIR->NIR compiler, Wave32)",
                "kind": "automated",
                "status": "PASS",
                "exit_code": 0,
                "metrics": {"latency_ms": 0.610, "wall_sec": 0.85},
                "watchdog": {
                    "passed": True,
                    "abort_remaining": False,
                    "reasons": [],
                    "fault_deltas": _clean_faults(),
                    "vram_delta_bytes": 0,
                    "vcn_decodes_delta": 0,
                    "vcn_encodes_delta": 0,
                    "zc_flips_delta": 10,
                    "windowserver_pid_changed": False,
                },
                "pre": {"phx_build": 36, "zc_enabled": 1},
                "post": {"phx_build": 36, "zc_enabled": 1},
            },
            {
                "case_id": "video_vcn_probe_4k_hevc_main10",
                "suite": "video",
                "title": "VCN 4.0.2 Probe: 4K HEVC Main10 Hardware Decode",
                "kind": "automated",
                "status": "PASS",
                "exit_code": 0,
                "metrics": {"fps": 96.4, "wall_sec": 2.1},
                "watchdog": {
                    "passed": True,
                    "abort_remaining": False,
                    "reasons": [],
                    "fault_deltas": _clean_faults(),
                    "vram_delta_bytes": 0,
                    "vcn_decodes_delta": 15,
                    "vcn_encodes_delta": 0,
                    "zc_flips_delta": 30,
                    "windowserver_pid_changed": False,
                },
                "pre": {"phx_build": 36, "zc_enabled": 1},
                "post": {
                    "phx_build": 36,
                    "zc_enabled": 1,
                    "stapm_cur_mw_raw": 50,
                    "gfx_temp_c": 45.2,
                    "soc_temp_c": 47.0,
                    "cpu_temp_c": 54.1,
                },
            },
            {
                "case_id": "render_native_g05_probe",
                "suite": "render",
                "title": "Native Render G0.5 Textured Quad Compositor Probe",
                "kind": "automated",
                "status": "PASS",
                "exit_code": 0,
                "metrics": {"latency_ms": 0.310, "wall_sec": 0.4},
                "watchdog": {
                    "passed": True,
                    "abort_remaining": False,
                    "reasons": [],
                    "fault_deltas": _clean_faults(),
                    "vram_delta_bytes": 0,
                    "vcn_decodes_delta": 0,
                    "vcn_encodes_delta": 0,
                    "zc_flips_delta": 15,
                    "windowserver_pid_changed": False,
                },
                "pre": {"phx_build": 36, "zc_enabled": 1},
                "post": {"phx_build": 36, "zc_enabled": 1},
            },
        ],
    }


def _make_compat_matrix_with_skipped_observer() -> dict:
    """Compat matrix run with a documented SKIPPED interactive observer row.

    Mirrors ``video_uuremote_vcn_observer`` from Wave 6 Final live evidence:
    kind=observer, SKIPPED (interactive_stream_required), exit_code=0, empty
    failures, and metrics containing only wall_sec (no active remote stream).
    """
    raw = _make_compat_matrix_run_json()
    raw["counts"] = {"PASS": 5, "FAIL": 0, "SKIPPED": 1, "ABORTED": 0}
    raw["cases"].append(
        {
            "case_id": "video_uuremote_vcn_observer",
            "suite": "video",
            "title": "UURemote VCN Telemetry Observer (strict_sync profile)",
            "kind": "observer",
            "status": "SKIPPED",
            "exit_code": 0,
            "failures": [],
            "reason": (
                "interactive_stream_required: no active remote stream detected "
                "(vcn_decodes+encodes_delta=0, 0 faults)"
            ),
            "skip_code": "interactive_stream_required",
            "metrics": {"wall_sec": 5.0},
            "watchdog": {
                "passed": True,
                "abort_remaining": False,
                "reasons": [],
                "fault_deltas": _clean_faults(),
                "vram_delta_bytes": 0,
                "vcn_decodes_delta": 0,
                "vcn_encodes_delta": 0,
                "zc_flips_delta": 72,
                "windowserver_pid_changed": False,
            },
            "pre": {"phx_build": 36, "zc_enabled": 1},
            "post": {"phx_build": 36, "zc_enabled": 1},
        }
    )
    return raw


def _make_nullarc_bench_json() -> dict:
    return {
        "tool": "nullarc_bench",
        "mode": "live",
        "status": "pass",
        "generated_utc": "2026-12-15T01:16:42Z",
        "results": {
            "env.macos": "26.7.2",
            "env.kext_build": 36,
            "env.nvmtl_wave": 32,
            "env.windowserver_pid": 204,
            "gate.windowserver_pid_after": 204,
            "gate.all_counters_unchanged": True,
            "surface.relaxed_commit_p50_us": 8.7,
            "vcn.pass_lines": 42,
            "vcn.fail_lines": 0,
            "display.zc_flips": 44,
            "display.zc_presented": 44,
            "display.zc_fallbacks": 0,
            "display.vbl_per_s": 130,
            "display.vbl_late_us_avg": 179,
            "telemetry.apu_mw": 18941,
            "telemetry.gfx_temp_mc": 3937,
        },
    }


class TestIngestionAndSpeedupMath(unittest.TestCase):
    def test_ingest_compat_matrix_json(self) -> None:
        raw = _make_compat_matrix_run_json()
        snap = dash.ingest_json_payload(raw, source_label="compat_v080")
        self.assertEqual(snap.source_format, "compat-matrix")
        self.assertEqual(snap.kext_build, 36)
        self.assertEqual(snap.macos_version, "26.7.2 (25G332)")
        self.assertTrue(snap.desktop.windowserver_pid_stable)
        self.assertFalse(snap.desktop.has_fault_drift)
        self.assertEqual(snap.desktop.zc_flips, 77)
        self.assertEqual(len(snap.backends), 4)
        self.assertEqual(len(snap.media), 1)
        self.assertAlmostEqual(snap.media[0].decode_fps, 96.4)
        self.assertEqual(snap.media[0].stapm_watts, 50.0)

        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)
        by_b = {(r.workload, r.backend): r for r in report.backend_rows}
        radv_row = by_b[("metal_compute_e2e", "radv")]
        nat_row = by_b[("metal_compute_e2e", "native_compute_spirv")]
        air_row = by_b[("metal_compute_e2e", "native_compute_air_nir")]
        self.assertEqual(radv_row.speedup_vs_radv, 1.0)
        self.assertAlmostEqual(nat_row.speedup_vs_radv, round(0.950 / 0.645, 3))
        self.assertAlmostEqual(air_row.speedup_vs_radv, round(0.950 / 0.610, 3))

    def test_ingest_nullarc_bench_json(self) -> None:
        raw = _make_nullarc_bench_json()
        snap = dash.ingest_json_payload(raw, source_label="baseline_79")
        self.assertEqual(snap.source_format, "nullarc-bench")
        self.assertEqual(snap.kext_build, 36)
        self.assertTrue(snap.wave32_interlock)
        self.assertTrue(snap.desktop.windowserver_pid_stable)
        self.assertFalse(snap.desktop.has_fault_drift)
        self.assertEqual(snap.desktop.zc_hit_rate_pct, 100.0)
        self.assertEqual(len(snap.media), 1)
        self.assertAlmostEqual(snap.media[0].stapm_watts, 18.94)
        self.assertAlmostEqual(snap.media[0].gfx_temp_c, 39.37)

    def test_speedup_ratios_and_cpu_reduction(self) -> None:
        snap = dash.ingest_json_payload(_make_snapshot_v070(), source_label="v070")
        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)

        by_key = {(r.workload, r.backend): r for r in report.backend_rows}
        # 0.907 / 0.407 = 2.229x
        self.assertAlmostEqual(by_key[("async_16cb_16kib", "native_compute_spirv")].speedup_vs_radv, 2.229)
        # 0.157 / 0.129 = 1.217x
        self.assertAlmostEqual(by_key[("vecadd_f32", "native_compute_air_nir")].speedup_vs_radv, 1.217)
        # 0.420 / 0.210 = 2.000x
        self.assertAlmostEqual(by_key[("blit_copy_4mib", "native_blit")].speedup_vs_radv, 2.0)
        # 0.600 / 0.240 = 2.500x, 0.600 / 0.300 = 2.000x
        self.assertAlmostEqual(by_key[("offscreen_quad_256", "native_render_g0")].speedup_vs_radv, 2.5)
        self.assertAlmostEqual(by_key[("offscreen_quad_256", "native_render_g05")].speedup_vs_radv, 2.0)

        # CPU% reduction: (68.4 - 11.2) / 68.4 * 100 = 83.63%
        hevc_row = next(m for m in report.media_rows if m["workload"] == "vcn_hevc_main10_4k")
        self.assertAlmostEqual(hevc_row["computed_cpu_reduction_pct"], 83.63)

        # Zero-copy hit rate: 1430 / 1430 = 100%
        self.assertEqual(report.desktop_rows[0]["zc_hit_rate_pct"], 100.0)


class TestRegressionAndFaultGates(unittest.TestCase):
    def test_clean_release_comparison_passes_with_exit_0(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1 = pathlib.Path(td) / "v070.json"
            p2 = pathlib.Path(td) / "v080.json"
            md_out = pathlib.Path(td) / "dashboard.md"
            html_out = pathlib.Path(td) / "dashboard.html"
            json_out = pathlib.Path(td) / "dashboard.json"
            p1.write_text(json.dumps(_make_snapshot_v070()), encoding="utf-8")
            p2.write_text(json.dumps(_make_snapshot_v080_improved()), encoding="utf-8")

            stdout_buf = io.StringIO()
            with redirect_stdout(stdout_buf):
                rc = dash.main(
                    [
                        "--inputs",
                        str(p1),
                        str(p2),
                        "--fail-on-regression",
                        "5.0",
                        "--out-md",
                        str(md_out),
                        "--out-html",
                        str(html_out),
                        "--out-json",
                        str(json_out),
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertTrue(md_out.is_file())
            self.assertTrue(html_out.is_file())
            self.assertTrue(json_out.is_file())

            md_txt = md_out.read_text(encoding="utf-8")
            html_txt = html_out.read_text(encoding="utf-8")
            self.assertIn("Overall Verdict:** **PASS**", md_txt)
            self.assertIn("```mermaid", md_txt)
            self.assertIn("xychart-beta", md_txt)
            self.assertIn("<svg viewBox=", html_txt)
            self.assertIn("VERDICT: PASS", html_txt)
            self.assertIn("0 FAULT DRIFT (CLEAN)", html_txt)
            # Zero external CDN links in self-contained HTML.
            self.assertNotIn("https://", html_txt)
            self.assertNotIn("http://", html_txt)

    def test_latency_regression_fails_with_nonzero_exit(self) -> None:
        base = _make_snapshot_v070()
        reg = _make_snapshot_v070()
        reg["release"] = "v0.8.0-regressed"
        # Regress native_compute_spirv latency by +25% (0.407 -> 0.509 ms).
        reg["backends"][1]["latency_ms"] = 0.509

        with tempfile.TemporaryDirectory() as td:
            p1 = pathlib.Path(td) / "base.json"
            p2 = pathlib.Path(td) / "reg.json"
            p1.write_text(json.dumps(base), encoding="utf-8")
            p2.write_text(json.dumps(reg), encoding="utf-8")

            rc = dash.main(["--inputs", str(p1), str(p2), "--fail-on-regression", "10.0", "--quiet"])
            self.assertEqual(rc, 1)

            # With higher threshold (30%), it should pass.
            rc_wide = dash.main(["--inputs", str(p1), str(p2), "--fail-on-regression", "30.0", "--quiet"])
            self.assertEqual(rc_wide, 0)

    def test_media_fps_and_desktop_p99_regression_detected(self) -> None:
        base = _make_snapshot_v070()
        cand = _make_snapshot_v070()
        cand["release"] = "v0.8.0-slow-media"
        cand["media"][0]["decode_fps"] = 90.0  # -25.3% drop
        cand["desktop"]["p99_frame_ms"] = 9.50  # +21.8% increase

        s1 = dash.ingest_json_payload(base, source_label="base")
        s2 = dash.ingest_json_payload(cand, source_label="cand")
        report = dash.aggregate_dashboard([s1, s2], fail_on_regression_pct=10.0)
        self.assertFalse(report.passed)
        cats = {r.category for r in report.regressions}
        self.assertIn("media_fps", cats)
        self.assertIn("desktop_p99", cats)

    def test_any_fault_sysctl_drift_hard_flags_red_and_exits_nonzero(self) -> None:
        snap = _make_snapshot_v070()
        snap["release"] = "v0.8.0-faulty"
        snap["desktop"]["fault_deltas"]["debug.phx_vcn_errors"] = 2
        snap["desktop"]["fault_deltas"]["debug.phx_hang_kills"] = 1

        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "faulty.json"
            md_out = pathlib.Path(td) / "faulty.md"
            html_out = pathlib.Path(td) / "faulty.html"
            p.write_text(json.dumps(snap), encoding="utf-8")

            rc = dash.main(
                [
                    "--inputs",
                    str(p),
                    "--out-md",
                    str(md_out),
                    "--out-html",
                    str(html_out),
                    "--quiet",
                ]
            )
            self.assertEqual(rc, 1)
            md_txt = md_out.read_text(encoding="utf-8")
            html_txt = html_out.read_text(encoding="utf-8")
            self.assertIn("RED ALERT", md_txt)
            self.assertIn("debug.phx_vcn_errors=+2", md_txt)
            self.assertIn("FAULT DRIFT DETECTED", html_txt)
            self.assertIn("fault-red", html_txt)
            self.assertIn("row-alert", html_txt)

    def test_windowserver_pid_change_hard_fails(self) -> None:
        raw = _make_compat_matrix_run_json()
        raw["cases"][0]["watchdog"]["windowserver_pid_changed"] = True
        snap = dash.ingest_json_payload(raw, source_label="ws_crash")
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        self.assertTrue(report.has_any_fault_drift)
        self.assertTrue(any(r.category == "windowserver_pid" for r in report.regressions))


class TestSkippedInteractiveObserverClassification(unittest.TestCase):
    def test_skipped_observer_row_is_informational_and_passes(self) -> None:
        raw = _make_compat_matrix_with_skipped_observer()
        snap = dash.ingest_json_payload(raw, source_label="wave6_compat_live")
        self.assertEqual(snap.source_format, "compat-matrix")
        obs = next(m for m in snap.media if m.workload == "video_uuremote_vcn_observer")
        self.assertEqual(obs.status, "SKIPPED")
        # Skipped rows were not executed: bit_exact stays unknown, never False.
        self.assertIsNone(obs.bit_exact)

        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)
        self.assertEqual(len(report.regressions), 0)
        self.assertFalse(report.has_any_fault_drift)
        obs_row = next(r for r in report.media_rows if r["workload"] == "video_uuremote_vcn_observer")
        self.assertEqual(obs_row["status"], "SKIPPED")
        self.assertIsNone(obs_row["bit_exact"])

        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "compat.json"
            md_out = pathlib.Path(td) / "out.md"
            json_out = pathlib.Path(td) / "out.json"
            p.write_text(json.dumps(raw), encoding="utf-8")
            rc = dash.main(
                [
                    "--inputs",
                    str(p),
                    "--out-md",
                    str(md_out),
                    "--out-json",
                    str(json_out),
                    "--quiet",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertIn("**SKIPPED**", md_out.read_text(encoding="utf-8"))
            parsed = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertTrue(parsed["passed"])
            self.assertEqual(parsed["regressions"], [])

    def test_skipped_backend_row_with_metrics_is_not_bit_exact_failure(self) -> None:
        raw = _make_compat_matrix_with_skipped_observer()
        raw["cases"][0]["status"] = "SKIPPED"
        raw["cases"][0]["metrics"] = {"wall_sec": 2.5}
        snap = dash.ingest_json_payload(raw, source_label="skipped_backend")
        row = next(b for b in snap.backends if b.backend == "radv")
        self.assertEqual(row.status, "SKIPPED")
        self.assertIsNone(row.bit_exact)
        # wall_sec from a non-executed row must not masquerade as latency.
        self.assertIsNone(row.latency_ms)
        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)
        self.assertEqual(len(report.regressions), 0)

    def test_real_fail_and_aborted_rows_still_fail(self) -> None:
        for status in ("FAIL", "ABORTED"):
            with self.subTest(status=status):
                raw = _make_compat_matrix_with_skipped_observer()
                obs = raw["cases"][-1]
                obs["status"] = status
                obs["exit_code"] = 1
                obs["failures"] = ["vcn submit failed"]
                snap = dash.ingest_json_payload(raw, source_label=f"real_{status}")
                obs_row = next(m for m in snap.media if m.workload == "video_uuremote_vcn_observer")
                self.assertEqual(obs_row.status, status)
                self.assertIs(obs_row.bit_exact, False)
                report = dash.aggregate_dashboard([snap])
                self.assertFalse(report.passed)
                self.assertTrue(any(r.category == "media_integrity" for r in report.regressions))

    def test_skipped_row_with_fault_drift_or_bit_exact_mismatch_still_fails(self) -> None:
        # A SKIPPED row must never mask a fault counter drift.
        raw = _make_compat_matrix_with_skipped_observer()
        raw["cases"][-1]["watchdog"]["fault_deltas"]["debug.phx_vcn_errors"] = 1
        snap = dash.ingest_json_payload(raw, source_label="skipped_fault")
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        self.assertTrue(report.has_any_fault_drift)
        self.assertTrue(any(r.category == "fault_drift" for r in report.regressions))

        # An explicit bit_exact=False mismatch on a PASS media row still fails.
        dirty = _make_snapshot_v070()
        dirty["media"][0]["bit_exact"] = False
        snap2 = dash.ingest_json_payload(dirty, source_label="bit_mismatch")
        report2 = dash.aggregate_dashboard([snap2])
        self.assertFalse(report2.passed)
        self.assertTrue(any(r.category == "media_integrity" for r in report2.regressions))


class TestPIIScrubber(unittest.TestCase):
    def test_scrubs_all_sensitive_tokens_in_md_html_json(self) -> None:
        dirty = _make_snapshot_v070()
        dirty["notes"] = (
            "Host alice-macbook.local path=/Users/alice/private/bench "
            "IOPlatformSerialNumber=C02ZX123ABCD "
            "IOPlatformUUID=12345678-90AB-CDEF-1234-567890ABCDEF "
            "MAC=aa:bb:cc:dd:ee:ff IP=192.168.1.42 email=alice@example.com "
            "tmp=/private/var/folders/ab/cdef1234/T/run.log"
        )
        dirty["backends"][0]["notes"] = "user alice ran on /Users/alice/work/nullarc"

        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "dirty.json"
            md_out = pathlib.Path(td) / "out.md"
            html_out = pathlib.Path(td) / "out.html"
            json_out = pathlib.Path(td) / "out.json"
            p.write_text(json.dumps(dirty), encoding="utf-8")

            rc = dash.main(
                [
                    "--inputs",
                    str(p),
                    "--out-md",
                    str(md_out),
                    "--out-html",
                    str(html_out),
                    "--out-json",
                    str(json_out),
                    "--redact-user",
                    "alice",
                    "--redact-host",
                    "alice-macbook.local",
                    "--redact-serial",
                    "C02ZX123ABCD",
                    "--quiet",
                ]
            )
            self.assertEqual(rc, 0)

            forbidden = (
                "/Users/alice",
                "alice-macbook.local",
                "C02ZX123ABCD",
                "12345678-90AB-CDEF-1234-567890ABCDEF",
                "aa:bb:cc:dd:ee:ff",
                "192.168.1.42",
                "alice@example.com",
                "/private/var/folders/ab/cdef1234",
            )
            for out_path in (md_out, html_out, json_out):
                content = out_path.read_text(encoding="utf-8")
                for secret in forbidden:
                    self.assertNotIn(secret, content, f"Leaked {secret!r} in {out_path.name}")

            # Verify JSON output explicitly contains redacted markers.
            jtxt = json_out.read_text(encoding="utf-8")
            self.assertIn("<REDACTED_USER>", jtxt)
            self.assertIn("<REDACTED_HOST>", jtxt)
            self.assertIn("<REDACTED_SERIAL>", jtxt)
            self.assertIn("<REDACTED_UUID>", jtxt)
            self.assertIn("<REDACTED_MAC>", jtxt)
            self.assertIn("<REDACTED_IP>", jtxt)
            self.assertIn("<REDACTED_EMAIL>", jtxt)

    def test_invalid_input_returns_exit_2(self) -> None:
        err_buf = io.StringIO()
        with redirect_stderr(err_buf):
            rc = dash.main(["--inputs", "/nonexistent/does_not_exist_140.json", "--quiet"])
        self.assertEqual(rc, 2)
        self.assertIn("ERROR", err_buf.getvalue())


if __name__ == "__main__":
    unittest.main()
