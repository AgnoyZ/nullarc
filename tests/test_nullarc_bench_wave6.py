#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline unit tests for Wave 4-6 benchmark dashboard enhancements.

Covers Native Render G1, Stage 3 AIR->NIR + opt-in 2D texture, P3B native blit
7/7 suite, VCN 4.0.2 4K GPUVM, GPU sensors (SMC TG0D/PCPG + IOAccelerator),
schema validation, 7-fault guard abort logic, dry-run CLI, privacy scrubbing,
and offline shell-script checks. Zero GPU/Metal/Vulkan/VCN submissions.
"""

from __future__ import annotations

import dataclasses
import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import nullarc_bench_dashboard as dash  # noqa: E402


def _run_main(argv: list[str]) -> tuple[int, str, str]:
    out = io.StringIO()
    err = io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = dash.main(argv)
    return rc, out.getvalue(), err.getvalue()


def _g1_live_text(runs: int = 3) -> str:
    lines = ["# G1-LIVE-REPORT-V0400"]
    for r in range(1, runs + 1):
        g1 = 0.180 + 0.001 * r
        g2 = 0.260 + 0.001 * r
        g3 = 0.170 + 0.001 * r
        lines += [
            f"LIVE [ws-desktop-bg-window  ] PASS tier=g1a run={r} gpu={g1:.3f}ms fence=OK pixels=65536 exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
            f"LIVE [ws-three-layer-stack  ] PASS tier=g1b run={r} gpu={g2:.3f}ms fence=OK pixels=65536 exact=65500 within_tol=65536(tol=12) max_delta=7 pad=44800B(corrupt=0)",
            f"LIVE [ws-rounded-window-clip] PASS tier=g1b run={r} gpu={g3:.3f}ms fence=OK pixels=65536 exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
            f"LIVE [ws-fallback-rejection ] PASS fail-closed refused ib=0dw mask=0x38 (msaa,depth_stencil,tiled_surface) tier=g1b run={r} fence=OK pad=0B(corrupt=0)",
        ]
    return "\n".join(lines) + "\n"


class TestRenderG1Parser(unittest.TestCase):
    def test_parse_live_report_4_scenes_3_runs_summary(self) -> None:
        results = dash.parse_g1_report_text(_g1_live_text(3))
        self.assertEqual(len(results), 12)
        self.assertEqual({r.scene for r in results}, set(dash.G1_SCENES))
        self.assertTrue(all(r.status == "PASS" for r in results))
        self.assertTrue(all(r.fence_ok is True for r in results))
        self.assertTrue(all(r.pad_corruptions == 0 for r in results))
        summaries = {s.scene: s for s in dash.summarize_g1_runs(results)}
        self.assertEqual(len(summaries), 4)
        desktop = summaries["ws-desktop-bg-window"]
        self.assertEqual(desktop.runs, 3)
        self.assertAlmostEqual(desktop.gpu_ms_median, 0.182, places=3)
        self.assertEqual(desktop.total_pixels, 65536)
        self.assertEqual(desktop.exact_pixels, 65536)
        self.assertEqual(desktop.within_tol_pixels, 65536)
        self.assertEqual(desktop.pad_corruptions, 0)
        self.assertTrue(desktop.repeatable)
        stack = summaries["ws-three-layer-stack"]
        self.assertEqual(stack.pad_bytes, 44800)
        self.assertEqual(stack.max_delta, 7)
        self.assertEqual(stack.exact_pixels, 65500)
        self.assertEqual(stack.within_tol_pixels, 65536)
        self.assertEqual(summaries["ws-fallback-rejection"].status, "PASS")
        self.assertTrue(summaries["ws-fallback-rejection"].repeatable)

    def test_parse_dry_run_probe_lines_and_json(self) -> None:
        dry_text = "\n".join(
            [
                "DRY-RUN [ws-desktop-bg-window  ] PASS tier=g1a ib=605dw pkts=170 draws=2 fence=1 w32=1 pad=0B(corrupt=0)",
                "DRY-RUN [ws-three-layer-stack  ] PASS tier=g1b ib=738dw pkts=205 draws=4 fence=1 w32=1 pad=44800B(corrupt=0)",
                "DRY-RUN [ws-rounded-window-clip] PASS tier=g1b ib=600dw pkts=169 draws=2 fence=1 w32=1 pad=0B(corrupt=0)",
                "DRY-RUN [ws-fallback-rejection ] PASS fail-closed refused ib=0dw mask=0x38 (msaa,depth_stencil,tiled_surface)",
            ]
        )
        parsed = dash.parse_g1_report_text(dry_text)
        self.assertEqual(len(parsed), 4)
        self.assertTrue(all(r.dry_run for r in parsed))
        self.assertTrue(all(r.status == "PASS" for r in parsed))
        self.assertTrue(parsed[0].fence_ok)
        self.assertEqual(parsed[1].pad_bytes, 44800)
        self.assertEqual(parsed[0].ib_dwords, 605)

        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "g1.json"
            p.write_text(
                json.dumps(
                    {
                        "schema": dash.G1_REPORT_SCHEMA,
                        "runs": [
                            {
                                "run": i,
                                "scenes": [
                                    {
                                        "scene": "ws-desktop-bg-window",
                                        "status": "PASS",
                                        "gpu_ms": 0.180 + 0.001 * i,
                                        "total_pixels": 65536,
                                        "exact_pixels": 65536,
                                        "within_tol_pixels": 65536,
                                        "tol_lsb": 8,
                                        "max_delta": 0,
                                        "pad_bytes": 0,
                                        "pad_corruptions": 0,
                                        "fence_ok": True,
                                    }
                                ],
                            }
                            for i in range(1, 4)
                        ],
                    }
                ),
                encoding="utf-8",
            )
            results = dash.parse_g1_report_file(p)
            self.assertEqual(len(results), 3)
            self.assertEqual([r.run for r in results], [1, 2, 3])

    def test_g1_failures_detected_by_aggregate(self) -> None:
        bad_text = _g1_live_text(3).replace(
            "exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
            "exact=65536 within_tol=65530(tol=8) max_delta=99 pad=0B(corrupt=3)",
            1,
        ).replace("fence=OK", "fence=MISMATCH", 1)
        results = dash.parse_g1_report_text(bad_text)
        summaries = {s.scene: s for s in dash.summarize_g1_runs(results)}
        self.assertFalse(summaries["ws-desktop-bg-window"].repeatable)
        self.assertEqual(summaries["ws-desktop-bg-window"].pad_corruptions, 3)
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), g1_scenes=tuple(results))
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        cats = {r.category for r in report.regressions}
        self.assertIn("render_g1", cats)
        self.assertIn("render_g1_repeatability", cats)

    def test_g1_missing_scene_warns_and_incomplete_runs_warn(self) -> None:
        results = dash.parse_g1_report_text(_g1_live_text(1))
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), g1_scenes=tuple(results))
        report = dash.aggregate_dashboard([snap])
        sev = [(r.severity, r.category) for r in report.regressions]
        self.assertIn(("WARN", "render_g1_repeatability"), sev)
        # A failing scene status is a hard FAIL.
        fail_text = _g1_live_text(3).replace("PASS tier=g1a run=2", "FAIL tier=g1a run=2", 1)
        fail_results = dash.parse_g1_report_text(fail_text)
        snap2 = dataclasses.replace(dash.build_dry_run_snapshot(), g1_scenes=tuple(fail_results))
        report2 = dash.aggregate_dashboard([snap2])
        self.assertFalse(report2.passed)
        self.assertTrue(any(r.category == "render_g1" and r.severity == "FAIL" for r in report2.regressions))


class TestBlitParser(unittest.TestCase):
    def test_parse_7of7_suite_and_metrics(self) -> None:
        text = "\n".join(
            [
                "radv_latency_ms=4.800 ms",
                "native_latency_ms=1.900 ms",
                "throughput=2140.0 MiB/s",
                "PASS test 1: copyFromBuffer",
                "PASS test 2: fillBuffer",
                "PASS tests 3/4/5: Buffer -> 2D Linear Tex -> 2D Linear Tex -> Buffer",
                "PASS test 6: Blit -> Compute -> Blit chained + single-CB coherency",
                "PASS test 7: fail-closed fallback (unaligned fill + tiled 2D texture)",
                "native_blit_metal_e2e: ALL PASS",
            ]
        )
        report = dash.parse_blit_report_text(text, source_label="blit.log")
        self.assertEqual(report.tests_passed, 7)
        self.assertTrue(report.all_pass)
        self.assertTrue(report.blit_compute_blit)
        self.assertTrue(report.fallback_unaligned_fill)
        self.assertAlmostEqual(report.native_latency_ms, 1.9)
        self.assertAlmostEqual(report.radv_latency_ms, 4.8)
        self.assertAlmostEqual(report.throughput_mib_s, 2140.0)
        self.assertAlmostEqual(report.native_speedup_vs_radv, round(4.8 / 1.9, 3))
        self.assertIn("source=blit.log", report.notes)

    def test_blit_failure_detected(self) -> None:
        text = "\n".join(
            [
                "PASS test 1: copyFromBuffer",
                "PASS test 2: fillBuffer",
                "PASS tests 3/4/5: buffer tex chain",
                "FAIL test 6: blit_compute_blit chained coherency",
                "FAIL test 7: fallback_unaligned_fill",
                "RESULT: FAIL",
            ]
        )
        bs = dash.parse_blit_report_text(text)
        self.assertFalse(bs.all_pass)
        self.assertFalse(bs.blit_compute_blit)
        self.assertFalse(bs.fallback_unaligned_fill)
        self.assertEqual(bs.tests_passed, 5)
        self.assertEqual(bs.status, "FAIL")
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), blit_suite=bs)
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        cats = {r.category for r in report.regressions}
        self.assertIn("blit_suite", cats)
        self.assertIn("blit_coherence", cats)

    def test_parse_blit_json_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "blit.json"
            p.write_text(
                json.dumps(
                    {
                        "tests_total": 7,
                        "tests_passed": 7,
                        "cases": {name: True for name in dash.BLIT_SUITE_CASES},
                        "native_latency_ms": 1.8,
                        "radv_latency_ms": 4.5,
                        "throughput_mib_s": 2200,
                        "status": "PASS",
                    }
                ),
                encoding="utf-8",
            )
            bs = dash.parse_blit_report_file(p)
            self.assertEqual(bs.tests_passed, 7)
            self.assertTrue(bs.all_pass)


class TestAirNirParser(unittest.TestCase):
    def test_parse_stage3_air_nir_and_tex_probe(self) -> None:
        text = "\n".join(
            [
                "NVMTL_AIR_COMPILER=nir",
                "NVMTL_AIR_COMPILER_TEX=1",
                "radv_compute_ms=0.950",
                "native_compute_ms=0.645",
                "native_air_nir_ms=0.610",
                "log markers (optin=1): air_hits=417 air_fallbacks=0",
                "air_nir_telemetry: air_nir_attempts=417 air_nir_hits=417 air_nir_fallbacks=0",
                "compile_failures=0",
                "crashes=0",
                "self-contained pure-buffer coverage: 894/900 (99.3%)",
                "pure-buffer overall corpus coverage: 882/1196 (73.7%)",
                "2D texture opt-in coverage: 541/744 (72.7%)",
                "tex_copy_f32: radv=0.420 ms native=0.310 ms bit_exact=exact PASS",
                "tex_sample_f32: radv=0.510 ms native=0.365 ms bit_exact=exact PASS",
                "RESULT: PASS",
            ]
        )
        a = dash.parse_air_nir_report_text(text, source_label="air.log")
        self.assertAlmostEqual(a.radv_compute_ms, 0.950)
        self.assertAlmostEqual(a.native_compute_ms, 0.645)
        self.assertAlmostEqual(a.native_air_nir_ms, 0.610)
        self.assertEqual(a.air_nir_attempts, 417)
        self.assertEqual(a.air_nir_hits, 417)
        self.assertEqual(a.air_nir_fallbacks, 0)
        self.assertEqual(a.hit_rate_pct, 100.0)
        self.assertEqual(a.compile_failures, 0)
        self.assertEqual(a.crashes, 0)
        self.assertEqual((a.pure_buffer_covered, a.pure_buffer_total), (894, 900))
        self.assertEqual(a.pure_buffer_self_contained_pct, 99.3)
        self.assertEqual((a.pure_buffer_overall_covered, a.pure_buffer_overall_total), (882, 1196))
        self.assertEqual((a.tex_covered, a.tex_total), (541, 744))
        self.assertEqual(a.tex_coverage_pct, 72.7)
        self.assertTrue(a.tex_opt_in_enabled)
        self.assertEqual(len(a.tex_probe), 2)
        by_kernel = {k.kernel: k for k in a.tex_probe}
        self.assertAlmostEqual(by_kernel["tex_copy_f32"].native_ms, 0.310)
        self.assertAlmostEqual(by_kernel["tex_copy_f32"].radv_ms, 0.420)
        self.assertTrue(by_kernel["tex_copy_f32"].bit_exact)
        self.assertAlmostEqual(by_kernel["tex_sample_f32"].speedup_vs_radv, round(0.510 / 0.365, 3))
        self.assertAlmostEqual(a.native_speedup_vs_radv, round(0.950 / 0.610, 3))
        self.assertEqual(a.status, "PASS")

    def test_parse_metal_e2e_single_backend_and_failures(self) -> None:
        native_nir_log = "\n".join(
            [
                "NVMTL_COMPUTE_BACKEND=native",
                "NVMTL_AIR_COMPILER=nir",
                "vecadd_f32: 20 submissions, median 0.612 ms, max abs err 0",
                "scale_bias_f32: 20 submissions, median 0.700 ms, max abs err 0",
                "RESULT: PASS",
            ]
        )
        a = dash.parse_air_nir_report_text(native_nir_log)
        self.assertAlmostEqual(a.native_air_nir_ms, 0.612)

        bad = "\n".join(
            [
                "radv_compute_ms=0.950",
                "native_air_nir_ms=0.610",
                "compile_failures=3",
                "crashes=1",
                "tex_copy_f32: radv=0.420 ms native=0.310 ms bit_exact=mismatch FAIL",
                "RESULT: FAIL",
            ]
        )
        bad_report = dash.parse_air_nir_report_text(bad)
        self.assertEqual(bad_report.status, "FAIL")
        self.assertEqual(bad_report.compile_failures, 3)
        self.assertEqual(bad_report.crashes, 1)
        self.assertFalse(bad_report.tex_probe[0].bit_exact)
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), air_nir=bad_report)
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        cats = {r.category for r in report.regressions}
        self.assertIn("air_nir", cats)
        self.assertIn("air_nir_tex", cats)

    def test_parse_air_nir_json_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "air.json"
            p.write_text(
                json.dumps(
                    {
                        "radv_compute_ms": 0.95,
                        "native_air_nir_ms": 0.61,
                        "attempts": 417,
                        "hits": 417,
                        "fallbacks": 0,
                        "compile_failures": 0,
                        "crashes": 0,
                        "pure_buffer_covered": 894,
                        "pure_buffer_total": 900,
                        "tex_opt_in_enabled": True,
                        "tex_covered": 541,
                        "tex_total": 744,
                        "tex_probe": {
                            "tex_copy_f32": {
                                "radv_ms": 0.42,
                                "native_ms": 0.31,
                                "bit_exact": True,
                                "status": "PASS",
                            }
                        },
                        "status": "PASS",
                    }
                ),
                encoding="utf-8",
            )
            a = dash.parse_air_nir_report_file(p)
            self.assertEqual(a.pure_buffer_self_contained_pct, 99.3)
            self.assertEqual(len(a.tex_probe), 1)
            self.assertTrue(a.tex_probe[0].bit_exact)


class TestVcnAndSensorsParser(unittest.TestCase):
    def test_parse_vcn_4k_gpuvm_rows(self) -> None:
        entries, meta = dash.parse_vcn_report_text(
            dash._dry_run_vcn_fixture(), source_label="vcn.log"
        )
        self.assertEqual(len(entries), 4)
        self.assertEqual(meta.get("errors_delta"), 0)
        self.assertEqual(meta.get("resets_delta"), 0)
        self.assertTrue(meta.get("gpuvm_enabled"))
        by_codec_res = {(e.codec, e.resolution): e for e in entries}
        h264 = by_codec_res[("H.264", "4K")]
        self.assertAlmostEqual(h264.decode_fps, 118.5)
        self.assertAlmostEqual(h264.computed_decode_ms, 8.44)
        self.assertEqual(h264.pixel_format, "NV12")
        self.assertTrue(h264.gpuvm_enabled)
        self.assertEqual(h264.vcn_errors_delta, 0)
        self.assertEqual(h264.vcn_resets_delta, 0)
        self.assertEqual(h264.bo_drain, 0)
        main10 = by_codec_res[("HEVC Main10", "4K")]
        self.assertEqual(main10.pixel_format, "P010")
        self.assertGreaterEqual(main10.refs or 0, 3)
        self.assertEqual(by_codec_res[("HEVC 8-bit", "4K")].resolution, "4K")
        av1 = by_codec_res[("AV1 8-bit", "1080p")]
        self.assertAlmostEqual(av1.decode_fps, 189.4)
        self.assertEqual(av1.bo_drain, 0)

    def test_vcn_fault_and_bo_drain_fail_gate(self) -> None:
        text = dash._dry_run_vcn_fixture().replace(
            "decodes_delta=120 errors_delta=0 resets_delta=0 bo_drain=0",
            "decodes_delta=120 errors_delta=2 resets_delta=1 bo_drain=3",
            1,
        )
        entries, _ = dash.parse_vcn_report_text(text)
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), media=tuple(entries))
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        cats = {r.category for r in report.regressions}
        self.assertIn("vcn_fault", cats)
        self.assertIn("vcn_bo_drain", cats)

    def test_parse_vcn_json_report(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "vcn.json"
            p.write_text(
                json.dumps(
                    {
                        "counters": {
                            "decodes_delta": 120,
                            "errors_delta": 0,
                            "resets_delta": 0,
                            "bo_drain": 0,
                            "gpuvm_enabled": True,
                        },
                        "codecs": [
                            {
                                "workload": "vcn_4k_hevc_main10",
                                "codec": "HEVC Main10",
                                "resolution": "4K",
                                "decode_fps": 92.8,
                                "pixel_format": "P010",
                                "refs": 4,
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            entries, meta = dash.parse_vcn_report_file(p)
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0].pixel_format, "P010")
            self.assertEqual(entries[0].vcn_errors_delta, 0)
            self.assertEqual(entries[0].bo_drain, 0)
            self.assertTrue(meta["gpuvm_enabled"])

    def test_parse_sensors_text_and_json(self) -> None:
        sensors = dash.parse_sensors_text(dash._dry_run_sensors_fixture())
        self.assertAlmostEqual(sensors.smc_tg0d_c, 41.25)
        self.assertAlmostEqual(sensors.smc_pcpg_w, 14.8)
        self.assertAlmostEqual(sensors.ioaccel_gpu_core_clock_mhz, 1800.0)
        self.assertAlmostEqual(sensors.ioaccel_gpu_memory_clock_mhz, 1200.0)
        self.assertAlmostEqual(sensors.ioaccel_temp_c, 41.0)
        self.assertAlmostEqual(sensors.ioaccel_total_power_w, 14.5)
        self.assertAlmostEqual(sensors.gfxclk_mhz, 1800.0)
        self.assertAlmostEqual(sensors.gpu_busy_pct, 27.5)
        self.assertAlmostEqual(sensors.apu_watts, 18.9)
        self.assertAlmostEqual(sensors.gfx_temp_c, 41.25)

        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "sensors.json"
            p.write_text(
                json.dumps(
                    {
                        "sensors": {
                            "debug.phx_smc_gpu_temp_mc": 42500,
                            "debug.phx_smc_gpu_mw": 15200,
                            "GPU Core Clock": 1900,
                            "Total Power(W)": 15.5,
                            "notes": "SMCPhxSensor TG0D/PCPG",
                        }
                    }
                ),
                encoding="utf-8",
            )
            s2 = dash.parse_sensors_report_file(p)
            self.assertAlmostEqual(s2.smc_tg0d_c, 42.5)
            self.assertAlmostEqual(s2.smc_pcpg_w, 15.2)
            self.assertAlmostEqual(s2.ioaccel_gpu_core_clock_mhz, 1900.0)
            self.assertAlmostEqual(s2.ioaccel_total_power_w, 15.5)


class TestNullarcBenchWave6Ingestion(unittest.TestCase):
    def _payload(self) -> dict:
        res: dict = {
            "env.kext_build": 36,
            "env.nvmtl_wave": 32,
            "env.windowserver_pid": 1234,
            "gate.all_counters_unchanged": True,
            "gate.windowserver_pid_after": 1234,
            "dry.gpu_submits": 0,
            "air_nir.radv_compute_ms": 0.95,
            "air_nir.native_compute_ms": 0.645,
            "air_nir.native_air_nir_ms": 0.61,
            "air_nir.attempts": 417,
            "air_nir.hits": 417,
            "air_nir.fallbacks": 0,
            "air_nir.compile_failures": 0,
            "air_nir.crashes": 0,
            "air_nir.pure_buffer_covered": 894,
            "air_nir.pure_buffer_total": 900,
            "air_nir.pure_buffer_overall_covered": 882,
            "air_nir.pure_buffer_overall_total": 1196,
            "air_nir.tex_opt_in_enabled": True,
            "air_nir.tex_covered": 541,
            "air_nir.tex_total": 744,
            "air_nir.tex_copy_f32_native_ms": 0.31,
            "air_nir.tex_copy_f32_radv_ms": 0.42,
            "air_nir.tex_copy_f32_bit_exact": True,
            "air_nir.tex_copy_f32_status": "PASS",
            "blit.tests_total": 7,
            "blit.tests_passed": 7,
            "blit.native_latency_ms": 1.9,
            "blit.radv_latency_ms": 4.8,
            "blit.throughput_mib_s": 2140.0,
            "blit.status": "PASS",
            "vcn.gpuvm_enabled": True,
            "vcn.bo_drain": 0,
            "vcn4k.vcn_4k_hevc_main10.workload": "vcn_4k_hevc_main10",
            "vcn4k.vcn_4k_hevc_main10.codec": "HEVC Main10",
            "vcn4k.vcn_4k_hevc_main10.resolution": "4K",
            "vcn4k.vcn_4k_hevc_main10.decode_fps": 92.8,
            "vcn4k.vcn_4k_hevc_main10.decode_ms": 10.78,
            "vcn4k.vcn_4k_hevc_main10.pixel_format": "P010",
            "vcn4k.vcn_4k_hevc_main10.refs": 4,
            "vcn4k.vcn_4k_hevc_main10.gpuvm_enabled": True,
            "vcn4k.vcn_4k_hevc_main10.decodes_delta": 120,
            "vcn4k.vcn_4k_hevc_main10.errors_delta": 0,
            "vcn4k.vcn_4k_hevc_main10.resets_delta": 0,
            "vcn4k.vcn_4k_hevc_main10.bo_drain": 0,
            "vcn4k.vcn_4k_hevc_main10.status": "PASS",
            "sensors.debug.phx_smc_gpu_temp_mc": 41250,
            "sensors.debug.phx_smc_gpu_mw": 14800,
            "sensors.ioaccel_gpu_core_clock_mhz": 1800,
            "sensors.ioaccel_gpu_memory_clock_mhz": 1200,
            "sensors.ioaccel_temp_c": 41.0,
            "sensors.ioaccel_total_power_w": 14.5,
            "telemetry.gfxclk_mhz": 1800,
            "telemetry.busy_pct": 27.5,
            "telemetry.apu_mw": 18900,
        }
        for name in dash.BLIT_SUITE_CASES:
            res[f"blit.case.{name}"] = True
        for i in range(1, 4):
            for scene in dash.G1_SCENES:
                base = f"g1.{scene}.r{i}"
                res[f"{base}.status"] = "PASS"
                res[f"{base}.fence_ok"] = True
                res[f"{base}.pad_corruptions"] = 0
                res[f"{base}.tier"] = "g1a" if scene == "ws-desktop-bg-window" else "g1b"
                if scene != "ws-fallback-rejection":
                    res[f"{base}.gpu_ms"] = 0.18 + 0.01 * i
                    res[f"{base}.pixels"] = 65536
                    res[f"{base}.exact"] = 65536
                    res[f"{base}.within_tol"] = 65536
                    res[f"{base}.tol"] = 8
                    res[f"{base}.max_delta"] = 0
                    res[f"{base}.pad"] = 0
        return {
            "tool": "nullarc_bench",
            "mode": "dry-run",
            "status": "pass",
            "generated_utc": "2026-12-19T00:00:00Z",
            "release": "v0.8.0",
            "results": res,
        }

    def test_ingest_flat_wave6_keys(self) -> None:
        snap = dash.ingest_json_payload(self._payload(), source_label="bench")
        self.assertEqual(snap.mode, "dry-run")
        self.assertEqual(len(snap.g1_scenes), 12)
        self.assertEqual(len(dash.summarize_g1_runs(snap.g1_scenes)), 4)
        self.assertIsNotNone(snap.blit_suite)
        self.assertEqual(snap.blit_suite.tests_passed, 7)
        self.assertTrue(snap.blit_suite.all_pass)
        self.assertIsNotNone(snap.air_nir)
        self.assertEqual(snap.air_nir.pure_buffer_self_contained_pct, 99.3)
        self.assertEqual(snap.air_nir.tex_coverage_pct, 72.7)
        self.assertEqual(len(snap.air_nir.tex_probe), 1)
        self.assertTrue(snap.air_nir.tex_probe[0].bit_exact)
        self.assertIsNotNone(snap.sensors)
        self.assertAlmostEqual(snap.sensors.smc_tg0d_c, 41.25)
        self.assertAlmostEqual(snap.sensors.smc_pcpg_w, 14.8)
        self.assertAlmostEqual(snap.sensors.ioaccel_gpu_core_clock_mhz, 1800.0)
        vcn_rows = [m for m in snap.media if m.workload == "vcn_4k_hevc_main10"]
        self.assertEqual(len(vcn_rows), 1)
        self.assertEqual(vcn_rows[0].pixel_format, "P010")
        self.assertEqual(vcn_rows[0].refs, 4)
        self.assertTrue(vcn_rows[0].gpuvm_enabled)
        self.assertEqual(vcn_rows[0].computed_decode_ms, 10.78)
        self.assertEqual(vcn_rows[0].bo_drain, 0)
        self.assertTrue(snap.desktop.windowserver_pid_stable)
        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)
        self.assertEqual(len(report.g1_rows), 4)
        self.assertEqual(len(report.blit_rows), 1)
        self.assertEqual(len(report.air_nir_rows), 1)
        self.assertEqual(len(report.sensor_rows), 1)
        self.assertGreater(len(report.release_notes_rows), 0)

    def test_dry_run_only_blit_air_keys_do_not_fake_failure(self) -> None:
        payload = {
            "tool": "nullarc_bench",
            "mode": "dry-run",
            "status": "pass",
            "results": {
                "blit.dry_run": "skipped: optional GPU probe not executed",
                "air_nir.dry_run": "skipped: optional GPU probe not executed",
                "air_nir.available": "yes",
                "g1.ws-desktop-bg-window.status": "PASS",
                "g1.ws-desktop-bg-window.dry_run": True,
                "gate.all_counters_unchanged": True,
                "env.windowserver_pid": 1,
                "gate.windowserver_pid_after": 1,
            },
        }
        snap = dash.ingest_json_payload(payload, source_label="dry")
        self.assertIsNone(snap.blit_suite)
        self.assertIsNone(snap.air_nir)
        report = dash.aggregate_dashboard([snap])
        self.assertTrue(report.passed)


class TestSchemaValidation(unittest.TestCase):
    def test_validate_benchmark_payload_v1_v2_and_errors(self) -> None:
        self.assertEqual(dash.validate_benchmark_payload({}), ["unrecognized benchmark payload: missing schema/tool and no standard snapshot fields"])
        self.assertEqual(dash.validate_benchmark_payload([]), ["top-level JSON value must be an object"])
        valid_v1 = {
            "schema": "nullarc-bench-snapshot/1",
            "release": "v0.7.0",
            "backends": [{"workload": "w", "backend": "radv", "latency_ms": 1.0}],
            "media": [{"workload": "v", "codec": "HEVC", "resolution": "1080p", "decode_fps": 90.0}],
            "desktop": {"fault_deltas": {k: 0 for k in dash.FAULT_SYSCTLS}},
        }
        self.assertEqual(dash.validate_benchmark_payload(valid_v1), [])
        valid_v2 = dict(valid_v1, schema="nullarc-bench-snapshot/2")
        valid_v2["render_g1"] = [{"scene": "ws-desktop-bg-window", "gpu_ms": 0.18}]
        valid_v2["blit_suite"] = {"tests_total": 7}
        valid_v2["air_nir"] = {"compile_failures": 0}
        valid_v2["sensors"] = {"smc_tg0d_c": 41.2}
        self.assertEqual(dash.validate_benchmark_payload(valid_v2), [])

        errs = dash.validate_benchmark_payload(dict(valid_v1, schema="nullarc-bench-snapshot/9"))
        self.assertTrue(any("unsupported snapshot schema" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, backends="bad"))
        self.assertTrue(any("'backends' must be a list" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, backends=[{"backend": "", "latency_ms": "x"}]))
        self.assertTrue(any("backend must be a non-empty string" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, media=[{
            "workload": "v",
            "codec": "HEVC",
            "decode_fps": float("nan"),
        }]))
        self.assertTrue(any("non-finite" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, desktop={"fault_deltas": {dash.FAULT_SYSCTLS[0]: "bad"}}))
        self.assertTrue(any("fault_deltas" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, air_nir=[1, 2]))
        self.assertTrue(any("'air_nir' must be an object" in e for e in errs))
        errs = dash.validate_benchmark_payload(dict(valid_v1, render_g1=[{"scene": 5}]))
        self.assertTrue(any("render_g1[0].scene must be a string" in e for e in errs))

        with self.assertRaises(ValueError):
            dash.ingest_json_payload({"schema": "nullarc-bench-snapshot/9", "release": "x"})

    def test_validate_dashboard_report_dict(self) -> None:
        snap = dash.build_dry_run_snapshot()
        report = dash.aggregate_dashboard([snap])
        d = report.to_dict()
        self.assertEqual(d["schema"], dash.DASHBOARD_REPORT_SCHEMA)
        self.assertEqual(dash.validate_dashboard_report_dict(d), [])
        bad = dict(d, schema="nullarc-bench-dashboard/1")
        self.assertTrue(any("report schema" in e for e in dash.validate_dashboard_report_dict(bad)))
        missing = {k: v for k, v in d.items() if k != "g1_rows"}
        self.assertTrue(any("g1_rows" in e for e in dash.validate_dashboard_report_dict(missing)))


class TestFaultGuardAndLiveSafety(unittest.TestCase):
    def test_each_of_seven_fault_sysctls_triggers_fail(self) -> None:
        self.assertEqual(len(dash.FAULT_SYSCTLS), 7)
        for key in dash.FAULT_SYSCTLS:
            faults = {k: 0 for k in dash.FAULT_SYSCTLS}
            faults[key] = 2
            snap = dataclasses.replace(
                dash.build_dry_run_snapshot(),
                release="fault-test",
                desktop=dataclasses.replace(
                    dash.build_dry_run_snapshot().desktop, fault_deltas=faults
                ),
            )
            report = dash.aggregate_dashboard([snap])
            self.assertFalse(report.passed, key)
            self.assertTrue(report.has_any_fault_drift, key)
            self.assertTrue(
                any(r.category == "fault_drift" and r.metric == key for r in report.regressions),
                key,
            )

    def test_check_7_fault_guard_pure_helper(self) -> None:
        zeros = {k: 0 for k in dash.FAULT_SYSCTLS}
        self.assertEqual(dash.check_7_fault_guard(zeros, dict(zeros), "100", "100"), [])
        for key in dash.FAULT_SYSCTLS:
            after = dict(zeros)
            after[key] = 1
            v = dash.check_7_fault_guard(zeros, after, "100", "100")
            self.assertEqual(len(v), 1, key)
            self.assertIn(key, v[0])
        after_none = dict(zeros)
        after_none[dash.FAULT_SYSCTLS[0]] = None
        self.assertTrue(any("unreadable" in x for x in dash.check_7_fault_guard(zeros, after_none, "100", "100")))
        self.assertTrue(any("WindowServer PID" in x for x in dash.check_7_fault_guard(zeros, zeros, "100", "200")))
        self.assertTrue(any("WindowServer PID" in x for x in dash.check_7_fault_guard(zeros, zeros, None, "200")))

    def test_windowserver_pid_change_hard_fails(self) -> None:
        base = dash.build_dry_run_snapshot()
        snap = dataclasses.replace(
            base,
            desktop=dataclasses.replace(base.desktop, windowserver_pid_stable=False),
        )
        report = dash.aggregate_dashboard([snap])
        self.assertFalse(report.passed)
        self.assertTrue(any(r.category == "windowserver_pid" for r in report.regressions))

    def test_live_requires_ack_and_wave32_interlock_without_running_probes(self) -> None:
        with mock.patch.object(dash, "_run_live_command", side_effect=AssertionError("probe must not run")):
            rc, _out, err = _run_main(["--live"])
            self.assertEqual(rc, 2)
            self.assertIn("--i-understand-live-gpu", err)

            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("RADV_PERFTEST", None)
                os.environ.pop("NVMTL_COMPUTE_WAVE_SIZE", None)
                rc, _out, err = _run_main(["--live", "--i-understand-live-gpu"])
                self.assertEqual(rc, 2)
                self.assertIn("Wave32 interlock", err)

            # Missing token even with wave size 32.
            with mock.patch.dict(os.environ, {"NVMTL_COMPUTE_WAVE_SIZE": "32", "RADV_PERFTEST": ""}, clear=False):
                rc, _out, err = _run_main(["--live", "--i-understand-live-gpu"])
                self.assertEqual(rc, 2)
                self.assertIn("RADV_PERFTEST", err)

    def test_live_guard_aborts_on_dirty_baseline_or_drift(self) -> None:
        dirty = {k: 0 for k in dash.FAULT_SYSCTLS}
        dirty[dash.FAULT_SYSCTLS[5]] = 1
        with mock.patch.object(dash, "_guard_snapshot", return_value=(dirty, "100")), mock.patch.object(
            dash, "_run_live_command", side_effect=AssertionError("probe must not run")
        ), mock.patch.dict(
            os.environ,
            {
                "NVMTL_COMPUTE_WAVE_SIZE": "32",
                "RADV_PERFTEST": dash.WAVE32_RADV_PERFTEST_TOKEN,
            },
        ):
            with self.assertRaises(dash.LiveGuardError):
                dash.collect_live_snapshot(
                    dash.build_arg_parser().parse_args(["--live", "--i-understand-live-gpu"])
                )

        zeros = {k: 0 for k in dash.FAULT_SYSCTLS}
        after = dict(zeros)
        after[dash.FAULT_SYSCTLS[6]] = 1
        snaps = iter([(zeros, "100"), (after, "100")])
        args = dash.build_arg_parser().parse_args(
            ["--live", "--i-understand-live-gpu", "--g1-probe", sys.executable]
        )
        with mock.patch.object(dash, "_guard_snapshot", side_effect=lambda: next(snaps)), mock.patch.object(
            dash, "_run_live_command", return_value="DRY-RUN [ws-desktop-bg-window] PASS"
        ), mock.patch.dict(
            os.environ,
            {
                "NVMTL_COMPUTE_WAVE_SIZE": "32",
                "RADV_PERFTEST": f"x,{dash.WAVE32_RADV_PERFTEST_TOKEN},y",
            },
        ):
            with self.assertRaises(dash.LiveGuardError):
                dash.collect_live_snapshot(args)

        with mock.patch.object(dash, "collect_live_snapshot", side_effect=dash.LiveGuardError("drift")):
            rc, _out, err = _run_main(["--live", "--i-understand-live-gpu"])
            self.assertEqual(rc, 3)
            self.assertIn("LIVE GUARD ABORT", err)

    def test_live_dry_run_mutually_exclusive(self) -> None:
        rc, _out, err = _run_main(["--live", "--dry-run", "--i-understand-live-gpu"])
        self.assertEqual(rc, 2)
        self.assertIn("mutually exclusive", err)


class TestDryRunCLIAndPrivacy(unittest.TestCase):
    def test_dry_run_outputs_all_sections_and_valid_schema(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            md = pathlib.Path(td) / "dash.md"
            html = pathlib.Path(td) / "dash.html"
            js = pathlib.Path(td) / "dash.json"
            rc, out, err = _run_main(
                [
                    "--dry-run",
                    "--quiet",
                    "--out-md",
                    str(md),
                    "--out-html",
                    str(html),
                    "--out-json",
                    str(js),
                ]
            )
            self.assertEqual(rc, 0, err)
            self.assertEqual(out, "")
            md_txt = md.read_text(encoding="utf-8")
            html_txt = html.read_text(encoding="utf-8")
            js_txt = js.read_text(encoding="utf-8")
            data = json.loads(js_txt)
            self.assertEqual(data["schema"], dash.DASHBOARD_REPORT_SCHEMA)
            self.assertEqual(dash.validate_dashboard_report_dict(data), [])
            self.assertTrue(data["passed"])
            self.assertEqual(data["snapshots"][0]["mode"], "dry-run")
            self.assertEqual(len(data["g1_rows"]), 4)
            self.assertEqual(len(data["blit_rows"]), 1)
            self.assertEqual(len(data["air_nir_rows"]), 1)
            self.assertEqual(len(data["sensor_rows"]), 1)
            self.assertEqual(len(data["media_rows"]), 4)
            self.assertGreaterEqual(len(data["release_notes_rows"]), 10)
            vcn_workloads = {m["workload"] for m in data["media_rows"]}
            self.assertEqual(
                vcn_workloads,
                {"vcn_4k_h264", "vcn_4k_hevc_8bit", "vcn_4k_hevc_main10", "vcn_av1_1080p"},
            )
            for heading in (
                "## 2. Release Notes Comparison",
                "## 4. Native Render G1",
                "## 5. Stage 3 AIR->NIR",
                "## 6. P3B Native Blit",
                "## 7. Media & Power",
                "## 8. Desktop Smoothness",
                "## 9. GPU Sensor Telemetry",
                "## 10. Regression & Stability Gate Verdict",
            ):
                self.assertIn(heading, md_txt)
            for token in (
                "894/900 (99.3%)",
                "541/744 (72.7%)",
                "7/7",
                "ws-desktop-bg-window",
                "ws-three-layer-stack",
                "ws-rounded-window-clip",
                "ws-fallback-rejection",
                "blit_compute_blit",
                "fallback_unaligned_fill",
                "P010",
                "GPUVM",
                "TG0D",
                "PCPG",
                "NVMTL_AIR_COMPILER_TEX=1",
            ):
                self.assertIn(token, md_txt)
            self.assertIn("Overall Verdict:** **PASS**", md_txt)
            self.assertIn("```mermaid", md_txt)
            self.assertIn("xychart-beta", md_txt)
            self.assertIn("<svg viewBox=", html_txt)
            self.assertIn("VERDICT: PASS", html_txt)
            self.assertIn("0 FAULT DRIFT (CLEAN)", html_txt)
            self.assertIn("Native Render G1", html_txt)
            self.assertIn("GPU Sensor Telemetry", html_txt)
            self.assertNotIn("http://", html_txt)
            self.assertNotIn("https://", html_txt)
            self.assertNotIn("/Users/", md_txt)
            self.assertNotIn("/Users/", html_txt)
            self.assertNotIn("/Users/", js_txt)
            self.assertNotIn(dash.WAVE32_RADV_PERFTEST_TOKEN, md_txt + html_txt + js_txt)

    def test_dry_run_with_imported_reports(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = pathlib.Path(td)
            g1 = tdp / "G1-LIVE-REPORT-V0400.txt"
            g1.write_text(_g1_live_text(3), encoding="utf-8")
            blit = tdp / "blit.txt"
            blit.write_text(dash._dry_run_blit_fixture().replace("1.900", "1.750"), encoding="utf-8")
            air = tdp / "air.txt"
            air.write_text(dash._dry_run_air_nir_fixture().replace("0.610", "0.599"), encoding="utf-8")
            vcn = tdp / "vcn.txt"
            vcn.write_text(dash._dry_run_vcn_fixture().replace("fps=92.8", "fps=95.5"), encoding="utf-8")
            sensors = tdp / "sensors.txt"
            sensors.write_text(dash._dry_run_sensors_fixture().replace("TG0D=41.25", "TG0D=44.75"), encoding="utf-8")
            js = tdp / "out.json"
            rc, _out, err = _run_main(
                [
                    "--dry-run",
                    "--g1-report",
                    str(g1),
                    "--blit-report",
                    str(blit),
                    "--air-nir-report",
                    str(air),
                    "--vcn-report",
                    str(vcn),
                    "--sensors-report",
                    str(sensors),
                    "--out-json",
                    str(js),
                    "--quiet",
                ]
            )
            self.assertEqual(rc, 0, err)
            data = json.loads(js.read_text(encoding="utf-8"))
            self.assertAlmostEqual(data["blit_rows"][0]["native_latency_ms"], 1.75)
            self.assertAlmostEqual(data["air_nir_rows"][0]["native_air_nir_ms"], 0.599)
            main10 = next(m for m in data["media_rows"] if m["workload"] == "vcn_4k_hevc_main10")
            self.assertAlmostEqual(main10["decode_fps"], 95.5)
            self.assertAlmostEqual(data["sensor_rows"][0]["smc_tg0d_c"], 44.75)
            # Imported G1 report (3 runs) replaces synthetic G1 rows.
            desktop_runs = [r for r in data["g1_run_rows"] if r["scene"] == "ws-desktop-bg-window"]
            self.assertEqual(len(desktop_runs), 3)

    def test_pii_scrubbed_in_new_wave6_fields(self) -> None:
        secret_path = "/" + "Users/alice/private/bench"
        base = dash.build_dry_run_snapshot()
        g1 = tuple(
            dataclasses.replace(r, notes=f"leaked {secret_path}") for r in base.g1_scenes
        )
        media = tuple(
            dataclasses.replace(m, notes=f"leaked {secret_path}") for m in base.media
        )
        snap = dataclasses.replace(
            base,
            source_label=f"leak {secret_path}",
            notes=f"leaked {secret_path}",
            g1_scenes=g1,
            media=media,
            blit_suite=dataclasses.replace(base.blit_suite, notes=f"leaked {secret_path}"),
            air_nir=dataclasses.replace(base.air_nir, notes=f"leaked {secret_path}"),
            sensors=dataclasses.replace(base.sensors, notes=f"leaked {secret_path}"),
        )
        report, md_txt, html_txt, js_txt = dash._generate_from_snapshots([snap])
        self.assertTrue(report.passed)
        for blob in (md_txt, html_txt, js_txt):
            self.assertNotIn(secret_path, blob)
            self.assertNotIn("alice/private", blob)

    def test_inputs_mode_with_wave6_standard_snapshot(self) -> None:
        snap_dict = dash.build_dry_run_snapshot().to_dict()
        snap_dict["release"] = "v0.8.0"
        snap_dict["mode"] = "live"
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "snap.json"
            p.write_text(json.dumps(snap_dict), encoding="utf-8")
            js = pathlib.Path(td) / "out.json"
            rc, _out, err = _run_main(["--inputs", str(p), "--out-json", str(js), "--quiet"])
            self.assertEqual(rc, 0, err)
            data = json.loads(js.read_text(encoding="utf-8"))
            self.assertEqual(data["releases"], ["v0.8.0"])
            self.assertEqual(len(data["g1_rows"]), 4)
            self.assertEqual(len(data["blit_rows"]), 1)
            self.assertEqual(len(data["air_nir_rows"]), 1)
            self.assertEqual(len(data["sensor_rows"]), 1)
            self.assertEqual(len(data["media_rows"]), 4)


class TestShellScriptOffline(unittest.TestCase):
    SCRIPT = REPO_ROOT / "tools" / "bench" / "nullarc_bench.sh"

    def test_bash_syntax_check(self) -> None:
        proc = subprocess.run(["bash", "-n", str(self.SCRIPT)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_all_seven_counters_and_wave6_stages_present(self) -> None:
        text = self.SCRIPT.read_text(encoding="utf-8")
        block_start = text.index("COUNTERS=(")
        block_end = text.index(")", block_start)
        block = text[block_start:block_end]
        for key in dash.FAULT_SYSCTLS:
            self.assertIn(key, block, key)
        for token in (
            "build_g1_probe",
            "parse_g1_log",
            "parse_blit_log",
            "parse_air_nir_logs",
            "run_vcn4k_case",
            "collect_ioreg_sensors",
            "debug.phx_smc_gpu_temp_mc",
            "debug.phx_smc_gpu_mw",
            "--g1-probe",
            "--blit-probe",
            "--air-nir-probe",
            "--metal-air-tex-probe",
            "NVMTL_AIR_COMPILER_TEX=1",
            "NVMTL_BLIT_BACKEND=native",
            "debug.phx_vcn_gpuvm",
            "dry.gpu_submits",
            "gate.windowserver_pid_after",
        ):
            self.assertIn(token, text, token)
        self.assertIn("seven Phx / VCN fault counters", text)
        self.assertNotIn("five Phx fault", text)


class TestWave6FinalProbesAndFaultDeltas(unittest.TestCase):
    def test_parse_g1_metal_probe_live_and_failure_gating(self) -> None:
        live_ok = "\n".join(
            [
                "metal_native_render_g1_probe: MODE=live gpu_calls=0 state=starting",
                "env: NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe NVMTL_AIR_GRAPHICS_COMPILER=nir render_mode=optin",
                "scene solid_quad: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.210 gpu_calls=1",
                "scene textured_quad: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.250 gpu_calls=1",
                "scene rounded_rect_clip: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.310 gpu_calls=1",
                "summary: scenes=3 passed=3 failed=0 pixels_each=4096 format=BGRA8Unorm target=64x64 elapsed_ms=0.800 gpu_calls=3",
            ]
        )
        rows = dash.parse_g1_metal_report_text(live_ok)
        self.assertEqual(len(rows), 3)
        self.assertEqual([r.scene for r in rows], ["solid_quad", "textured_quad", "rounded_rect_clip"])
        self.assertTrue(all(r.mode == "optin" and r.bit_exact is True and r.status == "PASS" for r in rows))

        bad_text = live_ok.replace("exact=4096/4096", "exact=4095/4096", 1).replace("scene solid_quad: PASS", "scene solid_quad: FAIL")
        bad_rows = dash.parse_g1_metal_report_text(bad_text)
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), g1_metal_scenes=tuple(bad_rows))
        rep = dash.aggregate_dashboard([snap])
        self.assertFalse(rep.passed)
        self.assertTrue(any(r.category == "render_g1_metal" for r in rep.regressions))

    def test_parse_g2_standalone_and_metal_probes(self) -> None:
        combined = "\n".join(
            [
                "LIVE [3d-indexed-triangle-color] PASS 256x256 MRT1 draws=1 seq=11 gpu=0.220ms fence=OK rt0_pixels=65536 exact=65536 within_tol=65536(tol=2) max_delta=0",
                "LIVE [3d-depth-occlusion       ] PASS 256x256 MRT1 draws=2 seq=12 gpu=0.290ms fence=OK rt0_pixels=65536 exact=65536 within_tol=65536(tol=2) max_delta=0 depth_write=OK",
                "LIVE [3d-mrt2-dual-color       ] PASS 256x256 MRT2 draws=1 seq=13 gpu=0.310ms fence=OK rt0_pixels=65536 exact=65536 within_tol=65536(tol=2) max_delta=0",
                "DRY-RUN [3d-fallback-rejection ] PASS fail-closed: MSAA4x=0dw(mask=0x4)",
                "metal_native_render_g2_probe: MODE=live gpu_calls=0 state=starting",
                "env: NVMTL_RENDER_BACKEND=native NVMTL_RENDER_G2=1 render_mode=optin",
                "scene vbo_triangle: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.180 gpu_calls=1",
                "scene indexed_quad_u16: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.195 gpu_calls=1",
                "scene indexed_quad_u32: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.198 gpu_calls=1",
                "scene depth_d32f_overlap: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.240 gpu_calls=1",
                "scene stencil_mrt_rt0: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.275 gpu_calls=1",
                "scene stencil_mrt_rt1: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.275 gpu_calls=1",
                "scene failclosed_d16_depth: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.210 gpu_calls=1",
            ]
        )
        rows = dash.parse_g2_report_text(combined)
        self.assertEqual(len(rows), 11)
        standalone = [r for r in rows if r.probe == "standalone"]
        metal = [r for r in rows if r.probe == "metal"]
        self.assertEqual(len(standalone), 4)
        self.assertEqual(len(metal), 7)
        self.assertEqual(standalone[1].depth_write_ok, True)
        self.assertEqual(standalone[2].rt_count, 2)
        self.assertTrue(standalone[3].fail_closed_ok)

        # Depth write missing fails dashboard gate.
        bad = combined.replace("depth_write=OK", "depth_write=MISSING")
        bad_snap = dataclasses.replace(dash.build_dry_run_snapshot(), g2_scenes=tuple(dash.parse_g2_report_text(bad)))
        rep = dash.aggregate_dashboard([bad_snap])
        self.assertFalse(rep.passed)
        self.assertTrue(any(r.category == "render_g2" for r in rep.regressions))

    def test_parse_air_nir_phase11_and_metal_air_tex_probe(self) -> None:
        txt = "\n".join(
            [
                "metal_air_tex_probe: MODE=live gpu_calls=0 state=starting",
                "env: NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 NVMTL_COMPUTE_WAVE_SIZE=32",
                "2D texture coverage: 665/744 (89.4%)",
                "pure-2D texture coverage: 574/576 (99.7%)",
                "graphics VS/PS coverage: 48/113",
                "kernel tex_copy_f32: PASS pixels=4096 exact=4096/4096 max_delta=0.000000 tolerance=0.000000 elapsed_ms=0.310 gpu_calls=1",
                "kernel tex_sample_f32: PASS pixels=4096 exact=4096/4096 max_delta=0.000120 tolerance=0.001000 elapsed_ms=0.365 gpu_calls=1",
                "summary: kernels=2 passed=2 failed=0 pixels_each=4096 dispatches=2 elapsed_ms=0.800",
            ]
        )
        rep = dash.parse_air_nir_report_text(txt)
        self.assertEqual(rep.tex_covered, 665)
        self.assertEqual(rep.tex_total, 744)
        self.assertAlmostEqual(rep.tex_coverage_pct, 89.4, places=1)
        self.assertIn("pure_2d=574/576", rep.notes)
        self.assertIn("graphics=48/113", rep.notes)
        self.assertEqual(len(rep.tex_probe), 2)
        self.assertEqual(rep.tex_probe[0].kernel, "tex_copy_f32")
        self.assertTrue(rep.tex_probe[0].bit_exact)
        self.assertAlmostEqual(rep.tex_probe[0].native_ms, 0.310, places=3)

    def test_parse_tessellation_safety_gate_and_hang_delta_failure(self) -> None:
        ok_txt = "\n".join(
            [
                "test_nmplugin_tess_synth: PASS (84 checks, 0 failures)",
                "spirv-val: PASS",
                "Ran 5 tests in 0.012s",
                "OK",
                "defects_verified=tcs_nan_neg_outer_gate,patch_id_factor_indexing,patch_draw_range_bounds,instance_count_zero,nan_safe_max_tess_factor",
                "staged_bundle_verified=true",
                "trust_list_verified=true",
                "rollback_verified=true",
                "live_executed=false",
                "debug.phx_hang_kills=0",
                "fault_deltas_clean=true",
            ]
        )
        tg = dash.parse_tess_gate_report_text(ok_txt)
        self.assertTrue(tg.offline_ready)
        self.assertTrue(tg.controlled_live_ready)
        self.assertEqual(len(tg.defects_verified), 5)
        self.assertEqual(tg.hang_kills_delta, 0)
        self.assertEqual(tg.status, "PASS")

        hang_txt = ok_txt.replace("debug.phx_hang_kills=0", "debug.phx_hang_kills=1")
        tg_bad = dash.parse_tess_gate_report_text(hang_txt)
        self.assertEqual(tg_bad.status, "FAIL")
        snap = dataclasses.replace(dash.build_dry_run_snapshot(), tess_gate=tg_bad)
        rep = dash.aggregate_dashboard([snap])
        self.assertFalse(rep.passed)
        self.assertTrue(any(r.category == "tessellation_safety" for r in rep.regressions))

    def test_evaluate_7_fault_deltas_assertions(self) -> None:
        before = {k: 0 for k in dash.FAULT_SYSCTLS}
        after_clean = {k: 0 for k in dash.FAULT_SYSCTLS}
        res_ok = dash.evaluate_7_fault_deltas(before, after_clean, 204, 204)
        self.assertTrue(res_ok["passed"])
        self.assertTrue(res_ok["windowserver_pid_stable"])
        self.assertEqual(res_ok["violations"], [])
        self.assertTrue(all(v == 0 for v in res_ok["deltas"].values()))

        after_hang = dict(after_clean)
        after_hang["debug.phx_hang_kills"] = 1
        after_hang["debug.phx_vcn_errors"] = 2
        res_bad = dash.evaluate_7_fault_deltas(before, after_hang, 204, 999)
        self.assertFalse(res_bad["passed"])
        self.assertFalse(res_bad["windowserver_pid_stable"])
        self.assertEqual(res_bad["deltas"]["debug.phx_hang_kills"], 1)
        self.assertEqual(res_bad["deltas"]["debug.phx_vcn_errors"], 2)
        self.assertEqual(len(res_bad["violations"]), 3)

    def test_dry_run_cli_includes_wave6_final_sections_and_overlays(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = pathlib.Path(td)
            g1m = tdp / "g1m.txt"
            g1m.write_text(
                "metal_native_render_g1_probe: MODE=live\n"
                "env: render_mode=optin\n"
                "scene solid_quad: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.205 gpu_calls=1\n",
                encoding="utf-8",
            )
            g2 = tdp / "g2.txt"
            g2.write_text(
                "LIVE [3d-indexed-triangle-color] PASS 256x256 MRT1 draws=1 seq=1 gpu=0.215ms fence=OK rt0_pixels=65536 exact=65536 within_tol=65536(tol=2) max_delta=0\n",
                encoding="utf-8",
            )
            tg = tdp / "tess.txt"
            tg.write_text(dash._dry_run_tess_gate_fixture(), encoding="utf-8")
            md = tdp / "out.md"
            html = tdp / "out.html"
            js = tdp / "out.json"
            rc, _out, err = _run_main(
                [
                    "--dry-run",
                    "--g1-metal-report",
                    str(g1m),
                    "--g2-report",
                    str(g2),
                    "--tess-gate-report",
                    str(tg),
                    "--out-md",
                    str(md),
                    "--out-html",
                    str(html),
                    "--out-json",
                    str(js),
                    "--quiet",
                ]
            )
            self.assertEqual(rc, 0, err)
            data = json.loads(js.read_text(encoding="utf-8"))
            self.assertTrue(data["passed"])
            self.assertEqual(len(data["g1_metal_rows"]), 1)
            self.assertEqual(len(data["g2_rows"]), 1)
            self.assertEqual(len(data["tess_gate_rows"]), 1)
            md_txt = md.read_text(encoding="utf-8")
            html_txt = html.read_text(encoding="utf-8")
            for token in (
                "Native Render G1 Metal Opt-In",
                "Native Render G2 3D Probes",
                "Tessellation Safety Regression Gate",
                "solid_quad",
                "3d-indexed-triangle-color",
                "84/84",
            ):
                self.assertIn(token, md_txt)
                self.assertIn(token, html_txt)


if __name__ == "__main__":
    unittest.main()
