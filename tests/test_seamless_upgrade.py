#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item #82: offline acceptance tests for the seamless upgrade engine.

Everything is fake-rooted: temporary roots, recording tool mocks through the
documented ``*_BIN``/``PHX_*`` environment hooks, and no live system paths are
touched.  Coverage:

* controlled single-reboot KextPolicy CDHash sync (approved rows only,
  parameterised SQL, never inserts/approves, graceful read-only/schema warn);
* nvrm610.conf marked user settings with strict shell-injection filtering and
  inode/hardlink preservation;
* app-profiles.conf preservation + transaction snapshot;
* shader cache safety validation, stash/restore and clean fallback;
* atomic install.lock stale recovery, restore-incomplete refusal and unsafe
  backup rejection;
* bootguard stabilization / crash-loop detection and lastgood bounded
  rollback, self-cleanup and no self-bootout;
* OTA prepare/finish/cancel/status: simulated macOS wipe recovery, trust and
  AuxKC rebuild preserving third-party kexts, boot-args digest check/sync,
  14-day stale cancel, 3-try bound, dry-run and read-only status.
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
sys.path.insert(0, str(TESTS))
sys.path.insert(0, str(ROOT / "tools/installer"))

import test_nullarc_installer as base  # noqa: E402
import test_installer_v040 as v040  # noqa: E402

from nullarc_lib import kext_policy  # noqa: E402
from nullarc_lib import manifest as manifest_mod  # noqa: E402
from nullarc_lib import model  # noqa: E402
from nullarc_lib import ota  # noqa: E402
from nullarc_lib import upgrade_guard as guard  # noqa: E402

CTL = ROOT / "tools/installer/nullarc_ctl.py"
LAUNCHD = ROOT / "tools/launchd"

EXTRA_MOCK = r'''#!/usr/bin/env python3
import json, os, sys, time

TOOL = os.path.basename(sys.argv[0])
if TOOL.startswith("extra-"):
    TOOL = TOOL[len("extra-"):]
ARGS = sys.argv[1:]
STATE = os.environ["MOCK_STATE"]
os.makedirs(STATE, exist_ok=True)
with open(os.path.join(STATE, "calls.jsonl"), "a", encoding="utf-8") as fh:
    fh.write(json.dumps({"tool": TOOL, "argv": ARGS}) + "\n")

if TOOL == "sw_vers":
    if "-productVersion" in ARGS:
        print(os.environ.get("MOCK_OS_VERSION", "26.7.2"))
    elif "-buildVersion" in ARGS:
        print(os.environ.get("MOCK_OS_BUILD", "25G1000"))
    else:
        print("ProductName:\tmacOS")
        print("ProductVersion:\t" + os.environ.get("MOCK_OS_VERSION", "26.7.2"))
        print("BuildVersion:\t" + os.environ.get("MOCK_OS_BUILD", "25G1000"))
    sys.exit(0)

if TOOL == "nvram":
    if ARGS == ["boot-args"]:
        if os.environ.get("MOCK_NVRAM_FAIL") == "1":
            sys.stderr.write("nvram: not found\n")
            sys.exit(1)
        print("boot-args\t" + os.environ.get("MOCK_BOOT_ARGS", "phxdebug=1 -v"))
    sys.exit(0)

if TOOL == "diskutil":
    if ARGS and ARGS[0] == "info":
        if os.environ.get("MOCK_DISKUTIL_FAIL") == "1":
            sys.stderr.write("Could not find disk\n")
            sys.exit(1)
        print("   Device Identifier:         disk0s1")
        print("   Disk / Partition UUID:     %s" % os.environ.get("MOCK_EFI_UUID", "EFI-UUID-1234"))
        print("   Volume Name:               EFI")
    elif ARGS and ARGS[0] == "mount":
        print("/Volumes/EFI")
    sys.exit(0)

if TOOL == "sysctl":
    if ARGS and ARGS[0] == "-n" and len(ARGS) > 1:
        key = ARGS[1]
        if key == "kern.bootsessionuuid":
            print(os.environ.get("MOCK_BOOT_UUID", "BOOT-TEST"))
        elif key == "kern.boottime":
            print("{ sec = %s, usec = 0 }" % os.environ.get("MOCK_BOOT_EPOCH", "1"))
        elif key.startswith("debug."):
            env_key = "MOCK_" + key.upper().replace(".", "_")
            print(os.environ.get(env_key, "0"))
        else:
            print("0")
    sys.exit(0)

if TOOL == "shutdown":
    log = os.environ.get("MOCK_SHUTDOWN_LOG")
    if log:
        with open(log, "a", encoding="utf-8") as fh:
            fh.write(" ".join(ARGS) + "\n")
    sys.exit(0)

if TOOL == "pgrep":
    print(os.environ.get("MOCK_PGREP_PID", "4242"))
    sys.exit(0)

sys.exit(0)
'''

EXTRA_TOOLS = ("sw_vers", "nvram", "diskutil", "sysctl", "shutdown", "pgrep")


class SeamlessEnv(v040.V040Env):
    """V040 fake root plus the extra read-only/system tool mocks."""

    def __init__(self, base_dir: Path):
        super().__init__(base_dir)
        self.extra_mock = self.bin / "extra_mock.py"
        self.extra_mock.write_text(EXTRA_MOCK)
        self.extra_mock.chmod(0o755)
        for name in EXTRA_TOOLS:
            link = self.bin / ("extra-" + name)
            os.symlink(self.extra_mock, link)
        self.env.update({
            "SW_VERS_BIN": str(self.bin / "extra-sw_vers"),
            "NVRAM_BIN": str(self.bin / "extra-nvram"),
            "DISKUTIL_BIN": str(self.bin / "extra-diskutil"),
            "SYSCTL_BIN": str(self.bin / "extra-sysctl"),
            "SHUTDOWN_BIN": str(self.bin / "extra-shutdown"),
            "PGREP_BIN": str(self.bin / "extra-pgrep"),
            "MOCK_OS_VERSION": "26.7.2",
            "MOCK_OS_BUILD": "25G1000",
            "MOCK_EFI_UUID": "EFI-UUID-1234",
            "MOCK_BOOT_ARGS": "phxdebug=1 -v",
            "MOCK_BOOT_UUID": "BOOT-TEST",
        })

    def install_ok(self, command: str = "install", extra: dict | None = None,
                   args: tuple[str, ...] = (), components: str | None = None):
        cmd = [command, "--root", str(self.root), "--stage-dir", str(self.stage),
               "--efi-mount", str(self.root / "Volumes/EFI")]
        if components is not None:
            cmd += ["--component", components]
        elif command == "install":
            cmd += ["--component", "all"]
        res = self.run(*(cmd + list(args)), extra=extra)
        if res.returncode != 0:
            raise AssertionError(res.stdout + res.stderr)
        return res

    def prepare_v040(self) -> str:
        plugin_cdhash = v040.add_macho_plugin(self, seed=11)
        v040.add_nmtrust(self)
        v040.add_apple_hda(self)
        return plugin_cdhash

    def pending_path(self) -> Path:
        return self.root / "private/var/db/nullarc-installer/ota-pending.json"

    def finished_path(self) -> Path:
        return self.root / "private/var/db/nullarc-installer/ota-finished.json"

    def plist_path(self) -> Path:
        return self.root / "Library/LaunchDaemons/local.nullarc.ota-finish.plist"

    def script_path(self) -> Path:
        return self.root / "Library/Application Support/NullArc/phx-ota-finish.sh"

    def state_dir(self) -> Path:
        return self.root / "private/var/db/nullarc-installer"


