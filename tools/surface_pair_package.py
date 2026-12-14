#!/usr/bin/env python3
"""Freeze the selector-23 NVMTL/Mesa pair as a complete, readback-verifiable trial package.

The previous receipts paired a plugin binary with a Mesa dylib from a different
commit. This tool builds each side from its own pinned source, refuses to freeze
a pair whose hashes drift, and writes a package whose manifest can be re-read
with --verify-only (every packaged file is re-hashed; the frozen list must match
the packaged content exactly).

    python3 -B tools/surface_pair_package.py --build \
        --mesa-candidate /path/libvulkan_radeon.dylib \
        --mesa-rollback  /path/libvulkan_radeon.dylib \
        --mesa-baseline  /path/libvulkan_radeon.dylib \
        [--mesa-patches-dir /path/to/candidate/patches] \
        [--vulkan-headers ~/gpu/Vulkan-Headers/include]
    python3 -B tools/surface_pair_package.py --verify-only

The package is build/surface-pair/; pass --package to freeze or verify a
candidate beside the existing sealed packages instead of replacing it. A new
candidate pair also needs --candidate-commit, --candidate-nvmtl-sha,
--candidate-mesa-sha, optionally --extra-repo-patch, and a row in
KNOWN_CANDIDATE_PINS so --verify-only can anchor that package's pins.
Nothing is installed, loaded, rebooted or written outside build/; the emitted
stage/recover scripts are NOT run here.

Sealed candidate rows (see KNOWN_CANDIDATE_PINS):
  4dfbbc5  NVMTL 280339c0...  Mesa 28d588c8...  (baseline + 1..19 + 0008 + 0009 + 0010)
  64d5a34  NVMTL d229ba6c...  Mesa bdf08e51...  (above + 0011 non-exec Shared map)
  d845ead  NVMTL 2e0aaf1d...  Mesa 319db706...  (above + 0012 GEM_VA connection trace)
  14ce47d  NVMTL f11fad03...  Mesa d4362dd7...  (0012 per-transport lifetime ordinal)
  a6b1496  NVMTL 5e012b4d...  Mesa cc6cba9c...  (above + 0013 registration/authorization split, provider v3)
  1d66df7  NVMTL adea6fe9...  Mesa 28d588c8...  (the pre-4dfbbc5 pair)

The rollback pair is the exact predecessor of the candidate. The "previous
offline baseline" is the older provider-only pair the earlier receipt mixed up
(0daad8d0 belongs to e826c41, not to 973673e).
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "surface-pair"
SCRATCH = WORK / "work"

CANDIDATE_COMMIT = "1d66df7ecb9b0014604c23b68f600716ab17131e"
ROLLBACK_COMMIT = "e826c41fda12903ece12f39ca978fec284e74f13"
BASELINE_COMMIT = "973673ec827b10af2ad2cc09daf9e550453c6041"

# Sealed packages already on disk carry their own candidate pins; --verify-only selects the row by the
# manifest's candidate_commit so freezing a newer pair never re-labels or breaks an older package.
KNOWN_CANDIDATE_PINS = {
    "1d66df7ecb9b0014604c23b68f600716ab17131e":
        ("adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc",
         "28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1"),
    "4dfbbc5f764af5e054178ca6b9deeb19995c920d":
        ("280339c002b5e454c41e28792b3ea6a7b40f4c23f57b43086d1d95be90769648",
         "28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1"),
    "64d5a34e4fcde3d2f72244062aed897d45629615":
        ("d229ba6c74dc5f8f42c6db6d89707f5923df1f5108b61c48919cf4dcd0129877",
         "bdf08e515be98f0c29d6de6780e410ec3939cb0441ef0894fcf4fb5576dd7b51"),
    "d845ead5dc480f312deafee82407d7892674511b":
        ("2e0aaf1de15b7a6108d95f475a05ab5a4094af6e96a71085de518eeb278fb548",
         "319db7064016e20e27706199ffb77ca8679e7501dd113ae4fb4692568a0ee383"),
    "14ce47df5c2fe2e9959d97f64afe47f87fdb2a7d":
        ("f11fad03b5ce75d05f1e9e2ef8fdea429f30f2f0850a4c568423cee56d11149d",
         "d4362dd741709dbc82df02f5a2b4df3d103d158c50433d07e12df53c3affb64b"),
    "a6b14965a8086c0bba0f61a9dd2ce7621327dbe1":
        ("5e012b4dc3255a4e5bfedc0e84d31655b38fc33384cdaa1047367abc50035919",
         "cc6cba9c68abfd533453e1e7033d955f85fd53cf7d08f3a9f35cc9b89e54cc5e"),
    "973673ec827b10af2ad2cc09daf9e550453c6041":
        ("4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e",
         "9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067"),
    "e826c41fda12903ece12f39ca978fec284e74f13":
        ("0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2",
         "2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782"),
}

# Kernel pins by short commit.  --verify-only anchors a package against this table rather than the
# globals, so an older package still verifies after a newer kernel candidate is sealed.
KNOWN_KERNEL_PINS = {
    "5c19f41": (
        "6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9",
        "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1",
        "9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d",
        "8632A2AB-2500-3241-876B-F95D46515B15",
    ),
    "bce18c1": (
        "b5537870ed4d0c8ba5ae4bd0900649cc4c9f2265e3e41a58de6c7c5f977fcd20",
        "2428F4C0-25FA-3973-85E9-2030064D6F6D",
        "9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d",
        "8632A2AB-2500-3241-876B-F95D46515B15",
    ),
}

# Kernel companions that carry the two switches this trial documents.  They are
# built from the same tree as the userspace pair (the surface-share commits did
# not touch src/phxbringup or src/phxaccel) and are byte-identical to the
# build36 pins.
KERNEL_COMMIT = "5c19f41"
ACCEL_COMMIT = "5c19f41"
SDK_COMMIT = "3f750085caa17ec3a7880f11c11bf4f48cd6a164"
BRINGUP_SHA = "6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9"
BRINGUP_UUID = "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1"
ACCEL_SHA = "9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d"
ACCEL_UUID = "8632A2AB-2500-3241-876B-F95D46515B15"

CANDIDATE_NVMTL_SHA = "adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc"
ROLLBACK_NVMTL_SHA = "0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2"
BASELINE_NVMTL_SHA = "4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e"

MESA_BASELINE_SHA = "b66b7e4b8a5a6a9049e0266209f6f719895777932f2cbcd5eeb7bcbbfd47767d"
CANDIDATE_MESA_SHA = "28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1"
ROLLBACK_MESA_SHA = "2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782"
BASELINE_MESA_SHA = "9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067"

V2_EXPORTS = ["radv_darwin_surf_share_nominate_host_bo_v2", "radv_darwin_surf_share_clear_host_bo_v2",
              "radv_darwin_surf_share_host_import_result"]
V1_EXPORTS = ["radv_darwin_surf_share_nominate_host_bo", "radv_darwin_surf_share_clear_host_bo"]

REPO_PATCHES = ["0008-radv-darwin-surface-share-provider.patch",
                "0009-radv-darwin-nominate-canonical-bo.patch",
                "0010-radv-darwin-token-nominate-result.patch"]

SWITCHES = {
    "userspace": {
        "NVMTL_PHX_SURFSHARE": "1 selects the nominated host import; unset/default keeps the copy/mark path",
        "scope": "environment of the launched application, or the inode-preserving nvrm610.conf line the stage tool adds",
    },
    "kernel_gates": {"debug.phx_surfshare": 0, "debug.phxfb_zerocopy": 0, "debug.phxfb_hwcursor": 0},
    "phases": [
        {"phase": "0", "name": "offline", "state": "no live change; packages, hashes and drills only"},
        {"phase": "1", "name": "share only",
         "requires": ["PhxBringup v2 build36 selector 23 loaded", "debug.phx_surfshare=1 (authorized sysctl)",
                      "NVMTL_PHX_SURFSHARE=1 (stage tool)"],
         "keep_off": ["debug.phxfb_zerocopy=0"],
         "accept": "two-process pixel readback on one shared backing"},
        {"phase": "2", "name": "internal-display zero-copy",
         "requires": ["phase 1 accepted", "pinned PhxAccel candidate loaded", "debug.phxfb_zerocopy=1 (authorized sysctl)"],
         "accept": "same-load head 0 latch counters and zero CPU scanout copies in the direct-scan window; HOME picture normal"},
        {"phase": "3", "name": "disable / copy-present",
         "actions": [
             "debug.phxfb_zerocopy=0 (close the direct-scan gate first; a 0 readback alone is NOT HOME proof)",
             "require positive HOME evidence and a settled copy-present window: after no new "
             "phxfb_zc_flips/phxfb_zc_presented over two refresh intervals, phxfb_zc_present_unconfirmed "
             "and phxfb_zc_scaled_release_deferred do not rise, the panel picture is normal, and the CPU "
             "copy path is visible for the same quiet head-0 workload (nvaccel_iop_src_surf + "
             "nvaccel_iop_src_res and nvaccel_iop_copy_us_sum rise; heads 1-4 quiet). Absolute "
             "acquired == released is not proof (page-mismatch releases are counted without an acquire); "
             "no counter reports the HUBP HOME address/VMID latch. If positive HOME evidence is "
             "unavailable, stop before any user-space mutation",
             "close/drain shared surfaces: quit every sharing application (no process left, no new lease), "
             "then debug.phx_surfshare=0",
             "trial-stage.sh recover (restore the user-space files)",
             "relaunch the app (WindowServer separately)"],
         "accept": "byte-identical live files restored, conf inode preserved, CPU copy path visible"},
    ],
    "unchanged": ["kernel ABI", "EFI", "AuxKC", "NVRAM", "sysctl values", "WindowServer"],
    "provider_abi": "v3 (registration pair + live epoch/authorization reads); a v2/absent provider keeps the old path",
}


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=None, capture=True, check=True):
    return subprocess.run(cmd, cwd=cwd, check=check, text=True,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.STDOUT if capture else None).stdout


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT)] + list(args), text=True)


def extract(commit, destination):
    if destination.exists():
        shutil.rmtree(destination)
    destination.mkdir(parents=True)
    archive = subprocess.Popen(["git", "-C", str(ROOT), "archive", commit], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError(f"git archive {commit} failed")


def extract_paths(commit, destination, *paths):
    if destination.exists():
        shutil.rmtree(destination)
    destination.mkdir(parents=True)
    archive = subprocess.Popen(["git", "-C", str(ROOT), "archive", commit, *paths],
                               stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError(f"git archive {commit} {' '.join(paths)} failed")


def build_nvmtl(commit, vulkan_headers):
    tree = SCRATCH / f"nvmtl-{commit[:7]}"
    extract(commit, tree)
    env = {"OUT": "build", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}
    subprocess.run(["sh", str(tree / "src/nmplugin/build.sh"), str(vulkan_headers)],
                   cwd=tree / "src/nmplugin", env=env, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    return tree / "src/nmplugin/NVMTLDriver.new"


def file_info(path):
    return run(["file", str(path)]).strip().split(":", 1)[1].strip()


def uuid_of(path):
    out = run(["dwarfdump", "--uuid", str(path)])
    for line in out.splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    return None


def binary(kext):
    return Path(kext) / "Contents/MacOS" / Path(kext).stem


uuid = uuid_of


def exports(path):
    out = run(["/usr/bin/nm", "-gU", str(path)])
    return sorted(line.split()[-1].lstrip("_") for line in out.splitlines() if line.split())


def expect_hash(what, path, want):
    got = sha(path)
    if got != want:
        raise RuntimeError(f"{what} drift: {got} != {want} ({path})")
    return got


def patch_records(mesa_patches_dir):
    records = []
    if mesa_patches_dir:
        base = Path(mesa_patches_dir)
        external = sorted(base.glob("*.patch"))
        if len(external) != 19:
            raise RuntimeError(f"expected 19 external Mesa patches in {base}, found {len(external)}")
        for path in external:
            records.append({"name": path.name, "source": "candidate-tree",
                            "sha256": sha(path), "bytes": path.stat().st_size})
    for name in REPO_PATCHES:
        path = ROOT / "mesa-patches-phoenix-work" / name
        records.append({"name": name, "source": "repo", "sha256": sha(path), "bytes": path.stat().st_size})
    return records


def copy_artifact(src, dest):
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dest)
    return {"path": str(dest.relative_to(WORK)), "sha256": sha(dest), "bytes": dest.stat().st_size}


def pair_entry(commit, nvmtl_path, nvmtl_sha, mesa_path, mesa_sha, mesa_inputs, expect_exports,
               forbid_v1=False, based_on=None):
    expect_hash(f"{commit[:7]} NVMTL", nvmtl_path, nvmtl_sha)
    expect_hash(f"{commit[:7]} Mesa", mesa_path, mesa_sha)
    got = exports(mesa_path)
    missing = [s for s in expect_exports if s not in got]
    if missing:
        raise RuntimeError(f"{commit[:7]} Mesa is missing {missing}")
    if forbid_v1:
        stale = [s for s in V1_EXPORTS if s in got]
        if stale:
            raise RuntimeError(f"{commit[:7]} Mesa still exports v1 names {stale}")
    nv = copy_artifact(nvmtl_path, WORK / "pairs" / commit[:7] / "NVMTLDriver.new")
    me = copy_artifact(mesa_path, WORK / "pairs" / commit[:7] / "libvulkan_radeon.dylib")
    entry = {
        "commit": commit,
        "mesa_inputs": mesa_inputs,
        "nvmtl": {**nv, "file": file_info(nvmtl_path), "uuid": uuid_of(nvmtl_path)},
        "mesa": {**me, "file": file_info(mesa_path), "exports": expect_exports},
    }
    if based_on:
        entry["based_on_commit"] = based_on
    return entry


def write_stage_tool():
    """Deliver the audited stage/recover program and a thin wrapper that runs it."""
    program = WORK / "trial_stage.py"
    shutil.copy2(ROOT / "tools" / "surface_trial_stage.py", program)
    wrapper = WORK / "trial-stage.sh"
    wrapper.write_text("""#!/bin/sh
