#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Offline unit tests for tools/bench/p12_ws_hotpath_ab.py (Wave 8A / W8-E1 / Item 220).

100% offline: deterministic synthetic `sample WindowServer` text dumps only.
The script is strictly read-only and never invokes `sample`, sysctl, or IOKit.
"""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools" / "bench"
SCRIPT = TOOLS_DIR / "p12_ws_hotpath_ab.py"
sys.path.insert(0, str(TOOLS_DIR))

import p12_ws_hotpath_ab as ab  # noqa: E402


MINI_BASELINE = """\
Analysis of sampling WindowServer (pid 204) every 1 millisecond
Process:         WindowServer [204]
Sample duration: 5.000000 seconds
Call graph:
    1000 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)
    + 1000 start  (in dyld) + 1  [0x1000]
    +   1000 main  (in WindowServer) + 2  [0x1010]
    +     400 -[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]  (in NVMTLDriver) + 8  [0x1020]
    +       100 nvmtl_surface_keep  (in NVMTLDriver) + 4  [0x1030]
    +       300 objc_msgSend  (in libobjc.A.dylib) + 4  [0x1040]
    +     200 newSamplerStateWithDescriptor:  (in NVMTLDriver) + 12  [0x1050]
    +     400 MetalFlush  (in Metal) + 16  [0x1060]
Total number of samples: 1000
Sort by top of stack, same collapsed (when sample count is >= 10):
        400 Thread_1
Binary Images:
"""

MINI_CANDIDATE = """\
Analysis of sampling WindowServer (pid 204) every 1 millisecond
Process:         WindowServer [204]
Sample duration: 5.000000 seconds
Call graph:
    2000 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)
    + 2000 start  (in dyld) + 1  [0x1000]
    +   2000 main  (in WindowServer) + 2  [0x1010]
    +     200 -[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]  (in NVMTLDriver) + 8  [0x1020]
    +       50 nvmtl_surface_keep  (in NVMTLDriver) + 4  [0x1030]
    +       150 objc_msgSend  (in libobjc.A.dylib) + 4  [0x1040]
    +     100 newSamplerStateWithDescriptor:  (in NVMTLDriver) + 12  [0x1050]
    +     1700 MetalFlush  (in Metal) + 16  [0x1060]
Total number of samples: 2000
Sort by top of stack, same collapsed (when sample count is >= 10):
        1700 Thread_1
