#!/usr/bin/env python3
"""Offline drills for the generated build/surface-pair/trial-stage.sh.

Every case builds an isolated temporary root (never a system directory), runs
the package's actual wrapper and program, and checks the live files, the frozen
backup and the state machine.  The cases cover:

  * stage -> recover round trips with the real candidate hashes, for one bundle
    reached through a symlink alias and for two distinct signed bundles with
    different live resources;
  * hard-linked dylib names stay one inode through install and rollback, and
    the two nvrm610.conf names keep their frozen inode;
  * a caller-supplied backup directory (or file, or symlink target) is never
    removed, and concurrent starts produce exactly one owner;
  * a bad staged signature, a corrupted backup, a changed binary and a
    replaced conf inode all refuse before any live write;
  * an interrupted in-place conf write is recovered through its durable
    progress record only when the current bytes are an exact prefix of the
    operation's verified payload; an unrelated config edit after a successful
    stage, an edit appended to a genuine fragment, a record with the wrong
    operation/endpoints, and a drift after a completed restore all refuse;
  * an interrupted restore and a repeated interruption (a leftover earlier
    fragment proven through bounded history) still recover;
  * a backup lock or a target-directory lock refuses a concurrent run before
    it writes anything;
  * a same-volume reboot leaves the conf inode intact but changes st_dev: both
    the backup device and every frozen conf `meta.dev` may be stale, and
    recovery accepts the live device only while the inode and link set match
    and the file is on the current root volume (a replaced inode, split link
    set, changed link count, another volume, or a mid-run device change still
    refuse);
  * recovery metadata from another backup directory is refused.

No GPU, kext, EFI, sysctl, WindowServer or reboot is touched.
"""
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
# PHX_TRIAL_PACKAGE lets the same drills run against a newly sealed package
# without replacing or re-freezing build/surface-pair.  Prefer the newest sealed
# follow-up locally; an explicitly named package is always honoured as given.
_DEFAULT_PACKAGE = REPO / "build" / "surface-pair-fix-14ce47d-recover-fix"
if not (_DEFAULT_PACKAGE / "manifest.json").is_file():
    _DEFAULT_PACKAGE = REPO / "build" / "surface-pair"
PACKAGE = Path(os.environ.get("PHX_TRIAL_PACKAGE", str(_DEFAULT_PACKAGE))).expanduser()
WRAPPER = PACKAGE / "trial-stage.sh"
BUNDLE_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle"
DYLIB_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libvulkan_radeon.dylib"
CONF_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/nvrm610.conf"
GB_BUNDLE_REL = "Library/GPUBundles/NVMTLDriver.bundle"
GB_DYLIB_REL = "Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"
GB_CONF_REL = "Library/GPUBundles/nvmtl/nvrm610.conf"
CODESIGN_REL = "Contents/_CodeSignature/CodeResources"

NO_FAULTS = ("PHX_TRIAL_FAIL_AFTER", "PHX_TRIAL_FAIL_DYLIB_PATH", "PHX_TRIAL_SIGN",
             "PHX_TRIAL_ROOT", "PHX_TRIAL_TEST", "PHX_TRIAL_CRASH_AFTER",
             "PHX_TRIAL_CRASH_CONF_BYTES", "PHX_TRIAL_CRASH_BEFORE_CONF_WRITE",
             "PHX_TRIAL_CRASH_AFTER_RESTORE", "PHX_TRIAL_WRITE_LOG")


def sha(path):
    import hashlib
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def checked(argv, **kwargs):
    result = subprocess.run(argv, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs)
    if result.returncode:
        raise AssertionError("%s failed: %s" % (argv, result.stdout[-800:]))
    return result.stdout


def compile_exe(base, tag):
    source = base / ("bundle-%s.c" % tag)
    source.write_text("int phx_drill_bundle_%s(void) { return %d; }\n" % (tag, ord(tag[0])))
    out = base / ("NVMTLDriver-%s" % tag)
    checked(["clang", "-arch", "x86_64", "-bundle", "-o", str(out), str(source)])
    return out


def compile_dylib(base, tag):
    source = base / ("dylib-%s.c" % tag)
    source.write_text("int phx_drill_dylib_%s(void) { return %d; }\n" % (tag, ord(tag[0])))
    out = base / ("libvulkan_radeon-%s.dylib" % tag)
    checked(["clang", "-arch", "x86_64", "-dynamiclib", "-install_name",
             "@rpath/libvulkan_radeon.dylib", "-o", str(out), str(source)])
    return out


def make_bundle(base, root, rel, tag, resource_text):
    exe = compile_exe(base, tag)
    bundle = root / rel
    (bundle / "Contents/MacOS").mkdir(parents=True)
    (bundle / "Contents/_CodeSignature").mkdir()
    (bundle / "Contents/Resources").mkdir()
    shutil.copy2(exe, bundle / "Contents/MacOS/NVMTLDriver")
    with open(bundle / "Contents/Info.plist", "wb") as handle:
        plistlib.dump({"CFBundleIdentifier": "com.nullmoth.NVMTLDriver",
                       "CFBundleExecutable": "NVMTLDriver",
                       "CFBundleName": "NVMTLDriver",
                       "CFBundleVersion": "1.0",
                       "CFBundlePackageType": "BNDL"}, handle)
    (bundle / ("Contents/Resources/resource-%s.txt" % tag)).write_text(resource_text)
    checked(["codesign", "--force", "--sign", "-", "--identifier", "com.nullmoth.NVMTLDriver",
             str(bundle)])
    return bundle


def make_dylib(base, root, rel, tag):
    dylib = compile_dylib(base, tag)
    target = root / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(dylib, target)
    checked(["codesign", "--force", "--sign", "-", str(target)])
    return target


def make_conf(root, rel, text):
    target = root / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(text)
    return target