# Stage/recover the frozen selector-23 NVMTL/Mesa pair.  NOT RUN by the package build.
# The program preflights every live target, locks the target directories,
# creates the backup directory exclusively (never removing a caller-supplied
# path), freezes bytes/metadata/backups, signs in an isolated directory and
# installs only by atomic single-file replacement; all live writes stop at the
# first failure and roll back.  Disable one switch at a time: close
# debug.phxfb_zerocopy first and require positive HOME evidence plus a settled
# normal copy-present window before closing debug.phx_surfshare and running
# recover.  Counter equality is not HOME proof (see README).
#   ./trial-stage.sh status  [--gpubundles|--phxgpu|--both]
#   ./trial-stage.sh stage   [--gpubundles|--phxgpu|--both] [--backup DIR]
#   ./trial-stage.sh recover [--backup DIR]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
exec /usr/bin/python3 "$HERE/trial_stage.py" --package "$HERE" "$@"
""")
    wrapper.chmod(0o755)
    return {
        "wrapper": "trial-stage.sh",
        "program": "trial_stage.py",
        "sha256": {"trial-stage.sh": sha(wrapper), "trial_stage.py": sha(program)},
        "interface": ["status", "stage", "recover"],
        "test": "tests/test_surface_trial_stage.py",
        "safety": [
            "preflight resolves every live target and refuses an unproven identity or permission",
            "target directories and the backup are locked; a concurrent stage/recover refuses target-busy/backup-busy",
            "the backup directory is created exclusively with an ownership token; a caller-supplied path is never removed",
            "cleanup removes only this invocation's backup and only before the first live write",
            "all targets and metadata (mode/owner/flags/times/xattrs) and the original conf bytes are frozen before any write",
            "two distinct bundles get separate staged directories, backups and target ids; aliases stay one target",
            "signs each bundle and dylib in a private staging directory, then codesign --verify --deep --strict",
            "live binaries are replaced only by a new file in the same directory and os.replace",
            "NVMTLDriver.bundle keeps its directory/Info.plist/nested libraries; only the executable and CodeResources",
            "grouped hard-linked dylib names are installed once and relinked to one new inode",
            "nvrm610.conf is written in place once to keep its inode and both hard links; progress is durable before the write",
            "any failure after the first write rolls back every written target and verifies the original hashes",
            "recover proves the backup marker/token, verifies every backup and current hash, and refuses unrelated conf drift",
            "a third conf hash is recovered only through a per-target progress record naming an interrupted in-place write",
        ],
    }


def copy_probe_package(source, want_sha):
    """Copy the sealed acceptance probe and its sources beside the pair.

    The probe is built by tools/surface_accept_package.py from the same source
    commit; this verifies that exact binary and its listed inputs, then copies
    them without re-signing or rebuilding.
    """
    src = Path(source).expanduser().resolve()
    binary = src / "phx_surface_accept"
    manifest_path = src / "manifest.json"
    if not binary.is_file() or not manifest_path.is_file():
        raise RuntimeError(f"probe package incomplete: {src}")
    expect_hash("probe binary", binary, want_sha)
    accept = json.loads(manifest_path.read_text())
    if accept.get("tool", {}).get("sha256") != want_sha:
        raise RuntimeError("probe package manifest disagrees with the requested binary pin")
    if accept.get("self_check", {}).get("ok") is not True:
        raise RuntimeError("probe package did not record a passing self-check")
    dest = WORK / "probe"
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    sources = {}
    for rel, digest in accept.get("files", {}).items():
        path = src / rel
        if not path.is_file():
            raise RuntimeError(f"probe package file missing: {rel}")
        expect_hash(f"probe {rel}", path, digest)
        out = dest / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, out)
        sources[rel] = digest
    return {
        "path": "probe/phx_surface_accept",
        "sha256": want_sha,
        "bytes": binary.stat().st_size,
        "file": file_info(binary),
        "uuid": uuid_of(binary),
        "source_commit": accept.get("source_commit"),
        "self_check": accept["self_check"]["summary"],
        "package_manifest_sha256": sha(manifest_path),
        "sources": sources,
    }


def build_kernel_candidates(sdk):
    bringup_tree = SCRATCH / "kernel-bringup"
    extract_paths(KERNEL_COMMIT, bringup_tree, "src/phxbringup", "src/amd")
    run(["sh", str(bringup_tree / "src/phxbringup/v2/build.sh"), str(sdk)])
    bringup = bringup_tree / "src/phxbringup/build/v2-private/PhxBringup.kext"

    accel_tree = SCRATCH / "kernel-accel"
    extract_paths(ACCEL_COMMIT, accel_tree, "src/phxaccel", "src/phxbringup/PhxTelemetry.h")
    run(["sh", str(accel_tree / "src/phxaccel/build.sh"), str(sdk)])
    accel = accel_tree / "src/phxaccel/build/PhxAccel.kext"

    records = {}
    for name, kext, want_sha, want_uuid, identifier in (
            ("PhxBringup", bringup, BRINGUP_SHA, BRINGUP_UUID, "org.drip.PhxBringup"),
            ("PhxAccel", accel, ACCEL_SHA, ACCEL_UUID, "com.luuumi.PhxAccel")):
        exe = binary(kext)
        got_sha, got_uuid = sha(exe), uuid(exe)
        if got_sha != want_sha or got_uuid != want_uuid:
            raise RuntimeError(f"{name} kernel candidate drifted: {got_sha} {got_uuid}")
        run(["codesign", "--verify", "--deep", "--strict", str(kext)])
        plist = kext / "Contents/Info.plist"
        got_id = run(["/usr/libexec/PlistBuddy", "-c", "Print :CFBundleIdentifier", str(plist)]).strip()
        if got_id != identifier:
            raise RuntimeError(f"{name} identifier drifted: {got_id}")
        dest = WORK / "kernel" / kext.name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(kext, dest)
        files = {str(p.relative_to(dest)): sha(p) for p in sorted(dest.rglob("*")) if p.is_file()}
        records[name] = {
            "kext": str(dest.relative_to(WORK)),
            "executable": str(Path("Contents/MacOS") / Path(kext).stem),
            "executable_sha256": got_sha,
            "uuid": got_uuid,
            "identifier": got_id,
            "codesign": "codesign --verify --deep --strict OK",
            "files": files,
            "built_from": KERNEL_COMMIT if name == "PhxBringup" else ACCEL_COMMIT,
            "sdk_commit": SDK_COMMIT,
            "paths": ["src/phxbringup", "src/amd"] if name == "PhxBringup"
                     else ["src/phxaccel", "src/phxbringup/PhxTelemetry.h"],
        }
    records["PhxBringup"].update({
        "build": 36, "stage": "V2", "abi": "1.12 (0xC0001)",
        "selector_23": "export/import/release + arm/ready/present/cancel",
        "gates": {"debug.phx_surfshare": 0},
        "gate_note": "selector-23 mutating ops are refused while debug.phx_surfshare is 0; "
                     "the table registers lazily from the first user client",
    })
    records["PhxAccel"].update({
        "gates": {"debug.phxfb_zerocopy": 0},
        "gate_note": "direct-scan DCN VMID flat-page-table is opt-in; 0 returns HOME and uses the CPU copy path",
    })
    return records


def observe_live():
    """Read-only snapshot of the live identities and switch visibility; never writes."""
    def text(argv):
        result = subprocess.run(argv, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return result.stdout.strip() if result.returncode == 0 else None

    obs = {"observed_on": "2026-12-04", "method": "read-only kextstat/ioreg/sysctl/shasum/dwarfdump",
           "note": "observations, not package pins; the live userspace binaries are not shipped",
           "live_kexts": None, "phxbringup": None, "phxaccel_bundle": None,
           "userspace": {}, "gates": {}}
    kexts = text(["/usr/sbin/kextstat"])
    if kexts:
        obs["live_kexts"] = [line for line in kexts.splitlines()
                             if "PhxBringup" in line or "PhxAccel" in line]
    ioreg = text(["/usr/sbin/ioreg", "-l", "-n", "PhxBringup", "-r"])
    if ioreg:
        obs["phxbringup"] = [line.strip() for line in ioreg.splitlines()
                             if any(key in line for key in ('"phx-build"', '"phx-stage"', '"phx-startup"'))]
    accel = text(["/usr/sbin/ioreg", "-l", "-n", "PhxAccel", "-r"])
    obs["phxaccel_loaded"] = bool(accel and "PhxAccel" in accel)
    installed = Path("/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel")
    if installed.is_file():
        obs["phxaccel_bundle"] = {"path": str(installed), "sha256": sha(installed),
                                  "uuid": uuid(installed)}
    for rel in ("/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
                "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib",
                "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
                "PhxGPU/nvmtl/libvulkan_radeon.dylib"):
        path = Path(rel)
        if path.is_file():
            obs["userspace"][rel] = {"sha256": sha(path), "uuid": uuid(path)}
    for name in ("phx_surfshare", "phxfb_zerocopy", "phxfb_hwcursor"):
        value = text(["/usr/sbin/sysctl", "-n", "debug." + name])
        obs["gates"]["debug." + name] = value if value is not None else "unknown (OID absent/unregistered)"
    return obs


def write_readme(m):
    p = m["pairs"]

    def line(name, e):
        return (f"  {name:26s} {e['commit'][:7]}  NVMTL {e['nvmtl']['sha256']}  "
                f"Mesa {e['mesa']['sha256']}")
    probe = m.get("probe")
    probe_block = ""
    if probe:
        probe_block = f"""