Binary Images:
"""


def _run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(SCRIPT), *args],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        timeout=60,
    )


class TestParser(unittest.TestCase):
    def test_parse_metadata_and_self_counts(self) -> None:
        parsed = ab.parse_sample_dump(MINI_BASELINE)
        self.assertTrue(parsed.ok, parsed.error)
        self.assertEqual(parsed.process_name, "WindowServer")
        self.assertEqual(parsed.pid, 204)
        self.assertEqual(parsed.duration_sec, 5.0)
        self.assertEqual(parsed.header_total_samples, 1000)
        self.assertEqual(parsed.call_graph_total_samples, 1000)
        self.assertEqual(parsed.total_samples, 1000)
        # Thread roots are excluded from symbol aggregation.
        self.assertFalse(any(s.startswith("Thread_") for s in parsed.symbols))

        tex = parsed.symbols["-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]"]
        self.assertEqual(tex["inclusive_samples"], 400)
        # 400 inclusive minus direct children 100 (surface_keep) + 300 (objc_msgSend).
        self.assertEqual(tex["self_samples"], 0)
        self.assertEqual(tex["binary"], "NVMTLDriver")

        keep = parsed.symbols["nvmtl_surface_keep"]
        self.assertEqual(keep["inclusive_samples"], 100)
        self.assertEqual(keep["self_samples"], 100)

        main = parsed.symbols["main"]
        self.assertEqual(main["inclusive_samples"], 1000)
        self.assertEqual(main["self_samples"], 0)

        sampler = parsed.symbols["newSamplerStateWithDescriptor:"]
        self.assertEqual(sampler["self_samples"], 200)

    def test_hotpath_group_matching_and_shared_helper_symbols(self) -> None:
        # Encoder helpers belong to render_encoder_state first, then module helpers.
        self.assertEqual(ab._group_key_for_symbol("nvmtl_ws_enc_set_viewport"), "render_encoder_state")
        self.assertEqual(ab._group_key_for_symbol("nvmtl_ws_hotpath_enabled"), "hotpath_module")
        self.assertEqual(
            ab._group_key_for_symbol("-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]"),
            "surface_texture_import",
        )
        self.assertEqual(
            ab._group_key_for_symbol("nvmtl_surface_keep_observe"), "surface_texture_import"
        )
        self.assertEqual(
            ab._group_key_for_symbol("nvmtl_ws_sampler_cache_lookup"), "sampler_lookup"
        )
        self.assertEqual(ab._group_key_for_symbol("objc_msgSend"), None)

    def test_parse_errors_on_empty_or_missing_call_graph(self) -> None:
        empty = ab.parse_sample_dump("")
        self.assertFalse(empty.ok)
        self.assertIn("empty", empty.error or "")
        no_graph = ab.parse_sample_dump("Process: WindowServer [204]\nTotal number of samples: 1\n")
        self.assertFalse(no_graph.ok)
        self.assertIn("Call graph", no_graph.error or "")
        no_frames = ab.parse_sample_dump(
            "Process: WindowServer [204]\nCall graph:\nTotal number of samples: 1\n"
        )
        self.assertFalse(no_frames.ok)
        self.assertIn("no sampled frames", no_frames.error or "")

    def test_duration_without_header_falls_back_to_call_graph_total(self) -> None:
        text = MINI_BASELINE.replace("Total number of samples: 1000\n", "")
        parsed = ab.parse_sample_dump(text)
        self.assertTrue(parsed.ok)
        self.assertIsNone(parsed.header_total_samples)
        self.assertEqual(parsed.total_samples, 1000)

    def test_real_tree_art_colon_prefix_and_stack_section_terminator(self) -> None:
        # Real macOS `sample` dumps render nested frames with `+`, `!`, `:`, and
        # `|` tree-art glyphs. Regression: the old `[+!|]` prefix class dropped
        # every `:` line (the majority of nested frames) and then kept parsing
        # the "Total number in stack" summary rows as call-graph frames.
        text = """\
Analysis of sampling WindowServer (pid 204) every 1 millisecond
Process:         WindowServer [204]
Sample duration: 5.000000 seconds
Call graph:
    1000 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)
    + 1000 start  (in dyld) + 1  [0x1000]
    +   1000 main  (in WindowServer) + 2  [0x1010]
    +     ! 600 CGXUpdateDisplay  (in SkyLight) + 91  [0x1020]
    +     ! : 400 waitUntilScheduled  (in NVMTLDriver) + 86  [0x1030]
    +     ! : | 400 __psynch_cvwait  (in libsystem_kernel.dylib) + 10  [0x1040]
    +     ! 200 newTextureWithDescriptor:iosurface:plane:  (in NVMTLDriver) + 8  [0x1050]
    +     ! : 100 nvmtl_surface_keep  (in NVMTLDriver) + 4  [0x1060]
Total number in stack (recursive counted multiple, when >=5):
        41       mach_msg2_trap  (in libsystem_kernel.dylib) + 0  [0x1070]
        33       io_connect_method  (in IOKit) + 409  [0x1080]
Sort by top of stack, same collapsed (when >= 5):
        400 Thread_1