def make_root(base, layout="alias"):
    root = base / "root"
    root.mkdir(parents=True)
    (root / ".phx-trial-sandbox").write_text("offline drill\n")
    if layout == "alias":
        make_bundle(base, root, BUNDLE_REL, "pg", "unchanged resource\n")
        dylib = make_dylib(base, root, DYLIB_REL, "pg")
        conf = make_conf(root, CONF_REL, "NVMTL_OTHER=1\nNVMTL_KEEP=yes\n")
        gb = root / "Library/GPUBundles"
        (gb / "nvmtl").mkdir(parents=True)
        os.symlink(root / BUNDLE_REL, gb / "NVMTLDriver.bundle")
        os.link(dylib, root / GB_DYLIB_REL)
        os.link(conf, root / GB_CONF_REL)
    elif layout == "distinct":
        make_bundle(base, root, GB_BUNDLE_REL, "ga", "gb-bundle resource\n")
        make_dylib(base, root, GB_DYLIB_REL, "ga")
        make_conf(root, GB_CONF_REL, "NVMTL_SIDE=gb\nNVMTL_KEEP=gb\n")
        make_bundle(base, root, BUNDLE_REL, "pg", "pg-bundle resource\n")
        make_dylib(base, root, DYLIB_REL, "pg")
        make_conf(root, CONF_REL, "NVMTL_SIDE=pg\nNVMTL_KEEP=pg\n")
    else:
        raise AssertionError("unknown layout %r" % layout)
    return root


def snapshot(root, layout="alias"):
    """Everything recovery must restore byte-for-byte, with link identities."""
    if layout == "alias":
        bundle_paths = [root / BUNDLE_REL]
        dylib_groups = [[root / DYLIB_REL, root / GB_DYLIB_REL]]
        conf_groups = [[root / CONF_REL, root / GB_CONF_REL]]
    else:
        bundle_paths = [root / GB_BUNDLE_REL, root / BUNDLE_REL]
        dylib_groups = [[root / GB_DYLIB_REL], [root / DYLIB_REL]]
        conf_groups = [[root / GB_CONF_REL], [root / CONF_REL]]
    bundles = []
    for bundle in bundle_paths:
        resources = {path.name: sha(path) for path in (bundle / "Contents/Resources").iterdir()
                     if path.is_file()}
        bundles.append({
            "path": str(bundle),
            "plist": sha(bundle / "Contents/Info.plist"),
            "resources": resources,
            "exe": sha(bundle / "Contents/MacOS/NVMTLDriver"),
            "code": sha(bundle / CODESIGN_REL),
        })
    dylibs = []
    for group in dylib_groups:
        st = os.lstat(group[0])
        dylibs.append({"paths": [str(path) for path in group], "sha": sha(group[0]),
                       "inos": [(os.lstat(path).st_dev, os.lstat(path).st_ino) for path in group],
                       "frozen_ino": (st.st_dev, st.st_ino)})
    confs = []
    for group in conf_groups:
        st = os.lstat(group[0])
        confs.append({"paths": [str(path) for path in group],
                      "bytes": group[0].read_bytes(), "frozen_ino": (st.st_dev, st.st_ino)})
    return {"bundles": bundles, "dylibs": dylibs, "confs": confs}


def assert_live(root, layout, want, label):
    cur = snapshot(root, layout)
    for index, (before, after) in enumerate(zip(want["bundles"], cur["bundles"])):
        assert after["exe"] == before["exe"], label + ": bundle %d executable differs" % index
        assert after["plist"] == before["plist"], label + ": bundle %d plist differs" % index
        assert after["resources"] == before["resources"], label + ": bundle %d resources differ" % index
        assert after["code"] == before["code"], label + ": bundle %d CodeResources differs" % index
        checked(["codesign", "--verify", "--deep", "--strict", after["path"]])
    for index, (before, after) in enumerate(zip(want["dylibs"], cur["dylibs"])):
        assert after["sha"] == before["sha"], label + ": dylib %d bytes differ" % index
        assert len(set(after["inos"])) == 1, label + ": dylib %d hard links were split" % index
        checked(["codesign", "--verify", "--strict", after["paths"][0]])
    for index, (before, after) in enumerate(zip(want["confs"], cur["confs"])):
        assert after["bytes"] == before["bytes"], label + ": conf %d bytes differ" % index
        assert after["frozen_ino"] == before["frozen_ino"], label + ": conf %d inode changed" % index
        assert len({os.lstat(path).st_ino for path in after["paths"]}) == 1, \
            label + ": conf %d link set split" % index


def env_for(root, extra=None):
    env = {key: value for key, value in os.environ.items() if key not in NO_FAULTS}
    env["PHX_TRIAL_ROOT"] = str(root)
    env["PHX_TRIAL_TEST"] = "1"
    if extra:
        env.update(extra)
    return env


