#!/usr/bin/env python3
"""Seal the PhxBringup half of the #30 generation-0 ARM fix, offline, with a reproducible manifest.

    python3 -B tools/surface_bringup_package.py --build --commit <sha> \
        --sdk-repo /path/to/MacKernelSDK --package build/surface-bringup-fix-<sha7>
    python3 -B tools/surface_bringup_package.py --verify-only --package <same dir>
    python3 -B tools/surface_bringup_package.py --rebuild-check --commit <sha> \
        --sdk-repo /path/to/MacKernelSDK --package <same dir>

The build extracts the named commit (not the working tree) with `git archive`, builds it with the pinned
MacKernelSDK through src/phxbringup/v2/build.sh exactly as the existing build36 package does, ad-hoc signs the
kext with the live identity, and freezes the bundle plus a manifest (commit, tree hashes, binary SHA-256/UUID,
Info.plist hash, imports, signature result, rollback pairing). Nothing is installed, loaded, rebooted or written
outside the package directory.

This package contains ONLY PhxBringup. The userspace pair (NVMTLDriver + libvulkan_radeon.dylib + conf) is reused
from the sealed 64d5a34 package; PhxAccel is unchanged. Those pins are recorded in the manifest so a later trial
cannot silently mix a different userspace binary with this kernel.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SDK_COMMIT = "3f750085caa17ec3a7880f11c11bf4f48cd6a164"
SOURCE_PATHS = ["src/phxbringup", "src/amd"]

# The live/sealed baseline this candidate replaces. It is the kernel half of build/surface-pair-fix-64d5a34 and
# the binary restored by the #30 trial; pairing the candidate with it is the rollback plan.
ROLLBACK_SHA = "6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9"
ROLLBACK_UUID = "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1"
ROLLBACK_PACKAGE = "build/surface-pair-fix-64d5a34/kernel/PhxBringup.kext"

# Reused userspace pair, frozen with 64d5a34. The generation-0 ARM fix is kernel-only; Mesa keeps the existing
# non-exec Shared BO mapping and NVMTL keeps the existing selector-23 publish path. The optional selector-5 trace
# patch (mesa-patches-phoenix-work/0012-...) is recorded but NOT part of the reused Mesa binary.
REUSED = {
    "pair_package": "build/surface-pair-fix-64d5a34",
    "pair_commit": "64d5a34e4fcde3d2f72244062aed897d45629615",
    "nvmtl_sha256": "d229ba6c74dc5f8f42c6db6d89707f5923df1f5108b61c48919cf4dcd0129877",
    "mesa_sha256": "bdf08e515be98f0c29d6de6780e410ec3939cb0441ef0894fcf4fb5576dd7b51",
    "conf_sha256": "f4886efe0424372f25477ad6d42ca5fe52d1d73e688f2113330505f7a86f7599",
    "mesa_reused": True,
    "mesa_trace_patch": "mesa-patches-phoenix-work/0012-radv-darwin-gem-va-trace.patch",
    "mesa_trace_built": False,
}
PHXACCEL = {"sha256": "9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d",
            "uuid": "8632A2AB-2500-3241-876B-F95D46515B15",
            "role": "unchanged control; this fix does not touch PhxAccel"}


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=None, capture=True, check=True):
    return subprocess.run(cmd, cwd=str(cwd) if cwd else None, check=check, text=True,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.STDOUT if capture else None).stdout


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT)] + list(args), text=True)


def binary(kext):
    return Path(kext) / "Contents/MacOS/PhxBringup"


def uuid_of(path):
    out = run(["dwarfdump", "--uuid", str(path)])
    for line in out.splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    raise RuntimeError("no UUID in %s" % path)


def imports(path):
    out = run(["/usr/bin/nm", "-u", str(path)])
    return sorted(line.split()[-1] for line in out.splitlines() if line.split())


def verify_signature(kext):
    return subprocess.run(["codesign", "--verify", "--deep", "--strict", str(kext)],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def extract(commit, destination):
    destination.mkdir(parents=True, exist_ok=True)
    archive = subprocess.Popen(["git", "-C", str(ROOT), "archive", commit, *SOURCE_PATHS],
                               stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError("git archive %s failed" % commit)


def stage_sdk(sdk_repo):
    sdk = Path(tempfile.mkdtemp(prefix="phx-surface-sdk-"))
    archive = subprocess.Popen(["git", "-C", sdk_repo, "archive", SDK_COMMIT], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(sdk)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError("MacKernelSDK archive failed")
    return sdk


def build_from_commit(commit, sdk_repo):
    work = Path(tempfile.mkdtemp(prefix="phx-surface-bringup-"))
    sdk = stage_sdk(sdk_repo)
    try:
        extract(commit, work)
        log = run(["sh", str(work / "src/phxbringup/v2/build.sh"), str(sdk)])
        kext = work / "src/phxbringup/build/v2-private/PhxBringup.kext"
        if not kext.is_dir():
            raise RuntimeError("build produced no kext:\n" + log)
        return kext, log
    finally:
        shutil.rmtree(sdk, ignore_errors=True)


def identity(kext):
    b = binary(kext)
    return {
        "sha256": sha(b),
        "bytes": b.stat().st_size,
        "uuid": uuid_of(b),
        "info_plist_sha256": sha(Path(kext) / "Contents/Info.plist"),
        "imports": imports(b),
        "signature": "ad-hoc org.drip.PhxBringup; codesign --verify --deep --strict OK",
        "signature_ok": verify_signature(kext),
        "build_script": "src/phxbringup/v2/build.sh",
        "sdk_commit": SDK_COMMIT,
    }


def build(args):
    pkg = Path(args.package).expanduser().resolve()
    if pkg.exists() and any(pkg.iterdir()):
        raise SystemExit("refusing to overwrite non-empty package %s" % pkg)
    pkg.mkdir(parents=True, exist_ok=True)

    commit = git("rev-parse", "--verify", args.commit + "^{commit}").strip()
    short = commit[:7]
    kext, log = build_from_commit(commit, args.sdk_repo)
    shutil.copytree(kext, pkg / "PhxBringup.kext")
    (pkg / "build.log").write_text(log)

    ident = identity(pkg / "PhxBringup.kext")
    if not ident["signature_ok"]:
        raise SystemExit("refusing to freeze: kext signature does not verify")
    if ident["sha256"] == ROLLBACK_SHA:
        raise SystemExit("refusing to freeze: candidate equals the rollback binary")

    manifest = {
        "schema": 1,
        "generated_by": "tools/surface_bringup_package.py",
        "scope": "offline kernel build only; nothing installed, loaded, rebooted or written outside this package",
        "candidate": {
            "commit": commit,
            "short": short,
            "tree": {p: git("rev-parse", "%s:%s" % (commit, p)).strip() for p in SOURCE_PATHS},
            "changed_by_this_fix": {
                "src/phxbringup/core/sched/surface_ready.cpp": sha(ROOT / "src/phxbringup/core/sched/surface_ready.cpp"),
                "src/phxbringup/core/sched/surface_ready.h": sha(ROOT / "src/phxbringup/core/sched/surface_ready.h"),
                "tests/core/test_surface_ready.cpp": sha(ROOT / "tests/core/test_surface_ready.cpp"),
            },
            **ident,
        },
        "rollback": {
            "sha256": ROLLBACK_SHA,
            "uuid": ROLLBACK_UUID,
            "package": ROLLBACK_PACKAGE,
            "restore": "stage the 6fe41923 / 74942C6A bundle (or the live original) with the same EFI/AuxKC "
                       "backup discipline; PhxAccel and the userspace pair are unchanged",
        },
        "phxaccel": PHXACCEL,
        "userspace_reused": REUSED,
        "signature": {"identifier": "org.drip.PhxBringup", "verify": "codesign --verify --deep --strict OK"},
        "not_deployable": "sealed offline candidate; installing/loading needs separate owner authorization",
    }
    (pkg / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    files = {str(p.relative_to(pkg)): sha(p) for p in sorted(pkg.rglob("*")) if p.is_file()
             and p.name not in ("manifest.json", "FROZEN.sha256")}
    manifest["files"] = files
    (pkg / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (pkg / "FROZEN.sha256").write_text("".join("%s  %s\n" % (d, n) for n, d in files.items()))

    print("surface-bringup: sealed %s" % short)
    print("  kext  %s  %s" % (ident["sha256"], ident["uuid"]))
    print("  package %s" % pkg)
    return 0


def load_manifest(pkg):
    path = Path(pkg).expanduser().resolve() / "manifest.json"
    if not path.is_file():
        raise SystemExit("missing %s" % path)
    return path, json.loads(path.read_text())


def verify(args):
    pkg = Path(args.package).expanduser().resolve()
    path, manifest = load_manifest(pkg)
    problems = []
    for name, want in manifest.get("files", {}).items():
        f = pkg / name
        if not f.is_file():
            problems.append("missing %s" % name)
        elif sha(f) != want:
            problems.append("hash drift %s" % name)
    frozen = pkg / "FROZEN.sha256"
    if not frozen.is_file():
        problems.append("missing FROZEN.sha256")
    else:
        for line in frozen.read_text().splitlines():
            digest, name = line.split("  ", 1)
            if manifest.get("files", {}).get(name) != digest:
                problems.append("FROZEN.sha256 disagrees %s" % name)
    actual = {str(p.relative_to(pkg)) for p in pkg.rglob("*") if p.is_file()
              and p.name not in ("manifest.json", "FROZEN.sha256")}
    extra = sorted(actual - set(manifest.get("files", {})))
    if extra:
        problems.append("unlisted files %s" % extra)

    cand = manifest.get("candidate", {})
    kext = pkg / "PhxBringup.kext"
    if not kext.is_dir():
        problems.append("PhxBringup.kext missing")
    else:
        got = identity(kext)
        if got["sha256"] != cand.get("sha256"):
            problems.append("binary hash drift")
        if got["uuid"] != cand.get("uuid"):
            problems.append("binary UUID drift")
        if not got["signature_ok"]:
            problems.append("signature invalid")
    if subprocess.run(["git", "-C", str(ROOT), "cat-file", "-e", cand.get("commit", "") + "^{commit}"],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        problems.append("candidate commit is not in this repository")
    else:
        commit = cand["commit"]
        for rel, want in cand.get("changed_by_this_fix", {}).items():
            try:
                got = hashlib.sha256(subprocess.check_output(["git", "-C", str(ROOT), "show", "%s:%s" % (commit, rel)])).hexdigest()
            except subprocess.CalledProcessError:
                problems.append("commit does not contain %s" % rel)
                continue
            if got != want:
                problems.append("manifest source hash does not match commit for %s" % rel)
        for rel, want in cand.get("tree", {}).items():
            got = git("rev-parse", "%s:%s" % (commit, rel)).strip()
            if got != want:
                problems.append("tree hash drift for %s" % rel)
    if problems:
        for p in problems:
            print("FAIL " + p)
        return 1
    print("surface-bringup: reads back OK (%d files); kext %s %s"
          % (len(manifest.get("files", {})), cand.get("sha256"), cand.get("uuid")))
    return 0


def rebuild(args):
    pkg = Path(args.package).expanduser().resolve()
    _, manifest = load_manifest(pkg)
    commit = manifest["candidate"]["commit"]
    want_sha = manifest["candidate"]["sha256"]
    want_uuid = manifest["candidate"]["uuid"]
    kext, _ = build_from_commit(commit, args.sdk_repo)
    got = identity(kext)
    if got["sha256"] != want_sha or got["uuid"] != want_uuid:
        print("FAIL rebuild drifted: %s %s != %s %s"
              % (got["sha256"], got["uuid"], want_sha, want_uuid))
        return 1
    print("surface-bringup: rebuild-check OK (%s %s)" % (want_sha, want_uuid))
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--rebuild-check", action="store_true")
    ap.add_argument("--package", default="build/surface-bringup-fix")
    ap.add_argument("--commit", help="source commit to build (required with --build/--rebuild-check)")
    ap.add_argument("--sdk-repo", help="MacKernelSDK git checkout at the pinned commit")
    args = ap.parse_args()
    if args.build:
        if not args.commit or not args.sdk_repo:
            ap.error("--build needs --commit and --sdk-repo")
        return build(args)
    if args.verify_only:
        return verify(args)
    if args.rebuild_check:
        if not args.sdk_repo:
            ap.error("--rebuild-check needs --sdk-repo")
        return rebuild(args)
    ap.error("choose --build, --verify-only or --rebuild-check")


if __name__ == "__main__":
    sys.exit(main())