Binary Images:
"""
        parsed = ab.parse_sample_dump(text)
        self.assertTrue(parsed.ok, parsed.error)
        self.assertEqual(parsed.total_samples, 1000)
        self.assertEqual(parsed.frame_count, 8)

        cgx = parsed.symbols["CGXUpdateDisplay"]
        self.assertEqual(cgx["inclusive_samples"], 600)
        self.assertEqual(cgx["self_samples"], 200)
        self.assertEqual(cgx["binary"], "SkyLight")

        wait = parsed.symbols["waitUntilScheduled"]
        self.assertEqual(wait["inclusive_samples"], 400)
        self.assertEqual(wait["self_samples"], 0)
        self.assertEqual(wait["binary"], "NVMTLDriver")
        self.assertEqual(parsed.symbols["__psynch_cvwait"]["self_samples"], 400)

        tex = parsed.symbols["newTextureWithDescriptor:iosurface:plane:"]
        self.assertEqual(tex["inclusive_samples"], 200)
        self.assertEqual(tex["self_samples"], 100)
        self.assertEqual(parsed.symbols["nvmtl_surface_keep"]["self_samples"], 100)
        self.assertEqual(parsed.symbols["main"]["self_samples"], 200)

        # Summary rows after the call graph must not be parsed as frames.
        self.assertNotIn("mach_msg2_trap", parsed.symbols)
        self.assertNotIn("io_connect_method", parsed.symbols)

    def test_load_address_tail_keeps_binary(self) -> None:
        text = MINI_BASELINE.replace(
            "    +     400 MetalFlush  (in Metal) + 16  [0x1060]\n",
            "    +     400 MetalFlush  (in Metal) + 16  [0x1060]\n"
            "    +       1 ???  (in WindowServer)  load address 0x1000 + 0x6d1  [0x106d1]\n",
        )
        parsed = ab.parse_sample_dump(text)
        self.assertTrue(parsed.ok, parsed.error)
        self.assertEqual(parsed.symbols["???"]["binary"], "WindowServer")
        self.assertEqual(parsed.symbols["???"]["inclusive_samples"], 1)


class TestReportAndCLI(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="p12-ws-ab-test-")
        self.tmp = pathlib.Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_offline_fixture_json_contains_all_hotpath_groups_and_improvement(self) -> None:
        proc = _run_cli("--offline-fixture", "--format", "json")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["schema"], ab.SCHEMA_VERSION)
        self.assertEqual(report["mode"], "offline-fixture")
        self.assertTrue(report["read_only"])
        self.assertEqual(report["baseline"]["total_samples"], 10000)
        self.assertEqual(report["candidate"]["total_samples"], 10000)
        self.assertEqual(report["baseline"]["duration_sec"], 10.0)
        self.assertEqual(
            [g["key"] for g in report["groups"]],
            [g[0] for g in ab.HOTPATH_GROUPS],
        )
        hs = report["hotpath_summary"]
        self.assertEqual(hs["baseline_self_samples"], 2200)
        self.assertEqual(hs["candidate_self_samples"], 800)
        self.assertEqual(hs["self_samples_delta"], -1400)
        self.assertAlmostEqual(hs["baseline_self_pct"], 22.0)
        self.assertAlmostEqual(hs["candidate_self_pct"], 8.0)
        self.assertGreater(hs["self_pct_reduction"], 60.0)
        self.assertEqual(hs["status"], "improved")
        self.assertTrue(
            any("never a live WindowServer acceptance claim" in w for w in report["warnings"])
        )
        symbols = {
            row["symbol"]
            for grp in report["groups"]
            for row in grp["symbols"]
        }
        self.assertIn("-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]", symbols)
        self.assertIn("nvmtl_surface_keep", symbols)
        self.assertIn("-[NVMTLRenderCommandEncoder setRenderPipelineState:]", symbols)
        self.assertIn("nvmtl_ws_enc_set_viewport", symbols)
        self.assertIn("nvmtl_ws_sampler_cache_lookup", symbols)

    def test_offline_fixture_markdown_and_output_files(self) -> None:
        json_out = self.tmp / "report.json"
        md_out = self.tmp / "report.md"
        proc = _run_cli(
            "--offline-fixture",
            "--json-out",
            str(json_out),
            "--md-out",
            str(md_out),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        md = md_out.read_text(encoding="utf-8")
        self.assertIn("P12-1 WindowServer 120 Hz Hot-Path", md)
        self.assertIn("`nullarc-p12-ws-hotpath-ab/1`", md)
        self.assertIn("`improved`", md)
        self.assertIn("newTextureWithDescriptor:iosurface:plane:", md)
        self.assertIn("nvmtl_surface_keep", md)
        self.assertIn("nvmtl_ws_sampler_cache_lookup", md)
        self.assertIn("63.636%", md)
        self.assertEqual(proc.stdout, md)
        data = json.loads(json_out.read_text(encoding="utf-8"))
        self.assertEqual(data["hotpath_summary"]["status"], "improved")

    def test_file_mode_labels_different_totals_normalization_and_read_only_source(self) -> None:
        base = self.tmp / "baseline.sample.txt"
        cand = self.tmp / "candidate.sample.txt"
        base.write_text(MINI_BASELINE, encoding="utf-8")
        cand.write_text(MINI_CANDIDATE, encoding="utf-8")
        proc = _run_cli(
            "--baseline",
            str(base),
            "--candidate",
            str(cand),
            "--label-baseline",
            "OFF",
            "--label-candidate",
            "ON",
            "--format",
            "json",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["mode"], "files")
        self.assertEqual(report["baseline"]["label"], "OFF")
        self.assertEqual(report["candidate"]["label"], "ON")
        self.assertEqual(report["baseline"]["source"], "baseline.sample.txt")
        self.assertEqual(report["baseline"]["total_samples"], 1000)
        self.assertEqual(report["candidate"]["total_samples"], 2000)
        # Baseline hotpath self=100 + 200 = 300 / 1000 = 30%.
        # Candidate hotpath self=50 + 100 = 150 / 2000 = 7.5%.
        hs = report["hotpath_summary"]
        self.assertEqual(hs["baseline_self_samples"], 300)
        self.assertEqual(hs["candidate_self_samples"], 150)
        self.assertAlmostEqual(hs["baseline_self_pct"], 30.0)
        self.assertAlmostEqual(hs["candidate_self_pct"], 7.5)
        self.assertAlmostEqual(hs["self_pct_delta"], -22.5)
        self.assertEqual(hs["status"], "improved")

        # No external process / live command plumbing may exist in this helper.
        src = SCRIPT.read_text(encoding="utf-8")
        for forbidden in ("import subprocess", "os.system", "os.popen", "subprocess."):
            self.assertNotIn(forbidden, src)

    def test_cli_argument_errors_and_parse_failure(self) -> None:
        both = _run_cli(
            "--offline-fixture",
            "--baseline",
            str(self.tmp / "a"),
            "--candidate",
            str(self.tmp / "b"),
        )
        self.assertEqual(both.returncode, 2)
        self.assertIn("cannot be combined", both.stderr)

        missing = _run_cli("--baseline", str(self.tmp / "a"))
        self.assertEqual(missing.returncode, 2)
        self.assertIn("--baseline and --candidate are required", missing.stderr)

        nonexistent = _run_cli(
            "--baseline",
            str(self.tmp / "missing-a.txt"),
            "--candidate",
            str(self.tmp / "missing-b.txt"),
        )
        self.assertEqual(nonexistent.returncode, 1)
        self.assertIn("cannot read sample dump", nonexistent.stderr)

        bad = self.tmp / "bad.txt"
        bad.write_text("not a sample dump\n", encoding="utf-8")
        good = self.tmp / "good.txt"
        good.write_text(MINI_BASELINE, encoding="utf-8")
        parse_fail = _run_cli(
            "--baseline",
            str(bad),
            "--candidate",
            str(good),
        )
        self.assertEqual(parse_fail.returncode, 1)
        self.assertIn("parse failed", parse_fail.stderr)
        self.assertIn("baseline (bad.txt)", parse_fail.stderr)

    def test_markdown_status_for_regression_and_unchanged(self) -> None:
        base = ab.parse_sample_dump(MINI_BASELINE)
        cand = ab.parse_sample_dump(MINI_BASELINE)
        same = ab.build_report(
            base,
            cand,
            baseline_label="A",
            candidate_label="B",
            baseline_source="a",
            candidate_source="b",
            mode="files",
        )
        self.assertEqual(same["hotpath_summary"]["status"], "unchanged")
        self.assertIn("`unchanged`", ab.render_markdown(same))

        rev = ab.build_report(
            ab.parse_sample_dump(MINI_CANDIDATE),
            ab.parse_sample_dump(MINI_BASELINE),
            baseline_label="B",
            candidate_label="A",
            baseline_source="b",
            candidate_source="a",
            mode="files",
        )
        self.assertEqual(rev["hotpath_summary"]["status"], "regressed")
        self.assertIn("`regressed`", ab.render_markdown(rev))


if __name__ == "__main__":
    unittest.main()
