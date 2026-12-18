#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Matrix unit tests for tools/nullarc_probe_hw.py (100% offline, stdlib only)."""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
PROBE_TOOL = REPO_ROOT / "tools" / "nullarc_probe_hw.py"
sys.path.insert(0, str(REPO_ROOT / "tools"))

import phx_v2_startup  # noqa: E402


def run_probe(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, "-B", str(PROBE_TOOL), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )


class TestNullarcProbeHw(unittest.TestCase):
    def test_simulate_apu_vram_splits(self) -> None:
        # Radeon 780M (0x15bf & 0x1900) across 512M / 1G / 2G / 4G BIOS VRAM splits
        cases = [
            ("0x15bf", 512, 32, "APU_512M", "BAR0_58M_FALLBACK", True),
            ("0x15bf", 1024, 32, "APU_1G", "UMA_64M", True),
            ("0x15bf", 2048, 32, "APU_2G", "UMA_128M", False),
            ("0x15bf", 4096, 32, "APU_4G_PLUS", "UMA_128M", False),
            ("0x1900", 512, 16, "APU_512M", "BAR0_58M_FALLBACK", True),
            ("0x1900", 4096, 32, "APU_4G_PLUS", "UMA_128M", False),
        ]
        for pci_id, vram_mib, ram_gib, exp_tier, exp_vcn, exp_gpuvm_pref in cases:
            with self.subTest(pci_id=pci_id, vram_mib=vram_mib):
                res = run_probe("--simulate", "--pci-id", pci_id,
                                "--vram-mib", str(vram_mib), "--ram-gib", str(ram_gib))
                self.assertEqual(res.returncode, 0, res.stderr)
                data = json.loads(res.stdout)
                self.assertEqual(data["hw_profile"]["gfx_target"], "gfx1103")
                self.assertEqual(data["hw_profile"]["support_tier"], "SUPPORTED")
                vp = data["vram_policy"]
                self.assertEqual(vp["status"], "OK")
                self.assertEqual(vp["tier"], exp_tier)
                self.assertEqual(vp["vcn_arena_mode"], exp_vcn)
                self.assertEqual(vp["vcn_gpuvm_preferred"], exp_gpuvm_pref)
                self._assert_regions_non_overlapping(vp["regions"], vram_mib * 1024 * 1024)

    def test_simulate_subskus_and_rdna35(self) -> None:
        # 760M via CU hint, 740M (0x15c8), 890M (0x150e), 8060S (0x1586), 860M (0x1114)
        res_760 = run_probe("--simulate", "--pci-id", "0x15bf", "--cu-count", "8",
                            "--vram-mib", "2048", "--ram-gib", "16")
        self.assertEqual(res_760.returncode, 0)
        d760 = json.loads(res_760.stdout)
        self.assertIn("760M", d760["hw_profile"]["name"])
        self.assertEqual(d760["hw_profile"]["cu_active_count"], 8)

        res_740 = run_probe("--simulate", "--pci-id", "0x15c8", "--vram-mib", "512", "--ram-gib", "16")
        self.assertEqual(res_740.returncode, 0)
        d740 = json.loads(res_740.stdout)
        self.assertEqual(d740["hw_profile"]["family"], "phoenix2")
        self.assertEqual(d740["hw_profile"]["support_tier"], "EXPERIMENTAL")
        self.assertEqual(d740["hw_profile"]["fw"]["gc"], "gc_11_0_4")

        res_890 = run_probe("--simulate", "--pci-id", "0x150e", "--vram-mib", "4096", "--ram-gib", "32")
        self.assertEqual(res_890.returncode, 0)
        d890 = json.loads(res_890.stdout)
        self.assertEqual(d890["hw_profile"]["gfx_target"], "gfx1150")
        self.assertEqual(d890["hw_profile"]["support_tier"], "PLANNED")
        self.assertEqual(d890["hw_profile"]["smu_ip"], "14.0.0")
        self.assertIn("890M", d890["hw_profile"]["name"])

        res_halo = run_probe("--simulate", "--pci-id", "0x1586", "--vram-mib", "8192", "--ram-gib", "64")
        self.assertEqual(res_halo.returncode, 0)
        dhalo = json.loads(res_halo.stdout)
        self.assertEqual(dhalo["hw_profile"]["gfx_target"], "gfx1151")

        res_krackan = run_probe("--simulate", "--pci-id", "0x1114", "--vram-mib", "2048", "--ram-gib", "32")
        self.assertEqual(res_krackan.returncode, 0)
        dkrack = json.loads(res_krackan.stdout)
        self.assertEqual(dkrack["hw_profile"]["gfx_target"], "gfx1152")

    def test_simulate_desktop_dgpus_and_small_bar_rejection(self) -> None:
        dgpus = [
            ("0x7480", 8192, "gfx1102", "navi33"),
            ("0x747e", 16384, "gfx1101", "navi32"),
            ("0x744c", 24576, "gfx1100", "navi31"),
        ]
        for pci_id, vram_mib, gfx_target, family in dgpus:
            with self.subTest(pci_id=pci_id, vram_mib=vram_mib):
                res = run_probe("--simulate", "--pci-id", pci_id,
                                "--vram-mib", str(vram_mib), "--ram-gib", "64")
                self.assertEqual(res.returncode, 0, res.stderr)
                d = json.loads(res.stdout)
                self.assertEqual(d["hw_profile"]["gfx_target"], gfx_target)
                self.assertEqual(d["hw_profile"]["family"], family)
                self.assertFalse(d["hw_profile"]["is_apu"])
                vp = d["vram_policy"]
                self.assertEqual(vp["status"], "OK")
                self.assertEqual(vp["tier"], "DGPU_REBAR")
                self.assertEqual(vp["vcn_arena_mode"], "DEDICATED_128M")
                self.assertNotIn("pilot_window", vp["regions"])
                self._assert_regions_non_overlapping(vp["regions"], vram_mib * 1024 * 1024)

        # Small-BAR dGPU (16 GiB VRAM with 256 MiB BAR0) must fail closed
        res_sb = run_probe("--simulate", "--pci-id", "0x747e",
                           "--vram-mib", "16384", "--bar0-mib", "256", "--ram-gib", "64")
        self.assertEqual(res_sb.returncode, 1)
        dsb = json.loads(res_sb.stdout)
        self.assertEqual(dsb["vram_policy"]["status"], "ERR_SMALL_BAR_DGPU")
        self.assertIn("SMALL_BAR_UNSUPPORTED", dsb["vram_policy"]["warnings"])

    def test_simulate_unknown_pci_fail_closed(self) -> None:
        res = run_probe("--simulate", "--pci-id", "0xdead", "--vram-mib", "4096")
        self.assertEqual(res.returncode, 2)
        d = json.loads(res.stdout)
        self.assertEqual(d["status"], "UNSUPPORTED_PCI_ID")
        self.assertIsNone(d["hw_profile"])

    def test_simulate_quirk_matching_thinkbook_vs_generic(self) -> None:
        # ThinkBook with missing EDID mm triggers 344x215 fallback ONLY for CSOT panel
        res_tb = run_probe("--simulate", "--pci-id", "0x1900", "--vram-mib", "4096",
                           "--subsys-vendor", "0x17aa", "--subsys-device", "0x3801",
                           "--edid-vendor", "0x0e6f", "--edid-product", "0x1615",
                           "--edid-mm", "0x0")
        self.assertEqual(res_tb.returncode, 0)
        q_tb = json.loads(res_tb.stdout)["machine_quirk"]
        self.assertEqual(q_tb["id"], "NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP")
        self.assertEqual(q_tb["ec_stapm_cliff_watts"], 50)
        self.assertEqual(q_tb["recommended_cppc_epp"], 160)
        self.assertTrue(q_tb["panel_override_applied"])
        self.assertEqual(q_tb["effective_panel_mm"], {"width_mm": 344, "height_mm": 215})

        # Generic machine gets NULLARC_QUIRK_GENERIC and zero EC hacks
        res_gen = run_probe("--simulate", "--pci-id", "0x15bf", "--vram-mib", "2048",
                            "--board-vendor", "Framework", "--board-product", "Laptop 16",
                            "--edid-mm", "345x216")
        self.assertEqual(res_gen.returncode, 0)
        q_gen = json.loads(res_gen.stdout)["machine_quirk"]
        self.assertEqual(q_gen["id"], "NULLARC_QUIRK_GENERIC")
        self.assertEqual(q_gen["ec_stapm_cliff_watts"], 0)
        self.assertEqual(q_gen["recommended_cppc_epp"], 128)
        self.assertFalse(q_gen["panel_override_applied"])
        self.assertEqual(q_gen["effective_panel_mm"], {"width_mm": 345, "height_mm": 216})

    def test_emit_startup_config_schema_and_live_path_refusal(self) -> None:
        sample_ba = "keepsyms=1 phxdebug=1 phxfbhires"
        exp_sha = hashlib.sha256(sample_ba.encode("utf-8")).hexdigest()

        for desktop in ("auto", "m2"):
            with self.subTest(desktop=desktop):
                res = run_probe("--emit-startup-config", "--dry-run",
                                "--desktop", desktop, "--boot-args", sample_ba)
                self.assertEqual(res.returncode, 0, res.stderr)
                cfg = json.loads(res.stdout)
                self.assertEqual(cfg["expect_build"], 36)
                self.assertEqual(cfg["sealed_contract"]["boot_args_sha256"], exp_sha)
                # Validate against the authoritative tools/phx_v2_startup.py schema validator
                norm = phx_v2_startup.normalize_config(cfg)
                self.assertEqual(norm["expect_build"], 36)
                self.assertEqual(norm["desktop"], desktop)

        # Writing to a temp staging file succeeds
        with tempfile.TemporaryDirectory() as td:
            out_file = Path(td) / "startup-config.staged.json"
            res_out = run_probe("--emit-startup-config", "--boot-args", sample_ba,
                                "--out", str(out_file))
            self.assertEqual(res_out.returncode, 0, res_out.stderr)
            written = json.loads(out_file.read_text(encoding="utf-8"))
            self.assertEqual(written["expect_build"], 36)
            phx_v2_startup.normalize_config(written)

        # Writing to the live startup directory MUST be refused (exit 3)
        res_refused = run_probe("--emit-startup-config", "--boot-args", sample_ba,
                                "--out", "/Users/Shared/phx-v2/startup/startup-config.m2.json")
        self.assertEqual(res_refused.returncode, 3)
        self.assertIn("REFUSED", res_refused.stderr)

    def _assert_regions_non_overlapping(self, regions: dict, total_bytes: int) -> None:
        spans = []
        for name, r in regions.items():
            off = int(r["offset"], 16)
            sz = int(r["bytes"])
            self.assertGreater(sz, 0, f"{name} must have positive size")
            self.assertEqual(off % 4096, 0, f"{name} offset not 4K aligned")
            self.assertEqual(sz % 4096, 0, f"{name} size not 4K aligned")
            self.assertLessEqual(off + sz, total_bytes, f"{name} exceeds VRAM")
            spans.append((off, off + sz, name))
        spans.sort()
        for i in range(len(spans) - 1):
            a_start, a_end, a_name = spans[i]
            b_start, _b_end, b_name = spans[i + 1]
            self.assertLessEqual(
                a_end, b_start,
                f"overlap between {a_name} [0x{a_start:x},0x{a_end:x}) and {b_name} [0x{b_start:x},...)"
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)
