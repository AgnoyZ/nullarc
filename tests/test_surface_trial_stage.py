#!/usr/bin/env python3
"""Offline drills for the generated build/surface-pair/trial-stage.sh.

Every case builds an isolated temporary root (never a system directory), runs
the package's actual wrapper and program, and checks the live files, the frozen
backup and the state machine.  The cases cover:

  * stage -> recover round trip with the real candidate hashes;
  * the two nvrm610.conf hard links keep their inode through stage and recover;
  * both dylib aliases are replaced consistently, and a partial selection of a
    hard-linked binary is refused;
  * a bad staged signature refuses before any live write;
  * a corrupted backup refuses the whole recovery before any live write;
  * a failure on the second target rolls the first one back;
  * a wrong live bundle identity and an unwritable target directory refuse.

No GPU, kext, EFI, sysctl, WindowServer or reboot is touched.
"""
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PACKAGE = REPO / "build" / "surface-pair"
WRAPPER = PACKAGE / "trial-stage.sh"
BUNDLE_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle"
DYLIB_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libvulkan_radeon.dylib"
CONF_REL = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/nvrm610.conf"
GB_BUNDLE_REL = "Library/GPUBundles/NVMTLDriver.bundle"
GB_DYLIB_REL = "Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"
GB_CONF_REL = "Library/GPUBundles/nvmtl/nvrm610.conf"

NO_FAULTS = ("PHX_TRIAL_FAIL_AFTER", "PHX_TRIAL_FAIL_DYLIB_PATH", "PHX_TRIAL_SIGN",
             "PHX_TRIAL_ROOT", "PHX_TRIAL_TEST")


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


def make_root(base):
    root = base / "root"
    root.mkdir(parents=True)
    (root / ".phx-trial-sandbox").write_text("offline drill\n")

    exe_src = base / "bundle.c"
    exe_src.write_text("int phx_drill_bundle(void) { return 0; }\n")
    exe = base / "NVMTLDriver"
    checked(["clang", "-arch", "x86_64", "-bundle", "-o", str(exe), str(exe_src)])
    dylib_src = base / "dylib.c"
    dylib_src.write_text("int phx_drill_dylib(void) { return 0; }\n")
    dylib = base / "libvulkan_radeon.dylib"
    checked(["clang", "-arch", "x86_64", "-dynamiclib", "-install_name",
             "@rpath/libvulkan_radeon.dylib", "-o", str(dylib), str(dylib_src)])

    bundle = root / BUNDLE_REL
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
    (bundle / "Contents/Resources/drill.txt").write_text("unchanged resource\n")
    checked(["codesign", "--force", "--sign", "-", "--identifier", "com.nullmoth.NVMTLDriver",
             str(bundle)])

    gb = root / "Library/GPUBundles"
    (gb / "nvmtl").mkdir(parents=True)
    os.symlink(bundle, gb / "NVMTLDriver.bundle")

    sysn = bundle.parent / "nvmtl"
    sysn.mkdir()
    shutil.copy2(dylib, sysn / "libvulkan_radeon.dylib")
    checked(["codesign", "--force", "--sign", "-", str(sysn / "libvulkan_radeon.dylib")])
    os.link(sysn / "libvulkan_radeon.dylib", gb / "nvmtl/libvulkan_radeon.dylib")

    conf = sysn / "nvrm610.conf"
    conf.write_text("NVMTL_OTHER=1\nNVMTL_KEEP=yes\n")
    os.link(conf, gb / "nvmtl/nvrm610.conf")

    return root


def live(root):
    bundle = root / BUNDLE_REL
    exe = bundle / "Contents/MacOS/NVMTLDriver"
    dylib = root / DYLIB_REL
    conf = root / CONF_REL
    return {
        "exe": exe,
        "dylib": dylib,
        "gb_dylib": root / GB_DYLIB_REL,
        "conf": conf,
        "gb_conf": root / GB_CONF_REL,
        "bundle": bundle,
        "plist": sha(bundle / "Contents/Info.plist"),
        "resource": sha(bundle / "Contents/Resources/drill.txt"),
        "code": sha(bundle / "Contents/_CodeSignature/CodeResources"),
        "exe_sha": sha(exe),
        "dylib_sha": sha(dylib),
        "conf_bytes": conf.read_bytes(),
        "conf_ino": os.lstat(conf).st_ino,
    }


def env_for(root, extra=None):
    env = {key: value for key, value in os.environ.items() if key not in NO_FAULTS}
    env["PHX_TRIAL_ROOT"] = str(root)
    env["PHX_TRIAL_TEST"] = "1"
    if extra:
        env.update(extra)
    return env