Probe (built from source commit {probe['source_commit']}):
  {probe['path']}  {probe['sha256']}
  UUID {probe['uuid']}; self-check {probe['self_check']}
  The held-grant/no-version READY control is a private 64x64 surface the
  consumer alone exports and never submits or arms. A production publisher may
  legitimately arm the main probe surface on the same canonical backing before
  handoff, so that surface's READY answer is an observation, not the control.
"""
    checklist = "\n".join(
        f"  - {c['item']}\n      existing: {c['existing']}\n      pending:  {c['pending']}"
        for c in m["trial_checklist"])
    missing = "\n".join("  - " + item for item in m["missing_offline"])
    gates = m["kernel_companions"]
    phases = "\n".join(
        "  phase {phase} ({name}): {state}{req}{actions}".format(
            phase=x["phase"], name=x["name"], state=x.get("state", ""),
            req=(" requires " + ", ".join(x["requires"])) if x.get("requires") else "",
            actions=(" actions: " + "; ".join(x["actions"])) if x.get("actions") else "")
        for x in m["switches"]["phases"])
    readme = f"""selector-23 NVMTL/Mesa trial package (offline, frozen)
=====================================================
Nothing here is installed, loaded or rebooted. The stage/recover tool is
delivered for the real machine and must only run with explicit authorization.
All switches are off by default.