def digest(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def make_sqlite_kextpolicy(root: Path) -> Path:
    path = root / "var/db/SystemPolicyConfiguration/KextPolicy"
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        path.unlink()
    conn = sqlite3.connect(str(path))
    conn.executescript("""
        CREATE TABLE kext_policy (
            team_id TEXT, bundle_id TEXT, allowed INTEGER, idx INTEGER
        );
        CREATE TABLE kext_load_history_v3 (
            bundle_id TEXT, team_id TEXT, cdhash TEXT, path TEXT, created TEXT
        );
        INSERT INTO kext_policy(team_id, bundle_id, allowed)
            VALUES ('', 'com.luuumi.PhxAccel', 1);
        INSERT INTO kext_policy(team_id, bundle_id, allowed)
            VALUES ('', 'com.nullarc.NMTrust', 0);
        INSERT INTO kext_policy(team_id, bundle_id, allowed)
            VALUES ('TEAM123456', 'com.nullarc.NMTrustList', 1);
        INSERT INTO kext_policy(team_id, bundle_id, allowed)
            VALUES ('', 'com.nullarc.NMTrustList', 1);
        INSERT INTO kext_load_history_v3(bundle_id, team_id, cdhash, path, created)
            VALUES ('com.luuumi.PhxAccel', '', 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '/x', 'now');
        INSERT INTO kext_load_history_v3(bundle_id, team_id, cdhash, path, created)
            VALUES ('com.luuumi.PhxAccel', 'TEAM123456', 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', '/y', 'now');
        INSERT INTO kext_load_history_v3(bundle_id, team_id, cdhash, path, created)
            VALUES ('com.nullarc.NMTrust', '', 'cccccccccccccccccccccccccccccccccccccccc', '/z', 'now');
        INSERT INTO kext_load_history_v3(bundle_id, team_id, cdhash, path, created)
            VALUES ('com.nullarc.NMTrustList', '', 'dddddddddddddddddddddddddddddddddddddddd', '/w', 'now');
    """)
    conn.commit()
    conn.close()
    os.chmod(path, 0o600)
    return path


# --------------------------------------------------------------------------- #
# KextPolicy
# --------------------------------------------------------------------------- #

class KextPolicyTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.env = SeamlessEnv(self.base)
        self.root = self.env.root
        self.db = make_sqlite_kextpolicy(self.root)

    def tearDown(self):
        self._tmp.cleanup()

    def runner(self):
        return model.Runner(str(self.root), env=self.env.env)

    def _rows(self, sql, params=()):
        conn = sqlite3.connect(str(self.db))
        try:
            return conn.execute(sql, params).fetchall()
        finally:
            conn.close()

    def test_sync_updates_only_approved_empty_team_history(self):
        targets = [
            {"bundle_id": "com.luuumi.PhxAccel",
             "cdhash": "1111111111111111111111111111111111111111"},
            {"bundle_id": "com.nullarc.NMTrust",
             "cdhash": "2222222222222222222222222222222222222222"},
            {"bundle_id": "com.nullarc.NMTrustList",
             "cdhash": "3333333333333333333333333333333333333333"},
        ]
        report = kext_policy.sync(str(self.root), self.runner(), targets=targets)
        self.assertEqual(report["status"], "synced", report)
        updated = {row["bundle_id"]: row for row in report["updated"]}
        self.assertIn("com.luuumi.PhxAccel", updated)
        self.assertIn("com.nullarc.NMTrustList", updated)
        self.assertNotIn("com.nullarc.NMTrust", updated)
        self.assertTrue(any(row["bundle_id"] == "com.nullarc.NMTrust" for row in report["skipped"]))
        self.assertEqual(
            self._rows("SELECT cdhash FROM kext_load_history_v3 "
                       "WHERE bundle_id=? AND team_id=''", ("com.luuumi.PhxAccel",)),
            [("1111111111111111111111111111111111111111",)])
        # A history row carrying a non-empty team_id was not touched.
        self.assertEqual(
            self._rows("SELECT cdhash FROM kext_load_history_v3 "
                       "WHERE bundle_id=? AND team_id='TEAM123456'", ("com.luuumi.PhxAccel",)),
            [("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",)])
        # Unapproved bundle was not approved or inserted.
        self.assertEqual(
            self._rows("SELECT cdhash FROM kext_load_history_v3 WHERE bundle_id=?",
                       ("com.nullarc.NMTrust",)),
            [("cccccccccccccccccccccccccccccccccccccccc",)])
        self.assertEqual(
            self._rows("SELECT allowed FROM kext_policy WHERE bundle_id=?",
                       ("com.nullarc.NMTrust",)), [(0,)])
        self.assertEqual(
            self._rows("SELECT cdhash FROM kext_load_history_v3 "
                       "WHERE bundle_id=? AND team_id=''", ("com.nullarc.NMTrustList",)),
            [("3333333333333333333333333333333333333333",)])

    def test_invalid_inputs_are_skipped_and_sql_is_parameterised(self):
        bad = [
            {"bundle_id": "com.luuumi.PhxAccel'; DROP TABLE kext_policy;--",
             "cdhash": "4444444444444444444444444444444444444444"},
            {"bundle_id": "com.luuumi.PhxAccel", "cdhash": "not-a-cdhash"},
            {"bundle_id": "com.example.NotNullarc",
             "cdhash": "5555555555555555555555555555555555555555"},
        ]
        report = kext_policy.sync(str(self.root), self.runner(), targets=bad)
        self.assertEqual(report["status"], "no-targets")
        self.assertEqual(len(report["skipped"]), 3)
        # The kext_policy table still exists and no approval row was added.
        self.assertEqual(
            self._rows("SELECT count(*) FROM kext_policy"), [(4,)])
        self.assertEqual(
            self._rows("SELECT cdhash FROM kext_load_history_v3 "
                       "WHERE bundle_id=? AND team_id=''", ("com.luuumi.PhxAccel",)),
            [("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",)])

    def test_dry_run_does_not_write(self):
        targets = [{"bundle_id": "com.luuumi.PhxAccel",
                    "cdhash": "6666666666666666666666666666666666666666"}]
        before = self.db.read_bytes()
        report = kext_policy.sync(str(self.root), self.runner(), dry_run=True,
                                  targets=targets)
        self.assertEqual(report["status"], "dry-run")
        self.assertEqual(report["updated"][0]["action"], "would-update")
        self.assertEqual(before, self.db.read_bytes())

    def test_schema_mismatch_and_readonly_are_graceful_warnings(self):
        targets = [{"bundle_id": "com.luuumi.PhxAccel",
                    "cdhash": "7777777777777777777777777777777777777777"}]
        # Schema mismatch.
        bad = self.root / "bad.sqlite"
        conn = sqlite3.connect(str(bad))
        conn.execute("CREATE TABLE unrelated(x INTEGER)")
        conn.commit()
        conn.close()
        bad_path = self.root / "var/db/SystemPolicyConfiguration/BadPolicy"
        bad_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(bad, bad_path)
        os.chmod(bad_path, 0o600)
        # Use the API by patching model.KEXTPOLICY_DB temporarily through a
        # second root containing only the bad DB.
        root2 = self.base / "root2"
        db2 = root2 / "var/db/SystemPolicyConfiguration/KextPolicy"
        db2.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(bad, db2)
        os.chmod(db2, 0o600)
        report = kext_policy.sync(str(root2), self.runner(), targets=targets)
        self.assertEqual(report["status"], "schema-mismatch")
        self.assertTrue(report["warnings"])

        # Symlink DB is refused, not opened.
        link_root = self.base / "root3"
        link_db = link_root / "var/db/SystemPolicyConfiguration/KextPolicy"
        link_db.parent.mkdir(parents=True, exist_ok=True)
        os.symlink(str(self.db), link_db)
        report = kext_policy.sync(str(link_root), self.runner(), targets=targets)
        self.assertEqual(report["status"], "unsafe")
        self.assertTrue(report["warnings"])

    def test_upgrade_cli_syncs_by_default_and_respects_opt_out(self):
        v040.add_macho_plugin(self.env, seed=11)
        v040.add_nmtrust(self.env)
        db = make_sqlite_kextpolicy(self.env.root)
        conn = sqlite3.connect(str(self.env.root / "var/db/SystemPolicyConfiguration/KextPolicy"))
        conn.execute("INSERT INTO kext_policy(team_id,bundle_id,allowed) "
                     "VALUES ('','com.luuumi.PhxAccel',1)")
        conn.commit()
        conn.close()
        os.chmod(db, 0o600)
        # Base mock codesign reports this CDHash for every bundle.
        res = self.env.install_ok("upgrade")
        self.assertIn("KextPolicy", res.stdout + res.stderr)
        conn = sqlite3.connect(str(db))
        rows = conn.execute("SELECT cdhash FROM kext_load_history_v3 "
                            "WHERE bundle_id='com.luuumi.PhxAccel' AND team_id=''").fetchall()
        conn.close()
        self.assertEqual(rows, [("0123456789abcdef0123456789abcdef01234567",)])

        # Opt-out leaves a fresh DB untouched.
        env2_tmp = tempfile.TemporaryDirectory()
        try:
            env2 = SeamlessEnv(Path(env2_tmp.name))
            db2 = self.env2_db if False else None  # noqa: F841
            v040.add_macho_plugin(env2, seed=11)
            v040.add_nmtrust(env2)
            db2 = make_sqlite_kextpolicy(env2.root)
            conn = sqlite3.connect(str(env2.root / "var/db/SystemPolicyConfiguration/KextPolicy"))
            conn.execute("INSERT INTO kext_policy(team_id,bundle_id,allowed) "
                         "VALUES ('','com.luuumi.PhxAccel',1)")
            conn.commit()
            conn.close()
            os.chmod(db2, 0o600)
            res = env2.install_ok("upgrade", args=("--no-sync-kext-policy",))
            self.assertTrue(res.returncode == 0, res.stdout + res.stderr)
            conn = sqlite3.connect(str(db2))
            rows = conn.execute("SELECT cdhash FROM kext_load_history_v3 "
                                "WHERE bundle_id='com.luuumi.PhxAccel' AND team_id=''").fetchall()
            conn.close()
            self.assertEqual(rows, [("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",)])
        finally:
            env2_tmp.cleanup()


# --------------------------------------------------------------------------- #
# nvrm610.conf user settings, app-profiles, shader cache safety
# --------------------------------------------------------------------------- #

class NvrmMergeTest(unittest.TestCase):
    def test_merge_keeps_safe_lines_and_drops_shell_injection(self):
        staged = "NVMTL_NEW=1\n"
        existing = "\n".join([
            "NVMTL_OLD=1",
            guard.NVRCONF_BEGIN,
            "NVMTL_APP_PROFILE=exact=/Applications/Foo.app",
            "NVK_FORCE=1",
            "NVRM_X=foo:bar,baz_1",
            "PHX_ALLOW_NN=ExactProcess",
            "NVMTL_EVIL=$(touch /tmp/pwned)",
            "NVK_SEMI=1;reboot",
            "LD_PRELOAD=/tmp/evil.dylib",
            "NVMTL_SPACE=hello world",
            "UNRELATED=1",
            guard.NVRCONF_END,
            "NVMTL_AFTER=9",
        ]) + "\n"
        merged, info = guard.merge_nvrm_conf(staged, existing)
        self.assertIn("NVMTL_NEW=1", merged)
        self.assertEqual(info["kept"], [
            "NVMTL_APP_PROFILE=exact=/Applications/Foo.app",
            "NVK_FORCE=1",
            "NVRM_X=foo:bar,baz_1",
            "PHX_ALLOW_NN=ExactProcess",
        ])
        self.assertEqual(len(info["dropped"]), 5)
        self.assertNotIn("pwned", merged)
        self.assertNotIn("reboot", merged)
        self.assertNotIn("LD_PRELOAD", merged)
        self.assertNotIn("NVMTL_AFTER", merged)
        self.assertEqual(merged.count(guard.NVRCONF_BEGIN), 1)
        self.assertEqual(merged.count(guard.NVRCONF_END), 1)

    def test_unterminated_marker_block_is_ignored(self):
        staged = "NVMTL_NEW=1\n"
        existing = "NVMTL_OLD=1\n" + guard.NVRCONF_BEGIN + "\nNVMTL_SAFE=1\n"
        merged, info = guard.merge_nvrm_conf(staged, existing)
        self.assertEqual(info["kept"], [])
        self.assertFalse(info["terminated"])
        self.assertEqual(merged, staged)

    def test_install_preserves_markers_in_place_and_same_inode(self):
        tmp = tempfile.TemporaryDirectory()
        try:
            env = SeamlessEnv(Path(tmp.name))
            conf = (env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
                    "PhxGPU/nvmtl/nvrm610.conf")
            alias = env.root / "Library/GPUBundles/nvmtl/nvrm610.conf"
            inode = conf.stat().st_ino
            conf.write_text("NVMTL_OLD=1\n" + guard.NVRCONF_BEGIN + "\n"
                            "NVMTL_KEEP=1\nNVMTL_BAD=1;touch /tmp/x\n"
                            + guard.NVRCONF_END + "\n")
            res = env.install_ok("install", components="nvrm-conf")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(conf.stat().st_ino, inode)
            self.assertEqual(alias.stat().st_ino, inode)
            text = conf.read_text()
            self.assertIn("NVMTL_NEW=1", text)
            self.assertIn("NVMTL_KEEP=1", text)
            self.assertNotIn("NVMTL_BAD", text)
            self.assertEqual(alias.read_text(), text)
        finally:
            tmp.cleanup()


class AppProfilesCacheTest(unittest.TestCase):
    def test_app_profiles_preserved_and_snapshotted(self):
        tmp = tempfile.TemporaryDirectory()
        try:
            env = SeamlessEnv(Path(tmp.name))
            profiles = env.root / "Library/GPUBundles/nvmtl/app-profiles.conf"
            profiles.write_text("com.example.App=fast\n")
            env.install_ok("install", components="nvmtl,nvrm-conf")
            self.assertEqual(profiles.read_text(), "com.example.App=fast\n")
            backup = env.backup_dirs()[-1]
            manifest = json.loads((backup / "manifest.json").read_text())
            rels = {entry["rel"] for entry in manifest["entries"]}
            self.assertIn(model.APP_PROFILES_ALIAS, rels)
        finally:
            tmp.cleanup()

    def test_cache_stash_rejects_unsafe_and_restores_safe(self):
        tmp = tempfile.TemporaryDirectory()
        try:
            root = Path(tmp.name) / "root"
            nvmtl = root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl"
            air = nvmtl / "aircache"
            (air / "sub").mkdir(parents=True)
            (air / "sub/a.bin").write_bytes(b"shader")
            spv = nvmtl / "spvcache"
            spv.mkdir()
            (spv / "b.bin").write_bytes(b"spv")
            outside = Path(tmp.name) / "outside"
            outside.write_text("secret")
            os.symlink(outside, spv / "escape")
            for p in (root, root / "System", nvmtl, air, air / "sub", spv):
                os.chmod(p, 0o755)
            os.chmod(air / "sub/a.bin", 0o600)
            os.chmod(spv / "b.bin", 0o600)
            stash = Path(tmp.name) / "stash"
            report = guard.stash_caches(str(root), str(stash))
            stashed = {row["name"] for row in report["stashed"]}
            self.assertEqual(stashed, {"aircache"})
            unsafe = {row["name"] for row in report["unsafe"]}
            self.assertEqual(unsafe, {"spvcache"})
            self.assertTrue(any("starting clean" in note for note in report["notes"]))
            self.assertFalse(spv.exists(), "unsafe cache must be removed for a clean start")
            self.assertIn("shader", (stash / "aircache/sub/a.bin").read_text())
            # Simulate the upgrade replacing the tree, then restore the safe cache.
            shutil.rmtree(air)
            guard.restore_caches(str(root), str(stash), report)
            self.assertEqual((air / "sub/a.bin").read_text(), "shader")
            self.assertEqual(stat.S_IMODE((air / "sub/a.bin").stat().st_mode), 0o600)
            self.assertIn("aircache", {row["name"] for row in report["restored"]})
        finally:
            tmp.cleanup()

    def test_cache_world_writable_rejected(self):
        tmp = tempfile.TemporaryDirectory()
        try:
            root = Path(tmp.name) / "root"
            nvmtl = root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl"
            cache = nvmtl / "aircache"
            cache.mkdir(parents=True)
            os.chmod(root, 0o700)
            os.chmod(cache, 0o777)
            ok, issues = guard.validate_cache_dir(str(cache), str(root))
            self.assertFalse(ok)
            self.assertTrue(any("group/world writable" in issue for issue in issues))
        finally:
            tmp.cleanup()


# --------------------------------------------------------------------------- #
# Install lock / stale recovery / restore-incomplete refusal
# --------------------------------------------------------------------------- #

class LockRecoveryTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = SeamlessEnv(Path(self._tmp.name))
        v040.add_macho_plugin(self.env, seed=11)
        v040.add_nmtrust(self.env)

    def tearDown(self):
        self._tmp.cleanup()

    def _lock_dir(self) -> Path:
        return self.env.root / "private/var/db/nullarc-installer/install.lock"

    def _write_lock(self, *, pid: int, boot_uuid: str, backup_dir: str | None = None,
                    installing: bool = True) -> Path:
        lock = self._lock_dir()
        if lock.exists():
            shutil.rmtree(lock)
        lock.mkdir(parents=True, mode=0o700)
        (lock / "pid").write_text(str(pid) + "\n")
        (lock / "boot_uuid").write_text(boot_uuid + "\n")
        if backup_dir is not None:
            (lock / "backup_dir").write_text(backup_dir + "\n")
        if installing:
            (lock / "installing").write_text("1\n")
        for p in lock.iterdir():
            os.chmod(p, 0o600)
        return lock

    def test_stale_lock_rolls_back_recorded_backup_before_upgrade(self):
        plugin = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/"
                  "Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        conf = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/"
                "Library/PhxGPU/nvmtl/nvrm610.conf")
        original_plugin = plugin.read_bytes()
        self.env.install_ok("install")
        backup = self.env.backup_dirs()[-1]
        # Simulate a crashed install: live files left as "new", lock still set.
        plugin.write_text("new-plugin-v2")
        conf.write_text("NVMTL_NEW=1\n")
        self._write_lock(pid=999999, boot_uuid="OLD-BOOT", backup_dir=str(backup))
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf",
                           extra={"MOCK_BOOT_UUID": "NEW-BOOT"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        # The stale backup restored the old plugin before the new component ran.
        self.assertFalse((self._lock_dir()).exists())
        self.assertEqual(plugin.read_bytes(), original_plugin)

    def test_restore_incomplete_marker_refuses(self):
        marker = self.env.root / "private/var/db/nullarc-installer/restore-incomplete"
        marker.parent.mkdir(parents=True, exist_ok=True)
        marker.write_text("2026-01-01T00:00:00Z\n")
        before = base.snapshot(self.env.root)
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("restore-incomplete", res.stderr + res.stdout)
        self.assertEqual(before, base.snapshot(self.env.root))

    def test_lock_dir_restore_incomplete_marker_refuses(self):
        lock = self._write_lock(pid=999999, boot_uuid="OLD-BOOT", installing=False)
        (lock / "restore-incomplete").write_text("x\n")
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("restore-incomplete", res.stderr + res.stdout)

    def test_active_lock_refuses(self):
        self._write_lock(pid=os.getpid(), boot_uuid="BOOT-TEST", installing=False)
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("another nullarc install is running", res.stderr + res.stdout)

    def test_stale_lock_without_installing_marker_is_cleared(self):
        self._write_lock(pid=999999, boot_uuid="OLD-BOOT", installing=False)
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf",
                           extra={"MOCK_BOOT_UUID": "NEW-BOOT"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual(
            (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/"
             "Library/PhxGPU/nvmtl/nvrm610.conf").read_text(), "NVMTL_NEW=1\n")

    def test_stale_lock_rejects_unsafe_or_escaping_backup(self):
        outside = Path(self._tmp.name) / "outside-backup"
        outside.mkdir(mode=0o700)
        (outside / "manifest.json").write_text(json.dumps({
            "tool": "nullarc-installer", "version": 1, "root": "/",
            "entries": []}))
        os.chmod(outside / "manifest.json", 0o600)
        self._write_lock(pid=999999, boot_uuid="OLD-BOOT", backup_dir=str(outside))
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf",
                           extra={"MOCK_BOOT_UUID": "NEW-BOOT"})
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("containment", res.stderr + res.stdout)

        # Group/world-writable backup directory inside the allowed base.
        pk = self.env.root / "private/var/db/nullarc-installer/backup-bad"
        pk.mkdir(parents=True)
        shutil.copy2(outside / "manifest.json", pk / "manifest.json")
        os.chmod(pk, 0o777)
        self._write_lock(pid=999999, boot_uuid="OLD-BOOT", backup_dir=str(pk))
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf",
                           extra={"MOCK_BOOT_UUID": "NEW-BOOT"})
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("group/world writable", res.stderr + res.stdout)

    def test_failed_stale_restore_marks_restore_incomplete(self):
        backup = self.env.root / "private/var/db/nullarc-installer/20260101T000000Z"
        backup.mkdir(parents=True, mode=0o700)
        manifest = {
            "tool": "nullarc-installer", "version": 1, "root": str(self.env.root),
            "components": [], "entries": [{
                "component": "nvmtl", "rel": "/tmp/whatever", "kind": "file",
                "action": "replace", "inplace": False, "mode": 420, "uid": 0,
                "gid": 0, "sha256": "", "inode": 0, "link_target": "",
                "backup_rel": "files/001-missing", "referenced_by": "",
                "restore_inode": True,
            }],
        }
        (backup / "manifest.json").write_text(json.dumps(manifest))
        os.chmod(backup / "manifest.json", 0o600)
        self._write_lock(pid=999999, boot_uuid="OLD-BOOT", backup_dir=str(backup))
        res = self.env.run("install", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--component", "nvrm-conf",
                           extra={"MOCK_BOOT_UUID": "NEW-BOOT"})
        self.assertNotEqual(res.returncode, 0)
        self.assertTrue((backup / "restore-incomplete").exists())
        self.assertTrue((self._lock_dir() / "restore-incomplete").exists())
        self.assertTrue((self.env.root / "private/var/db/nullarc-installer/"
                         "restore-incomplete").exists())



