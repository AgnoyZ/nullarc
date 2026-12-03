#!/usr/bin/env python3
"""Build the two build36 v2 surface packages, offline, and record their identity.

This is the reproducible form of the 2026-12-03 evidence in
docs/V2-SURFACE-SHARE.md and docs/BUILD36-DCN-ZC.md. It never installs,
loads, reboots or writes outside build/: it materialises source trees from
pinned commits, builds with the pinned MacKernelSDK, and writes a manifest
plus acceptance/rollback notes.

    python3 -B tools/build36_surface_package.py --sdk-repo /path/to/MacKernelSDK

Increments:
  * PhxBringup (v2 shell, MIT): HEAD's src/phxbringup + src/amd, previous
    candidate commit 1027188 as the control.
  * PhxAccel (PolyForm-NC): the loaded B20053A6 control (d182b769) plus the
    historically verified zero-copy set (62b959f..2334d73) plus the latch
    patch (4f18e1f), restricted to the four zc files. The CONTROL ITSELF is
    rebuilt first and must hash to the loaded B20053A6 binary.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "phx30"

CONTROL_COMMIT = "d182b7695fe24b061cce08361838ab41d8fea2cf"
ZC_COMMIT = "2334d73"
LATCH_COMMIT = "4f18e1f"
BRINGUP_CONTROL = "1027188"
SDK_COMMIT = "3f750085caa17ec3a7880f11c11bf4f48cd6a164"

CONTROL_SHA = "8e677b77caa23f404e3a011ca0648fd839bd6ab9264d8697e27f8e2e70997564"
CONTROL_UUID = "B20053A6-6825-3EDF-90AA-3254C1436A68"
CANDIDATE_SHA = "184af830a80f6405f69aeefeaf340b603727a4bbf882bb7dc936c0d213a1f09a"
CANDIDATE_UUID = "461E0629-EA22-3629-883C-471D9BD4C5DC"
BRINGUP_SHA = "dcc24611aca2d239d1d71bdc2757e0ff19b723a4a9503f0da1d0f4fcb3395ac5"
BRINGUP_UUID = "54243603-7999-3A4C-834D-8848E842D018"

ZC_FILES = [
    "src/phxaccel/accel/nvrm-accel.cpp",
    "src/phxaccel/accel/phx_dcn_zerocopy.h",
    "src/phxaccel/accel/phxfb.cpp",
    "src/phxaccel/nvrm_vram_abi.h",
]

# The 2334d73 tree predates the cursor fields, so two hunks of the latch patch have different context there.
MEMBER_ANCHOR = "    int fZcFrontSlot = -1;\n    bool fZcArmed = false, fZcTripped = false;\n    bool fHiRes = false;"
MEMBER_REPLACEMENT = """    int fZcFrontSlot = -1;
    bool fZcArmed = false, fZcTripped = false;
    // The frame this driver programmed but has not yet confirmed latched. It stays pending (and its slot/backing
    // stay retained) until latchConfirmed() sees HUBP's programmed address/VMID agree with EARLIEST_INUSE and the
    // pending bit clear; only then is it reported. A HOME return, recycle or replacement first tries once more,
    // then DROPS the evidence -- an unconfirmed frame is never reported Presented.
    struct ZcPendingPresent {
        uint64_t seq = 0;
        uint64_t address = 0;
        uint32_t surfaceID = 0, plane = 0, head = 0, backingRef = 0, vmid = 0;
        void *identity = nullptr;
        bool valid = false;
    };
    ZcPendingPresent fZcPending;
    uint64_t fZcLatchToken = 0;
    bool fHiRes = false;"""
HOME_ANCHOR = """    IOReturn zcHomeLocked(bool teardownAll) {
        if (!fZcArmed) return kIOReturnSuccess;
        const uint32_t fault"""
HOME_REPLACEMENT = """    IOReturn zcHomeLocked(bool teardownAll) {
        if (!fZcArmed) return kIOReturnSuccess;
        // The frame being replaced gets one last chance to be recognized as latched; if it never latched, its
        // evidence is dropped BEFORE the HOME flip overwrites the registers. Nothing is reported on trust.
        zcConfirmPresentedLocked();
        zcDropPendingLocked();
        const uint32_t fault"""


def run(cmd, cwd=None, capture=False):
    return subprocess.run(cmd, cwd=cwd, check=True, text=True,
                          stdout=subprocess.PIPE if capture else None).stdout


def git(*args, text=True):
    return subprocess.check_output(["git", "-C", str(ROOT)] + list(args), text=text)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def binary(path):
    return Path(path) / "Contents/MacOS" / Path(path).stem


def uuid(path):
    out = run(["dwarfdump", "--uuid", str(path)], capture=True)
    for line in out.splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    raise RuntimeError(f"no UUID in {path}")


def imports(path):
    out = subprocess.check_output(["/usr/bin/nm", "-arch", "x86_64", "-u", str(path)], text=True)
    return sorted(line.split()[-1] for line in out.splitlines() if line.split())


def extract(commit, destination, *paths):
    destination.mkdir(parents=True, exist_ok=True)
    archive = subprocess.Popen(["git", "-C", str(ROOT), "archive", commit, *paths], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError(f"git archive {commit} failed")


def build_accel(tree, sdk):
    run(["sh", str(tree / "src/phxaccel/build.sh"), str(sdk)])


def stage_candidate():
    candidate = WORK / "candidate"
    shutil.copytree(WORK / "control", candidate)
    zc = git("diff", CONTROL_COMMIT, ZC_COMMIT, "--", *ZC_FILES)
    latch = git("diff", f"{LATCH_COMMIT}^", LATCH_COMMIT, "--", *ZC_FILES)
    (WORK / "zc.patch").write_text(zc)
    (WORK / "latch.patch").write_text(latch)
    for patch in (WORK / "zc.patch", WORK / "latch.patch"):
        subprocess.run(["patch", "-p1", "-s", "-i", str(patch)], cwd=candidate, check=False)
    source = candidate / "src/phxaccel/accel/phxfb.cpp"
    text = source.read_text()
    if "ZcPendingPresent" not in text.split("bool fHiRes", 1)[0]:
        if MEMBER_ANCHOR not in text:
            raise RuntimeError("latch member anchor missing")
        text = text.replace(MEMBER_ANCHOR, MEMBER_REPLACEMENT, 1)
    if HOME_ANCHOR in text:
        text = text.replace(HOME_ANCHOR, HOME_REPLACEMENT, 1)
    if "zcConfirmPresentedLocked();\n        zcDropPendingLocked();\n        const uint32_t fault" not in text:
        raise RuntimeError("HOME latch confirmation missing")
    source.write_text(text)
    return candidate


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk-repo", required=True, help="MacKernelSDK git checkout (SDK_COMMIT is extracted)")
    args = parser.parse_args()

    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    sdk = WORK / "sdk"
    sdk.mkdir()
    archive = subprocess.Popen(["git", "-C", args.sdk_repo, "archive", SDK_COMMIT], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(sdk)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError("MacKernelSDK archive failed")

    extract(CONTROL_COMMIT, WORK / "control", "src/phxaccel")
    build_accel(WORK / "control", sdk)
    control_bin = binary(WORK / "control/src/phxaccel/build/PhxAccel.kext")
    control = {"sha256": sha(control_bin), "uuid": uuid(control_bin), "imports": imports(control_bin)}
    if control["sha256"] != CONTROL_SHA or control["uuid"] != CONTROL_UUID:
        raise RuntimeError(f"control is not B20053A6: {control['sha256']} {control['uuid']}")

    candidate_tree = stage_candidate()
    build_accel(candidate_tree, sdk)
    candidate_bin = binary(candidate_tree / "src/phxaccel/build/PhxAccel.kext")
    candidate = {"sha256": sha(candidate_bin), "uuid": uuid(candidate_bin), "imports": imports(candidate_bin)}
    if candidate["sha256"] != CANDIDATE_SHA or candidate["uuid"] != CANDIDATE_UUID:
        raise RuntimeError(f"candidate drifted from the recorded build: {candidate['sha256']} {candidate['uuid']}")
    added = sorted(set(candidate["imports"]) - set(control["imports"]))
    dropped = sorted(set(control["imports"]) - set(candidate["imports"]))

    run(["sh", str(ROOT / "src/phxbringup/v2/build.sh"), str(sdk)])
    bringup = binary(ROOT / "src/phxbringup/build/v2-private/PhxBringup.kext")
    bringup_id = {"sha256": sha(bringup), "uuid": uuid(bringup), "imports": imports(bringup)}
    if bringup_id["sha256"] != BRINGUP_SHA or bringup_id["uuid"] != BRINGUP_UUID:
        raise RuntimeError(f"PhxBringup candidate drifted: {bringup_id['sha256']} {bringup_id['uuid']}")
    run(["codesign", "--verify", "--deep", "--strict", str(ROOT / "src/phxbringup/build/v2-private/PhxBringup.kext")])

    extract(BRINGUP_CONTROL, WORK / "bringup-control", "src/phxbringup", "src/amd")
    run(["sh", str(WORK / "bringup-control/src/phxbringup/v2/build.sh"), str(sdk)])
    bc = binary(WORK / "bringup-control/src/phxbringup/build/v2-private/PhxBringup.kext")
    bringup_control = {"sha256": sha(bc), "uuid": uuid(bc), "imports": imports(bc)}

    manifest = {
        "generated_by": "tools/build36_surface_package.py",
        "scope": "offline source/build evidence only; nothing installed, loaded, rebooted or pushed",
        "pins": {"control_commit": CONTROL_COMMIT, "zc_commit": ZC_COMMIT, "latch_commit": LATCH_COMMIT,
                 "bringup_control_commit": BRINGUP_CONTROL, "sdk_commit": SDK_COMMIT},
        "phxaccel": {"control": control, "candidate": candidate,
                     "imports_added": added, "imports_dropped": dropped,
                     "files": ZC_FILES},
        "phxbringup": {"control": bringup_control, "candidate": bringup_id,
                       "imports_added": sorted(set(bringup_id["imports"]) - set(bringup_control["imports"])),
                       "imports_dropped": sorted(set(bringup_control["imports"]) - set(bringup_id["imports"]))},
        "switches": {"debug.phx_surfshare": 0, "debug.phxfb_zerocopy": 0},
        "real_hardware": "not run",
    }
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (WORK / "README.txt").write_text(
        "build36 v2 surface packages (offline)\n"
        "-------------------------------------\n"
        f"PhxAccel control   {control['sha256']}  {control['uuid']}\n"
        f"PhxAccel candidate {candidate['sha256']}  {candidate['uuid']}\n"
        f"  import delta: +{len(added)} -{len(dropped)} (must be 0/0)\n"
        f"PhxBringup control   {bringup_control['sha256']}  {bringup_control['uuid']}\n"
        f"PhxBringup candidate {bringup_id['sha256']}  {bringup_id['uuid']}\n"
        f"  import delta: +{len(manifest['phxbringup']['imports_added'])} "
        f"-{len(manifest['phxbringup']['imports_dropped'])}\n\n"
        "Replace/restore each kext independently (they are separate bundles):\n"
        "  copy the built bundle over OC/Kexts/<name>.kext after an EFI backup; restore the backup to roll back.\n"
        "  PhxBringup: src/phxbringup/build/v2-private/PhxBringup.kext\n"
        "  PhxAccel:   build/phx30/candidate/src/phxaccel/build/PhxAccel.kext\n\n"
        "A/B after #28 (coordinator, hardware): copy path with both gates 0, then\n"
        "  sysctl -w debug.phx_surfshare=1 debug.phxfb_zerocopy=1 and the same workload.\n"
        "Accept: phxfb_zc_presented rises, head 0 latch/present counters rise, CPU scanout copies/time\n"
        "for the target window are 0, picture normal, no new GPU/UMA fault/hang/reset. Then\n"
        "  sysctl -w debug.phxfb_zerocopy=0 (HOME + copy-present normal), then debug.phx_surfshare=0.\n"
        "Rollback: restore both bundles from the EFI backup; no NVRAM/launchd/AuxKC change is involved.\n")
    print((WORK / "README.txt").read_text())
    print("build36-surface-package: OK")


if __name__ == "__main__":
    sys.exit(main())