Pairs (each side built from its own commit; hashes pinned):
{line('candidate', p['candidate'])}
    Mesa inputs: {p['candidate']['mesa_inputs']}
{line('rollback', p['rollback'])}
    Mesa inputs: {p['rollback']['mesa_inputs']}
{line('previous offline baseline', p['previous_offline_baseline'])}
    Mesa inputs: {p['previous_offline_baseline']['mesa_inputs']}

Earlier receipt correction (historical): NVMTL 0daad8d0 belongs to e826c41 and
pairs with Mesa 2cb548dd; the 973673e pair is NVMTL 4b537075 + Mesa 99371297
(provider only). The rollback for this trial is the {p['rollback']['commit'][:7]}
pair, which is the last sealed userspace candidate, not the live original bytes:
the actual live userspace is frozen by the stage tool at stage time and restored
from that backup by recover.

{probe_block}
Kernel companions built from the same tree with the pinned MacKernelSDK:
  PhxBringup  {gates['PhxBringup']['executable_sha256']}
              UUID {gates['PhxBringup']['uuid']}  {gates['PhxBringup']['identifier']}
              build {gates['PhxBringup']['build']} stage {gates['PhxBringup']['stage']} ABI {gates['PhxBringup']['abi']}
              selector 23, gate debug.phx_surfshare=0 (default off)
  PhxAccel    {gates['PhxAccel']['executable_sha256']}
              UUID {gates['PhxAccel']['uuid']}  {gates['PhxAccel']['identifier']}
              gate debug.phxfb_zerocopy=0 (default off, CPU copy fallback)