# --------------------------------------------------------------------------- #
# bootguard / lastgood shell scripts
# --------------------------------------------------------------------------- #

SHELL_DATE_MOCK = r'''#!/bin/bash
if [ "${1:-}" = "+%s" ]; then
    f="${MOCK_DATE_FILE:-/dev/null}"
    v="$(cat "$f" 2>/dev/null || echo 1000)"
    v=$((v + ${MOCK_DATE_STEP:-0}))
    printf '%s\n' "$v" >"$f" 2>/dev/null || true
    printf '%s\n' "$v"
else
    printf '2026-01-01 00:00:00\n'
fi
'''
SHELL_SLEEP_MOCK = r'''#!/bin/bash
echo "$@" >> "${MOCK_SLEEP_LOG:-/dev/null}"
exit 0
'''
SHELL_LOG_MOCK = r'''#!/bin/bash
echo "$(basename "$0") $*" >> "${MOCK_CMD_LOG:-/dev/null}"
exit 0
'''


class ShellMocks:
    def __init__(self, base: Path):
        self.base = base
        self.bin = base / "bin"
        self.bin.mkdir(parents=True)
        self.date_file = base / "date.txt"
        self.date_file.write_text("1000\n")
        self._write("date", SHELL_DATE_MOCK)
        self._write("sleep", SHELL_SLEEP_MOCK)
        self.cmd_log = base / "cmd.log"
        for name in ("launchctl", "pgrep", "kmutil", "kextstat", "shutdown"):
            self._write(name, SHELL_LOG_MOCK)

    def _write(self, name: str, text: str) -> Path:
        path = self.bin / name
        path.write_text(text)
        path.chmod(0o755)
        return path

    def write(self, name: str, text: str) -> Path:
        return self._write(name, text)

    def env(self, extra: dict | None = None) -> dict:
        env = dict(os.environ)
        env["PATH"] = str(self.bin) + ":" + env.get("PATH", "")
        env["MOCK_DATE_FILE"] = str(self.date_file)
        env["MOCK_CMD_LOG"] = str(self.cmd_log)
        if extra:
            env.update(extra)
        return env


class BootGuardScriptTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.mocks = ShellMocks(self.base)
        self.state = self.base / "state"
        self.dr = self.base / "dr"
        self.state.mkdir()
        self.dr.mkdir()
        self.shared = self.base / "shared"
        self.shared.mkdir()
        self.log = self.base / "bootguard.log"
        self.shutdown_log = self.base / "shutdown.log"
        self._write_runtime_mocks()

    def tearDown(self):
        self._tmp.cleanup()

    def _write_runtime_mocks(self):
        self.sysctl = self.mocks.write("sysctl", r'''#!/bin/bash
if [ "$1" = "-n" ]; then
    case "$2" in
        kern.bootsessionuuid) echo "${MOCK_BOOT_UUID:-BOOT-A}" ;;
        kern.boottime) echo "{ sec = ${MOCK_BOOT_EPOCH:-1}, usec = 0 }" ;;
        debug.*)
            key="MOCK_$(echo "$2" | tr '.' '_' | tr 'a-z' 'A-Z')"
            echo "${!key:-0}" ;;
        *) echo "0" ;;
    esac
fi
exit 0
''')
        self.pgrep = self.mocks.write("bg-pgrep", r'''#!/bin/bash
if [ -n "${MOCK_PGREP_SEQ:-}" ]; then
    v="$(cat "$MOCK_PGREP_SEQ" 2>/dev/null || echo 4000)"
    echo "$v"
    echo $((v + 1)) > "$MOCK_PGREP_SEQ"
else
    echo "${MOCK_PGREP_PID:-4242}"
fi
''')
        self.kmutil = self.mocks.write("bg-kmutil", r'''#!/bin/bash
if [ "${MOCK_PHXACCEL_LOADED:-1}" = "0" ]; then exit 0; fi
echo "    1 0 0x0 0x0 com.luuumi.PhxAccel (0.3) UUID"
''')
        self.kextstat = self.mocks.write("bg-kextstat", r'''#!/bin/bash
if [ "${MOCK_PHXACCEL_LOADED:-1}" = "0" ]; then exit 0; fi
echo "com.luuumi.PhxAccel (0.3) UUID"
''')
        self.shutdown = self.mocks.write("bg-shutdown", r'''#!/bin/bash
echo "$*" >> "$MOCK_SHUTDOWN_LOG"
''')

    def _base_env(self, extra: dict | None = None) -> dict:
        env = self.mocks.env({
            "PHX_BOOTGUARD_STATE_DIR": str(self.state),
            "PHX_BOOTGUARD_BOOT_OK": str(self.state / "boot-ok"),
            "PHX_BOOTGUARD_FAIL_COUNT": str(self.state / "fail-count"),
            "PHX_BOOTGUARD_TRIGGER": str(self.state / "lastgood-trigger"),
            "PHX_BOOTGUARD_ARMED_MARKER": str(self.state / "bootguard.armed"),
            "PHX_BOOTGUARD_REBOOT_MARKER": str(self.state / "bootguard-rebooted"),
            "PHX_BOOTGUARD_KILL_SWITCH": str(self.shared / "phx-off"),
            "PHX_BOOTGUARD_DR": str(self.dr),
            "PHX_BOOTGUARD_LOG": str(self.log),
            "PHX_BOOTGUARD_STABLE_S": "0",
            "PHX_BOOTGUARD_WAIT_S": "0",
            "PHX_BOOTGUARD_POLL_S": "0",
            "PHX_BOOTGUARD_SYSCTL_BIN": str(self.sysctl),
            "PHX_BOOTGUARD_PGREP_BIN": str(self.pgrep),
            "PHX_BOOTGUARD_KMUTIL_BIN": str(self.kmutil),
            "PHX_BOOTGUARD_KEXTSTAT_BIN": str(self.kextstat),
            "PHX_BOOTGUARD_SHUTDOWN_BIN": str(self.shutdown),
            "PHX_BOOTGUARD_BOOT_UUID": "BOOT-A",
            "PHX_BOOTGUARD_CONSOLE_OWNER": "root",
            "MOCK_BOOT_UUID": "BOOT-A",
            "MOCK_SHUTDOWN_LOG": str(self.shutdown_log),
        })
        if extra:
            env.update(extra)
        return env

    def run_guard(self, extra: dict | None = None, armed: bool = True):
        if armed:
            (self.state / "bootguard.armed").write_text("nullarc-bootguard/1\n")
        env = self._base_env(extra)
        return subprocess.run(["bash", str(LAUNCHD / "phx-bootguard.sh")],
                              env=env, capture_output=True, text=True, timeout=30)

    def test_healthy_waits_for_windowserver_and_writes_boot_ok(self):
        res = self.run_guard()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "boot-ok").read_text().strip(), "BOOT-A")
        self.assertEqual((self.state / "fail-count").read_text().strip(), "0")
        self.assertFalse((self.state / "lastgood-trigger").exists())
        self.assertFalse(self.shutdown_log.exists())

    def test_default_stability_window_is_45s(self):
        env = self._base_env({"MOCK_DATE_STEP": "10"})
        env.pop("PHX_BOOTGUARD_STABLE_S", None)
        (self.state / "bootguard.armed").write_text("nullarc-bootguard/1\n")
        res = subprocess.run(["bash", str(LAUNCHD / "phx-bootguard.sh")],
                             env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "boot-ok").read_text().strip(), "BOOT-A")
        self.assertRegex(res.stdout, r"stable=45s")

    def test_crash_loop_three_ips_triggers_trigger_killswitch_and_one_reboot(self):
        for i in range(3):
            (self.dr / ("WindowServer-%d.ips" % i)).write_text("crash")
        res = self.run_guard()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "fail-count").read_text().strip(), "1")
        self.assertTrue((self.state / "lastgood-trigger").exists())
        self.assertTrue((self.shared / "phx-off").exists())
        self.assertFalse((self.state / "boot-ok").exists())
        self.assertEqual(self.shutdown_log.read_text().strip(), "-r now")
        self.assertEqual((self.state / "bootguard-rebooted").read_text().strip(), "BOOT-A")

    def test_single_report_is_unhealthy_but_not_crash_loop(self):
        (self.dr / "WindowServer-1.ips").write_text("crash")
        res = self.run_guard()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "fail-count").read_text().strip(), "1")
        self.assertFalse((self.state / "boot-ok").exists())
        self.assertFalse((self.state / "lastgood-trigger").exists())
        self.assertTrue((self.shared / "phx-off").exists())
        self.assertFalse(self.shutdown_log.exists())

    def test_crash_loop_reboots_at_most_once_per_boot(self):
        for i in range(3):
            (self.dr / ("WindowServer-%d.ips" % i)).write_text("crash")
        (self.state / "bootguard-rebooted").write_text("BOOT-A\n")
        res = self.run_guard()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((self.state / "lastgood-trigger").exists())
        self.assertFalse(self.shutdown_log.exists())

    def test_crash_loop_at_desktop_console_does_not_reboot(self):
        for i in range(3):
            (self.dr / ("WindowServer-%d.ips" % i)).write_text("crash")
        res = self.run_guard({"PHX_BOOTGUARD_CONSOLE_OWNER": "alice"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((self.state / "lastgood-trigger").exists())
        self.assertFalse(self.shutdown_log.exists())

    def test_pid_churn_four_distinct_pids_is_crash_loop(self):
        seq = self.base / "pgrep-seq"
        seq.write_text("5000\n")
        env = self._base_env({
            "PHX_BOOTGUARD_STABLE_S": "1000",
            "MOCK_DATE_STEP": "1",
            "MOCK_PGREP_SEQ": str(seq),
        })
        (self.state / "bootguard.armed").write_text("nullarc-bootguard/1\n")
        res = subprocess.run(["bash", str(LAUNCHD / "phx-bootguard.sh")],
                             env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((self.state / "lastgood-trigger").exists(), res.stdout)
        self.assertIn("PID churn", (self.state / "lastgood-trigger").read_text())

    def test_missing_phxaccel_when_armed_is_unhealthy(self):
        res = self.run_guard({"MOCK_PHXACCEL_LOADED": "0"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "fail-count").read_text().strip(), "1")
        self.assertFalse((self.state / "boot-ok").exists())

    def test_phx_fault_counter_is_unhealthy(self):
        res = self.run_guard({"MOCK_DEBUG_PHX_HANG_KILLS": "2"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((self.state / "fail-count").read_text().strip(), "1")
        self.assertFalse((self.state / "boot-ok").exists())


class LastGoodScriptTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.root = self.base / "root"
        self.root.mkdir(mode=0o700)
        self.backup = self.root / "private/var/db/nullarc-installer/20260101T000000Z"
        self.backup.mkdir(parents=True)
        self.manifest = self.backup / "manifest.json"
        self.manifest.write_text(json.dumps({
            "tool": "nullarc-installer", "version": 1,
            "root": str(self.root), "entries": []}) + "\n")
        os.chmod(self.backup, 0o700)
        os.chmod(self.manifest, 0o600)
        self.sha = hashlib.sha256(self.manifest.read_bytes()).hexdigest()
        self.state = self.base / "state"
        self.state.mkdir()
        self.plist = self.base / "local.nullarc.lastgood.plist"
        self.script = self.base / "phx-lastgood.sh"
        self.alt = self.base / "alt-phx-lastgood.sh"
        self.plist.write_text("plist")
        self.script.write_text("script")
        self.log = self.base / "lastgood.log"
        self.ctl_log = self.base / "ctl.log"
        self.shutdown_log = self.base / "shutdown.log"
        self.launchctl_log = self.base / "launchctl.log"
        self.launchctl = self.base / "launchctl"
        self.launchctl.write_text("#!/bin/bash\necho \"$*\" >> \"$MOCK_LAUNCHCTL_LOG\"\n")
        self.launchctl.chmod(0o755)
        self.ctl = self.base / "fake-ctl"
        self.ctl.write_text(
            "#!/bin/bash\necho \"$*\" >> \"$MOCK_CTL_LOG\"\n"
            "exit \"${MOCK_CTL_RC:-0}\"\n")
        self.ctl.chmod(0o755)
        self.shutdown = self.base / "shutdown"
        self.shutdown.write_text("#!/bin/bash\necho \"$*\" >> \"$MOCK_SHUTDOWN_LOG\"\n")
        self.shutdown.chmod(0o755)
        self.write_state()

    def tearDown(self):
        self._tmp.cleanup()

    def write_state(self, *, sha: str | None = None, backup: Path | None = None):
        backup = backup or self.backup
        (self.state / "lastgood.conf").write_text(
            "VERSION=1\nBACKUP_DIR=%s\nROOT=%s\nMANIFEST_SHA256=%s\nARMED_UTC=now\n" % (
                backup, self.root, sha or self.sha))
        os.chmod(self.state / "lastgood.conf", 0o600)

    def run_lastgood(self, extra: dict | None = None):
        shasum = shutil.which("shasum") or "/usr/bin/shasum"
        env = dict(os.environ)
        env.update({
            "PATH": str(self.base) + ":" + env.get("PATH", ""),
            "PHX_LASTGOOD_STATE_DIR": str(self.state),
            "PHX_LASTGOOD_STATE_FILE": str(self.state / "lastgood.conf"),
            "PHX_LASTGOOD_BOOT_OK": str(self.state / "boot-ok"),
            "PHX_LASTGOOD_FAIL_COUNT": str(self.state / "fail-count"),
            "PHX_LASTGOOD_TRIGGER": str(self.state / "lastgood-trigger"),
            "PHX_LASTGOOD_RESTORED": str(self.state / "lastgood-restored.json"),
            "PHX_LASTGOOD_RESTORE_INCOMPLETE": str(self.state / "restore-incomplete"),
            "PHX_LASTGOOD_PLIST": str(self.plist),
            "PHX_LASTGOOD_SCRIPT": str(self.script),
            "PHX_LASTGOOD_ALT_SCRIPT": str(self.alt),
            "PHX_LASTGOOD_LOG": str(self.log),
            "PHX_LASTGOOD_WAIT_S": "0",
            "PHX_LASTGOOD_POLL_S": "0",
            "PHX_LASTGOOD_BOOT_UUID": "BOOT-B",
            "PHX_LASTGOOD_CTL": str(self.ctl),
            "PHX_LASTGOOD_SHUTDOWN_BIN": str(self.shutdown),
            "PHX_LASTGOOD_STAT_BIN": "/usr/bin/stat",
            "PHX_LASTGOOD_SHASUM_BIN": shasum,
            "PHX_LASTGOOD_ROOT": str(self.root),
            "MOCK_CTL_LOG": str(self.ctl_log),
            "MOCK_SHUTDOWN_LOG": str(self.shutdown_log),
            "MOCK_LAUNCHCTL_LOG": str(self.launchctl_log),
        })
        if extra:
            env.update(extra)
        return subprocess.run(["bash", str(LAUNCHD / "phx-lastgood.sh")],
                              env=env, capture_output=True, text=True, timeout=30)

    def test_healthy_boot_self_cleans_without_rollback(self):
        (self.state / "boot-ok").write_text("BOOT-B\n")
        res = self.run_lastgood()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertFalse(self.plist.exists())
        self.assertFalse(self.script.exists())
        self.assertFalse(self.ctl_log.exists())
        self.assertFalse(self.shutdown_log.exists())
        self.assertFalse(self.launchctl_log.exists())

    def test_fail_count_two_restores_removes_self_and_reboots(self):
        (self.state / "fail-count").write_text("2\n")
        res = self.run_lastgood()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue(self.ctl_log.exists())
        ctl_args = self.ctl_log.read_text()
        self.assertIn("rollback", ctl_args)
        self.assertIn("--backup", ctl_args)
        self.assertIn(str(self.backup), ctl_args)
        self.assertIn("--root", ctl_args)
        restored = json.loads((self.state / "lastgood-restored.json").read_text())
        self.assertEqual(restored["status"], "restored")
        self.assertEqual(restored["backup_dir"], str(self.backup))
        self.assertFalse(self.plist.exists())
        self.assertFalse(self.script.exists())
        self.assertEqual(self.shutdown_log.read_text().strip(), "-r now")
        self.assertEqual((self.state / "fail-count").read_text().strip(), "0")
        self.assertFalse((self.state / "lastgood-trigger").exists())
        self.assertFalse(self.launchctl_log.exists(),
                         "lastgood must never call launchctl bootout on itself")

    def test_trigger_restores_even_with_zero_fail_count(self):
        (self.state / "fail-count").write_text("0\n")
        (self.state / "lastgood-trigger").write_text("BOOT-B:crash loop\n")
        res = self.run_lastgood()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((self.state / "lastgood-restored.json").exists())
        self.assertFalse(self.plist.exists())

    def test_single_failure_without_trigger_stays_armed(self):
        (self.state / "fail-count").write_text("1\n")
        res = self.run_lastgood()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertFalse(self.ctl_log.exists())
        self.assertTrue(self.plist.exists())
        self.assertTrue(self.script.exists())
        self.assertFalse((self.state / "lastgood-restored.json").exists())

    def test_manifest_sha_mismatch_refuses_restore(self):
        (self.state / "fail-count").write_text("2\n")
        self.write_state(sha="0" * 64)
        res = self.run_lastgood()
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(self.ctl_log.exists())
        self.assertTrue(self.plist.exists())
        self.assertFalse((self.state / "lastgood-restored.json").exists())
        self.assertFalse(self.shutdown_log.exists())

    def test_world_writable_backup_refuses_restore(self):
        (self.state / "fail-count").write_text("2\n")
        os.chmod(self.backup, 0o777)
        res = self.run_lastgood()
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(self.ctl_log.exists())
        self.assertIn("mode rejected", res.stdout + res.stderr)

    def test_ctl_failure_marks_restore_incomplete_and_keeps_armed(self):
        (self.state / "fail-count").write_text("2\n")
        res = self.run_lastgood({"MOCK_CTL_RC": "9"})
        self.assertNotEqual(res.returncode, 0)
        self.assertTrue((self.state / "restore-incomplete").exists())
        self.assertTrue(self.plist.exists())
        self.assertTrue(self.script.exists())
        self.assertFalse((self.state / "lastgood-restored.json").exists())
        self.assertFalse(self.shutdown_log.exists())


class OtaManifestHardeningTest(unittest.TestCase):
    def test_ota_snapshot_manifest_traversal_refused(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            snap = root / "private/var/db/nullarc-installer/ota-phxgpu"
            snap.mkdir(parents=True)
            manifest = {
                "schema": ota.OTA_SCHEMA,
                "entries": [{"rel": "../../outside", "kind": "file",
                             "sha256": "0" * 64}],
            }
            (snap / "manifest.json").write_text(json.dumps(manifest))
            with self.assertRaises(ota.OtaError):
                ota.load_manifest(str(root))
            with self.assertRaises(ota.OtaError):
                ota.verify_backup(str(root), manifest)
            (snap / "manifest.json").write_text(json.dumps({
                "schema": ota.OTA_SCHEMA,
                "entries": [{"rel": "ok", "kind": "file", "sha256": "not-a-sha"}],
            }))
            with self.assertRaises(ota.OtaError):
                ota.load_manifest(str(root))


# --------------------------------------------------------------------------- #
# Upgrade guard wiring
# --------------------------------------------------------------------------- #

class UpgradeWiringTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = SeamlessEnv(Path(self._tmp.name))
        v040.add_macho_plugin(self.env, seed=11)
        v040.add_nmtrust(self.env)
        v040.add_apple_hda(self.env)

    def tearDown(self):
        self._tmp.cleanup()

    def _guard_paths(self):
        root = self.env.root
        return {
            "boot_plist": root / "Library/LaunchDaemons/local.nullarc.bootguard.plist",
            "boot_script": root / "Library/Application Support/NullArc/phx-bootguard.sh",
            "last_plist": root / "Library/LaunchDaemons/local.nullarc.lastgood.plist",
            "last_script": root / "Library/Application Support/NullArc/phx-lastgood.sh",
            "last_state": root / "private/var/db/nullarc-installer/lastgood.conf",
            "armed": root / "private/var/db/nullarc-installer/bootguard.armed",
            "fail": root / "private/var/db/nullarc-installer/fail-count",
            "runtime": root / "Library/Application Support/NullArc/nullarc/nullarc_ctl.py",
        }

    def test_upgrade_default_arms_bootguard_and_lastgood(self):
        self.env.install_ok("upgrade")
        paths = self._guard_paths()
        for key in ("boot_plist", "boot_script", "last_plist", "last_script",
                    "last_state", "armed", "fail", "runtime"):
            self.assertTrue(paths[key].is_file(), key)
        self.assertEqual(paths["fail"].read_text().strip(), "0")
        state = paths["last_state"].read_text()
        self.assertIn("VERSION=1", state)
        self.assertIn("BACKUP_DIR=", state)
        self.assertIn("MANIFEST_SHA256=", state)
        self.assertEqual(stat.S_IMODE(paths["last_state"].stat().st_mode), 0o600)
        # The configured backup obviously exists and verifies.
        backup_line = [l for l in state.splitlines() if l.startswith("BACKUP_DIR=")][0]
        backup_dir = Path(backup_line.split("=", 1)[1])
        self.assertTrue((backup_dir / "manifest.json").is_file())

    def test_upgrade_no_guards_and_no_lastgood_options(self):
        self.env.install_ok("upgrade", args=("--no-guards",))
        paths = self._guard_paths()
        self.assertFalse(paths["boot_plist"].exists())
        self.assertFalse(paths["last_plist"].exists())

        env2_tmp = tempfile.TemporaryDirectory()
        try:
            env2 = SeamlessEnv(Path(env2_tmp.name))
            v040.add_macho_plugin(env2, seed=11)
            v040.add_nmtrust(env2)
            env2.install_ok("upgrade", args=("--no-lastgood",))
            root = env2.root
            self.assertTrue((root / "Library/LaunchDaemons/local.nullarc.bootguard.plist").is_file())
            self.assertFalse((root / "Library/LaunchDaemons/local.nullarc.lastgood.plist").exists())
        finally:
            env2_tmp.cleanup()

        env3_tmp = tempfile.TemporaryDirectory()
        try:
            env3 = SeamlessEnv(Path(env3_tmp.name))
            v040.add_macho_plugin(env3, seed=11)
            v040.add_nmtrust(env3)
            env3.install_ok("install")
            root = env3.root
            self.assertFalse((root / "Library/LaunchDaemons/local.nullarc.bootguard.plist").exists())
            env3.install_ok("install", args=("--install-guards",))
            self.assertTrue((root / "Library/LaunchDaemons/local.nullarc.bootguard.plist").is_file())
            self.assertFalse((root / "Library/LaunchDaemons/local.nullarc.lastgood.plist").exists())
        finally:
            env3_tmp.cleanup()

    def test_guard_plist_lint_failure_rolls_back_upgrade(self):
        plugin = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/"
                  "Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        conf = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/"
                "Library/PhxGPU/nvmtl/nvrm610.conf")
        old_plugin = plugin.read_bytes()
        bad_plutil = self.env.bin / "bad-guard-plutil"
        bad_plutil.write_text(
            "#!/bin/bash\n"
            "case \"$*\" in *local.nullarc.bootguard.plist*) "
            "echo 'guard lint failed' >&2; exit 1;; esac\n"
            "exec \"%s\" \"$@\"\n" % (self.env.bin / "plutil"))
        bad_plutil.chmod(0o755)
        res = self.env.run("upgrade", "--root", str(self.env.root),
                           "--stage-dir", str(self.env.stage),
                           "--efi-mount", str(self.env.root / "Volumes/EFI"),
                           extra={"PLUTIL_BIN": str(bad_plutil)})
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("plutil -lint", res.stdout + res.stderr)
        self.assertEqual(plugin.read_bytes(), old_plugin)
        self.assertEqual(conf.read_text(), "NVMTL_OLD=1\n")
        self.assertFalse((self.env.root /
                          "Library/LaunchDaemons/local.nullarc.bootguard.plist").exists())
        self.assertFalse((self.env.root / "private/var/db/nullarc-installer/install.lock").exists())


# --------------------------------------------------------------------------- #
# OTA state machine
# --------------------------------------------------------------------------- #

class OtaStateMachineTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = SeamlessEnv(Path(self._tmp.name))
        self.plugin_cdhash = self.env.prepare_v040()
        self.env.install_ok("install")
        self.phxgpu = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/"
                       "Contents/Library/PhxGPU")
        self.plugin_bin = (self.phxgpu / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        self.plugin_bytes = self.plugin_bin.read_bytes()
        self.conf_alias = self.env.root / "Library/GPUBundles/nvmtl/nvrm610.conf"
        self.startup = self.env.root / "Users/Shared/phx-v2/startup"
        self.startup.mkdir(parents=True)
        self.boot_args_value = "phxdebug=1 -v"
        self.write_configs(digest(self.boot_args_value))

    def tearDown(self):
        self._tmp.cleanup()

    def write_configs(self, sealed_digest: str, trial_digest: str | None = None):
        m2 = self.startup / "startup-config.m2.json"
        trial = self.startup / "startup-config.trial.json"
        m2.write_text(json.dumps({
            "version": 2,
            "sealed_contract": {
                "boot_args_sha256": sealed_digest,
                "prepared_boot": "BOOT-PREV",
            },
            "note": "keep-me",
        }, indent=2) + "\n")
        trial.write_text(json.dumps({
            "version": 2,
            "sealed_contract": {
                "boot_args_sha256": trial_digest if trial_digest is not None else sealed_digest,
                "prepared_boot": "BOOT-PREV",
            },
        }, indent=2) + "\n")
        os.chmod(m2, 0o600)
        os.chmod(trial, 0o600)

    def run_ota(self, command: str, *extra_args: str, extra: dict | None = None):
        args = [command, "--root", str(self.env.root), "--json"] + list(extra_args)
        return self.env.run(*args, extra=extra)

    def prepare(self, *extra_args: str, extra: dict | None = None):
        res = self.run_ota("ota-prepare", *extra_args, extra=extra)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        return json.loads(res.stdout)

    def simulate_wipe(self, *, new_version: str = "26.7.3",
                      new_build: str = "25G2000", env_extra: dict | None = None):
        shutil.rmtree(self.phxgpu)
        return {"MOCK_OS_VERSION": new_version, "MOCK_OS_BUILD": new_build,
                **(env_extra or {})}

    def test_prepare_captures_state_installs_hook_and_parks(self):
        # Pre-existing kill switch must be recorded but never overwritten/removed.
        preexisting = self.env.root / "Users/Shared/gpu/phx-off"
        preexisting.write_text("operator-owned\n")
        res = self.run_ota("ota-prepare", "--efi-device", "disk0s1", "--park",
                           extra={"MOCK_OS_VERSION": "26.7.3", "MOCK_OS_BUILD": "25G2000",
                                  "MOCK_EFI_UUID": "EFI-UUID-9876",
                                  "MOCK_BOOT_ARGS": "phxdebug=1 -v"})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        report = json.loads(res.stdout)
        self.assertEqual(report["status"], "prepared")
        pending = json.loads(self.env.pending_path().read_text())
        self.assertEqual(pending["schema"], "nullarc-ota-pending/1")
        self.assertEqual(pending["macos"], {"product_version": "26.7.3",
                                            "build_version": "25G2000"})
        self.assertEqual(pending["efi_partition_uuid"], "EFI-UUID-9876")
        self.assertEqual(pending["boot_args"]["value"], "phxdebug=1 -v")
        self.assertEqual(pending["boot_args_sha256"], digest("phxdebug=1 -v"))
        self.assertIn("com.highpoint-tech.kext.HighPointIOP", pending["auxkc_kexts"])
        self.assertEqual(pending["tries"], 0)
        self.assertTrue(pending["park"]["enabled"])
        self.assertIn("/Users/Shared/gpu/phxboot-off", pending["park"]["created"])
        self.assertNotIn("/Users/Shared/gpu/phx-off", pending["park"]["created"])
        self.assertEqual(preexisting.read_text(), "operator-owned\n")
        self.assertTrue((self.env.root / "Users/Shared/gpu/phxboot-off").exists())
        # Snapshot refreshed and verified.
        snap = self.env.state_dir() / "ota-phxgpu/manifest.json"
        self.assertTrue(snap.is_file())
        self.assertTrue(report["snapshot"]["manifest"]["files"] >= 1)
        # One-shot hook installed valid and executable.
        self.assertTrue(self.env.plist_path().is_file())
        self.assertTrue(self.env.script_path().is_file())
        self.assertTrue(os.access(self.env.script_path(), os.X_OK))
        self.assertTrue((self.env.root / "Library/Application Support/NullArc/nullarc/"
                         "nullarc_ctl.py").is_file())
        lint = subprocess.run(["plutil", "-lint", str(self.env.plist_path())],
                              capture_output=True, text=True)
        self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)
        # diskutil info was queried for the requested device.
        self.assertIn(["info", "disk0s1"],
                      [c for c in self.env.calls("diskutil") if c and c[0] == "info"][:1])

    def test_prepare_plutil_failure_makes_zero_mutations(self):
        bad = self.env.bin / "fail-plutil"
        bad.write_text("#!/bin/bash\necho 'bad plist' >&2\nexit 1\n")
        bad.chmod(0o755)
        before = base.snapshot(self.env.root)
        res = self.run_ota("ota-prepare", "--park",
                           extra={"PLUTIL_BIN": str(bad)})
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("plutil -lint", res.stdout + res.stderr)
        self.assertEqual(before, base.snapshot(self.env.root))
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())

    def test_prepare_install_failure_rolls_back_pending_park_and_files(self):
        # Make the script destination a directory so atomic replace fails after
        # the snapshot/park/pending steps.
        self.env.script_path().parent.mkdir(parents=True, exist_ok=True)
        self.env.script_path().mkdir()
        old_plist = self.env.plist_path()
        old_plist.write_text("sentinel-plist")
        res = self.run_ota("ota-prepare", "--park")
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(self.env.pending_path().exists())
        self.assertTrue(self.env.script_path().is_dir())
        self.assertEqual(old_plist.read_text(), "sentinel-plist")
        self.assertFalse((self.env.root / "Users/Shared/gpu/phx-off").exists())
        self.assertFalse((self.env.root / "Users/Shared/gpu/phxboot-off").exists())

    def test_cancel_unparks_and_noop_when_not_armed(self):
        idle = self.run_ota("ota-cancel")
        self.assertEqual(idle.returncode, 0, idle.stdout + idle.stderr)
        self.assertEqual(json.loads(idle.stdout)["status"], "not-armed")
        self.prepare("--park")
        self.assertTrue((self.env.root / "Users/Shared/gpu/phx-off").exists())
        res = self.run_ota("ota-cancel")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "cancelled")
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())
        self.assertFalse(self.env.script_path().exists())
        self.assertFalse((self.env.root / "Users/Shared/gpu/phx-off").exists())
        self.assertFalse((self.env.root / "Users/Shared/gpu/phxboot-off").exists())
        again = self.run_ota("ota-cancel")
        self.assertEqual(again.returncode, 0)
        self.assertEqual(json.loads(again.stdout)["status"], "not-armed")

    def test_status_is_read_only_and_reports_armed_state(self):
        idle = self.run_ota("ota-status")
        self.assertEqual(idle.returncode, 0, idle.stdout + idle.stderr)
        self.assertEqual(json.loads(idle.stdout)["status"], "idle")
        self.prepare()
        before = base.snapshot(self.env.root)
        res = self.run_ota("ota-status")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "armed")
        self.assertTrue(data["pending_present"])
        self.assertTrue(data["snapshot"]["present"])
        self.assertTrue(data["snapshot"]["valid"])
        self.assertTrue(data["plist"]["present"])
        self.assertEqual(data["pending"]["schema"], "nullarc-ota-pending/1")
        self.assertEqual(before, base.snapshot(self.env.root))

    def test_finish_waits_when_os_unchanged_and_phxgpu_intact(self):
        self.prepare()
        res = self.run_ota("ota-finish")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "waiting")
        self.assertTrue(self.env.pending_path().exists())
        self.assertTrue(self.env.plist_path().exists())
        self.assertEqual(json.loads(self.env.pending_path().read_text())["tries"], 0)

    def test_finish_auto_cancels_stale_pending_after_14_days(self):
        self.prepare()
        pending = json.loads(self.env.pending_path().read_text())
        pending["created_epoch"] = int(time.time()) - 15 * 86400
        pending["created_utc"] = "2020-01-01T00:00:00Z"
        self.env.pending_path().write_text(json.dumps(pending))
        res = self.run_ota("ota-finish")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual(json.loads(res.stdout)["status"], "auto-cancelled-stale")
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())

    def test_finish_does_not_auto_cancel_while_install_data_exists(self):
        self.prepare()
        pending = json.loads(self.env.pending_path().read_text())
        pending["created_epoch"] = int(time.time()) - 20 * 86400
        self.env.pending_path().write_text(json.dumps(pending))
        (self.env.root / "macOS Install Data").mkdir()
        res = self.run_ota("ota-finish")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual(json.loads(res.stdout)["status"], "waiting")
        self.assertTrue(self.env.pending_path().exists())

    def test_finish_dry_run_and_no_pending_make_no_changes(self):
        idle = self.run_ota("ota-finish")
        self.assertEqual(idle.returncode, 0, idle.stdout + idle.stderr)
        self.assertEqual(json.loads(idle.stdout)["status"], "no-pending")
        self.prepare()
        extra = self.simulate_wipe()
        before = base.snapshot(self.env.root)
        res = self.run_ota("ota-finish", "--dry-run", extra=extra)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "dry-run-would-restore")
        self.assertEqual(before, base.snapshot(self.env.root))
        self.assertFalse(self.phxgpu.exists())

    def test_finish_simulated_ota_restores_trust_auxkc_syncs_digest_and_reboots(self):
        # Prepare parked with one stale startup config digest to resync.
        self.write_configs(digest(self.boot_args_value), trial_digest="0" * 64)
        self.prepare("--park")
        extra = self.simulate_wipe()
        # Simulate an OTA that also removed the trust list and emptied AuxKC.
        shutil.rmtree(self.env.root / "Library/Extensions/NMTrustList.kext")
        kc = self.env.root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"
        kc.write_text("")
        gen_calls_before = len(self.env.calls("gen-cdhash"))

        extra["MOCK_SHUTDOWN_LOG"] = str(self.env.base / "shutdown.log")
        res = self.run_ota("ota-finish", "--sync-boot-args-digest", "--auto-reboot",
                           extra=extra)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "restored", data)
        self.assertTrue(data["restored"])
        self.assertEqual(data["tries"], 1)
        # PhxGPU/aliases/hardlink restored from the verified snapshot.
        self.assertEqual(self.plugin_bin.read_bytes(), self.plugin_bytes)
        alias = self.env.root / "Library/GPUBundles/NVMTLDriver.bundle"
        self.assertTrue(alias.is_symlink())
        self.assertEqual(os.path.realpath(alias),
                         os.path.realpath(self.phxgpu / "NVMTLDriver.bundle"))
        self.assertEqual(self.conf_alias.stat().st_ino,
                         (self.phxgpu / "nvmtl/nvrm610.conf").stat().st_ino)
        self.assertTrue(any("--verify" in c and any("NVMTLDriver.bundle" in a for a in c)
                            for c in self.env.calls("codesign")))
        # Trust list regenerated from installed images and AuxKC rebuilt with
        # every third-party kext preserved.
        self.assertEqual(len(self.env.calls("gen-cdhash")), gen_calls_before + 1)
        self.assertIn(self.plugin_cdhash, self.env.trust_list_hashes())
        creates = [c for c in self.env.calls("kmutil") if "create" in c]
        self.assertTrue(creates)
        last_create = creates[-1]
        bundle_paths = [last_create[i + 1] for i, a in enumerate(last_create)
                        if a == "--bundle-path" and i + 1 < len(last_create)]
        self.assertTrue(any("HighPointIOP.kext" in p for p in bundle_paths), bundle_paths)
        self.assertTrue(any("NMTrustList.kext" in p for p in bundle_paths), bundle_paths)
        self.assertTrue(any("PhxAccel.kext" in p for p in bundle_paths), bundle_paths)
        kc_text = kc.read_text()
        for bid in ("com.highpoint-tech.kext.HighPointIOP",
                    "com.highpoint-tech.kext.HighPointRR",
                    "com.apple.driver.AppleMobileDevice",
                    "com.luuumi.PhxAccel",
                    "com.nullarc.NMTrustList"):
            self.assertIn(bid, kc_text)
        # Startup config digest resynced with mode 600 and other fields intact.
        trial = self.startup / "startup-config.trial.json"
        trial_data = json.loads(trial.read_text())
        self.assertEqual(trial_data["sealed_contract"]["boot_args_sha256"],
                         digest(self.boot_args_value))
        self.assertEqual(trial_data["sealed_contract"]["prepared_boot"], "BOOT-PREV")
        self.assertEqual(stat.S_IMODE(trial.stat().st_mode), 0o600)
        m2 = json.loads((self.startup / "startup-config.m2.json").read_text())
        self.assertEqual(m2["note"], "keep-me")
        self.assertIn("/Users/Shared/phx-v2/startup/startup-config.trial.json",
                      data["boot_args"]["updated"])
        # Parked kill switches removed, one-shot hook and pending disarmed.
        self.assertFalse((self.env.root / "Users/Shared/gpu/phx-off").exists())
        self.assertFalse((self.env.root / "Users/Shared/gpu/phxboot-off").exists())
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())
        self.assertFalse(self.env.script_path().exists())
        finished = json.loads(self.env.finished_path().read_text())
        self.assertEqual(finished["schema"], "nullarc-ota-finished/1")
        self.assertTrue(finished["ok"])
        self.assertEqual(finished["tries"], 1)
        self.assertTrue(finished["reboot_requested"])
        # Exactly one bounded reboot was requested.
        shutdown_log = self.env.base / "shutdown.log"
        self.assertEqual(shutdown_log.read_text().strip(), "-r now")

    def test_finish_warns_without_resyncing_boot_args_digest_by_default(self):
        self.write_configs(digest(self.boot_args_value), trial_digest="0" * 64)
        self.prepare()
        extra = self.simulate_wipe()
        res = self.run_ota("ota-finish", extra=extra)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["boot_args"]["status"], "mismatch")
        self.assertTrue(data["boot_args"]["warnings"])
        trial = json.loads((self.startup / "startup-config.trial.json").read_text())
        self.assertEqual(trial["sealed_contract"]["boot_args_sha256"], "0" * 64)
        self.assertTrue(data["reboot_requested"] is False)

    def test_finish_bounds_attempts_at_three_then_disarms(self):
        self.prepare()
        # Corrupt the snapshot so check/restore fail on every attempt.
        snap_plugin = (self.env.state_dir() / "ota-phxgpu/PhxGPU/NVMTLDriver.bundle/"
                       "Contents/MacOS/NVMTLDriver")
        snap_plugin.write_bytes(b"corrupt-snapshot")
        extra = {"MOCK_OS_VERSION": "26.7.3", "MOCK_OS_BUILD": "25G2000"}
        for attempt in (1, 2):
            res = self.run_ota("ota-finish", extra=extra)
            self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
            data = json.loads(res.stdout)
            self.assertEqual(data["status"], "retry-scheduled")
            self.assertEqual(data["tries"], attempt)
            self.assertTrue(self.env.pending_path().exists())
            self.assertTrue(self.env.plist_path().exists())
            self.assertEqual(json.loads(self.env.pending_path().read_text())["tries"], attempt)
        res = self.run_ota("ota-finish", extra=extra)
        self.assertNotEqual(res.returncode, 0)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "failed")
        self.assertEqual(data["tries"], 3)
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())
        finished = json.loads(self.env.finished_path().read_text())
        self.assertEqual(finished["status"], "failed")
        self.assertEqual(finished["tries"], 3)
        self.assertEqual(finished["max_tries"], 3)
        # A later run is a clean no-op.
        again = self.run_ota("ota-finish", extra=extra)
        self.assertEqual(again.returncode, 0)
        self.assertEqual(json.loads(again.stdout)["status"], "no-pending")

    def test_finish_exhausted_tries_disarms_without_attempting_restore(self):
        self.prepare()
        pending = json.loads(self.env.pending_path().read_text())
        pending["tries"] = 3
        self.env.pending_path().write_text(json.dumps(pending))
        before_creates = len([c for c in self.env.calls("kmutil") if "create" in c])
        extra = self.simulate_wipe()
        res = self.run_ota("ota-finish", extra=extra)
        self.assertNotEqual(res.returncode, 0)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "failed")
        self.assertEqual(data["tries"], 3)
        self.assertFalse(self.env.pending_path().exists())
        self.assertFalse(self.env.plist_path().exists())
        after_creates = len([c for c in self.env.calls("kmutil") if "create" in c])
        self.assertEqual(before_creates, after_creates)

    def test_ota_finish_hook_wrapper_offline_waiting(self):
        self.prepare()
        env = dict(self.env.env)
        env.update({
            "PHX_OTA_CTL": str(CTL),
            "PHX_OTA_ROOT": str(self.env.root),
            "PHX_OTA_STATE_DIR": str(self.env.state_dir()),
            "PHX_OTA_LOG": str(self.env.base / "ota-hook.log"),
            "PHX_OTA_AUTO_REBOOT": "0",
            "PHX_OTA_WAIT_READY_S": "0",
        })
        proc = subprocess.run(["bash", str(LAUNCHD / "phx-ota-finish.sh")],
                              env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        log = (self.env.base / "ota-hook.log").read_text()
        self.assertIn("ota-finish: waiting", log)
        self.assertTrue(self.env.pending_path().exists())
        self.assertIn("finished rc=0", log)

    def test_ota_scripts_pass_syntax_and_plists_lint(self):
        for script in sorted(LAUNCHD.glob("*.sh")):
            proc = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, "%s: %s" % (script, proc.stderr))
        for plist in sorted(LAUNCHD.glob("*.plist")):
            proc = subprocess.run(["plutil", "-lint", str(plist)], capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, "%s: %s" % (plist, proc.stdout + proc.stderr))


