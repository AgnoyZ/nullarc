#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AgnoyZ / NullArc Contributors
"""Offline unit tests for tools/release/verify_wave6_staging.py (Item 177)."""

from __future__ import annotations

import json
import pathlib
import plistlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
RELEASE_TOOLS_DIR = REPO_ROOT / "tools" / "release"
if str(RELEASE_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(RELEASE_TOOLS_DIR))
if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import build_release_bundle as brb  # noqa: E402
import verify_wave6_staging as w6  # noqa: E402


def _ok_codesign(_path: pathlib.Path) -> tuple[bool, str]:
    return True, "synthetic-ok"


class TestWave6StagingChecker(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="nullarc-test-wave6-staging-")
        self.stage = w6.build_synthetic_wave6_staging(pathlib.Path(self._tmp.name) / "stage")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_synthetic_fixture_passes_and_cli_json(self) -> None:
        res = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertTrue(res["passed"], res["errors"])
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["manifest_record_count"], 6)
        self.assertEqual(res["components"]["air_nir"]["export_count"], 6)
        self.assertEqual(res["components"]["air_nir"]["syslib_count"], 3)
        self.assertEqual(res["components"]["vcn"]["copies"], 3)
        self.assertEqual(res["components"]["trust_list"]["unique_cdhashes"], 9)
        self.assertTrue(res["scripts"]["dry_run"]["staging_dir_unchanged"])

        proc = subprocess.run(
            [
                sys.executable,
                "-B",
                str(RELEASE_TOOLS_DIR / "verify_wave6_staging.py"),
                "--synthetic-fixture",
                "--dry-run",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"])
        self.assertTrue(payload["synthetic_fixture"])

    def test_manifest_uuid_cdhash_sha256_mismatch_fails(self) -> None:
        manifest_path = self.stage / "WAVE6-STAGING-MANIFEST.txt"
        orig = manifest_path.read_text(encoding="utf-8")
        # Tamper UUID
        manifest_path.write_text(orig.replace("66660001", "66669999", 1), encoding="utf-8")
        res = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res["passed"])
        self.assertTrue(any("UUID mismatch" in e for e in res["errors"]))

        # Restore and tamper SHA-256
        lines = orig.splitlines()
        for idx, ln in enumerate(lines):
            if "artifact=libnullarc_air_nir.dylib" in ln:
                lines[idx] = ln[:-4] + ("0000" if not ln.endswith("0000") else "ffff")
                break
        manifest_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res2 = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res2["passed"])
        self.assertTrue(any("SHA-256 mismatch" in e for e in res2["errors"]))

    def test_air_nir_and_vcn_abi_violations_fail(self) -> None:
        # Break libnullarc_air_nir.dylib export set (5 instead of 6)
        bad_air, _, _ = brb.build_synthetic_macho(
            b"wave6-air-nir-bad",
            uuid_bytes=bytes.fromhex("11111111222233334444555566660002"),
            dylib_id="@rpath/libnullarc_air_nir.dylib",
            dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS),
            exported_symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS)[:5],
        )
        (self.stage / "libnullarc_air_nir.dylib").write_bytes(bad_air)
        res = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res["passed"])
        self.assertTrue(any("libnullarc_air_nir.dylib exports mismatch" in e for e in res["errors"]))

        # Break VCN shared CDHash across nested libnmxvt.dylib
        other_vcn, _, _ = brb.build_synthetic_macho(
            b"wave6-phxvcnvt-different",
            uuid_bytes=bytes.fromhex("11111111222233334444555566660003"),
            dylibs=["/usr/lib/libSystem.B.dylib"],
            exported_symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS),
        )
        (self.stage / "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib").write_bytes(other_vcn)
        res2 = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res2["passed"])
        self.assertTrue(any("VCN plugin CDHash mismatch" in e for e in res2["errors"]))

    def test_trust_list_count_and_missing_cdhash_fail(self) -> None:
        tpl_path = self.stage / "NMTrustList.kext/Contents/Info.plist"
        tpl = plistlib.loads(tpl_path.read_bytes())
        hashes = tpl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]
        tpl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"] = hashes[:-1]
        tpl_path.write_bytes(plistlib.dumps(tpl))
        res = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res["passed"])
        self.assertTrue(any("unique CDHash count=8 expected=9" in e for e in res["errors"]))

    def test_script_invariants_reject_unsafe_apply_and_rollback(self) -> None:
        apply_p = self.stage / "apply-wave6.sh"
        orig = apply_p.read_text(encoding="utf-8")

        # 1. In-place codesign on live NVMTLDriver.bundle
        apply_p.write_text(orig + "\ncodesign -s - /Users/Shared/PhxGPU/NVMTLDriver.bundle\n", encoding="utf-8")
        res = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res["passed"])
        self.assertTrue(any("codesign in-place" in e for e in res["errors"]))

        # 2. Overwriting nvrm610.conf instead of preserving inode
        apply_p.write_text(orig + "\ncp new.conf /Users/Shared/nvmtl/nvrm610.conf\n", encoding="utf-8")
        res2 = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res2["passed"])
        self.assertTrue(any("nvrm610.conf" in e for e in res2["errors"]))

        # 3. Auto-reboot forbidden
        apply_p.write_text(orig + "\nsudo reboot\n", encoding="utf-8")
        res3 = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res3["passed"])
        self.assertTrue(any("reboot" in e for e in res3["errors"]))

        # 4. Missing required AuxKC kext preservation
        apply_p.write_text(orig.replace("HighPointRR", "OtherKext"), encoding="utf-8")
        res4 = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res4["passed"])
        self.assertTrue(any("HighPointRR" in e for e in res4["errors"]))

    def test_dry_run_detects_staging_mutation(self) -> None:
        rb = self.stage / "rollback-wave6.sh"
        orig = rb.read_text(encoding="utf-8")
        mutated = orig.replace("exit 0", "touch leaked_by_dry_run.tmp\n  exit 0", 1)
        rb.write_text(mutated, encoding="utf-8")
        res = w6.verify_wave6_staging(self.stage, codesign_runner=_ok_codesign)
        self.assertFalse(res["passed"])
        self.assertFalse(res["scripts"]["dry_run"]["staging_dir_unchanged"])
        self.assertTrue(any("mutated files" in e for e in res["errors"]))

    def test_video_decoder_bundle_cmclass_and_factory_export_checks(self) -> None:
        # Verify real CMClassImplementations codec extraction & DRM rejection.
        plist_p = self.stage / "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/Info.plist"
        pl = plistlib.loads(plist_p.read_bytes())
        self.assertIn("CMClassImplementations", pl)

        # Adding a forbidden DRM fourcc must fail.
        pl_drm = plistlib.loads(plist_p.read_bytes())
        pl_drm["CMClassImplementations"].append(
            {
                "CMClassID": "com.apple.videotoolbox.videodecoder",
                "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
                "CMMatchingInfo": {
                    "VTCodecType": "cavc",
                    "VTIsHardwareAccelerated": True,
                    "VTRating": 1100,
                },
            }
        )
        plist_p.write_bytes(plistlib.dumps(pl_drm))
        res_drm = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res_drm["passed"])
        self.assertTrue(any("forbidden DRM fourccs" in e for e in res_drm["errors"]))

        # Restore plist and replace binary without _PhxVcnVideoDecoder_CreateInstance.
        plist_p.write_bytes(plistlib.dumps(pl))
        vdec_bin = self.stage / "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder"
        bad_vdec, _, _ = brb.build_synthetic_macho(
            b"wave6-video-decoder-bad",
            uuid_bytes=bytes.fromhex("11111111222233334444555566660004"),
            dylibs=["/usr/lib/libSystem.B.dylib"],
            exported_symbols=["_PhxVcnVtCreateInstance"],
        )
        vdec_bin.write_bytes(bad_vdec)
        res_sym = w6.verify_wave6_staging(self.stage, run_dry_run_scripts=False, codesign_runner=_ok_codesign)
        self.assertFalse(res_sym["passed"])
        self.assertTrue(any("_PhxVcnVideoDecoder_CreateInstance" in e for e in res_sym["errors"]))


if __name__ == "__main__":
    unittest.main()
