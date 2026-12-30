import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/nullarc_recovery_rollback.sh"
INSTALL = ROOT / "tools/install_recovery_rollback_bundle.sh"

class RecoveryRollbackTest(unittest.TestCase):
    def test_scripts_are_posix_and_have_no_python_or_sudo(self):
        for path in (SCRIPT, INSTALL):
            text = path.read_text()
            self.assertNotRegex(text, r"(?i)python|sudo")
            subprocess.run(["/bin/sh", "-n", str(path)], check=True)

    def test_unicode_recovery_restore_and_fail_closed_manifest(self):
        with tempfile.TemporaryDirectory() as td:
            data = Path(td) / "Volumes" / "MACOS - 数据"
            subprocess.run([str(INSTALL), "--root", str(data), "--release", "r1"], check=True)
            rel = data / "Users/Shared/nullarc-rollback/r1"
            backup = rel / "file.bin"
            target = data / "Library/Test/file.bin"
            target.parent.mkdir(parents=True)
            rel.joinpath("rollback-swapped-out").mkdir(exist_ok=True)
            backup.write_bytes(b"backup bytes\n")
            target.write_bytes(b"current bytes\n")
            digest = hashlib.sha256(backup.read_bytes()).hexdigest()
            (rel / "rollback-manifest.tsv").write_text(f"{digest}\tfile.bin\t/Library/Test/file.bin\n")
            env = {"PATH": "/bin:/usr/bin:/sbin:/usr/sbin"}
            entry = data / "Users/Shared/nullarc-rollback/rollback-latest.sh"
            subprocess.run(["/bin/sh", str(entry)], cwd=td, env=env, check=True)
            self.assertEqual(target.read_bytes(), b"backup bytes\n")
            self.assertEqual((rel / "rollback-swapped-out/file.bin").read_bytes(), b"current bytes\n")
            target.write_bytes(b"untouched\n")
            (rel / "rollback-manifest.tsv").write_text("bad row\n")
            self.assertNotEqual(subprocess.run(["/bin/sh", str(entry)], cwd=td, env=env).returncode, 0)
            self.assertEqual(target.read_bytes(), b"untouched\n")

if __name__ == "__main__":
    unittest.main()