def stage(root, backup, selection="--both", extra=None, layout="alias"):
    return subprocess.run([str(WRAPPER), "stage", selection, "--backup", str(backup)],
                          env=env_for(root, extra), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def recover(root, backup, extra=None):
    return subprocess.run([str(WRAPPER), "recover", "--backup", str(backup)],
                          env=env_for(root, extra), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def state(backup):
    return json.loads((backup / "state.json").read_text())


def test_roundtrip(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-roundtrip"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    assert data["status"] == "staged", data["status"]
    assert [t["id"] for t in data["targets"]] == ["bundle-0-exe", "dylib-0", "conf-0"], data["targets"]
    installed = snapshot(root)
    post = {t["id"]: t["post_sha256"] for t in data["targets"]}
    assert installed["bundles"][0]["exe"] == post["bundle-0-exe"]
    assert installed["dylibs"][0]["sha"] == post["dylib-0"]
    assert len(set(installed["dylibs"][0]["inos"])) == 1, "grouped dylib links were split"
    assert b"NVMTL_PHX_SURFSHARE=1" in installed["confs"][0]["bytes"]
    assert installed["confs"][0]["frozen_ino"] == orig["confs"][0]["frozen_ino"]
    assert installed["bundles"][0]["plist"] == orig["bundles"][0]["plist"]
    assert installed["bundles"][0]["resources"] == orig["bundles"][0]["resources"]
    assert installed["bundles"][0]["code"] == orig["bundles"][0]["code"]
    checked(["codesign", "--verify", "--deep", "--strict", installed["bundles"][0]["path"]])
    checked(["codesign", "--verify", "--strict", installed["dylibs"][0]["paths"][0]])

    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert state(backup)["status"] == "recovered"
    assert_live(root, "alias", orig, "roundtrip")


def test_hardlinks_and_coderesources(base):
    root = make_root(base)
    orig = snapshot(root)
    assert os.lstat(root / DYLIB_REL).st_nlink == 2
    assert os.lstat(root / CONF_REL).st_nlink == 2
    backup = root / "private/tmp/backup-links"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    ids = [t["id"] for t in data["targets"]]
    assert "bundle-0-code" not in ids, "no-op CodeResources must not be a write target"
    installed = snapshot(root)
    assert installed["confs"][0]["frozen_ino"] == orig["confs"][0]["frozen_ino"]
    assert len(set(installed["dylibs"][0]["inos"])) == 1
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "hardlinks")


def test_partial_binary_hardlink_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-partial"
    result = stage(root, backup, selection="--gpubundles")
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "dylib-hardlink-not-covered" in result.stderr, result.stderr
    assert not backup.exists(), "a refused preflight must leave no backup directory"
    assert_live(root, "alias", orig, "partial-binary")


def test_partial_conf_hardlink_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    gb = root / GB_DYLIB_REL
    independent = base / "independent.dylib"
    shutil.copy2(gb, independent)
    gb.unlink()
    shutil.copy2(independent, gb)
    assert os.lstat(gb).st_nlink == 1
    assert os.lstat(root / CONF_REL).st_nlink == 2
    backup = root / "private/tmp/backup-partial-conf"
    result = stage(root, backup, selection="--gpubundles")
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "conf-hardlink-not-covered" in result.stderr, result.stderr
    assert not backup.exists(), "a refused preflight must leave no backup directory"
    # This drill deliberately splits the dylib aliases, so only byte identity
    # is meaningful here; the conf link set is still one inode.
    cur = snapshot(root)
    assert cur["dylibs"][0]["sha"] == orig["dylibs"][0]["sha"]
    assert cur["confs"][0]["bytes"] == orig["confs"][0]["bytes"]
    assert cur["confs"][0]["frozen_ino"] == orig["confs"][0]["frozen_ino"]
    assert cur["bundles"][0]["exe"] == orig["bundles"][0]["exe"]


def test_bad_signature_refused_before_write(base):
    root = make_root(base)
    orig = snapshot(root)
    stub = base / "fake-codesign"
    stub.write_text("#!/bin/sh\nexit 0\n")
    stub.chmod(0o755)
    backup = root / "private/tmp/backup-badsig"
    result = stage(root, backup, extra={"PHX_TRIAL_SIGN": str(stub)})
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "signature-invalid" in result.stderr, result.stderr
    assert not backup.exists()
    assert_live(root, "alias", orig, "badsig")


def test_bad_backup_refuses_recover(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-bad"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    target = next(t for t in data["targets"] if t["id"] == "dylib-0")
    with open(backup / target["backup"], "ab") as handle:
        handle.write(b"corrupt")
    before = snapshot(root)
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    after = snapshot(root)
    assert after["dylibs"][0]["sha"] == before["dylibs"][0]["sha"], "recovery wrote despite a bad backup"
    assert after["bundles"][0]["exe"] == before["bundles"][0]["exe"]
    assert after["confs"][0]["bytes"] == before["confs"][0]["bytes"]


def test_partial_dylib_path_failure_rolls_back(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-partial-dylib"
    result = stage(root, backup, extra={"PHX_TRIAL_FAIL_DYLIB_PATH": "1"})
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "test-fault-injected" in result.stderr, result.stderr
    data = state(backup)
    assert data["status"] == "rolled-back", data
    assert data["rollback_errors"] == []
    assert_live(root, "alias", orig, "partial-dylib")


def test_changed_live_refuses_recover(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-changed-live"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    dylib = root / DYLIB_REL
    dylib.write_bytes(b"changed by another process\n")
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert dylib.read_bytes() == b"changed by another process\n", "recover overwrote an unexpected file"


def test_conf_inode_change_refuses_recover(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-conf-inode"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    conf = root / CONF_REL
    replacement = base / "replacement.conf"
    replacement.write_bytes(conf.read_bytes())
    os.replace(replacement, conf)
    before = conf.read_bytes()
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert conf.read_bytes() == before, "recover wrote through a replaced conf inode"
    assert os.lstat(root / GB_CONF_REL).st_ino != os.lstat(conf).st_ino


def test_second_target_failure_rolls_back(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-partial-fail"
    result = stage(root, backup, extra={"PHX_TRIAL_FAIL_AFTER": "1"})
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "test-fault-injected" in result.stderr, result.stderr
    data = state(backup)
    assert data["status"] == "rolled-back", data
    assert data["rollback_errors"] == []
    assert data["mutation_started"] is True
    assert all((backup / target["backup"]).is_file() for target in data["targets"]), \
        "the frozen originals must survive a rollback"
    assert_live(root, "alias", orig, "second-target")


def test_wrong_live_identity_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    plist = root / BUNDLE_REL / "Contents/Info.plist"
    with open(plist, "wb") as handle:
        plistlib.dump({"CFBundleIdentifier": "com.example.Other",
                       "CFBundleExecutable": "NVMTLDriver"}, handle)
    backup = root / "private/tmp/backup-wrong"
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "bundle-identity-mismatch" in result.stderr, result.stderr
    assert not backup.exists()
    cur = snapshot(root)
    assert cur["bundles"][0]["exe"] == orig["bundles"][0]["exe"]
    assert cur["dylibs"][0]["sha"] == orig["dylibs"][0]["sha"]


def test_unwritable_target_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    target_dir = (root / DYLIB_REL).parent
    target_dir.chmod(0o555)
    try:
        backup = root / "private/tmp/backup-unwritable"
        result = stage(root, backup)
        assert result.returncode == 2, (result.returncode, result.stderr)
        assert "directory-not-writable" in result.stderr, result.stderr
        assert not backup.exists()
        assert_live(root, "alias", orig, "unwritable")
    finally:
        target_dir.chmod(0o755)


def test_hidden_atomic_link_allowed(base):
    root = make_root(base)
    orig = snapshot(root)
    original_dylib = (root / DYLIB_REL).read_bytes()
    sysn = root / DYLIB_REL
    hidden = sysn.parent / ".libvulkan_radeon.dylib.link.999"
    os.link(sysn, hidden)
    assert os.lstat(sysn).st_nlink == 3
    backup = root / "private/tmp/backup-hidden-link"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    assert snapshot(root)["dylibs"][0]["sha"] != orig["dylibs"][0]["sha"]
    assert hidden.read_bytes() == original_dylib, "hidden atomic link must keep the live bytes"
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "hidden-link")
    assert hidden.read_bytes() == original_dylib


def test_unexpected_hidden_link_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    sysn = root / DYLIB_REL
    os.link(sysn, sysn.parent / ".unexpected.link.1")
    backup = root / "private/tmp/backup-unexpected-hidden"
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "dylib-extra-hardlink" in result.stderr, result.stderr
    assert not backup.exists()
    assert_live(root, "alias", orig, "unexpected-hidden")


def test_status_reports_candidate_and_live(base):
    root = make_root(base)
    result = subprocess.run([str(WRAPPER), "status", "--both"], env=env_for(root),
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    manifest = json.loads((PACKAGE / "manifest.json").read_text())
    assert report["manifest"]["candidate_nvmtl"] == manifest["pairs"]["candidate"]["nvmtl"]["sha256"]
    assert report["manifest"]["candidate_mesa"] == manifest["pairs"]["candidate"]["mesa"]["sha256"]
    assert any(entry.get("sha256") for entry in report["live"])


# ---- backup ownership ----------------------------------------------------------------------------------------------
def test_preexisting_backup_dir_preserved(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/existing"
    backup.mkdir(parents=True)
    sentinel = backup / "sentinel.txt"
    sentinel.write_text("keep me\n")
    ino = os.lstat(backup).st_ino
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "backup-exists" in result.stderr, result.stderr
    assert backup.is_dir() and os.lstat(backup).st_ino == ino
    assert sentinel.read_text() == "keep me\n"
    assert sorted(path.name for path in backup.iterdir()) == ["sentinel.txt"]
    assert_live(root, "alias", orig, "existing-backup-dir")


def test_preexisting_backup_file_preserved(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/existing-file"
    backup.parent.mkdir(parents=True, exist_ok=True)
    backup.write_text("not a directory\n")
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "backup-exists" in result.stderr, result.stderr
    assert backup.is_file() and backup.read_text() == "not a directory\n"
    assert_live(root, "alias", orig, "existing-backup-file")


def test_backup_symlink_target_preserved(base):
    root = make_root(base)
    orig = snapshot(root)
    real = root / "private/tmp/real-backup"
    real.mkdir(parents=True)
    sentinel = real / "sentinel.txt"
    sentinel.write_text("survive\n")
    link = root / "private/tmp/backup-link"
    os.symlink(real, link)
    result = stage(root, link)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "backup-exists" in result.stderr, result.stderr
    assert real.is_dir() and sentinel.read_text() == "survive\n"
    assert sorted(path.name for path in real.iterdir()) == ["sentinel.txt"]
    assert_live(root, "alias", orig, "backup-symlink")


def test_concurrent_starts_one_owner(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-race"
    argv = [str(WRAPPER), "stage", "--both", "--backup", str(backup)]
    env = env_for(root)
    first = subprocess.Popen(argv, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    second = subprocess.Popen(argv, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out1, err1 = first.communicate(timeout=120)
    out2, err2 = second.communicate(timeout=120)
    codes = sorted([first.returncode, second.returncode])
    assert codes == [0, 2], (codes, err1, err2)
    loser = err1 if first.returncode == 2 else err2
    # The loser is refused either at the exclusive backup creation or at the
    # target-directory lock, whichever it reaches first; either way exactly
    # one process owns the stage and the other wrote nothing.
    assert "backup-exists" in loser or "target-busy" in loser, loser
    assert state(backup)["status"] == "staged"
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "concurrent-starts")


def test_existing_parent_sentinel_survives(base):
    root = make_root(base)
    orig = snapshot(root)
    parent = root / "private/tmp"
    parent.mkdir(parents=True)
    sentinel = parent / "parent-sentinel.txt"
    sentinel.write_text("parent stays\n")
    stub = base / "fake-codesign"
    stub.write_text("#!/bin/sh\nexit 1\n")
    stub.chmod(0o755)
    backup = parent / "backup-fails-after-create"
    result = stage(root, backup, extra={"PHX_TRIAL_SIGN": str(stub)})
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert not backup.exists(), "the owned backup should be cleaned before any live write"
    assert parent.is_dir() and sentinel.read_text() == "parent stays\n"
    assert_live(root, "alias", orig, "parent-sentinel")


# ---- two distinct bundles ------------------------------------------------------------------------------------------
def test_two_distinct_bundles_roundtrip(base):
    root = make_root(base, layout="distinct")
    orig = snapshot(root, "distinct")
    assert orig["bundles"][0]["resources"] != orig["bundles"][1]["resources"]
    assert orig["dylibs"][0]["sha"] != orig["dylibs"][1]["sha"]
    backup = root / "private/tmp/backup-two"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    ids = [t["id"] for t in data["targets"]]
    assert ids == ["bundle-0-exe", "bundle-1-exe", "dylib-0", "dylib-1", "conf-0", "conf-1"], ids
    assert data["status"] == "staged"
    post = {t["id"]: t["post_sha256"] for t in data["targets"]}
    installed = snapshot(root, "distinct")
    assert installed["bundles"][0]["exe"] == post["bundle-0-exe"]
    assert installed["bundles"][1]["exe"] == post["bundle-1-exe"]
    assert installed["bundles"][0]["exe"] != installed["bundles"][1]["exe"]
    # Both live dylibs are replaced by the same packaged candidate bytes; the
    # two bundles differ in their live resources, not in the staged dylib.
    assert installed["dylibs"][0]["sha"] == post["dylib-0"]
    assert installed["dylibs"][1]["sha"] == post["dylib-1"]
    for index in (0, 1):
        assert installed["bundles"][index]["resources"] == orig["bundles"][index]["resources"]
        assert installed["bundles"][index]["plist"] == orig["bundles"][index]["plist"]
        checked(["codesign", "--verify", "--deep", "--strict", installed["bundles"][index]["path"]])
        checked(["codesign", "--verify", "--strict", installed["dylibs"][index]["paths"][0]])
        assert b"NVMTL_PHX_SURFSHARE=1" in installed["confs"][index]["bytes"]
        assert installed["confs"][index]["frozen_ino"] == orig["confs"][index]["frozen_ino"]
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "distinct", orig, "two-bundles")


def test_two_distinct_bundles_second_group_rolls_back(base):
    root = make_root(base, layout="distinct")
    orig = snapshot(root, "distinct")
    backup = root / "private/tmp/backup-two-rollback"
    result = stage(root, backup, extra={"PHX_TRIAL_FAIL_AFTER": "2"})
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "test-fault-injected" in result.stderr, result.stderr
    data = state(backup)
    assert data["status"] == "rolled-back", data
    assert data["rollback_errors"] == []
    assert data["written"] == ["bundle-0-exe", "bundle-1-exe"], data["written"]
    assert_live(root, "distinct", orig, "two-bundles-rollback")


def test_alias_duplicates_dedupe(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-dedupe"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    assert [t["id"] for t in data["targets"]] == ["bundle-0-exe", "dylib-0", "conf-0"], data["targets"]
    assert len(data["targets"][1]["paths"]) == 2, "the two dylib aliases must be one target"
    assert len(data["targets"][2]["paths"]) == 2, "the two conf aliases must be one target"
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "dedupe")


def test_conf_inode_written_once(base):
    root = make_root(base)
    orig = snapshot(root)
    log = base / "writes.log"
    backup = root / "private/tmp/backup-write-once"
    result = stage(root, backup, extra={"PHX_TRIAL_WRITE_LOG": str(log)})
    assert result.returncode == 0, result.stderr
    lines = log.read_text().splitlines()
    assert len(lines) == 1, lines
    assert Path(lines[0]) == root / GB_CONF_REL
    result = recover(root, backup, extra={"PHX_TRIAL_WRITE_LOG": str(log)})
    assert result.returncode == 0, result.stderr
    lines = log.read_text().splitlines()
    assert len(lines) == 2, lines
    assert lines[0] == lines[1]
    assert_live(root, "alias", orig, "write-once")


# ---- interruption vs drift -----------------------------------------------------------------------------------------
def test_crash_mid_stage_recover(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-crash-stage"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_AFTER": "0"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    assert data["status"] == "staging", data["status"]
    assert data["mutation_started"] is True
    assert data["written"] == ["bundle-0-exe"], data["written"]
    assert snapshot(root)["bundles"][0]["exe"] == data["targets"][0]["post_sha256"]
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "crash-stage")


def test_crash_mid_conf_write_recover(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-crash-conf"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": "3"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    assert data["status"] == "staging", data["status"]
    assert data["progress"]["conf-0"]["operation"] == "install"
    assert data["progress"]["conf-0"]["phase"] == "begin"
    conf = root / CONF_REL
    broken = conf.read_bytes()
    assert broken != orig["confs"][0]["bytes"] and len(broken) == 3, broken
    assert os.lstat(root / GB_CONF_REL).st_ino == os.lstat(conf).st_ino
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "crash-conf")


def test_operator_conf_drift_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-drift"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    conf = root / CONF_REL
    staged = conf.read_bytes()
    with open(conf, "ab") as handle:
        handle.write(b"OPERATOR_EDIT=1\n")
    drifted = conf.read_bytes()
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert conf.read_bytes() == drifted, "recover silently discarded an unrelated config edit"
    assert snapshot(root)["bundles"][0]["exe"] == next(
        t["post_sha256"] for t in data["targets"] if t["id"] == "bundle-0-exe")
    # Removing the unrelated edit restores the supported staged state, and a
    # retry then recovers the original bytes through the same inode.
    with open(conf, "wb") as handle:
        handle.write(staged)
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "drift-retry")


def test_backup_busy_refuses_recover(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-busy"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    holder = base / "hold.py"
    holder.write_text(
        "import fcntl, os, sys, time\n"
        "fd = os.open(sys.argv[1], os.O_RDWR)\n"
        "fcntl.flock(fd, fcntl.LOCK_EX)\n"
        "open(sys.argv[2], 'w').write('ready')\n"
        "time.sleep(120)\n")
    ready = base / "holder-ready"
    process = subprocess.Popen([sys.executable, str(holder), str(backup / "lock"), str(ready)])
    try:
        deadline = time.time() + 20
        while not ready.exists() and time.time() < deadline:
            time.sleep(0.05)
        assert ready.exists(), "lock holder did not start"
        before = snapshot(root)
        result = recover(root, backup)
        assert result.returncode == 2, (result.returncode, result.stderr)
        assert "backup-busy" in result.stderr, result.stderr
        after = snapshot(root)
        assert after["bundles"][0]["exe"] == before["bundles"][0]["exe"]
        assert after["confs"][0]["bytes"] == before["confs"][0]["bytes"]
    finally:
        process.kill()
        process.wait()
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr


def test_target_busy_refuses_stage(base):
    root = make_root(base)
    orig = snapshot(root)
    holder = base / "hold-dir.py"
    holder.write_text(
        "import fcntl, os, sys, time\n"
        "fd = os.open(sys.argv[1], os.O_RDONLY)\n"
        "fcntl.flock(fd, fcntl.LOCK_EX)\n"
        "open(sys.argv[2], 'w').write('ready')\n"
        "time.sleep(120)\n")
    ready = base / "dir-ready"
    process = subprocess.Popen([sys.executable, str(holder),
                                str((root / GB_DYLIB_REL).parent), str(ready)])
    try:
        deadline = time.time() + 20
        while not ready.exists() and time.time() < deadline:
            time.sleep(0.05)
        assert ready.exists(), "directory lock holder did not start"
        backup = root / "private/tmp/backup-target-busy"
        result = stage(root, backup)
        assert result.returncode == 2, (result.returncode, result.stderr)
        assert "target-busy" in result.stderr, result.stderr
        assert not backup.exists(), "a busy target must not leave a backup behind"
        assert_live(root, "alias", orig, "target-busy")
    finally:
        process.kill()
        process.wait()


def test_recover_tolerates_stale_device_number(base):
    # A reboot can change st_dev for the same APFS volume while the inode is unchanged.  The frozen device in
    # the state (backup and per-target metadata) is then a stale anchor: recovery must accept the SAME inode on
    # the CURRENT root volume, and must not rewrite the frozen numbers while doing so.
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-dev"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    stale = 123456789
    data["backup_dev"] = stale
    conf_targets = [t for t in data["targets"] if t["kind"] == "conf"]
    assert len(conf_targets) == 1
    for entry in conf_targets[0]["paths"]:
        entry["meta"]["dev"] = stale
    (backup / "state.json").write_text(json.dumps(data))

    # The old preflight compared (st_dev, st_ino) to this frozen pair, so it refused exactly here: the live
    # inode is the frozen one, but the live device is not the recorded one.
    live = os.lstat(root / CONF_REL)
    assert live.st_ino == conf_targets[0]["inode"]
    assert live.st_dev != conf_targets[0]["paths"][0]["meta"]["dev"]

    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "stale-device")
    # Recovery accepted the live device for this run only; the durable metadata keeps the frozen number.
    again = state(backup)
    assert again["backup_dev"] == stale
    assert all(entry["meta"]["dev"] == stale for target in again["targets"]
               if target["kind"] == "conf" for entry in target["paths"])


def load_trial_stage():
    import importlib.util
    path = PACKAGE / "trial_stage.py"
    spec = importlib.util.spec_from_file_location("phx_trial_stage_under_test", str(path))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fake_stat(real, dev=None, ino=None, nlink=None):
    fields = list(real)
    if dev is not None:
        fields[2] = dev
    if ino is not None:
        fields[1] = ino
    if nlink is not None:
        fields[3] = nlink
    return os.stat_result(fields)


def test_conf_link_volume_guard(base):
    # Unit-level guard for the same-volume reboot rule: a device change is admitted only while the inode is the
    # frozen one and the file is on the run's current root volume.  Replaced inodes, a split link set and a
    # changed link count still refuse, with or without the device change.
    from unittest import mock

    tool = load_trial_stage()
    root = base / "guard-root"
    root.mkdir()
    conf = root / "nvrm610.conf"
    alias = root / "alias.conf"
    conf.write_text("NVMTL_X=1\n")
    os.link(conf, alias)
    st = os.lstat(conf)
    target = {
        "inode": st.st_ino,
        "paths": [{"path": str(conf), "meta": {"dev": st.st_dev, "ino": st.st_ino}},
                  {"path": str(alias), "meta": {"dev": st.st_dev, "ino": st.st_ino}}],
    }
    real_lstat = os.lstat
    new_dev = st.st_dev + 7

    def on_new_volume(path, ino=None, nlink=None, split_alias=False):
        real = real_lstat(path)
        if Path(path) == conf:
            return fake_stat(real, dev=new_dev, ino=ino, nlink=nlink)
        if Path(path) == alias:
            return fake_stat(real, dev=new_dev, ino=(real.st_ino + 1 if split_alias else ino))
        if Path(path) == root:
            return fake_stat(real, dev=new_dev)
        return real

    # Same inode, changed device, same current volume: the reboot-shaped case succeeds.
    with mock.patch.object(tool.os, "lstat", side_effect=on_new_volume):
        live = tool.check_conf_links(target, str(root))
    assert (live.st_dev, live.st_ino) == (new_dev, st.st_ino)
    # ... and the legacy fixed-pair comparison is precisely what would have refused it.
    assert (live.st_dev, live.st_ino) != (st.st_dev, target["inode"])

    # Same inode, changed device, but the file is NOT on the run's root volume: refused.
    def other_volume(path):
        real = real_lstat(path)
        if Path(path) in (conf, alias):
            return fake_stat(real, dev=new_dev)
        return real   # the root still reports the original device
    with mock.patch.object(tool.os, "lstat", side_effect=other_volume):
        try:
            tool.check_conf_links(target, str(root))
            raise AssertionError("a conf on another volume was accepted")
        except tool.Refused as exc:
            assert exc.reason == "conf-device-changed", exc.reason

    # A replaced inode refuses even when the device matches the current volume.
    with mock.patch.object(tool.os, "lstat", side_effect=lambda p: on_new_volume(p, ino=st.st_ino + 1)):
        try:
            tool.check_conf_links(target, str(root))
            raise AssertionError("a replaced inode was accepted")
        except tool.Refused as exc:
            assert exc.reason == "conf-inode-changed", exc.reason

    # One alias pointing at a different inode is still a split link set.
    with mock.patch.object(tool.os, "lstat",
                           side_effect=lambda p: on_new_volume(p, split_alias=True)):
        try:
            tool.check_conf_links(target, str(root))
            raise AssertionError("a split link set was accepted")
        except tool.Refused as exc:
            assert exc.reason == "conf-hardlink-set-split", exc.reason

    # A changed link count is still refused.
    with mock.patch.object(tool.os, "lstat", side_effect=lambda p: on_new_volume(p, nlink=1)):
        try:
            tool.check_conf_links(target, str(root))
            raise AssertionError("a changed link count was accepted")
        except tool.Refused as exc:
            assert exc.reason == "conf-hardlink-set-changed", exc.reason

    # write_in_place pins the ONE write to the live device, so a device change between preflight and the write
    # cannot be silently followed.
    payload = b"NVMTL_X=2\n"
    import hashlib
    digest = hashlib.sha256(payload).hexdigest()
    tool.write_in_place(str(conf), payload, digest, target["paths"][0]["meta"], test=False,
                        expect_dev=st.st_dev)
    assert conf.read_bytes() == payload
    with mock.patch.object(tool.os, "lstat",
                           side_effect=lambda p: fake_stat(real_lstat(p), dev=st.st_dev + 1)):
        try:
            tool.write_in_place(str(conf), payload, digest, target["paths"][0]["meta"], test=False,
                                expect_dev=st.st_dev)
            raise AssertionError("a mid-run device change was written through")
        except tool.Refused as exc:
            assert exc.reason == "conf-inode-changed", exc.reason
    assert conf.read_bytes() == payload


def test_conf_write_rechecks_the_opened_inode(base):
    # lstat() and open() are separate lookups.  A concurrent rename between them can put a DIFFERENT regular file
    # at the conf path; O_NOFOLLOW does not stop that.  The write must re-validate the descriptor it actually
    # opened (regular file, same device and the frozen inode) before ftruncate, and leave a substitute untouched.
    import hashlib
    from unittest import mock

    tool = load_trial_stage()
    root = base / "write-race"
    root.mkdir()
    conf = root / "nvrm610.conf"
    conf.write_text("NVMTL_X=1\n")
    st = os.lstat(conf)
    meta = {"dev": st.st_dev, "ino": st.st_ino}
    payload = b"NVMTL_X=2\n"
    digest = hashlib.sha256(payload).hexdigest()

    substitute = root / "substitute.conf"
    substitute.write_text("SUBSTITUTE-BYTES\n")
    sub_st = os.lstat(substitute)
    real_open = os.open

    def swapping_open(path, flags, *args, **kwargs):
        # Runs after write_in_place's lstat(): the subsequent open names another regular file (new inode).
        os.replace(substitute, conf)
        return real_open(path, flags, *args, **kwargs)

    with mock.patch.object(tool.os, "open", side_effect=swapping_open):
        try:
            tool.write_in_place(str(conf), payload, digest, meta)
            raise AssertionError("a substituted regular file was written through")
        except tool.Refused as exc:
            assert exc.reason == "conf-inode-changed", exc.reason

    # Refused BEFORE ftruncate: the substitute keeps its bytes and identity (nothing was written to it).
    assert conf.read_bytes() == b"SUBSTITUTE-BYTES\n"
    now = os.lstat(conf)
    assert (now.st_dev, now.st_ino) == (sub_st.st_dev, sub_st.st_ino)
    # The same descriptor check is what a legitimate write passes, so an unchanged file still writes normally.
    tool.write_in_place(str(conf), payload, digest, {"dev": now.st_dev, "ino": now.st_ino})
    assert conf.read_bytes() == payload


def test_state_from_other_backup_refused(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-owner"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    before = snapshot(root)
    other = root / "private/tmp/backup-other"
    shutil.copytree(backup, other)
    data = json.loads((other / "state.json").read_text())
    data["backup"] = str(other)
    (other / "state.json").write_text(json.dumps(data))
    result = recover(root, other)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "backup-owner-mismatch" in result.stderr, result.stderr
    after = snapshot(root)
    assert after["bundles"][0]["exe"] == before["bundles"][0]["exe"]
    assert after["confs"][0]["bytes"] == before["confs"][0]["bytes"]


def test_drift_after_interrupted_install_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-drift-after-crash"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": "3"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    assert data["progress"]["conf-0"]["operation"] == "install"
    conf = root / CONF_REL
    assert conf.read_bytes() == b"NVM"
    installed = snapshot(root)
    installed_exe = next(t["post_sha256"] for t in data["targets"] if t["id"] == "bundle-0-exe")
    assert installed["bundles"][0]["exe"] == installed_exe
    # An unrelated edit appended to the genuine fragment is not a prefix of
    # the intended staged payload: recovery must refuse before writing.
    with open(conf, "ab") as handle:
        handle.write(b"\nNVMTL_OPERATOR_EDIT=survive\n")
    drifted = conf.read_bytes()
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert conf.read_bytes() == drifted, "recover clobbered a post-interruption edit"
    after = snapshot(root)
    assert after["bundles"][0]["exe"] == installed_exe, "recover wrote after a refused preflight"
    assert after["dylibs"][0]["sha"] == installed["dylibs"][0]["sha"]
    # Restoring the exact proven fragment is still a supported retry.
    conf.write_bytes(b"NVM")
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "drift-after-crash-retry")


def test_forged_conf_progress_endpoints_refused(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-forged-progress"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": "3"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    conf = root / CONF_REL
    assert conf.read_bytes() == b"NVM"
    # The fragment is a prefix of the staged payload, but this record claims a
    # restore whose endpoint pair is the install pair.  Endpoint identity is
    # part of admission, so the record cannot license the fragment.
    data = state(backup)
    data["progress"]["conf-0"]["operation"] = "restore"
    (backup / "state.json").write_text(json.dumps(data))
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert conf.read_bytes() == b"NVM"
    # The genuine install record still recovers the trial.
    data["progress"]["conf-0"]["operation"] = "install"
    (backup / "state.json").write_text(json.dumps(data))
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "forged-progress-retry")


def test_interrupted_restore_retry(base):
    root = make_root(base)
    orig = snapshot(root)
    orig_bytes = orig["confs"][0]["bytes"]
    backup = root / "private/tmp/backup-crash-restore"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    result = recover(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": "4"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    progress = data["progress"]["conf-0"]
    assert progress["operation"] == "restore", progress
    assert progress["phase"] == "begin"
    conf = root / CONF_REL
    assert conf.read_bytes() == orig_bytes[:4], conf.read_bytes()
    assert os.lstat(root / GB_CONF_REL).st_ino == os.lstat(conf).st_ino
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "crash-restore-retry")
    assert not (state(backup).get("progress") or {}).get("conf-0")


def test_repeated_interruption_history_admits_earlier_fragment(base):
    root = make_root(base)
    orig = snapshot(root)
    orig_len = len(orig["confs"][0]["bytes"])
    # This fragment includes bytes past the original length, so it is a prefix
    # of the staged install payload but NOT a prefix of the restore payload.
    # After the retry records a restore attempt but crashes before truncating,
    # only the carried install history can prove the leftover fragment.
    backup = root / "private/tmp/backup-repeat-crash"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": str(orig_len + 5)})
    assert result.returncode == 137, (result.returncode, result.stderr)
    fragment = (root / CONF_REL).read_bytes()
    assert len(fragment) == orig_len + 5 and fragment[:orig_len] == orig["confs"][0]["bytes"]
    result = recover(root, backup, extra={"PHX_TRIAL_CRASH_BEFORE_CONF_WRITE": "1"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    progress = data["progress"]["conf-0"]
    assert progress["operation"] == "restore", progress
    assert any(item.get("operation") == "install" for item in progress.get("history") or []), progress
    assert (root / CONF_REL).read_bytes() == fragment
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_live(root, "alias", orig, "repeat-crash-history")


def test_durable_restore_progress_blocks_later_drift(base):
    root = make_root(base)
    orig = snapshot(root)
    backup = root / "private/tmp/backup-durable-restore"
    result = stage(root, backup, extra={"PHX_TRIAL_CRASH_CONF_BYTES": "3"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    assert state(backup)["progress"]["conf-0"]["operation"] == "install"
    result = recover(root, backup, extra={"PHX_TRIAL_CRASH_AFTER_RESTORE": "conf-0"})
    assert result.returncode == 137, (result.returncode, result.stderr)
    data = state(backup)
    # The verified restore withdrew the begin record durably; a later crash
    # cannot leave stale permission to accept a third hash.
    assert "conf-0" not in (data.get("progress") or {}), data.get("progress")
    conf = root / CONF_REL
    assert conf.read_bytes() == orig["confs"][0]["bytes"]
    assert os.lstat(root / GB_CONF_REL).st_ino == os.lstat(conf).st_ino
    with open(conf, "ab") as handle:
        handle.write(b"\nNVMTL_OPERATOR_EDIT=late\n")
    drifted = conf.read_bytes()
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    assert conf.read_bytes() == drifted, "a completed restore left stale third-hash permission"


CASES = [
    test_roundtrip,
    test_hardlinks_and_coderesources,
    test_partial_binary_hardlink_refused,
    test_partial_conf_hardlink_refused,
    test_bad_signature_refused_before_write,
    test_bad_backup_refuses_recover,
    test_partial_dylib_path_failure_rolls_back,
    test_changed_live_refuses_recover,
    test_conf_inode_change_refuses_recover,
    test_second_target_failure_rolls_back,
    test_wrong_live_identity_refused,
    test_unwritable_target_refused,
    test_hidden_atomic_link_allowed,
    test_unexpected_hidden_link_refused,
    test_status_reports_candidate_and_live,
    test_preexisting_backup_dir_preserved,
    test_preexisting_backup_file_preserved,
    test_backup_symlink_target_preserved,
    test_concurrent_starts_one_owner,
    test_existing_parent_sentinel_survives,
    test_two_distinct_bundles_roundtrip,
    test_two_distinct_bundles_second_group_rolls_back,
    test_alias_duplicates_dedupe,
    test_conf_inode_written_once,
    test_crash_mid_stage_recover,
    test_crash_mid_conf_write_recover,
    test_operator_conf_drift_refused,
    test_backup_busy_refuses_recover,
    test_target_busy_refuses_stage,
    test_recover_tolerates_stale_device_number,
    test_conf_link_volume_guard,
    test_conf_write_rechecks_the_opened_inode,
    test_state_from_other_backup_refused,
    test_drift_after_interrupted_install_refused,
    test_forged_conf_progress_endpoints_refused,
    test_interrupted_restore_retry,
    test_repeated_interruption_history_admits_earlier_fragment,
    test_durable_restore_progress_blocks_later_drift,
]


def main():
    if not WRAPPER.is_file():
        print("FAIL %s missing; build the package first" % WRAPPER, file=sys.stderr)
        return 1
    if not (PACKAGE / "manifest.json").is_file():
        print("FAIL %s missing" % (PACKAGE / "manifest.json"), file=sys.stderr)
        return 1
    failures = 0
    for case in CASES:
        base = Path(tempfile.mkdtemp(prefix="phx-surface-drill-", dir=str(REPO / "build")))
        try:
            case(base)
            print("[PASS] %s" % case.__name__)
        except Exception as exc:  # noqa: BLE001 - report every drill
            failures += 1
            print("[FAIL] %s: %s" % (case.__name__, exc))
        finally:
            shutil.rmtree(base, ignore_errors=True)
    if failures:
        print("%d drill(s) failed" % failures, file=sys.stderr)
        return 1
    print("all %d stage/recover drills PASSED" % len(CASES))
    return 0


if __name__ == "__main__":
    sys.exit(main())
