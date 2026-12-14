"""The offline startup cutover: two boots, a fake launchctl and the owner's original config restored.

The test builds a temporary root that looks like the live machine (the old supervisor, the guardian
helper that shares its private runner, and the installed power-tune daemon), stages a delivery package
with the repository's own stage tool, and runs the real cutover tool against it. Nothing reaches the
host's launchd, /Library or sysctls.
"""
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools/v2_startup_cutover.py"
KIT = ROOT / "tools/phx-power-tune"
SUPERVISOR = "local.phxboot"
GUARDIAN = "local.nullarc.build34-startup-admission"
NEW = "local.phxv2startup"
POWER = "local.nullarc.phx-power-tune"
OLD_SCRIPT = "#!/bin/bash\n# OLD DAEMON\n"
OLD_CONFIG = "PM_GFX_MAX=1200\n"

FAKE = r"""
import json, os, plistlib, sys
from pathlib import Path
base = Path(os.environ['FAKE_LAUNCHD'])
state_path = base / 'state.json'
state = json.loads(state_path.read_text())
args = sys.argv[1:]
with (base / 'calls').open('a') as log:
    log.write(' '.join(args) + '\n')


def save():
    state_path.write_text(json.dumps(state))


if args == ['print-disabled', 'system']:
    for label, disabled in sorted(state['disabled'].items()):
        print('\t\t"%s" => %s' % (label, 'disabled' if disabled else 'enabled'))
    sys.exit(0)
if len(args) == 2 and args[0] in ('disable', 'enable') and args[1].startswith('system/'):
    state['disabled'][args[1][len('system/'):]] = (args[0] == 'disable')
    save()
    sys.exit(0)
if len(args) == 2 and args[0] == 'bootout' and args[1].startswith('system/'):
    label = args[1][len('system/'):]
    if label in state['loaded']:
        state['loaded'].remove(label)
    save()
    sys.exit(0)
if len(args) == 2 and args[0] == 'print' and args[1].startswith('system/'):
    sys.exit(0 if args[1][len('system/'):] in state['loaded'] else 113)
if args and args[0] == 'bootstrap' and len(args) == 3:
    data = plistlib.loads(Path(args[2]).read_bytes())
    state['loaded'].append(data['Label'])
    save()
    sys.exit(0)
sys.stderr.write('fake launchctl: unexpected %r\n' % (args,))
sys.exit(2)
"""


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


