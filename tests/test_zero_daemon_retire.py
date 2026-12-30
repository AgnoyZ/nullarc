import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).parents[1] / "tools/zero_daemon/retire_daemons.py"
DAEMONS = ("local.phxv2startup.plist", "local.nullarc.phx-m2-rearm.plist", "local.nullarc.phx-zerocopy.plist", "local.nullarc.phx-vcn.plist", "local.nullarc.phx-power-tune.plist")
SCRIPTS = ("phx-m2-rearm.sh", "phx-zerocopy.sh", "phx-vcn.sh", "phx-power-tune.sh")
KEXTS = ("PhxBringup.kext", "PhxAccel.kext", "PhxCPPC.kext", "NMTrustList.kext")


def run(*args, ok=True):
    result = subprocess.run([sys.executable, str(TOOL), *map(str, args)], capture_output=True, text=True)
    if (result.returncode == 0) != ok:
        raise AssertionError(result.stderr + result.stdout)
    return result


class Retirement(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.root = self.base / "root"
        self.tx = self.base / "tx"
        for directory in (self.root / "Library/LaunchDaemons", self.root / "Library/Application Support/Nullarc", self.root / "Library/Extensions"):
            directory.mkdir(parents=True)
        for name in DAEMONS:
            self.write(self.root / "Library/LaunchDaemons" / name, name, 0o640)
        for name in SCRIPTS:
            self.write(self.root / "Library/Application Support/Nullarc" / name, name, 0o750)
        for name in KEXTS:
            bundle = self.root / "Library/Extensions" / name
            bundle.mkdir()
            self.write(bundle / "Info.plist", name, 0o644)

    @staticmethod
    def write(path, text, mode):
        path.write_text(text)
        path.chmod(mode)

    def tearDown(self):
        self.tmp.cleanup()

    def fake_launchctl(self):
        script = self.base / "launchctl.py"
        log = self.base / "launchctl.log"
        script.write_text("import pathlib,sys; pathlib.Path(sys.argv[1]).open('a').write(' '.join(sys.argv[2:]) + chr(10))")
        return sys.executable, script, log

    def test_four_flow(self):
        command, script, log = self.fake_launchctl()
        run("preflight", "--root", self.root, "--tx-dir", self.tx)
        run("retire", "--root", self.root, "--tx-dir", self.tx, "--dry-run")
        run("retire", "--root", self.root, "--tx-dir", self.tx, "--apply", "--launchctl-cmd", command, script, log)
        self.assertTrue(all((self.root / "Library/Extensions" / name / "Info.plist").exists() for name in KEXTS))
        self.assertTrue((self.root / "Library/LaunchDaemons" / DAEMONS[0]).exists())
        self.assertEqual(len(log.read_text().splitlines()), 4)
        self.assertFalse(any((self.root / "Library/Application Support/Nullarc").iterdir()))
        run("verify", "--tx-dir", self.tx)
        run("rollback", "--root", self.root, "--tx-dir", self.tx, "--apply")
        self.assertTrue(all((self.root / "Library/LaunchDaemons" / name).exists() for name in DAEMONS[1:]))

    def test_all_five_and_restore_kexts(self):
        shared = self.root / "Users/Shared/phx-v2/state"
        shared.parent.mkdir(parents=True)
        shared.write_text("state")
        firmware = self.root / "Users/Shared/gpu/fw/psp_13_0_4_toc.bin"
        firmware.parent.mkdir(parents=True)
        firmware.write_bytes(b"firmware")
        vcn_firmware = self.root / "Library/Application Support/Nullarc/vcn_4_0_2.bin"
        vcn_firmware.write_bytes(b"vcn")
        run("retire", "--root", self.root, "--tx-dir", self.tx, "--scope", "all-five", "--apply", "--launchctl-cmd", *self.fake_launchctl()[:2], self.fake_launchctl()[2])
        self.assertFalse(shared.parent.exists())
        self.assertTrue(firmware.exists())
        self.assertTrue(vcn_firmware.exists())
        run("rollback", "--root", self.root, "--tx-dir", self.tx, "--scope", "all-five", "--apply", "--restore-kexts")
        self.assertTrue(shared.exists())

    def test_corrupt_backup_preserves_sources_and_resume(self):
        preflight_tx = self.base / "preflight-corrupt"
        preflight = run("preflight", "--root", self.root, "--tx-dir", preflight_tx)
        journal = json.loads(preflight.stdout)
        entries = journal["entries"]
        journal["state"] = "preflight"
        preflight_tx.mkdir(exist_ok=True)
        (preflight_tx / "journal.json").write_text(json.dumps(journal))
        backup = preflight_tx / "backup" / entries[0]["path"]
        backup.parent.mkdir(parents=True)
        backup.write_text("corrupt")
        source_snapshot = {path.name: path.read_bytes() for path in (self.root / "Library/LaunchDaemons").iterdir()}
        run("retire", "--root", self.root, "--tx-dir", preflight_tx, "--apply", "--launchctl-cmd", *self.fake_launchctl()[:2], self.fake_launchctl()[2], ok=False)
        self.assertEqual({path.name: path.read_bytes() for path in (self.root / "Library/LaunchDaemons").iterdir()}, source_snapshot)

        command, script, log = self.fake_launchctl()
        run("retire", "--root", self.root, "--tx-dir", self.tx, "--apply", "--launchctl-cmd", command, script, log)
        journal = json.loads((self.tx / "journal.json").read_text())
        for stopped_state in ("backed_up", "disabled"):
            resume_tx = self.base / stopped_state
            resume_tx.mkdir()
            (resume_tx / "backup").mkdir()
            import shutil
            shutil.copytree(self.tx / "backup", resume_tx / "backup", dirs_exist_ok=True)
            resumed = dict(journal)
            resumed["state"] = stopped_state
            (resume_tx / "journal.json").write_text(json.dumps(resumed))
            if stopped_state == "disabled":
                for entry in resumed["entries"]:
                    if entry["action"] == "retire":
                        target = self.root / entry["path"]
                        if target.is_file():
                            target.unlink()
            run("retire", "--root", self.root, "--tx-dir", resume_tx, "--apply", "--launchctl-cmd", command, script, log)
            self.assertEqual(json.loads((resume_tx / "journal.json").read_text())["state"], "committed")
            run("rollback", "--root", self.root, "--tx-dir", resume_tx, "--apply")
        backup = self.tx / "backup" / journal["entries"][0]["path"]
        backup.write_text("bad")
        run("rollback", "--root", self.root, "--tx-dir", self.tx, "--apply", ok=False)

    def test_live_root_and_missing_optional(self):
        run("retire", "--root", "/", "--tx-dir", self.tx, "--apply", ok=False)
        run("rollback", "--root", "/", "--tx-dir", self.tx, "--apply", ok=False)
        empty = self.base / "empty"
        empty.mkdir()
        run("preflight", "--root", empty, "--tx-dir", self.tx)


if __name__ == "__main__":
    unittest.main()
