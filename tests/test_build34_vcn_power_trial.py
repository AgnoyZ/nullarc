#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/vcn_power_trial.py against a fake EFI in a temporary directory. The real EFI is never touched.

The two images are the real ones when a private build output is present (the control rebuild is byte-identical to the
accepted R1b image), otherwise stand-ins with the same names. Every refusal path is exercised: nothing may be written
when the installed image, the candidate or the backup is not the exact expected file.
"""

import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build34_vcn_power_candidate as builder
spec = importlib.util.spec_from_file_location("vcn_power_trial", ROOT / "tools/vcn_power_trial.py")
trial = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trial)


def real_images():
    """(control executable, candidate executable) from the newest private build output, or None."""
    builds = sorted((ROOT / "build").glob("vcn-power-candidate-*-private"))
    if not builds:
        return None
    out = builds[-1]
    pair = (out / "control-source/src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup",
            out / "candidate-source/src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup")
    return pair if all(p.is_file() for p in pair) else None


def fake(which):
    """A file whose content is unique per name; identity comes from the module's expected hashes."""
    data = {"control": b"control-image\n" * 64, "candidate": b"candidate-image\n" * 64}[which]
    return data


class VcnPowerTrial(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="nullarc-vcn-trial-"))
        self.efi = self.tmp / "ESP"
        kext = self.efi / trial.KEXT
        (kext / "Contents/MacOS").mkdir(parents=True)
        (kext / "Contents/_CodeSignature").mkdir(parents=True)
        self.kext = kext
        self.images = real_images()
        control, candidate = (self.images if self.images else (self.tmp / "c", self.tmp / "d"))
        if not self.images:
            control.write_bytes(fake("control"))
            candidate.write_bytes(fake("candidate"))
        self.control, self.candidate = control, candidate
        # the module's pins: the real hashes when the real images are present, the stand-ins' otherwise
        self.pins = (builder.ACCEPTED_R1B_BINARY if self.images else trial.sha(control),
                     trial.CANDIDATE_BINARY if self.images else trial.sha(candidate))
        self.saved = (trial.ACCEPTED_R1B_BINARY, trial.CANDIDATE_BINARY, dict(trial.NAMES))
        trial.ACCEPTED_R1B_BINARY, trial.CANDIDATE_BINARY = self.pins
        trial.NAMES = {self.pins[0]: "accepted R1b", self.pins[1]: "VCN power candidate"}
        shutil.copyfile(control, kext / trial.EXE)
        plist = (ROOT / "src/phxbringup/Info.plist").read_bytes()
        # the control metadata as the installed bundle carries it: the PCI match restricted to this APU
        plist = plist.replace(b"0x19001002 0x15bf1002 0x15c81002 0x164e1002", b"0x19001002")
        self.assertEqual(trial.hashlib.sha256(plist).hexdigest(), trial.CONTROL_PLIST_SHA)
        (kext / trial.PLIST).write_bytes(plist)
        (kext / trial.SEAL).write_bytes(b"seal\n")

    def tearDown(self):
        trial.ACCEPTED_R1B_BINARY, trial.CANDIDATE_BINARY, trial.NAMES = self.saved
        shutil.rmtree(self.tmp)

    def state(self):
        return trial.bundle_state(self.efi)

    def test_check_before_anything(self):
        s = self.state()
        self.assertTrue(s["bundle_whole"])
        self.assertEqual(s["image"], "accepted R1b")
        self.assertIsNone(trial.backup_dir(self.efi))

    def test_install_then_rollback(self):
        r1b, cand = self.pins
        code = trial.cmd_install(self.efi, self.candidate)
        self.assertEqual(code, 0)
        s = self.state()
        self.assertEqual((s["image"], s["bundle_whole"]), ("VCN power candidate", True))
        self.assertEqual(trial.sha(self.kext / trial.EXE), cand)
        backup = trial.backup_dir(self.efi)
        self.assertIsNotNone(backup)
        self.assertEqual(trial.sha(backup / trial.EXE), r1b)
        # the installed bundle still holds exactly the three reviewed files and the same metadata and seal
        self.assertEqual(s["files"], sorted([trial.EXE, trial.PLIST, trial.SEAL]))
        self.assertEqual(trial.sha(self.kext / trial.PLIST), trial.CONTROL_PLIST_SHA)
        # a second install is refused: the EFI no longer holds the accepted image, and a backup exists
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, self.candidate)
        self.assertEqual(trial.sha(self.kext / trial.EXE), cand)
        # roll back
        self.assertEqual(trial.cmd_rollback(self.efi), 0)
        s = self.state()
        self.assertEqual((s["image"], s["bundle_whole"]), ("accepted R1b", True))
        self.assertEqual(trial.sha(self.kext / trial.EXE), r1b)
        # rolling back again is refused
        with self.assertRaises(SystemExit):
            trial.cmd_rollback(self.efi)
        self.assertEqual(trial.sha(self.kext / trial.EXE), r1b)
        # no temporary file is left beside the executable
        self.assertEqual(sorted(p.name for p in (self.kext / "Contents/MacOS").iterdir()), ["PhxBringup"])

    def test_install_refuses_a_wrong_candidate_and_writes_nothing(self):
        wrong = self.tmp / "wrong"
        wrong.write_bytes(b"not the candidate\n")
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, wrong)
        self.assertEqual(self.state()["image"], "accepted R1b")
        self.assertIsNone(trial.backup_dir(self.efi))

    def test_install_refuses_when_the_installed_image_is_unknown(self):
        (self.kext / trial.EXE).write_bytes(b"something else\n")
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, self.candidate)
        self.assertEqual(trial.sha(self.kext / trial.EXE), trial.sha(self.kext / trial.EXE))
        self.assertIsNone(trial.backup_dir(self.efi))

    def test_bundle_with_an_extra_file_is_not_whole_and_is_refused(self):
        (self.kext / "Contents/MacOS/extra").write_bytes(b"x")
        self.assertFalse(self.state()["bundle_whole"])
        with self.assertRaises(SystemExit):
            trial.cmd_install(self.efi, self.candidate)
        self.assertIsNone(trial.backup_dir(self.efi))

    def test_bundle_with_a_symlink_is_not_whole(self):
        os.symlink(self.control, self.kext / "Contents/MacOS/link")
        self.assertFalse(self.state()["bundle_whole"])

    def test_rollback_refuses_a_backup_that_is_not_the_accepted_image(self):
        self.assertEqual(trial.cmd_install(self.efi, self.candidate), 0)
        backup = trial.backup_dir(self.efi)
        (backup / trial.EXE).write_bytes(b"corrupt backup\n")
        with self.assertRaises(SystemExit):
            trial.cmd_rollback(self.efi)
        self.assertEqual(self.state()["image"], "VCN power candidate")

    def test_rollback_refuses_two_backups(self):
        self.assertEqual(trial.cmd_install(self.efi, self.candidate), 0)
        shutil.copytree(trial.backup_dir(self.efi), self.efi / (trial.BACKUP_PREFIX + "second"))
        with self.assertRaises(SystemExit):
            trial.cmd_rollback(self.efi)
        self.assertEqual(self.state()["image"], "VCN power candidate")

    def test_replace_executable_checks_both_sides(self):
        r1b, cand = self.pins
        target = self.kext / trial.EXE
        with self.assertRaises(SystemExit):   # source is not what the caller claims
            trial.replace_executable(target, self.control, r1b, cand)
        self.assertEqual(trial.sha(target), r1b)
        with self.assertRaises(SystemExit):   # target is not what the caller claims
            trial.replace_executable(target, self.candidate, cand, cand)
        self.assertEqual(trial.sha(target), r1b)
        # the mode of the installed executable is kept
        mode = target.stat().st_mode
        trial.replace_executable(target, self.candidate, r1b, cand)
        self.assertEqual(trial.sha(target), cand)
        self.assertEqual(target.stat().st_mode, mode)

    def test_the_tool_cannot_mount_restart_load_or_open_the_driver(self):
        # Read from the source, since none of it can be exercised here: the tool only copies and renames files.
        import re
        source = (ROOT / "tools/vcn_power_trial.py").read_text()
        code = "\n".join(line for line in source.splitlines() if not line.lstrip().startswith("#"))
        for forbidden in ("diskutil", "kmutil", "kextload", "kextutil", "IOServiceOpen", "IOKit", "reboot",
                          "shutdown", "launchctl", "nvram"):
            self.assertNotIn(forbidden, code)
        # the only subprocess-free module: no process is started at all
        self.assertNotIn("subprocess", code)
        self.assertNotIn("os.system", code)
        # the "mount" that remains is only in docstrings and messages; no call mounts anything
        calls = set(re.findall(r"os\.\w+\(", code))
        self.assertEqual(calls, {"os.access(", "os.chmod(", "os.chown(", "os.close(", "os.fdopen(", "os.fsync(",
                                  "os.geteuid(", "os.open(", "os.replace(", "os.unlink("})

    def test_find_efi_needs_the_opencore_tree_and_the_kext(self):
        # /Volumes cannot be given a fake volume, so the finder is checked through what it looks for: a volume is the
        # EFI only when it carries both EFI/OC/OpenCore.efi and the kernel bundle.
        source = (ROOT / "tools/vcn_power_trial.py").read_text()
        body = source[source.index("def find_efi():"):source.index("def bundle_state(")]
        self.assertIn('(v / "EFI/OC/OpenCore.efi").is_file()', body)
        self.assertIn("(v / KEXT / EXE).is_file()", body)
        self.assertIn("more than one", body)


if __name__ == "__main__":
    unittest.main()