class Fixture:
    def __init__(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.root = self.base / "root"
        self.launchd = self.root / "Library/LaunchDaemons"
        self.launchd.mkdir(parents=True)
        self.runner = "/private/var/db/nullarc-build34-hidpi-trial/owner-startup-private.py"
        self.script = self.root / "Library/Application Support/Nullarc/phx-power-tune.sh"
        self.conf = self.root / "Library/Preferences" / (POWER + ".conf")
        self.script.parent.mkdir(parents=True)
        self.conf.parent.mkdir(parents=True)
        self.script.write_text(OLD_SCRIPT)
        self.conf.write_text(OLD_CONFIG)
        self.write_job(SUPERVISOR, [sys.executable, "-B", "-I", self.runner, "startup"],
                       RunAtLoad=True, LaunchOnlyOnce=True)
        self.write_job(GUARDIAN, [sys.executable, "-B", "-I", self.runner, "guardian"],
                       RunAtLoad=True, LaunchOnlyOnce=True, UserName="root")
        self.write_job(POWER, ["/bin/bash", str(self.script)], RunAtLoad=True, KeepAlive=False)

        self.fake = self.base / "fake"
        self.fake.mkdir()
        launchctl = self.fake / "launchctl"
        launchctl.write_text("#!" + sys.executable + "\n" + FAKE)
        launchctl.chmod(0o755)
        self.state_dir = self.base / "launchd-state"
        self.state_dir.mkdir()
        self.state = {"disabled": {SUPERVISOR: False, GUARDIAN: False, POWER: False},
                      "loaded": [SUPERVISOR, POWER]}
        (self.state_dir / "state.json").write_text(json.dumps(self.state))
        (self.state_dir / "calls").write_text("")

        private = self.root / "Users/Shared/phx-v2/startup"
        private.mkdir(parents=True)
        tool = private / "phx_v2_startup.py"
        tool.write_text("#!/usr/bin/env python3\n")
        tool.chmod(0o755)
        config = private / "startup-config.trial.json"
        config.write_text("{}\n")
        self.gate = private / "pm-gate.conf"
        self.old_gate = "PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n" % (tool, config)
        self.gate.write_text(self.old_gate)

        stage = load("v2_startup_stage_under_test", ROOT / "tools/v2_startup_stage.py")
        self.package = self.base / "package"
        (self.package / "power-tune").mkdir(parents=True)
        for name in stage.POWER_TUNE_FILES:
            shutil.copy2(KIT / name, self.package / "power-tune" / name)
        (self.package / "power-tune/pm-gate.conf").write_text(stage.power_tune_gate())
        (self.package / "startup").mkdir()
        (self.package / "startup/local.phxv2startup.plist.example").write_text(
            stage.launchd_template())
        (self.package / "install-map.json").write_text(json.dumps(stage.install_map()))

    def close(self):
        self.tmp.cleanup()

    def write_job(self, label, program, **extra):
        data = dict(Label=label, ProgramArguments=program, **extra)
        (self.launchd / (label + ".plist")).write_bytes(plistlib.dumps(data))
        return data

    def cutover(self, *args):
        return subprocess.run([sys.executable, "-B", str(TOOL), "--root", str(self.root),
                               "--launchctl", str(self.fake / "launchctl")] + list(args),
                              capture_output=True, text=True, timeout=90,
                              env=dict(os.environ, FAKE_LAUNCHD=str(self.state_dir)))

    def output(self, *args):
        result = self.cutover(*args)
        if result.returncode:
            raise AssertionError("%s failed (%d): %s%s"
                                 % (" ".join(args), result.returncode, result.stdout, result.stderr))
        return json.loads(result.stdout)

    def launchd_state(self):
        return json.loads((self.state_dir / "state.json").read_text())

    def calls(self):
        return (self.state_dir / "calls").read_text().splitlines()

    def boot(self):
        """A cold boot: every enabled RunAtLoad job starts once; the domain starts empty."""
        state = self.launchd_state()
        started = []
        for path in sorted(self.launchd.glob("*.plist")):
            data = plistlib.loads(path.read_bytes())
            if data.get("RunAtLoad") and not state["disabled"].get(data["Label"], False):
                started.append(data["Label"])
        state["loaded"] = []          # LaunchOnlyOnce jobs run and exit; nothing stays loaded
        (self.state_dir / "state.json").write_text(json.dumps(state))
        return started


class CutoverTest(unittest.TestCase):
    def setUp(self):
        self.f = Fixture()
        self.backup = self.f.base / "backup"

    def tearDown(self):
        self.f.close()

    def prepared(self):
        self.f.output("backup", "--backup", str(self.backup))
        return self.f.output("prepare", "--backup", str(self.backup), "--package", str(self.f.package))

    def test_inspect_finds_the_guardian_that_shares_the_supervisor_runner(self):
        report = self.f.output("inspect")
        self.assertEqual(report["old_runner"], self.f.runner)
        self.assertEqual(report["old_labels"], [SUPERVISOR, GUARDIAN])
        self.assertTrue(report["labels"][SUPERVISOR]["enabled"])
        self.assertTrue(report["labels"][SUPERVISOR]["loaded"])
        self.assertTrue(report["labels"][GUARDIAN]["enabled"])
        self.assertTrue(report["labels"][POWER]["enabled"])

    def test_prepare_isolates_the_old_labels_and_stages_the_new_ones_to_the_next_boot(self):
        receipt = self.prepared()
        self.assertEqual(receipt["status"], "prepared")
        self.assertTrue(receipt["staged_not_bootstrapped"])
        self.assertFalse(receipt["gpu_or_sysctl_action"])
        state = self.f.launchd_state()
        self.assertTrue(state["disabled"][SUPERVISOR])
        self.assertTrue(state["disabled"][GUARDIAN])
        self.assertFalse(state["disabled"][NEW])
        self.assertFalse(state["disabled"][POWER])
        self.assertEqual(state["loaded"], [], "prepare must leave the current domain empty")
        self.assertFalse(any(call.startswith("bootstrap") for call in self.f.calls()),
                         "prepare must not bootstrap any job")
        self.assertNotIn("local.phxboot", state["loaded"])

        # The staged files exist, the owner's config is untouched, the new script and gate are current.
        self.assertTrue((self.f.launchd / (NEW + ".plist")).is_file())
        self.assertEqual(self.f.conf.read_text(), OLD_CONFIG)
        self.assertEqual(self.f.script.read_text(), (KIT / "phx-power-tune.sh").read_text())
        self.assertNotEqual(self.f.gate.read_text(), self.f.old_gate)
        self.assertIn("PHX_V2_GATE_TOOL=", self.f.gate.read_text())

        boot = self.f.boot()
        self.assertIn(NEW, boot)
        self.assertIn(POWER, boot)
        self.assertNotIn(SUPERVISOR, boot)
        self.assertNotIn(GUARDIAN, boot)
        self.assertEqual(self.f.output("verify", "--backup", str(self.backup), "--phase",
                                       "prepared")["ok"], True)

    def test_rollback_restores_the_owner_config_and_old_enable_states_before_the_next_boot(self):
        self.prepared()
        receipt = self.f.output("rollback", "--backup", str(self.backup))
        self.assertEqual(receipt["status"], "rolled-back")
        self.assertFalse(receipt["pm_config_deleted"])
        state = self.f.launchd_state()
        self.assertTrue(state["disabled"][NEW])
        # The power-tune daemon predates the v2 trial: rollback restores its own enabled state, it is
        # not left isolated like the new startup job.
        self.assertFalse(state["disabled"][POWER])
        self.assertEqual(receipt["power_tune_state"], "enabled")
        self.assertFalse(state["disabled"][SUPERVISOR])
        self.assertFalse(state["disabled"][GUARDIAN])
        self.assertEqual(state["loaded"], [])
        self.assertFalse((self.f.launchd / (NEW + ".plist")).exists())
        self.assertEqual(self.f.script.read_text(), OLD_SCRIPT)
        self.assertEqual(self.f.conf.read_text(), OLD_CONFIG)
        self.assertEqual(self.f.gate.read_text(), self.f.old_gate)
        self.assertEqual(self.f.output("verify", "--backup", str(self.backup), "--phase",
                                       "rolledback")["ok"], True)

        boot = self.f.boot()
        self.assertIn(SUPERVISOR, boot)
        self.assertIn(GUARDIAN, boot)
        self.assertIn(POWER, boot)
        self.assertNotIn(NEW, boot)

    def test_rollback_removes_only_the_files_that_were_absent_at_backup(self):
        for path in (self.f.script, self.f.conf, self.f.gate, self.f.launchd / (POWER + ".plist")):
            path.unlink()
        self.prepared()
        self.assertTrue(self.f.conf.is_file())      # prepare installed the default config
        self.assertTrue(self.f.gate.is_file())      # ... and the package's gate file
        self.f.output("rollback", "--backup", str(self.backup))
        self.assertFalse(self.f.script.exists())
        self.assertFalse(self.f.conf.exists())
        self.assertFalse(self.f.gate.exists())
        self.assertFalse((self.f.launchd / (POWER + ".plist")).exists())
        self.assertTrue(self.f.output("verify", "--backup", str(self.backup), "--phase",
                                      "rolledback")["ok"])

    def test_prepare_refuses_without_a_backup_or_over_a_changed_live_set(self):
        result = self.f.cutover("prepare", "--backup", str(self.backup), "--package",
                                str(self.f.package))
        self.assertEqual(result.returncode, 2)
        self.assertIn("no backup manifest", result.stdout)
        self.f.output("backup", "--backup", str(self.backup))
        self.f.write_job(GUARDIAN, [sys.executable, "-B", "-I", "/somewhere/else.py", "guardian"],
                         RunAtLoad=True, LaunchOnlyOnce=True)
        result = self.f.cutover("prepare", "--backup", str(self.backup), "--package",
                                str(self.f.package))
        self.assertEqual(result.returncode, 2)
        self.assertIn("changed since the backup", result.stdout)

    def test_verify_reports_a_config_that_was_not_restored(self):
        self.prepared()
        self.f.output("rollback", "--backup", str(self.backup))
        self.f.conf.write_text("PM_GFX_MAX=999\n")
        result = self.f.cutover("verify", "--backup", str(self.backup), "--phase", "rolledback")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertFalse(report["ok"])
        bad = [check["name"] for check in report["criteria"] if not check["ok"]]
        self.assertTrue(any(name.endswith(POWER + ".conf") for name in bad), bad)


if __name__ == "__main__":
    unittest.main(verbosity=2)