class ManifestHardeningTest(unittest.TestCase):
    def _write_manifest(self, base: Path, entry: dict) -> Path:
        backup = base / "backup"
        (backup / "files").mkdir(parents=True)
        (backup / "manifest.json").write_text(json.dumps({
            "version": 1, "tool": "nullarc-installer", "root": "/",
            "components": ["daemons"], "preserved_auxkc": [],
            "entries": [entry],
        }))
        return backup

    def test_manifest_live_path_traversal_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            entry = {"component": "daemons", "rel": "/../../etc/passwd",
                     "kind": "file", "action": "replace",
                     "backup_rel": "files/001-x", "sha256": "0" * 64}
            backup = self._write_manifest(Path(d), entry)
            (backup / "files/001-x").write_text("x")
            with self.assertRaises(manifest_mod.RollbackError):
                manifest_mod.load_manifest(str(backup))
            crafted = manifest_mod.Manifest(entries=[manifest_mod.Entry(**entry)])
            with self.assertRaises(manifest_mod.RollbackError):
                manifest_mod.restore_manifest(crafted, str(backup), "/")

    def test_manifest_backup_symlink_and_escape_are_refused(self):
        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            outside = base / "outside"
            outside.write_text("escape")
            entry = {"component": "daemons", "rel": "/Library/foo",
                     "kind": "file", "action": "replace",
                     "backup_rel": "files/001-foo", "sha256": "0" * 64}
            backup = self._write_manifest(base, entry)
            os.symlink(outside, backup / "files/001-foo")
            with self.assertRaises(manifest_mod.RollbackError):
                manifest_mod.load_manifest(str(backup))
            entry2 = dict(entry, backup_rel="../../outside")
            backup2 = self._write_manifest(base / "b2", entry2)
            with self.assertRaises(manifest_mod.RollbackError):
                manifest_mod.load_manifest(str(backup2))

    def test_audit_and_uninstall_know_guard_daemons(self):
        with tempfile.TemporaryDirectory() as d:
            env = SeamlessEnv(Path(d))
            env.prepare_v040()
            env.install_ok("upgrade")
            before = base.snapshot(env.root)
            audit = env.run("audit", "--root", str(env.root), "--json")
            self.assertEqual(audit.returncode, 0, audit.stdout + audit.stderr)
            data = json.loads(audit.stdout)
            self.assertIn("local.nullarc.bootguard.plist",
                          data["daemons"]["guard_present"])
            self.assertIn("local.nullarc.lastgood.plist",
                          data["daemons"]["guard_present"])
            self.assertNotIn("local.nullarc.bootguard.plist",
                             data["daemons"]["unmanaged_nullarc"])
            self.assertEqual(before, base.snapshot(env.root))
            env.install_ok("uninstall", components="daemons")
            self.assertFalse((env.root / "Library/LaunchDaemons/"
                              "local.nullarc.bootguard.plist").exists())
            self.assertFalse((env.root / "Library/LaunchDaemons/"
                              "local.nullarc.lastgood.plist").exists())

if __name__ == "__main__":
    unittest.main(verbosity=2)
