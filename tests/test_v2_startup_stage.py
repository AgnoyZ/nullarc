#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""The staged startup package: pinned tools, manifest hashes, rollback dry run, no installation.

The package build materializes the pinned upstream tools and compiles them with xcrun clang, exactly as
tests/test_upstream34_layout.py already does; no hardware, EFI, NVRAM or launchd state is touched.
"""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
STAGE = ROOT / "tools/v2_startup_stage.py"
PINNED = "9dd76b604fca5e0125bd3caa5723df0f611ff27f"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class StageTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def stage(self, destination):
        return subprocess.run([sys.executable, "-B", str(STAGE), str(destination), "--allow-dirty"],
                              stdin=subprocess.DEVNULL, capture_output=True, timeout=600)

    def test_package_is_pinned_hashed_and_inert(self):
        destination = self.tmp / "package"
        result = self.stage(destination)
        self.assertEqual(0, result.returncode, result.stderr.decode())
        summary = json.loads(result.stdout)
        self.assertEqual("staged", summary["status"])
        self.assertFalse(summary["installed"])
        self.assertFalse(summary["hardware_actions"])

        manifest = json.loads((destination / "manifest.json").read_text())
        self.assertEqual(PINNED, manifest["upstream_commit"])
        self.assertEqual(34, manifest["upstream_build"])
        self.assertFalse(manifest["installed"])
        self.assertFalse(manifest["hardware_actions"])
        self.assertFalse(manifest["efi_or_nvram_written"])
        self.assertFalse(manifest["launchd_installed"])
        self.assertFalse(manifest["kernel"]["built"])
        self.assertTrue(manifest["kernel"]["sdk_required"])
        self.assertIn("kext-v2-bundle", " ".join(manifest["kernel"]["recipe"]))

        # every hashed file is present and unchanged, and the package carries the expected pieces
        for relative, meta in manifest["files"].items():
            path = destination / relative
            self.assertTrue(path.is_file(), relative)
            self.assertEqual(meta["sha256"], sha(path), relative)
            self.assertEqual(meta["bytes"], path.stat().st_size, relative)
        for relative in ("startup/phx_v2_startup.py", "startup/startup-config.example.json",
                         "startup/test_phx_v2_startup.py", "docs/V2-STARTUP.md",
                         "tools/bin/mesboot", "tools/bin/phxctl", "tools/source/LICENSE",
                         "tools/source/LICENSES/MIT.txt", "tools/source/LICENSES/GPL-2.0-only.txt"):
            self.assertTrue((destination / relative).is_file(), relative)

        rollback = json.loads((destination / "rollback-dry-run.json").read_text())
        self.assertEqual("rollback-dry-run", rollback["status"])
        self.assertEqual([], rollback["rollback"]["changes_by_tool"])
        self.assertFalse(rollback["rollback"]["reboots"])
        self.assertEqual(manifest["rollback_dry_run_sha256"], sha(destination / "rollback-dry-run.json"))

        config = json.loads((destination / "startup/startup-config.example.json").read_text())
        self.assertIsNone(config["expect_build"])          # admits build 34 and build 36 explicitly
        self.assertEqual("explicit", config["hidpi"])
        self.assertTrue(config["claim"])

    def test_never_overwrites_a_previous_package(self):
        destination = self.tmp / "package"
        destination.mkdir()
        result = self.stage(destination)
        self.assertEqual(2, result.returncode)
        self.assertEqual("destination-exists", json.loads(result.stdout)["reason"])


if __name__ == "__main__":
    unittest.main()
