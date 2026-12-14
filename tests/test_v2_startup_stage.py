#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""The staged startup package: pinned tools, protected scripts, one install root, no installation.

The package build materializes the pinned upstream tools and compiles them with xcrun clang, exactly as
tests/test_upstream34_layout.py already does; no hardware, EFI, NVRAM or launchd state is touched.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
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


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


class StageUnitTest(unittest.TestCase):
    """The stage's own contract, without compiling anything."""

    @classmethod
    def setUpClass(cls):
        if str(ROOT / "tools") not in sys.path:
            sys.path.insert(0, str(ROOT / "tools"))
        cls.stage = load("v2_startup_stage_under_test", STAGE)

    def test_both_configurations_validate_in_one_private_root(self):
        trial = self.stage.startup_config(36)
        build34 = self.stage.startup_config(34)
        self.assertEqual(36, trial["expect_build"])
        self.assertEqual(34, build34["expect_build"])
        self.assertEqual(trial["install_root"], build34["install_root"])
        self.assertEqual(self.stage.STARTUP_ROOT, trial["install_root"])
        self.assertEqual(self.stage.STARTUP_ROOT + "/gpu/full.sh", trial["full_sh"])
        self.assertEqual(self.stage.STARTUP_ROOT + "/gpu/phxctl/mesboot", trial["mesboot"])
        self.assertTrue(trial["claim"])
        self.assertEqual("explicit", trial["hidpi"])
        # both are the same audited configuration apart from the admitted build
        self.assertEqual(dict(trial, expect_build=34), build34)

    def test_protected_scripts_carry_the_gate_and_no_shutdown_path(self):
        scripts = self.stage.protected_scripts()
        self.assertEqual({"full.sh", "bringup5.sh"}, set(scripts))
        for name, text in scripts.items():
            for marker in self.stage.STARTUP.PROTECTED_MARKERS:
                self.assertIn(marker, text, name)
            for forbidden in self.stage.STARTUP.FORBIDDEN_SCRIPT_TEXT:
                self.assertNotIn(forbidden, text, name)
            self.assertNotIn("nohup shutdown", text, name)
            self.assertNotIn("killall shutdown", text, name)
        # regenerated from the pinned sources with the audited transform, not copied raw
        self.assertEqual(self.stage.BOOTSTRAP.stage_full(self.stage.SOURCE_FULL.read_text()),
                         scripts["full.sh"])
        self.assertEqual(self.stage.BOOTSTRAP.stage_bringup(self.stage.SOURCE_BRINGUP.read_text()),
                         scripts["bringup5.sh"])
        raw = self.stage.SOURCE_FULL.read_text()
        self.assertIn("nohup shutdown", raw)          # the pinned source still carries the arming code

    def test_install_map_covers_every_installed_file_under_the_root(self):
        mapping = self.stage.install_map()
        root = self.stage.STARTUP_ROOT
        for entry in mapping["files"]:
            self.assertTrue(entry["to"].startswith(root + "/"), entry)
        targets = {entry["to"] for entry in mapping["files"]}
        self.assertIn(root + "/gpu/full.sh", targets)
        self.assertIn(root + "/gpu/bringup5.sh", targets)
        self.assertIn(root + "/gpu/phxctl/mesboot", targets)
        self.assertIn(root + "/startup/startup-config.trial.json", targets)
        self.assertIn(root + "/startup/startup-config.build34.json", targets)
        self.assertIn(root + "/startup/v2_startup_cutover.py", targets)
        self.assertIn(self.stage.JOURNAL_DIR, {m["path"] for m in mapping["layout"]})
        self.assertIn(self.stage.BOOTSTRAP_RESERVATION, {m["path"] for m in mapping["layout"]})
        self.assertEqual("startup/local.phxv2startup.plist.example", mapping["launchd"]["template"])
        self.assertEqual(root + "/startup/startup-config.trial.json", mapping["launchd"]["config"])
        self.assertIn("--pm-ready", mapping["pm_policy"]["gate_command"])
        self.assertIn("--boot-state", mapping["pm_policy"]["gate_command"])
        self.assertIn("state==1 alone", mapping["pm_policy"]["never"])
        self.assertIn("BOTH adopted queues", mapping["pm_policy"]["requires"])
        self.assertIn("file installation", mapping["not_performed_by_package"])
        # The daemon refuses an existing-but-unusable gate path instead of falling back to state==1.
        self.assertIn("unusable", mapping["power_tune"]["what"])
        self.assertIn("absent gate file", mapping["power_tune"]["what"])
        # The PM daemon integration: the gate file names this package's runner and one startup config.
        power = mapping["power_tune"]
        self.assertEqual(root + "/startup/pm-gate.conf", power["gate_file"])
        self.assertEqual(root + "/startup/phx_v2_startup.py", power["gate_tool"])
        self.assertEqual(root + "/startup/startup-config.trial.json", power["gate_config"])
        self.assertEqual(root + "/startup/startup-config.build34.json", power["gate_config_build34"])
        self.assertEqual([power["gate_file"]],
                         [entry["to"] for entry in power["files"] if entry["from"] == "power-tune/pm-gate.conf"])
        gate_text = self.stage.power_tune_gate()
        self.assertIn("PHX_V2_GATE_TOOL=" + root + "/startup/phx_v2_startup.py", gate_text)
        self.assertIn("PHX_V2_GATE_CONFIG=" + root + "/startup/startup-config.trial.json", gate_text)
        # Old (local.phxboot) and new (local.phxv2startup) startup jobs must never run in parallel, and
        # bootout alone is not enough: the old plists are RunAtLoad and their labels are enabled in the
        # persistent override store, so only launchctl disable survives the cold boot.
        cutover = mapping["cutover"]
        self.assertEqual(root + "/startup/v2_startup_cutover.py", cutover["tool"])
        self.assertEqual("startup/test_v2_startup_cutover.py", cutover["test"])
        self.assertEqual("local.phxboot", cutover["old_supervisor"])
        self.assertEqual("local.phxv2startup", cutover["new_label"])
        self.assertIn("build34-startup-admission", cutover["discovery"])
        self.assertIn("RunAtLoad=true", cutover["why_bootout_is_not_enough"])
        self.assertIn("launchctl disable", cutover["isolation"])
        self.assertIn("never calls launchctl bootstrap", cutover["staged_not_bootstrapped"])
        self.assertIn("backup hashes", cutover["backout_success"])
        self.assertIn("do NOT reboot", cutover["prepare_recovery"])
        self.assertIn("rollback --backup", cutover["prepare_recovery"])
        self.assertIn("pm-gate.conf", cutover["gate_backup"])
        self.assertIn("removes the gate", cutover["gate_backup"])
        activation = "\n".join(mapping["activation_order"])
        self.assertIn("v2_startup_cutover.py backup --backup", activation)
        self.assertIn("v2_startup_cutover.py prepare --backup", activation)
        self.assertIn("persistently DISABLE", activation)
        self.assertIn("does not bootstrap a job", activation)
        self.assertIn("verify --backup", activation)
        self.assertIn("--phase prepared", activation)
        self.assertIn("install.sh without --stage", activation)
        self.assertIn("Never bootstrap local.phxv2startup beside", activation)
        self.assertIn("Do NOT install power-tune/pm-gate.conf", activation)
        self.assertIn("restores the old labels, plists, power script/config", activation)
        self.assertIn("OC/Kexts/PhxBringup.kext", activation)
        self.assertIn("961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa", activation)
        self.assertIn("449631D4-A524-375E-8957-D40671EC73DA", activation)
        self.assertIn("dwarfdump --uuid", activation)
        self.assertIn("codesign --verify", activation)
        self.assertIn("BEFORE rebooting", activation)
        rollback = "\n".join(mapping["rollback_order"])
        self.assertIn("v2_startup_cutover.py rollback --backup", rollback)
        self.assertIn("Do NOT run power-tune/uninstall.sh", rollback)
        self.assertIn("deletion is not restoration", rollback)
        self.assertIn("--phase rolledback", rollback)
        self.assertIn("only the original startup labels", rollback)

    def test_launchd_template_uses_the_private_root_and_does_not_claim_the_window(self):
        template = self.stage.launchd_template()
        root = self.stage.STARTUP_ROOT
        self.assertIn(root + "/startup/phx_v2_startup.py", template)
        self.assertIn(root + "/startup/startup-config.trial.json", template)
        self.assertIn("NOT proof of the claim window", template)
        self.assertIn("boot-state 0 and pm-ready 0", template)
        self.assertNotIn("/Users/Shared/gpu/phx", template)
        # The template is a real plist: an XML comment may not contain "--", and plistlib must parse it.
        data = plistlib.loads(template.encode())
        self.assertEqual("local.phxv2startup", data["Label"])
        self.assertEqual(["/usr/bin/python3", root + "/startup/phx_v2_startup.py", "--config",
                          root + "/startup/startup-config.trial.json"], data["ProgramArguments"])
        self.assertIs(data["RunAtLoad"], True)
        self.assertIs(data["LaunchOnlyOnce"], True)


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
        self.assertEqual(36, summary["trial_expect_build"])
        self.assertEqual(34, summary["build34_expect_build"])

        manifest = json.loads((destination / "manifest.json").read_text())
        self.assertEqual(PINNED, manifest["upstream_commit"])
        self.assertEqual(34, manifest["upstream_build"])
        self.assertEqual("/Users/Shared/phx-v2", manifest["install_root"])
        self.assertFalse(manifest["installed"])
        self.assertFalse(manifest["hardware_actions"])
        self.assertFalse(manifest["efi_or_nvram_written"])
        self.assertFalse(manifest["launchd_installed"])
        self.assertFalse(manifest["kernel"]["built"])
        self.assertTrue(manifest["kernel"]["sdk_required"])
        self.assertIn("kext-v2-bundle", " ".join(manifest["kernel"]["recipe"]))
        self.assertEqual({"full.sh", "bringup5.sh"}, set(manifest["protected_scripts"]))
        for record in manifest["protected_scripts"].values():
            self.assertTrue(record["supervision_gate"])
            self.assertFalse(record["shutdown_paths"])

        # every hashed file is present and unchanged, and the package carries the expected pieces
        for relative, meta in manifest["files"].items():
            path = destination / relative
            self.assertTrue(path.is_file(), relative)
            self.assertEqual(meta["sha256"], sha(path), relative)
            self.assertEqual(meta["bytes"], path.stat().st_size, relative)
        for relative in ("startup/phx_v2_startup.py", "startup/v2_startup_cutover.py",
                         "startup/test_v2_startup_cutover.py",
                         "startup/startup-config.trial.json",
                         "startup/startup-config.build34.json", "startup/local.phxv2startup.plist.example",
                         "startup/test_phx_v2_startup.py", "scripts/full.sh", "scripts/bringup5.sh",
                         "power-tune/phx-power-tune.sh", "power-tune/install.sh",
                         "power-tune/uninstall.sh", "power-tune/pm-gate.conf",
                         "power-tune/local.nullarc.phx-power-tune.plist",
                         "power-tune/local.nullarc.phx-power-tune.conf",
                         "power-tune/test_phx_power_tune.py",
                         "install-map.json", "docs/V2-STARTUP.md",
                         "tools/bin/mesboot", "tools/bin/phxctl", "tools/source/LICENSE",
                         "tools/source/LICENSES/MIT.txt", "tools/source/LICENSES/GPL-2.0-only.txt"):
            self.assertTrue((destination / relative).is_file(), relative)

        cutover = manifest["cutover"]
        self.assertEqual("/Users/Shared/phx-v2/startup/v2_startup_cutover.py", cutover["tool"])
        self.assertEqual(sha(destination / "startup/v2_startup_cutover.py"), cutover["tool_sha256"])
        self.assertEqual(sha(destination / "startup/test_v2_startup_cutover.py"), cutover["test_sha256"])
        self.assertEqual("local.phxboot", cutover["old_supervisor"])
        self.assertEqual("local.phxv2startup", cutover["new_label"])
        self.assertIn("RunAtLoad=true", cutover["why_bootout_is_not_enough"])
        self.assertIn("backup hashes", cutover["backout_success"])
        self.assertIn("rollback --backup", cutover["prepare_recovery"])
        self.assertIn("pm-gate.conf", cutover["gate_backup"])

        power = manifest["power_tune"]
        self.assertEqual(sha(destination / "power-tune/phx-power-tune.sh"), power["script_sha256"])
        self.assertEqual(sha(destination / "power-tune/pm-gate.conf"), power["gate_sha256"])
        self.assertEqual("/Users/Shared/phx-v2/startup/pm-gate.conf", power["gate_file"])
        self.assertEqual("/Users/Shared/phx-v2/startup/phx_v2_startup.py", power["gate_tool"])
        self.assertTrue(power["activation_order"])
        self.assertTrue(power["rollback_order"])
        runner = (destination / "power-tune/phx-power-tune.sh").read_text()
        for marker in ("--boot-state", "--pm-ready", "pm-gate.conf", "V2_GATE"):
            self.assertIn(marker, runner)
        gate_text = (destination / "power-tune/pm-gate.conf").read_text()
        self.assertIn("PHX_V2_GATE_TOOL=/Users/Shared/phx-v2/startup/phx_v2_startup.py", gate_text)
        self.assertIn("PHX_V2_GATE_CONFIG=/Users/Shared/phx-v2/startup/startup-config.trial.json", gate_text)

        rollback = json.loads((destination / "rollback-dry-run.json").read_text())
        self.assertEqual("rollback-dry-run", rollback["status"])
        self.assertEqual([], rollback["rollback"]["changes_by_tool"])
        self.assertFalse(rollback["rollback"]["reboots"])
        self.assertEqual(manifest["rollback_dry_run_sha256"], sha(destination / "rollback-dry-run.json"))

        trial = json.loads((destination / "startup/startup-config.trial.json").read_text())
        build34 = json.loads((destination / "startup/startup-config.build34.json").read_text())
        self.assertEqual(36, trial["expect_build"])
        self.assertEqual(34, build34["expect_build"])
        self.assertEqual("/Users/Shared/phx-v2", trial["install_root"])
        self.assertTrue(trial["claim"])
        self.assertEqual("explicit", trial["hidpi"])
        self.assertEqual(sha(destination / "startup/startup-config.trial.json"),
                         manifest["startup_configs"]["trial"]["sha256"])

        mapping = json.loads((destination / "install-map.json").read_text())
        self.assertEqual("/Users/Shared/phx-v2", mapping["install_root"])
        self.assertEqual(sha(destination / "install-map.json"), manifest["install_map_sha256"])
        for entry in mapping["files"]:
            self.assertTrue((destination / entry["from"]).is_file(), entry)
            self.assertTrue(entry["to"].startswith("/Users/Shared/phx-v2/"), entry)
        for entry in mapping["power_tune"]["files"]:
            self.assertTrue((destination / entry["from"]).is_file(), entry)
        for relative in mapping["power_tune"]["kit_files"]:
            self.assertTrue((destination / relative).is_file(), relative)

        for name in ("full.sh", "bringup5.sh"):
            text = (destination / "scripts" / name).read_text()
            self.assertNotIn("killall shutdown", text)
            self.assertNotIn("nohup shutdown", text)
            self.assertIn("PHX34_WATCHDOG_ACK", text)

    def test_never_overwrites_a_previous_package(self):
        destination = self.tmp / "package"
        destination.mkdir()
        result = self.stage(destination)
        self.assertEqual(2, result.returncode)
        self.assertEqual("destination-exists", json.loads(result.stdout)["reason"])


if __name__ == "__main__":
    unittest.main()