Phased enablement (all off by default; sysctl writes need separate authorization):
{phases}

Switches:
  userspace: {m['switches']['userspace']['NVMTL_PHX_SURFSHARE']}
  kernel   : {m['switches']['kernel_gates']}
  unchanged: {', '.join(m['switches']['unchanged'])}

Build inputs:
  Mesa baseline {m['pins']['mesa_baseline_sha256']}
  Patch order: {' -> '.join(m['pins']['mesa_patch_order'])} (hashes in manifest)
  Toolchain: {m['pins']['toolchain']}
  Kernel: PhxBringup {m['pins']['kernel_candidate_commit']}, PhxAccel {m['pins'].get('accel_candidate_commit', m['pins']['kernel_candidate_commit'])}, SDK {m['pins']['kernel_sdk_commit']}
  NVMTL: src/nmplugin/build.sh at each commit with the pinned Vulkan-Headers.

Frozen list: manifest.json + FROZEN.sha256; re-read with
  python3 tools/surface_pair_package.py --verify-only

Real-machine checklist (evidence vs pending):
{checklist}

Staging and recovery (root; the tool preflights everything before writing):
  ./trial-stage.sh status  --both
  ./trial-stage.sh stage   --both --backup /path/to/private-backup
  ./trial-stage.sh recover --backup /path/to/private-backup
The tool signs in a private staging directory, verifies --deep --strict, and
replaces live binaries only by atomic new-inode replacement; NVMTLDriver.bundle
keeps its directory/Info.plist/nested libraries (only the executable and, when
changed, CodeResources are replaced). Two distinct bundles are staged and
recovered independently (separate ids, directories and backups); aliases of one
real bundle stay one target. Grouped hard-linked dylib names are written once
and relinked to one new inode. nvrm610.conf is written in place once so its
inode and both hard links survive; the write is preceded by a durable progress
record, so an interrupted write is recoverable only when the current bytes are
an exact prefix (including empty) of the operation's verified intended payload;
an edit appended to a genuine fragment, or a record whose operation/endpoints
do not match this target, is unrelated drift and is refused, not silently
discarded. Progress for a verified restore is persisted before the next target,
so a later crash cannot leave stale permission. The backup directory is
created exclusively and a caller-supplied path is never removed; target
directories and the backup are locked, so concurrent stage/recover runs refuse
instead of interleaving. Any failure before the first live write removes only
this invocation's backup; any failure after it rolls back everything written;
recover proves the backup marker/token, verifies every backup before writing
and refuses a bad backup. Run recover before staging again: a sequential second
stage would freeze the already-staged bytes as its originals, while the first
backup remains the only source of the true live bytes.

Disable order for phase 3 (do not run recover first):
  1. sudo sysctl -w debug.phxfb_zerocopy=0  (close the direct-scan gate)
  2. require positive HOME evidence and a settled copy-present window. A 0
     sysctl readback alone is not HOME proof: phxfb_zerocopy_sysctl discards
     zcDisableImmediate's return. Absolute acquired == released is also not
     proof: zcAcquireBackingLocked releases a pin on a page mismatch before
     incrementing phxfb_zc_lease_acquired, and zcReleasePin counts that
     successful release, so a release can exist without an acquire; the
     equality can fail on a clean HOME or pass with an outstanding lease. No
     counter reports the HUBP HOME address/VMID latch, and zcHomeLocked may
     confirm a prior in-flight frame on entry, so compare snapshots only after
     no new phxfb_zc_flips/phxfb_zc_presented over two refresh intervals.
     Require phxfb_zc_present_unconfirmed and
     phxfb_zc_scaled_release_deferred not to rise, the panel picture normal,
     and the CPU copy path visible for the same quiet head-0 workload using
     debug.nvaccel_iop_src_surf + debug.nvaccel_iop_src_res and
     debug.nvaccel_iop_copy_us_sum (device-wide; keep heads 1-4 quiet via
     nvaccel_iop_ok_h1..h4; src_surf alone includes zero-copy flips, so
     copy_us_sum must rise too). If positive HOME evidence is unavailable,
     phase 3 stays gated: stop before touching user-space.
  3. quit every application sharing a surface, then sudo sysctl -w debug.phx_surfshare=0
  4. ./trial-stage.sh recover --backup <the same backup>
  5. relaunch the app (WindowServer separately)

