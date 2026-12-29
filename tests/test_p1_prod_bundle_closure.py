#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Offline CPU-only test suite for P1-B production bundle & transitive closure.

Covers:
  1. All 22 synthetic transitive-graph cases from item502 (irrelevant cache
     entries, transitive libLLVM, all 6 load edge classes, cycles/self-loops,
     missing-node fail-closed, OS llvm-named vs forbidden project tokens,
     all 8 forbidden token families) plus 4 deterministic missing-node
     classification boundary tests (weak-absent system vs strong/project/non-system).
  2. DYLD_PRINT_LIBRARIES=1 parser and libSystem-control runtime diff tests.
  3. Offline NVMTLDriver.bundle Info.plist template rendering, plutil -lint,
     and fail-closed negative tests (missing Info.plist, corrupt plist,
     missing driver, missing dylib, tampered install_name, injected LC_RPATH,
     unauthorized extra file, legacy driver rejected in strict/p1a modes).
  4. Offline libnullarc_air_nir.dylib pre-audit fail-closed tests (missing
     Mesa archives, llvm=enabled build option rejected).
"""
from __future__ import annotations

import json
import pathlib
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import assemble_nvmtl_bundle_offline as asm  # noqa: E402
import audit_transitive_graph as atg  # noqa: E402
import build_air_nir_dylib_offline as bld  # noqa: E402

STAGE_STRICT = ROOT / "build/p1-prod-bundle-closure/stage_strict"
LEGACY_DRIVER = ROOT / "build/p1-prod-bundle-closure/out/legacy_prod/NVMTLDriver.new"


def make_graph(edges_by_node: dict[str, list[tuple[tuple[str, ...], str]]]) -> dict[str, dict]:
    g = {}
    for u, es in edges_by_node.items():
        g[u] = {
            "archs": ["synthetic"],
            "edges": sorted((tuple(sorted(attrs)), v) for attrs, v in es),
        }
    return g


class TransitiveGraphSyntheticTests(unittest.TestCase):
    """Covers the 22 item502 synthetic graph tests + 4 deterministic missing-node tests."""

    R = "/synthetic/root"

    def test_01_irrelevant_cache_entries_not_flagged(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/synthetic/real.dylib")],
                "/synthetic/real.dylib": [],
                "/System/Library/Caches/com.apple.libLLVM.dylib": [],
                "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libllvm-flatbuffers.dylib": [],
                "/usr/lib/libLLVM.dylib": [],
                "/System/Library/dyld/dyld_shared_cache_x86_64": [],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R])
        self.assertTrue(res["ok"])
        self.assertEqual(res["reachable"]["forbidden_project_tokens"], [])
        self.assertEqual(res["reachable_count"], 2)
        self.assertTrue(res["strict_closure_complete"])

    def test_02_transitive_libLLVM_via_weak_and_reexport(self) -> None:
        g = make_graph(
            {
                self.R: [(("weak-link",), "/synthetic/a.dylib")],
                "/synthetic/a.dylib": [(("re-export",), "/synthetic/b.dylib")],
                "/synthetic/b.dylib": [((), "/usr/lib/libLLVM.dylib")],
                "/usr/lib/libLLVM.dylib": [],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R])
        self.assertFalse(res["ok"])
        self.assertEqual(res["reachable"]["forbidden_project_tokens"], ["/usr/lib/libLLVM.dylib"])

    def test_03_to_08_all_six_edge_classes_propagate_forbidden(self) -> None:
        edge_classes = (
            (),
            ("weak-link",),
            ("re-export",),
            ("upward",),
            ("delay-init",),
            ("upward", "delay-init", "weak-link"),
        )
        for attrs in edge_classes:
            with self.subTest(attrs=attrs):
                g = make_graph(
                    {
                        self.R: [(attrs, "/synthetic/mid.dylib")],
                        "/synthetic/mid.dylib": [((), "/synthetic/libvulkan_radeon.dylib")],
                        "/synthetic/libvulkan_radeon.dylib": [],
                    }
                )
                res = atg.evaluate_graph_offline(g, [self.R])
                self.assertFalse(res["ok"])
                self.assertEqual(
                    res["reachable"]["forbidden_project_tokens"],
                    ["/synthetic/libvulkan_radeon.dylib"],
                )

    def test_09_and_10_cycle_and_self_loop_detects_forbidden_and_terminates(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/synthetic/A")],
                "/synthetic/A": [(("weak-link",), "/synthetic/B")],
                "/synthetic/B": [(("upward",), "/synthetic/A"), ((), "/synthetic/C")],
                "/synthetic/C": [
                    ((), "/synthetic/C"),
                    (("re-export",), "/usr/lib/libLLVM.dylib"),
                ],
                "/usr/lib/libLLVM.dylib": [],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R])
        self.assertFalse(res["ok"])
        self.assertEqual(res["reachable"]["forbidden_project_tokens"], ["/usr/lib/libLLVM.dylib"])
        self.assertGreaterEqual(res["cycle_scc_count"], 2)
        sp = atg.shortest_paths(g, self.R, "/usr/lib/libLLVM.dylib")
        self.assertIsNotNone(sp)
        self.assertEqual(sp["distance"], 4)
        self.assertEqual(sp["path_count"], 1)

    def test_11_missing_non_system_node_fail_closed_incomplete(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/synthetic/ok.dylib")],
                "/synthetic/ok.dylib": [(("weak-link",), "/synthetic/missing.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R], missing_nodes=["/synthetic/missing.dylib"])
        self.assertFalse(res["ok"])
        self.assertFalse(res["strict_closure_complete"])
        self.assertFalse(res["project_controllable_closure_complete"])
        self.assertEqual(res["missing_reached"], ["/synthetic/missing.dylib"])
        self.assertEqual(len(res["unreadable_blocking"]), 1)

    def test_12_missing_forbidden_node_flagged_and_incomplete(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/synthetic/ok.dylib")],
                "/synthetic/ok.dylib": [(("weak-link",), "/synthetic/libLLVM.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R], missing_nodes=["/synthetic/libLLVM.dylib"])
        self.assertFalse(res["ok"])
        self.assertFalse(res["strict_closure_complete"])
        self.assertEqual(res["reachable"]["forbidden_project_tokens"], ["/synthetic/libLLVM.dylib"])
        self.assertEqual(res["missing_reached"], ["/synthetic/libLLVM.dylib"])

    def test_13_os_llvm_named_separated_from_forbidden_project_token(self) -> None:
        fb = (
            "/System/Library/PrivateFrameworks/GPUCompiler.framework/"
            "Versions/32023/Libraries/libllvm-flatbuffers.dylib"
        )
        g = make_graph(
            {
                self.R: [((), "/System/Library/Frameworks/Metal.framework/Versions/A/Metal")],
                "/System/Library/Frameworks/Metal.framework/Versions/A/Metal": [
                    (("weak-link",), fb)
                ],
                fb: [],
            }
        )
        res = atg.evaluate_graph_offline(g, [self.R])
        self.assertTrue(res["ok"])
        self.assertEqual(res["reachable"]["forbidden_project_tokens"], [])
        self.assertEqual(res["reachable"]["exact_libLLVM_paths"], [])
        self.assertEqual(res["reachable"]["os_llvm_named_system"], [fb])

    def test_14_to_21_all_eight_forbidden_token_families(self) -> None:
        bad_paths = (
            "/x/libLLVM.dylib",
            "/x/libvulkan.dylib",
            "/x/libvulkan_radeon.dylib",
            "/x/libTurnip.dylib",
            "/x/libradv.dylib",
            "/x/libnvmtl_translate.dylib",
            "/x/air-opt",
            "/x/metal2vulkan.dylib",
        )
        for bad in bad_paths:
            with self.subTest(bad=bad):
                g = make_graph({self.R: [(("weak-link",), bad)], bad: []})
                res = atg.evaluate_graph_offline(g, [self.R])
                self.assertFalse(res["ok"])
                self.assertEqual(res["reachable"]["forbidden_project_tokens"], [bad])

    def test_22_deterministic_system_weak_absent_classification(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/usr/lib/libobjc.A.dylib")],
                "/usr/lib/libobjc.A.dylib": [(("weak-link",), "/usr/lib/libobjc-env.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(
            g,
            [self.R],
            missing_nodes=[{"path": "/usr/lib/libobjc-env.dylib", "on_disk": False}],
        )
        self.assertTrue(res["ok"])
        self.assertFalse(res["strict_closure_complete"])
        self.assertTrue(res["project_controllable_closure_complete"])
        self.assertEqual(len(res["unreadable_system_weak_absent"]), 1)
        self.assertEqual(len(res["unreadable_blocking"]), 0)

        res_strict = atg.evaluate_graph_offline(
            g,
            [self.R],
            missing_nodes=[{"path": "/usr/lib/libobjc-env.dylib", "on_disk": False}],
            fail_on_incomplete=True,
        )
        self.assertFalse(res_strict["ok"])

    def test_23_system_strong_missing_fails_closed(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/usr/lib/libobjc.A.dylib")],
                "/usr/lib/libobjc.A.dylib": [((), "/usr/lib/libobjc-env.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(
            g,
            [self.R],
            missing_nodes=[{"path": "/usr/lib/libobjc-env.dylib", "on_disk": False}],
        )
        self.assertFalse(res["ok"])
        self.assertEqual(len(res["unreadable_blocking"]), 1)
        self.assertIn(
            "non_weak_edge_from:/usr/lib/libobjc.A.dylib",
            res["unreadable_blocking"][0]["blocking_reasons"],
        )

    def test_24_project_parent_weak_missing_fails_closed(self) -> None:
        g = make_graph(
            {
                self.R: [(("weak-link",), "/usr/lib/libobjc-env.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(
            g,
            [self.R],
            missing_nodes=[{"path": "/usr/lib/libobjc-env.dylib", "on_disk": False}],
        )
        self.assertFalse(res["ok"])
        self.assertEqual(len(res["unreadable_blocking"]), 1)
        self.assertIn(
            f"non_system_parent:{self.R}",
            res["unreadable_blocking"][0]["blocking_reasons"],
        )

    def test_25_system_weak_non_system_target_fails_closed(self) -> None:
        g = make_graph(
            {
                self.R: [((), "/usr/lib/libobjc.A.dylib")],
                "/usr/lib/libobjc.A.dylib": [(("weak-link",), "/opt/local/libfoo.dylib")],
            }
        )
        res = atg.evaluate_graph_offline(
            g,
            [self.R],
            missing_nodes=[{"path": "/opt/local/libfoo.dylib", "on_disk": False}],
        )
        self.assertFalse(res["ok"])
        self.assertEqual(len(res["unreadable_blocking"]), 1)
        self.assertIn("non_system_path", res["unreadable_blocking"][0]["blocking_reasons"])

    def test_26_runtime_diff_detects_unexpected_and_forbidden_images(self) -> None:
        ctrl = (
            "dyld[100]: <11111111-1111-1111-1111-111111111111> /tmp/ctrl\n"
            "dyld[100]: <22222222-2222-2222-2222-222222222222> /usr/lib/libSystem.B.dylib\n"
        )
        probe_clean = (
            "dyld[101]: <33333333-3333-3333-3333-333333333333> /tmp/probe\n"
            "dyld[101]: <44444444-4444-4444-4444-444444444444> /tmp/libnullarc_air_nir.dylib\n"
            "dyld[101]: <22222222-2222-2222-2222-222222222222> /usr/lib/libSystem.B.dylib\n"
        )
        ok_diff = atg.diff_runtime_logs(
            probe_clean,
            ctrl,
            allowed_project_images={"/tmp/probe", "/tmp/libnullarc_air_nir.dylib"},
        )
        self.assertTrue(ok_diff["ok"])
        self.assertEqual(ok_diff["unexpected_non_system_in_probe"], [])

        probe_bad = probe_clean + (
            "dyld[101]: <55555555-5555-5555-5555-555555555555> /Library/GPUBundles/nvmtl/libLLVM.dylib\n"
        )
        bad_diff = atg.diff_runtime_logs(
            probe_bad,
            ctrl,
            allowed_project_images={"/tmp/probe", "/tmp/libnullarc_air_nir.dylib"},
        )
        self.assertFalse(bad_diff["ok"])
        self.assertEqual(
            bad_diff["probe_forbidden_project_tokens"],
            ["/Library/GPUBundles/nvmtl/libLLVM.dylib"],
        )


class OfflineBundleAndDylibFailClosedTests(unittest.TestCase):
    """Fail-closed validation tests for Info.plist, bundle assembly, and dylib pre-audit."""

    def test_info_plist_template_renders_valid_plist(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "Info.plist"
            p.write_bytes(
                asm.render_info_plist(
                    asm.INFO_PLIST_TEMPLATE,
                    short_version="0.14.0",
                    bundle_version="36",
                )
            )
            res = asm.verify_info_plist(p)
            self.assertTrue(res["ok"], res["errors"])
            self.assertEqual(res["bundle_id"], "com.nullmoth.NVMTLDriver")
            self.assertEqual(res["executable"], "NVMTLDriver")
            self.assertEqual(res["principal_class"], "NVMTLDevice")

    def test_dylib_preaudit_rejects_missing_and_llvm_enabled(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            mesa_dir = pathlib.Path(td) / "mesa"
            mesa_build = mesa_dir / "build"
            (mesa_build / "meson-info").mkdir(parents=True)
            (mesa_build / "meson-info/intro-buildoptions.json").write_text(
                json.dumps([{"name": "llvm", "value": "enabled"}]),
                encoding="utf-8",
            )
            res = bld.preaudit_mesa_archives(mesa_dir, mesa_build)
            self.assertFalse(res["ok"])
            self.assertEqual(res["meson_llvm_option"], "enabled")
            self.assertEqual(len(res["missing_archives"]), 8)
            self.assertTrue(any("llvm='enabled'" in e for e in res["errors"]))

    @unittest.skipUnless(STAGE_STRICT.is_dir(), "requires built stage_strict offline artifacts")
    def test_staged_bundle_positive_and_negative_tampering(self) -> None:
        # Positive: real assembled strict bundle passes
        pos = asm.verify_staged_bundle(STAGE_STRICT, driver_mode="strict-standalone")
        self.assertTrue(pos["ok"], pos["errors"])
        self.assertTrue(pos["zero_dependency_eligible"])

        with tempfile.TemporaryDirectory() as td:
            base = pathlib.Path(td)

            def clone_stage(name: str) -> pathlib.Path:
                dst = base / name
                shutil.copytree(STAGE_STRICT / "PhxGPU", dst / "PhxGPU")
                return dst

            # Negative 1: missing Info.plist
            s1 = clone_stage("missing_plist")
            (s1 / "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist").unlink()
            r1 = asm.verify_staged_bundle(s1, driver_mode="strict-standalone")
            self.assertFalse(r1["ok"])
            self.assertTrue(any("missing Info.plist" in e for e in r1["errors"]))

            # Negative 2: corrupt Info.plist (bad XML)
            s2 = clone_stage("corrupt_plist")
            (s2 / "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist").write_text(
                "<plist><broken", encoding="utf-8"
            )
            r2 = asm.verify_staged_bundle(s2, driver_mode="strict-standalone")
            self.assertFalse(r2["ok"])
            self.assertTrue(any("plutil -lint failed" in e for e in r2["errors"]))

            # Negative 3: missing driver binary
            s3 = clone_stage("missing_driver")
            (s3 / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").unlink()
            r3 = asm.verify_staged_bundle(s3, driver_mode="strict-standalone")
            self.assertFalse(r3["ok"])
            self.assertTrue(any("missing bundle executable" in e for e in r3["errors"]))

            # Negative 4: missing libnullarc_air_nir.dylib
            s4 = clone_stage("missing_dylib")
            (s4 / "PhxGPU/nvmtl/libnullarc_air_nir.dylib").unlink()
            r4 = asm.verify_staged_bundle(s4, driver_mode="strict-standalone")
            self.assertFalse(r4["ok"])
            self.assertTrue(any("missing compiler dylib" in e for e in r4["errors"]))

            # Negative 5: tampered install_name on libnullarc_air_nir.dylib
            s5 = clone_stage("tampered_install_name")
            dylib5 = s5 / "PhxGPU/nvmtl/libnullarc_air_nir.dylib"
            subprocess.run(
                ["nice", "-n", "15", "install_name_tool", "-id", "/tmp/tampered.dylib", str(dylib5)],
                check=True,
                capture_output=True,
            )
            r5 = asm.verify_staged_bundle(s5, driver_mode="strict-standalone")
            self.assertFalse(r5["ok"])
            self.assertTrue(any("install_name" in e for e in r5["errors"]))

            # Negative 6: injected LC_RPATH on NVMTLDriver
            s6 = clone_stage("tampered_rpath")
            drv6 = s6 / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
            subprocess.run(
                ["nice", "-n", "15", "install_name_tool", "-add_rpath", "/opt/homebrew/lib", str(drv6)],
                check=True,
                capture_output=True,
            )
            r6 = asm.verify_staged_bundle(s6, driver_mode="strict-standalone")
            self.assertFalse(r6["ok"])
            self.assertTrue(any("LC_RPATH" in e for e in r6["errors"]))

            # Negative 7: unauthorized extra file under PhxGPU/
            s7 = clone_stage("extra_file")
            (s7 / "PhxGPU/nvmtl/libLLVM.dylib").write_bytes(b"fake")
            r7 = asm.verify_staged_bundle(s7, driver_mode="strict-standalone")
            self.assertFalse(r7["ok"])
            self.assertTrue(any("unexpected extra files" in e for e in r7["errors"]))

            # Negative 8: legacy main NVMTLDriver.new rejected in strict-standalone and p1a-zero-dep
            if LEGACY_DRIVER.is_file():
                s8 = clone_stage("legacy_in_strict")
                shutil.copyfile(
                    LEGACY_DRIVER,
                    s8 / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
                )
                for mode in ("strict-standalone", "p1a-zero-dep"):
                    r8 = asm.verify_staged_bundle(s8, driver_mode=mode)
                    self.assertFalse(r8["ok"])
                    self.assertFalse(r8["zero_dependency_eligible"])
                    self.assertTrue(any("legacy anchor" in e for e in r8["errors"]))
                r8_diag = asm.verify_staged_bundle(s8, driver_mode="main-legacy-diag")
                self.assertTrue(r8_diag["ok"], r8_diag["errors"])
                self.assertFalse(r8_diag["zero_dependency_eligible"])
                self.assertGreater(r8_diag["driver"]["legacy_anchor_count"], 0)


class ProductionHeaderClosureTests(unittest.TestCase):
    def test_nvmtldevice_has_no_forbidden_header_inputs(self) -> None:
        import os
        src = ROOT / "src/nmplugin"
        cfg = ROOT / "tools/item328_native_standalone/strict_config.h"
        env = {k: v for k, v in os.environ.items() if k not in ("VULKAN_HEADERS", "VULKAN_HEADERS_INCLUDE")}
        proc = subprocess.run(
            ["xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O1", "-H",
             "-I" + str(src), "-I" + str(ROOT / "src"), "-DNVMTL_NATIVE_STANDALONE=1",
             "-include", str(cfg), "-fsyntax-only", str(src / "NVMTLDevice.m")],
            cwd=src, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout[-5000:])
        forbidden = __import__("re").compile(r"(?i)(vulkan|Vulkan-Headers|metal2vulkan|libllvm|/llvm/|gpucompiler|nvmtl_vk\.c)")
        paths = [line.lstrip(". ") for line in proc.stdout.splitlines() if line.lstrip().startswith(".")]
        self.assertFalse([path for path in paths if forbidden.search(path)], proc.stdout)

        def gate(lines: list[str]) -> bool:
            return not any(forbidden.search(line) for line in lines)

        self.assertFalse(gate([". /sdk/vulkan/vulkan_core.h"]))
        self.assertFalse(gate([". /repo/src/nmplugin/nvmtl_vk.c"]))


if __name__ == "__main__":
    unittest.main(verbosity=2)
