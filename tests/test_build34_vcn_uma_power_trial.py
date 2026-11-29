#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline fake-EFI tests for tools/vcn_uma_power_trial.py."""

import importlib.util
import os
from pathlib import Path
import re
import shutil
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("vcn_uma_power_trial", ROOT / "tools/vcn_uma_power_trial.py")
trial = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trial)


def real_images():
    ctls = sorted((ROOT / "build").glob("uma-control-*-private"))
    cands = sorted((ROOT / "build").glob("uma-vcn-power-candidate-*-private"))
    if not ctls or not cands:
        return None
    ctl = ctls[-1] / "src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup"
    cand = cands[-1] / "src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup"
    return (ctl, cand) if ctl.is_file() and cand.is_file() else None


class VcnUmaPowerTrialTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="nullarc-vcn-uma-trial-"))
        self.efi = self.tmp / "ESP"
        self.kext = self.efi / trial.KEXT
        (self.kext / "Contents/MacOS").mkdir(parents=True)
        (self.kext / "Contents/_CodeSignature").mkdir(parents=True)
        self.images = real_images()
        if self.images:
            self.control, self.candidate = self.images
        else:
            self.control = self.tmp / "ctl"
            self.candidate = self.tmp / "cand"
            self.control.write_bytes(b"uma-control\n" * 64)
            self.candidate.write_bytes(b"uma-vcn-candidate\n" * 64)
        self.saved = (trial.UMA_CONTROL_BINARY, trial.UMA_VCN_CANDIDATE_BINARY, dict(trial.NAMES))
        if not self.images:
            trial.UMA_CONTROL_BINARY = trial.sha(self.control)
            trial.UMA_VCN_CANDIDATE_BINARY = trial.sha(self.candidate)
            trial.NAMES = {
                trial.UMA_CONTROL_BINARY: "UMA+Telemetry control",
                trial.UMA_VCN_CANDIDATE_BINARY: "UMA+Telemetry+VCN-Power candidate",
            }
        shutil.copyfile(self.control, self.kext / trial.EXE)
        shutil.copyfile(ROOT / "src/phxbringup/Info.plist", self.kext / trial.PLIST)
        (self.kext / trial.SEAL).write_bytes(b"seal\n")

    def tearDown(self):
        trial.UMA_CONTROL_BINARY, trial.UMA_VCN_CANDIDATE_BINARY, trial.NAMES = self.saved
        shutil.rmtree(self.tmp)

    def test_install_and_rollback(self):
        self.assertEqual(trial.bundle_state(self.efi)["image"], "UMA+Telemetry control")
        self.assertEqual(trial.cmd_install(self.efi, self.candidate), 0)
        self.assertEqual(trial.bundle_state(self.efi)["image"], "UMA+Telemetry+VCN-Power candidate")
        self.assertIsNotNone(trial.backup_dir(self.efi))
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, self.candidate)
        self.assertEqual(trial.cmd_rollback(self.efi), 0)
        self.assertEqual(trial.bundle_state(self.efi)["image"], "UMA+Telemetry control")

    def test_refuses_unknown_or_wrong_candidate(self):
        wrong = self.tmp / "wrong"
        wrong.write_bytes(b"wrong\n")
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, wrong)
        self.assertIsNone(trial.backup_dir(self.efi))

    def test_subprocess_free_discipline(self):
        source = (ROOT / "tools/vcn_uma_power_trial.py").read_text()
        code = "\n".join(line for line in source.splitlines() if not line.lstrip().startswith("#"))
        for forbidden in ("subprocess", "os.system", "diskutil", "kmutil", "reboot", "shutdown", "IOKit"):
            self.assertNotIn(forbidden, code)
        calls = set(re.findall(r"os\.\w+\(", code))
        self.assertEqual(calls, {
            "os.access(", "os.chmod(", "os.chown(", "os.close(", "os.fdopen(", "os.fsync(",
            "os.geteuid(", "os.open(", "os.replace(", "os.unlink(",
        })


if __name__ == "__main__":
    unittest.main()