Missing offline (stated, not silently skipped):
{missing}
"""
    (WORK / "README.txt").write_text(readme)


def build(args):
    if not args.mesa_patches_dir:
        args.mesa_patches_dir = str(ROOT.parent / "phx333_candidate3" / "patches")
    if not Path(args.mesa_patches_dir).is_dir():
        args.mesa_patches_dir = None
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    SCRATCH.mkdir(parents=True)

    nv_candidate = build_nvmtl(CANDIDATE_COMMIT, args.vulkan_headers)
    nv_rollback = build_nvmtl(ROLLBACK_COMMIT, args.vulkan_headers)
    nv_baseline = build_nvmtl(BASELINE_COMMIT, args.vulkan_headers)

    candidate = pair_entry(CANDIDATE_COMMIT, nv_candidate, CANDIDATE_NVMTL_SHA,
                           Path(args.mesa_candidate), CANDIDATE_MESA_SHA,
                           args.candidate_mesa_inputs, V2_EXPORTS,
                           forbid_v1=True, based_on=CANDIDATE_BASED_ON)
    rollback_v2 = ROLLBACK_NVMTL_SHA == "d229ba6c74dc5f8f42c6db6d89707f5923df1f5108b61c48919cf4dcd0129877"
    rollback = pair_entry(ROLLBACK_COMMIT, nv_rollback, ROLLBACK_NVMTL_SHA,
                          Path(args.mesa_rollback), ROLLBACK_MESA_SHA,
                          args.rollback_mesa_inputs or
                          "mesa b66b7e4b + candidate patches 01..19 + 0008 + 0009",
                          V2_EXPORTS if rollback_v2 else V1_EXPORTS,
                          forbid_v1=rollback_v2)
    baseline = pair_entry(BASELINE_COMMIT, nv_baseline, BASELINE_NVMTL_SHA,
                          Path(args.mesa_baseline), BASELINE_MESA_SHA,
                          "mesa b66b7e4b + candidate patches 01..19 + 0008 (provider only)",
                          ["radv_darwin_surf_share_available", "radv_darwin_surf_share_set_provider"])

    script = write_stage_tool()
    sdk = Path(args.mksdk).expanduser().resolve()
    if not (sdk / "Headers").is_dir() or not (sdk / "Library/x86_64").is_dir():
        raise SystemExit(f"MacKernelSDK not found at {sdk}; pass --mksdk")
    kernel = build_kernel_candidates(sdk)
    probe = copy_probe_package(args.probe_package, args.probe_sha) if args.probe_package else None
    live = observe_live() if args.observe_live else None
    patches = patch_records(args.mesa_patches_dir)
    for rec in patches:
        src = (ROOT / "mesa-patches-phoenix-work" / rec["name"]) if rec["source"] == "repo" \
            else (Path(args.mesa_patches_dir) / rec["name"])
        dest = WORK / "patches" / rec["name"]
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dest)

    toolchain = {
        "clang": run(["xcrun", "--find", "clang"]).strip(),
        "meson": "1.9.1",
        "ninja": str(ROOT / "build" / "mesa-surfshare-verify" / "round2" / "fullbuild-attempt" / "tools" /
                     "site" / "bin" / "ninja"),
        "glslang": "16.5.0",
        "vulkan_headers": str(Path(args.vulkan_headers).expanduser()),
    }

    mesa_patch_order = ["candidate patches 01..19"] + [Path(name).name.split("-", 1)[0]
                                                        for name in REPO_PATCHES]
    switches = json.loads(json.dumps(SWITCHES))
    if probe:
        switches["userspace"]["NVMTL_PHX_SS_EVIDENCE"] = (
            "1 prints the bounded selector-23 evidence lines and performs one read-only READY query between "
            "ARM and COMPOSITE on the same captured client; unset/default makes no query, log or timing change")
    manifest = {
        "schema": 2,
        "generated_by": "tools/surface_pair_package.py",
        "scope": "offline userspace pair and pinned kernel companions; nothing installed, loaded, "
                 "rebooted or written outside build/",
        "pins": {
            "candidate_commit": CANDIDATE_COMMIT,
            "rollback_commit": ROLLBACK_COMMIT,
            "previous_offline_baseline_commit": BASELINE_COMMIT,
            "kernel_candidate_commit": KERNEL_COMMIT,
            "accel_candidate_commit": ACCEL_COMMIT,
            "kernel_sdk_commit": SDK_COMMIT,
            "kernel_build": {
                "PhxBringup": {"paths": ["src/phxbringup", "src/amd"],
                               "command": "src/phxbringup/v2/build.sh <MacKernelSDK>"},
                "PhxAccel": {"paths": ["src/phxaccel", "src/phxbringup/PhxTelemetry.h"],
                             "command": "src/phxaccel/build.sh <MacKernelSDK>"},
            },
            "mesa_baseline_sha256": MESA_BASELINE_SHA,
            "mesa_patch_order": mesa_patch_order,
            "mesa_patches": patches,
            "toolchain": toolchain,
        },
        "switches": switches,
        "kernel_companions": kernel,
        "stage_tool": script,
        "probe": probe,
        "pairs": {
            "candidate": candidate,
            "rollback": rollback,
            "previous_offline_baseline": {
                **baseline,
                "purpose": "older provider-only offline pair; not the rollback for this trial",
                "difference": "no nomination/result ABI: the plugin keeps the plain host import and the "
                              "copy/mark path; the earlier receipt mislabeled 0daad8d0 (e826c41) as its NVMTL",
            },
        },
        "live_observation": live,
        "live_copy_present_recovery": {
            "production_binaries": "the live NVMTL/Mesa binaries are not shipped; the stage-time backup is the "
                                   "only recovery source for the exact live bytes",
            "recorded_identity_is_stale": "the UUIDs recorded in AGENTS.md do not match the binaries currently "
                                          "live on this machine; the stage tool therefore proves the live target "
                                          "structurally and freezes its actual hash instead of pinning a stale UUID",
            "path": "the production plugin keeps its copy-present path whenever NVMTL_PHX_SURFSHARE is unset "
                    "(the default) and both kernel gates are 0",
            "stage_program": "trial-stage.sh",
            "recover": "trial-stage.sh recover restores the frozen bytes/metadata (the conf keeps its inode) and "
                       "removes the NVMTL_PHX_SURFSHARE line. Run it only after debug.phxfb_zerocopy=0 with HOME "
                       "evidence, the sharing applications have exited and debug.phx_surfshare=0; relaunch the app "
                       "(WindowServer separately) afterwards. A 0 zerocopy readback alone is not HOME proof.",
            "never": ["no EFI/AuxKC/NVRAM/sysctl change", "no driver load or reboot by this package"],
        },
        "missing_offline": [
            "the live PhxBringup binary is loaded from the boot collection/EFI (not mounted); only its reported "
            "kextstat UUID and ioreg build/stage are observable, so its bytes and selector-23 ABI cannot be "
            "verified offline",
            "the installed /Library/Extensions/PhxAccel.kext is not the pinned candidate and is not loaded, so the "
            "zero-copy phase needs an authorized EFI/AuxKC stage and reboot before it can run",
            "debug.phx_surfshare and debug.phxfb_zerocopy are not readable until the lazy sysctl table/client and "
            "PhxAccel exist; this pass records the OIDs as unknown rather than claiming a value",
            "the real-machine stage/recover and pixel/latch/copy-counter acceptance are not run in this offline pass",
        ],
        "verification": {
            "offline_this_pass": [
                "make test (full)", "test_phx_surf_provider", "test_surf_share_publish", "test_nvmtl_publish",
                "make test-core", "tests/test_mesa_nominate.cpp", "tests/test_mesa_nominate_patch.py",
                "tests/test_surface_trial_stage.py (38 isolated drills: stage/recover, two distinct signed "
                "bundles, grouped hardlink identity, exclusive backup ownership/collision/concurrent start, "
                "bad signature/backup, mid-install rollback, interrupted conf write vs operator drift, "
                "backup/target lock refusal, foreign recovery metadata, and the lstat/open substitute swap)",
                "tools/build36_surface_package.py --verify-only", "surface_pair_package.py --verify-only",
            ],
            "pending_hardware": [
                "phase 1: two-process Native RADV/Metal pixel readback on one shared backing",
                "phase 2: same-load head 0 latch counters and CPU scanout copy count/time",
                "phase 2: NullMoth P0 drop classification",
                "phase 3: copy-present after disabling both switches and recovering the files",
            ],
        },
        "trial_checklist": [
            {"item": "two-process pixel readback",
             "existing": "tools/phx_surface_xfer_probe.c 8/8 proves OS IOSurface authority across processes; "
                         "test_surface_binding pins the CPU grant rules",
             "pending": "real GPU write on one backing read by a second process, pixel-exact"},
            {"item": "same-load head 0 latch and CPU scanout copy count/time",
             "existing": "offline latch/fence and DCN handoff unit tests; copy-path counters documented in "
                         "docs/BUILD36-DCN-ZC.md",
             "pending": "hardware A/B: phxfb_zc_presented rises, head 0 latch counters rise, CPU scanout copies "
                        "and time for the direct-scan window are zero"},
            {"item": "P0 drop classification",
             "existing": "NullMoth P0 drop rule is documented and unit-tested in the offline classification",
             "pending": "no new P0 drops during the A/B window; none counted from a no-head/dark frame"},
            {"item": "copy-present after disable",
             "existing": "the stage tool writes nvrm610.conf in place once (inode preserved), keeps grouped dylib "
                         "links one inode, and recover restores the frozen bytes after proving every backup; it "
                         "refuses an unrelated conf edit and recovers an interrupted write only through its durable "
                         "progress record; the kernel gates default 0",
             "pending": "phase 3 on hardware: close debug.phxfb_zerocopy first, prove HOME (pins acquired==released, "
                        "no new presentations/deferred releases, normal picture with CPU copy-present), then quit the "
                        "sharing apps, close debug.phx_surfshare, recover and relaunch"},
        ],
        "files": {},
    }

    write_readme(manifest)

    files = sorted(p for p in WORK.rglob("*") if p.is_file() and p.name != "manifest.json" and "work/" not in str(p))
    manifest["files"] = {str(p.relative_to(WORK)): sha(p) for p in files}
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (WORK / "FROZEN.sha256").write_text(
        "".join(f"{digest}  {name}\n" for name, digest in manifest["files"].items()))
    print(f"surface-pair: frozen {len(manifest['files'])} files")
    for name in ("candidate", "rollback", "previous_offline_baseline"):
        p = manifest["pairs"][name]
        print(f"  {name:26s} {p['commit'][:7]}  NVMTL {p['nvmtl']['sha256'][:16]}  Mesa {p['mesa']['sha256'][:16]}")
    for name, info in manifest["kernel_companions"].items():
        print(f"  kernel {name:19s} {info['executable_sha256'][:16]}  {info['uuid']}")
    shutil.rmtree(SCRATCH, ignore_errors=True)
    print(f"package: {WORK}")
    return 0


def verify_only():
    manifest_path = WORK / "manifest.json"
    if not manifest_path.exists():
        print(f"FAIL missing {manifest_path}", file=sys.stderr)
        return 1
    manifest = json.loads(manifest_path.read_text())
    problems = []
    listed = manifest.get("files", {})
    for name, want in listed.items():
        path = WORK / name
        if not path.is_file():
            problems.append(f"missing {name}")
        elif sha(path) != want:
            problems.append(f"hash drift {name}")
    frozen_path = WORK / "FROZEN.sha256"
    if not frozen_path.exists():
        problems.append("missing FROZEN.sha256")
    else:
        for line in frozen_path.read_text().splitlines():
            digest, name = line.split("  ", 1)
            if listed.get(name) != digest:
                problems.append(f"FROZEN.sha256 disagrees {name}")
    actual = {str(p.relative_to(WORK)) for p in WORK.rglob("*")
              if p.is_file() and p.name not in ("manifest.json", "FROZEN.sha256") and "work/" not in str(p)}
    extra = sorted(actual - set(listed))
    if extra:
        problems.append(f"unlisted packaged files: {extra}")
    for role in ("candidate", "rollback", "previous_offline_baseline"):
        entry = manifest["pairs"][role]
        known = KNOWN_CANDIDATE_PINS.get(entry["commit"])
        if known is None:
            problems.append(f"no known pins for {role} commit {entry['commit']}")
            continue
        want_nvmtl, want_mesa = known
        if entry["mesa"]["sha256"] != want_mesa:
            problems.append(f"{role} Mesa pin drift")
        if entry["nvmtl"]["sha256"] != want_nvmtl:
            problems.append(f"{role} NVMTL pin drift")
    for rec in manifest["pins"]["mesa_patches"]:
        path = WORK / "patches" / rec["name"]
        if not path.is_file() or sha(path) != rec["sha256"]:
            problems.append(f"patch {rec['name']} missing or drifted")

    if manifest.get("schema") != 2:
        problems.append("manifest schema is not 2")
    kcommit = manifest.get("pins", {}).get("kernel_candidate_commit", "")
    known_kernel = KNOWN_KERNEL_PINS.get(kcommit[:7])
    if known_kernel is None:
        problems.append(f"no known kernel pins for commit {kcommit}")
        known_kernel = (None, None, None, None)
    want_bringup_sha, want_bringup_uuid, want_accel_sha, want_accel_uuid = known_kernel
    for name, want_sha, want_uuid in (("PhxBringup", want_bringup_sha, want_bringup_uuid),
                                      ("PhxAccel", want_accel_sha, want_accel_uuid)):
        info = manifest.get("kernel_companions", {}).get(name)
        if not info:
            problems.append(f"kernel companion {name} missing")
            continue
        if info.get("executable_sha256") != want_sha or info.get("uuid") != want_uuid:
            problems.append(f"kernel companion {name} pin drift")
        kext = WORK / info["kext"]
        exe = kext / info["executable"]
        if not exe.is_file() or sha(exe) != want_sha:
            problems.append(f"kernel companion {name} executable missing or drifted")
        elif subprocess.run(["codesign", "--verify", "--deep", "--strict", str(kext)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
            problems.append(f"kernel companion {name} signature invalid")
        for rel, digest in info.get("files", {}).items():
            path = kext / rel
            if not path.is_file() or sha(path) != digest:
                problems.append(f"kernel companion {name} file {rel} missing or drifted")
    stage = manifest.get("stage_tool", {})
    for name, digest in stage.get("sha256", {}).items():
        path = WORK / name
        if not path.is_file() or sha(path) != digest:
            problems.append(f"stage tool {name} missing or drifted")
    wrapper = WORK / stage.get("wrapper", "trial-stage.sh")
    if not wrapper.is_file() or subprocess.run(["sh", "-n", str(wrapper)],
                                               stdout=subprocess.DEVNULL,
                                               stderr=subprocess.DEVNULL).returncode:
        problems.append("stage wrapper is missing or not valid sh")
    program = WORK / stage.get("program", "trial_stage.py")
    if program.is_file():
        try:
            compile(program.read_text(), str(program), "exec")
        except SyntaxError as exc:
            problems.append(f"stage program does not compile: {exc}")
    else:
        problems.append("stage program missing")
    probe = manifest.get("probe")
    if probe:
        path = WORK / probe.get("path", "probe/phx_surface_accept")
        if not path.is_file() or sha(path) != probe.get("sha256"):
            problems.append("probe binary missing or drifted")
        elif uuid_of(path) != probe.get("uuid"):
            problems.append("probe UUID drifted")
        for rel, digest in probe.get("sources", {}).items():
            path = WORK / "probe" / rel
            if not path.is_file() or sha(path) != digest:
                problems.append(f"probe source {rel} missing or drifted")
    if problems:
        for p in problems:
            print("FAIL " + p)
        return 1
    extra = " probe" if probe else ""
    print(f"surface-pair: manifest reads back OK ({len(listed)} files, "
          f"{len(manifest['pins']['mesa_patches'])} patches{extra})")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--mesa-candidate")
    ap.add_argument("--mesa-rollback")
    ap.add_argument("--mesa-baseline")
    ap.add_argument("--mesa-patches-dir")
    ap.add_argument("--vulkan-headers", default=str(Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    ap.add_argument("--mksdk", default=str(ROOT / "build" / "phx30" / "sdk"))
    ap.add_argument("--observe-live", action="store_true",
                    help="read-only snapshot of the live identities/switch visibility into the package")
    ap.add_argument("--package", help="package directory (default build/surface-pair)")
    ap.add_argument("--candidate-commit")
    ap.add_argument("--candidate-nvmtl-sha")
    ap.add_argument("--candidate-mesa-sha")
    ap.add_argument("--candidate-based-on")
    ap.add_argument("--candidate-mesa-inputs",
                    default="mesa b66b7e4b + candidate patches 01..19 + 0008 + 0009 + 0010")
    ap.add_argument("--rollback-commit")
    ap.add_argument("--rollback-nvmtl-sha")
    ap.add_argument("--rollback-mesa-sha")
    ap.add_argument("--rollback-mesa-inputs")
    ap.add_argument("--kernel-commit")
    ap.add_argument("--accel-commit")
    ap.add_argument("--kernel-bringup-sha")
    ap.add_argument("--kernel-bringup-uuid")
    ap.add_argument("--kernel-accel-sha")
    ap.add_argument("--kernel-accel-uuid")
    ap.add_argument("--probe-package")
    ap.add_argument("--probe-sha")
    ap.add_argument("--extra-repo-patch", action="append", default=[],
                    help="additional mesa-patches-phoenix-work patch to include and copy (repeatable)")
    args = ap.parse_args()
    global WORK, SCRATCH, CANDIDATE_COMMIT, CANDIDATE_NVMTL_SHA, CANDIDATE_MESA_SHA, CANDIDATE_BASED_ON
    global ROLLBACK_COMMIT, ROLLBACK_NVMTL_SHA, ROLLBACK_MESA_SHA
    global KERNEL_COMMIT, ACCEL_COMMIT, BRINGUP_SHA, BRINGUP_UUID, ACCEL_SHA, ACCEL_UUID
    if args.package:
        WORK = Path(args.package).expanduser().resolve()
        SCRATCH = WORK / "work"
    CANDIDATE_BASED_ON = args.candidate_based_on
    if args.candidate_commit:
        CANDIDATE_COMMIT = args.candidate_commit
    if args.candidate_nvmtl_sha:
        CANDIDATE_NVMTL_SHA = args.candidate_nvmtl_sha
    if args.candidate_mesa_sha:
        CANDIDATE_MESA_SHA = args.candidate_mesa_sha
    if args.rollback_commit:
        ROLLBACK_COMMIT = args.rollback_commit
    if args.rollback_nvmtl_sha:
        ROLLBACK_NVMTL_SHA = args.rollback_nvmtl_sha
    if args.rollback_mesa_sha:
        ROLLBACK_MESA_SHA = args.rollback_mesa_sha
    if args.kernel_commit:
        KERNEL_COMMIT = args.kernel_commit
    if args.accel_commit:
        ACCEL_COMMIT = args.accel_commit
    if args.kernel_bringup_sha:
        BRINGUP_SHA = args.kernel_bringup_sha
    if args.kernel_bringup_uuid:
        BRINGUP_UUID = args.kernel_bringup_uuid
    if args.kernel_accel_sha:
        ACCEL_SHA = args.kernel_accel_sha
    if args.kernel_accel_uuid:
        ACCEL_UUID = args.kernel_accel_uuid
    for name in args.extra_repo_patch:
        if name not in REPO_PATCHES:
            REPO_PATCHES.append(name)
    if args.verify_only:
        return verify_only()
    if args.build:
        missing = [n for n in ("mesa_candidate", "mesa_rollback", "mesa_baseline") if not getattr(args, n)]
        if missing:
            ap.error("--build needs " + ", ".join("--" + m.replace("_", "-") for m in missing))
        if args.probe_package and not args.probe_sha:
            ap.error("--probe-package needs --probe-sha")
        return build(args)
    ap.error("choose --build or --verify-only")


if __name__ == "__main__":
    sys.exit(main())
