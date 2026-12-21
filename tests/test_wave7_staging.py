#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AgnoyZ / NullArc Contributors
"""Offline unit tests for tools/release/verify_wave7_staging.py (Wave 7C / P13-E / Item 209).

100% offline: synthetic Mach-O staging trees in TemporaryDirectory only; zero
live system paths, zero root, zero GPU/VCN workloads.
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

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
RELEASE_TOOLS_DIR = REPO_ROOT / "tools" / "release"
if str(RELEASE_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(RELEASE_TOOLS_DIR))
if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import build_release_bundle as brb  # noqa: E402
import verify_wave7_staging as w7  # noqa: E402


def _ok_codesign(_path: pathlib.Path) -> tuple[bool, str]:
    return True, "synthetic-ok"


class TestWave7StagingChecker(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="nullarc-test-wave7-staging-")
        self.base = pathlib.Path(self._tmp.name)
        self.userland = w7.build_synthetic_wave7_staging(
            self.base / "userland", mode="userland"
        )
        self.full = w7.build_synthetic_wave7_staging(self.base / "full", mode="full")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _verify(self, stage: pathlib.Path, mode: str = "userland", **kwargs):
        kwargs.setdefault("codesign_runner", _ok_codesign)
        return w7.verify_wave7_staging(stage, mode=mode, **kwargs)

    def test_self_test_cli_and_api(self) -> None:
        report = w7.run_self_test()
        self.assertTrue(report["passed"], report)
        self.assertGreaterEqual(report["checks_total"], 12)
        self.assertEqual(report["checks_passed"], report["checks_total"])

        proc = subprocess.run(
            [
                sys.executable,
                "-B",
                str(RELEASE_TOOLS_DIR / "verify_wave7_staging.py"),
                "--self-test",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"])
        self.assertTrue(payload["self_test"])

    def test_userland_positive_and_cli_json(self) -> None:
        res = self._verify(self.userland, "userland")
        self.assertTrue(res["passed"], res["errors"])
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["mode"], "userland")
        self.assertEqual(res["manifest_record_count"], 7)
        self.assertEqual(res["manifest_kext_build"], 36)
        comp = res["components"]
        self.assertEqual(comp["air_nir"]["export_count"], 6)
        self.assertEqual(comp["air_nir"]["syslib_count"], 3)
        self.assertEqual(comp["vcn"]["copies"], 3)
        self.assertTrue(comp["vcn"]["byte_identical"])
        self.assertEqual(comp["vcn"]["expected_exports"], 18)
        self.assertEqual(
            comp["video_decoder"]["codecs"],
            ["avc1", "avc3", "hvc1", "hev1", "av01"],
        )
        self.assertEqual(comp["translator"]["export_count"], 19)
        self.assertEqual(comp["trust_list"]["unique_cdhashes"], 9)
        self.assertTrue(res["scripts"]["dry_run"]["staging_dir_unchanged"])
        self.assertTrue(res["scripts"]["dry_run"]["nvrm610_conf_untouched"])

        proc = subprocess.run(
            [
                sys.executable,
                "-B",
                str(RELEASE_TOOLS_DIR / "verify_wave7_staging.py"),
                "--mode",
                "userland",
                "--stage-dir",
                str(self.userland),
                "--skip-codesign",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"])
        self.assertEqual(payload["mode"], "userland")

    def test_full_positive_and_cli_json(self) -> None:
        res = self._verify(self.full, "full")
        self.assertTrue(res["passed"], res["errors"])
        self.assertEqual(res["mode"], "full")
        self.assertEqual(res["manifest_record_count"], 8)
        self.assertEqual(res["manifest_kext_build"], 36)
        self.assertTrue(res["components"]["phxbringup_kext"]["staged"])
        self.assertTrue(res["scripts"]["reboot_rollback"]["exists"])
        self.assertTrue(res["scripts"]["reboot_rollback"]["bash_syntax_ok"])
        self.assertIn("PhxBringup.kext", res["components"]["codesign"])
        self.assertTrue(res["scripts"]["dry_run"]["staging_dir_unchanged"])

        proc = subprocess.run(
            [
                sys.executable,
                "-B",
                str(RELEASE_TOOLS_DIR / "verify_wave7_staging.py"),
                "--mode",
                "full",
                "--stage-dir",
                str(self.full),
                "--skip-codesign",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"])
        self.assertEqual(payload["mode"], "full")

    def test_full_requires_kext_and_reboot_rollback(self) -> None:
        # Missing PhxBringup.kext fails full mode.
        no_kext = self.base / "full-no-kext"
        shutil.copytree(self.full, no_kext)
        shutil.rmtree(no_kext / "PhxBringup.kext")
        res = self._verify(no_kext, "full")
        self.assertFalse(res["passed"])
        self.assertTrue(any("PhxBringup.kext" in e for e in res["errors"]))

        # Missing reboot rollback script fails full mode.
        no_rb = self.base / "full-no-reboot-rb"
        shutil.copytree(self.full, no_rb)
        (no_rb / w7.REBOOT_ROLLBACK_SCRIPT).unlink()
        res2 = self._verify(no_rb, "full")
        self.assertFalse(res2["passed"])
        self.assertTrue(any("reboot rollback" in e for e in res2["errors"]))

        # Missing reboot rollback README fails full mode.
        no_readme = self.base / "full-no-reboot-readme"
        shutil.copytree(self.full, no_readme)
        (no_readme / w7.REBOOT_ROLLBACK_README).unlink()
        res3 = self._verify(no_readme, "full")
        self.assertFalse(res3["passed"])
        self.assertTrue(any("reboot rollback bundle doc" in e for e in res3["errors"]))

    def test_full_kext_cdhash_not_required_in_nmtrust(self) -> None:
        # Regression (Item 212 / bug): a kext CDHash must NOT be required inside
        # NMTrustList.kext. NMTrustList holds userspace Mach-O CDHashes only (exact 9
        # unique across the 11 userspace trust images); PhxBringup.kext is
        # AuxKC/codesign-trusted and validated separately via kKextBuild=36.
        kext_bin = self.full / "PhxBringup.kext/Contents/MacOS/PhxBringup"
        kext_cd = brb.parse_macho_info(kext_bin).cdhash20
        self.assertTrue(kext_cd)
        assert kext_cd is not None
        plist_path = self.full / "NMTrustList.kext/Contents/Info.plist"
        pl = plistlib.loads(plist_path.read_bytes())
        hashes = [
            h.hex() if isinstance(h, (bytes, bytearray)) else h
            for h in pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]
        ]
        self.assertEqual(len(hashes), 9)
        self.assertEqual(len(set(hashes)), 9)
        self.assertNotIn(kext_cd, hashes)  # kext CDHash deliberately EXCLUDED

        # Full mode must PASS with the kext CDHash absent from the userspace trust list.
        res = self._verify(self.full, "full")
        self.assertTrue(res["passed"], res["errors"])
        self.assertEqual(res["errors"], [])
        # Kext contract still enforced (kKextBuild=36, codesign, staged binary).
        self.assertTrue(res["components"]["phxbringup_kext"]["staged"])
        self.assertEqual(res["components"]["phxbringup_kext"]["kext_build"], 36)

        # Non-regression guard: re-injecting the kext CDHash breaks the 9-unique
        # userspace invariant, proving it does not belong in NMTrustList.
        pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"] = hashes + [kext_cd]
        plist_path.write_bytes(plistlib.dumps(pl))
        res2 = self._verify(self.full, "full")
        self.assertFalse(res2["passed"])
        self.assertTrue(
            any("unique CDHash count=10 expected=9" in e for e in res2["errors"]),
            res2["errors"],
        )

    def test_optional_artifacts_can_be_absent(self) -> None:
        stage = self.base / "userland-minimal"
        shutil.copytree(self.userland, stage)
        for rel in w7.OPTIONAL_USERLAND_ARTIFACTS:
            (stage / rel).unlink()
        if (stage / w7.VIDEO_DECODER_BUNDLE_REL).exists():
            shutil.rmtree(stage / w7.VIDEO_DECODER_BUNDLE_REL)
        manifest = stage / w7.MANIFEST_NAME
        lines = [
            ln
            for ln in manifest.read_text(encoding="utf-8").splitlines()
            if not any(f"artifact={rel} " in ln for rel in w7.OPTIONAL_USERLAND_ARTIFACTS)
        ]
        manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res = self._verify(stage, "userland")
        self.assertTrue(res["passed"], res["errors"])
        self.assertFalse(res["components"]["video_decoder"]["staged"])
        self.assertFalse(res["components"]["translator"]["staged"])

    def test_trust_cdhash_count_and_missing_cdhash_fail(self) -> None:
        stage = self.base / "neg-trust-count"
        shutil.copytree(self.userland, stage)
        p = stage / "NMTrustList.kext/Contents/Info.plist"
        pl = plistlib.loads(p.read_bytes())
        hashes = pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]
        pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"] = hashes[:-1]
        p.write_bytes(plistlib.dumps(pl))
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(any("unique CDHash count=8 expected=9" in e for e in res["errors"]))

        # Wrong expected count override also fails.
        res2 = self._verify(self.userland, expect_trust_cdhashes=10)
        self.assertFalse(res2["passed"])
        self.assertTrue(any("expected=10" in e for e in res2["errors"]))

    def test_air_nir_extra_export_fails(self) -> None:
        stage = self.base / "neg-air-nir"
        shutil.copytree(self.userland, stage)
        raw, _, _ = brb.build_synthetic_macho(
            b"wave7-air-nir-bad",
            uuid_bytes=bytes.fromhex("11111111222233334444555566670002"),
            dylib_id="@rpath/libnullarc_air_nir.dylib",
            dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS),
            exported_symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS) + ["_extra_export"],
        )
        (stage / "libnullarc_air_nir.dylib").write_bytes(raw)
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(any("libnullarc_air_nir.dylib exports mismatch" in e for e in res["errors"]))

    def test_wrong_kkext_build_37_fails(self) -> None:
        stage = self.base / "neg-kext-37"
        shutil.copytree(self.full, stage)
        p = stage / w7.MANIFEST_NAME
        p.write_text(
            p.read_text(encoding="utf-8").replace("# kext_build=36", "# kext_build=37", 1),
            encoding="utf-8",
        )
        res = self._verify(stage, "full")
        self.assertFalse(res["passed"])
        self.assertTrue(any("kKextBuild=37 (must remain 36)" in e for e in res["errors"]))

        # Staged kext plist declaring build 37 also fails.
        stage2 = self.base / "neg-kext-plist-37"
        shutil.copytree(self.full, stage2)
        kp = stage2 / "PhxBringup.kext/Contents/Info.plist"
        pl = plistlib.loads(kp.read_bytes())
        pl["NullArcKextBuild"] = 37
        kp.write_bytes(plistlib.dumps(pl))
        res2 = self._verify(stage2, "full")
        self.assertFalse(res2["passed"])
        self.assertTrue(any("plist kKextBuild=37 (must remain 36)" in e for e in res2["errors"]))

    def test_missing_rollback_script_fails(self) -> None:
        stage = self.base / "neg-no-rollback"
        shutil.copytree(self.userland, stage)
        (stage / "rollback-wave7.sh").unlink()
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(any("missing rollback-wave7.sh" in e for e in res["errors"]))

    def test_vp09_in_default_bundle_fails(self) -> None:
        stage = self.base / "neg-vp09"
        shutil.copytree(self.userland, stage)
        p = stage / f"{w7.VIDEO_DECODER_BUNDLE_REL}/Contents/Info.plist"
        pl = plistlib.loads(p.read_bytes())
        pl["CMClassImplementations"].append(
            {
                "CMClassID": "com.apple.videotoolbox.videodecoder",
                "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
                "CMMatchingInfo": {
                    "VTCodecType": "vp09",
                    "VTIsHardwareAccelerated": True,
                    "VTRating": 1100,
                },
            }
        )
        p.write_bytes(plistlib.dumps(pl))
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(
            any("default 5-codec set violated" in e and "vp09" in e for e in res["errors"])
        )

    def test_vcn_byte_parity_and_translator_exports_fail(self) -> None:
        stage = self.base / "neg-vcn-bytes"
        shutil.copytree(self.userland, stage)
        other, _, _ = brb.build_synthetic_macho(
            b"wave7-phxvcnvt-different",
            uuid_bytes=bytes.fromhex("11111111222233334444555566670003"),
            dylib_id="@rpath/libphxvcnvt.dylib",
            dylibs=["/usr/lib/libSystem.B.dylib"],
            exported_symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS),
        )
        (stage / "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib").write_bytes(other)
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(any("byte parity" in e for e in res["errors"]))

        stage2 = self.base / "neg-translator-18"
        shutil.copytree(self.userland, stage2)
        bad_t, _, _ = brb.build_synthetic_macho(
            b"wave7-nvmtl-translate-bad",
            uuid_bytes=bytes.fromhex("11111111222233334444555566670005"),
            dylib_id=brb.TRANSLATOR_INSTALL_NAME,
            dylibs=["/usr/lib/libSystem.B.dylib"],
            exported_symbols=sorted(brb.EXPECTED_TRANSLATOR_EXPORTS)[:-1],
        )
        (stage2 / w7.TRANSLATOR_REL).write_bytes(bad_t)
        res2 = self._verify(stage2)
        self.assertFalse(res2["passed"])
        self.assertTrue(
            any("libnvmtl_translate.dylib exports mismatch" in e for e in res2["errors"])
        )

    def test_manifest_tamper_fails(self) -> None:
        stage = self.base / "neg-manifest"
        shutil.copytree(self.userland, stage)
        mp = stage / w7.MANIFEST_NAME
        orig = mp.read_text(encoding="utf-8")
        mp.write_text(orig.replace("66670001", "66679999", 1), encoding="utf-8")
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertTrue(any("UUID mismatch" in e for e in res["errors"]))

        lines = orig.splitlines()
        for idx, ln in enumerate(lines):
            if "artifact=libnullarc_air_nir.dylib" in ln:
                lines[idx] = ln[:-4] + ("0000" if not ln.endswith("0000") else "ffff")
                break
        mp.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res2 = self._verify(stage)
        self.assertFalse(res2["passed"])
        self.assertTrue(any("SHA-256 mismatch" in e for e in res2["errors"]))

    def test_unsafe_scripts_rejected(self) -> None:
        cases = [
            ("inplace_codesign", "apply-wave7.sh",
             "\ncodesign -s - /Users/Shared/PhxGPU/NVMTLDriver.bundle\n",
             "codesign in-place"),
            ("nvrm610_mutation", "apply-wave7.sh",
             "\ncp new.conf /Users/Shared/nvmtl/nvrm610.conf\n", "nvrm610.conf"),
            ("auto_reboot", "apply-wave7.sh", "\nsudo reboot\n", "reboot"),
            ("auxkc_kext", "apply-wave7.sh", None, "HighPointRR"),
            ("userland_efi", "apply-wave7.sh",
             "\necho /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext\n", "user-land-only"),
        ]
        for name, fname, suffix, needle in cases:
            with self.subTest(case=name):
                stage = self.base / f"neg-script-{name}"
                shutil.copytree(self.userland, stage)
                p = stage / fname
                orig = p.read_text(encoding="utf-8")
                if suffix is None:
                    p.write_text(orig.replace("HighPointRR", "OtherKext"), encoding="utf-8")
                else:
                    p.write_text(orig + suffix, encoding="utf-8")
                res = self._verify(stage, run_dry_run_scripts=False)
                self.assertFalse(res["passed"], name)
                self.assertTrue(
                    any(needle in e for e in res["errors"]),
                    f"{name}: expected {needle!r} in {res['errors']}",
                )

    def test_dry_run_detects_staging_mutation(self) -> None:
        stage = self.base / "neg-dry-run"
        shutil.copytree(self.userland, stage)
        rb = stage / "rollback-wave7.sh"
        orig = rb.read_text(encoding="utf-8")
        rb.write_text(
            orig.replace("exit 0", "touch leaked_by_dry_run.tmp\n  exit 0", 1),
            encoding="utf-8",
        )
        res = self._verify(stage)
        self.assertFalse(res["passed"])
        self.assertFalse(res["scripts"]["dry_run"]["staging_dir_unchanged"])
        self.assertTrue(any("mutated files" in e for e in res["errors"]))

    def test_invalid_mode_raises(self) -> None:
        with self.assertRaises(w7.StagingCheckError):
            w7.verify_wave7_staging(self.userland, mode="bogus")


if __name__ == "__main__":
    unittest.main()