def stage(root, backup, selection="--both", extra=None):
    return subprocess.run([str(WRAPPER), "stage", selection, "--backup", str(backup)],
                          env=env_for(root, extra), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def recover(root, backup, extra=None):
    return subprocess.run([str(WRAPPER), "recover", "--backup", str(backup)],
                          env=env_for(root, extra), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def state(backup):
    return json.loads((backup / "state.json").read_text())


def assert_original(root, orig, label):
    cur = live(root)
    assert cur["exe_sha"] == orig["exe_sha"], label + ": executable not restored"
    assert cur["dylib_sha"] == orig["dylib_sha"], label + ": dylib not restored"
    assert cur["conf_bytes"] == orig["conf_bytes"], label + ": conf bytes not restored"
    assert cur["conf_ino"] == orig["conf_ino"], label + ": conf inode changed"
    assert os.lstat(cur["gb_conf"]).st_ino == orig["conf_ino"], label + ": gb conf link split"
    assert cur["plist"] == orig["plist"] and cur["resource"] == orig["resource"], label + ": bundle metadata changed"
    checked(["codesign", "--verify", "--deep", "--strict", str(cur["bundle"])])


def test_roundtrip(base):
    root = make_root(base)
    orig = live(root)
    backup = root / "private/tmp/backup-roundtrip"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    assert data["status"] == "staged", data["status"]
    assert [t["id"] for t in data["targets"]] == ["bundle-exe", "dylib-0", "conf-0"], data["targets"]
    installed = live(root)
    post = {t["id"]: t["post_sha256"] for t in data["targets"]}
    assert installed["exe_sha"] == post["bundle-exe"]
    assert installed["dylib_sha"] == post["dylib-0"]
    assert installed["gb_dylib"].read_bytes() == installed["dylib"].read_bytes()
    assert b"NVMTL_PHX_SURFSHARE=1" in installed["conf"].read_bytes()
    assert installed["conf_ino"] == orig["conf_ino"]
    assert os.lstat(installed["gb_conf"]).st_ino == orig["conf_ino"]
    assert installed["plist"] == orig["plist"] and installed["resource"] == orig["resource"]
    assert installed["code"] == orig["code"], "CodeResources should stay identical"
    checked(["codesign", "--verify", "--deep", "--strict", str(installed["bundle"])])
    assert checked(["codesign", "--verify", "--strict", str(installed["dylib"])]) is not None

    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    assert data["status"] == "recovered", data["status"]
    assert_original(root, orig, "roundtrip")


def test_hardlinks_and_coderesources(base):
    root = make_root(base)
    orig = live(root)
    assert os.lstat(root / DYLIB_REL).st_nlink == 2
    assert os.lstat(root / CONF_REL).st_nlink == 2
    backup = root / "private/tmp/backup-links"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    ids = [t["id"] for t in data["targets"]]
    assert "bundle-code" not in ids, "no-op CodeResources must not be a write target"
    installed = live(root)
    assert installed["conf_ino"] == orig["conf_ino"]
    assert os.lstat(installed["conf"]).st_nlink == 2
    assert os.lstat(installed["gb_conf"]).st_ino == installed["conf_ino"]
    assert installed["dylib"].read_bytes() == installed["gb_dylib"].read_bytes()
    assert result.returncode == 0
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    assert_original(root, orig, "hardlinks")


def test_partial_binary_hardlink_refused(base):
    root = make_root(base)
    orig = live(root)
    backup = root / "private/tmp/backup-partial"
    result = stage(root, backup, selection="--gpubundles")
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "dylib-hardlink-not-covered" in result.stderr, result.stderr
    assert not backup.exists(), "a refused preflight must leave no backup directory"
    cur = live(root)
    assert cur["exe_sha"] == orig["exe_sha"] and cur["dylib_sha"] == orig["dylib_sha"]
    assert cur["conf_bytes"] == orig["conf_bytes"]


def test_partial_conf_hardlink_refused(base):
    root = make_root(base)
    orig = live(root)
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
    cur = live(root)
    assert cur["exe_sha"] == orig["exe_sha"] and cur["dylib_sha"] == orig["dylib_sha"]
    assert cur["conf_bytes"] == orig["conf_bytes"]
    assert os.lstat(cur["gb_conf"]).st_ino == orig["conf_ino"]


def test_bad_signature_refused_before_write(base):
    root = make_root(base)
    orig = live(root)
    stub = base / "fake-codesign"
    stub.write_text("#!/bin/sh\nexit 0\n")
    stub.chmod(0o755)
    backup = root / "private/tmp/backup-badsig"
    result = stage(root, backup, extra={"PHX_TRIAL_SIGN": str(stub)})
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "signature-invalid" in result.stderr, result.stderr
    assert not backup.exists()
    cur = live(root)
    assert cur["exe_sha"] == orig["exe_sha"] and cur["dylib_sha"] == orig["dylib_sha"]
    assert cur["conf_bytes"] == orig["conf_bytes"] and cur["conf_ino"] == orig["conf_ino"]


def test_bad_backup_refuses_recover(base):
    root = make_root(base)
    backup = root / "private/tmp/backup-bad"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    data = state(backup)
    target = next(t for t in data["targets"] if t["id"] == "dylib-0")
    with open(backup / target["backup"], "ab") as handle:
        handle.write(b"corrupt")
    before = live(root)
    result = recover(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "recovery-preflight-failed" in result.stderr, result.stderr
    after = live(root)
    assert after["dylib_sha"] == before["dylib_sha"], "recovery wrote despite a bad backup"
    assert after["exe_sha"] == before["exe_sha"]
    assert after["conf_bytes"] == before["conf_bytes"]


def test_partial_dylib_path_failure_rolls_back(base):
    root = make_root(base)
    orig = live(root)
    backup = root / "private/tmp/backup-partial-dylib"
    result = stage(root, backup, extra={"PHX_TRIAL_FAIL_DYLIB_PATH": "1"})
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "test-fault-injected" in result.stderr, result.stderr
    data = state(backup)
    assert data["status"] == "rolled-back", data
    assert data["rollback_errors"] == []
    assert_original(root, orig, "partial-dylib")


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
    orig = live(root)
    backup = root / "private/tmp/backup-partial-fail"
    result = stage(root, backup, extra={"PHX_TRIAL_FAIL_AFTER": "1"})
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "test-fault-injected" in result.stderr, result.stderr
    data = state(backup)
    assert data["status"] == "rolled-back", data
    assert data["rollback_errors"] == []
    assert_original(root, orig, "second-target")


def test_wrong_live_identity_refused(base):
    root = make_root(base)
    orig = live(root)
    plist = root / BUNDLE_REL / "Contents/Info.plist"
    with open(plist, "wb") as handle:
        plistlib.dump({"CFBundleIdentifier": "com.example.Other",
                       "CFBundleExecutable": "NVMTLDriver"}, handle)
    backup = root / "private/tmp/backup-wrong"
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "bundle-identity-mismatch" in result.stderr, result.stderr
    assert not backup.exists()
    cur = live(root)
    assert cur["exe_sha"] == orig["exe_sha"] and cur["dylib_sha"] == orig["dylib_sha"]


def test_unwritable_target_refused(base):
    root = make_root(base)
    orig = live(root)
    target_dir = root / DYLIB_REL
    target_dir = target_dir.parent
    target_dir.chmod(0o555)
    try:
        backup = root / "private/tmp/backup-unwritable"
        result = stage(root, backup)
        assert result.returncode == 2, (result.returncode, result.stderr)
        assert "directory-not-writable" in result.stderr, result.stderr
        assert not backup.exists()
        cur = live(root)
        assert cur["exe_sha"] == orig["exe_sha"] and cur["dylib_sha"] == orig["dylib_sha"]
    finally:
        target_dir.chmod(0o755)


def test_hidden_atomic_link_allowed(base):
    root = make_root(base)
    orig = live(root)
    original_dylib = (root / DYLIB_REL).read_bytes()
    sysn = root / DYLIB_REL
    hidden = sysn.parent / ".libvulkan_radeon.dylib.link.999"
    os.link(sysn, hidden)
    assert os.lstat(sysn).st_nlink == 3
    backup = root / "private/tmp/backup-hidden-link"
    result = stage(root, backup)
    assert result.returncode == 0, result.stderr
    assert live(root)["dylib_sha"] != orig["dylib_sha"]
    assert hidden.read_bytes() == original_dylib, "hidden atomic link must keep the live bytes"
    result = recover(root, backup)
    assert result.returncode == 0, result.stderr
    cur = live(root)
    assert cur["dylib_sha"] == orig["dylib_sha"]
    assert hidden.read_bytes() == original_dylib


def test_unexpected_hidden_link_refused(base):
    root = make_root(base)
    orig = live(root)
    sysn = root / DYLIB_REL
    os.link(sysn, sysn.parent / ".unexpected.link.1")
    backup = root / "private/tmp/backup-unexpected-hidden"
    result = stage(root, backup)
    assert result.returncode == 2, (result.returncode, result.stderr)
    assert "dylib-extra-hardlink" in result.stderr, result.stderr
    assert not backup.exists()
    cur = live(root)
    assert cur["dylib_sha"] == orig["dylib_sha"] and cur["conf_bytes"] == orig["conf_bytes"]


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
