#!/usr/bin/env python3
"""Build the two build36 v2 surface packages, offline, and record their identity.

This is the reproducible form of the evidence in docs/V2-SURFACE-SHARE.md and
docs/BUILD36-DCN-ZC.md. It never installs, loads, reboots or writes outside
build/: it materialises source trees from pinned commits, builds with the
pinned MacKernelSDK, and writes a manifest (readable back with --verify-only)
plus acceptance/rollback notes.

    python3 -B tools/build36_surface_package.py --sdk-repo /path/to/MacKernelSDK
    python3 -B tools/build36_surface_package.py --verify-only        # re-read + re-hash only

The two increments are INDEPENDENT bundles and are staged as separate trees and
separate patches, because they are installed/reverted separately:

  * PhxAccel (PolyForm-NC) — the native DCN direct-scan increment. Source is
    THIS branch's src/phxaccel. Its control is the live B20053A6 binary, which
    must rebuild byte-for-byte from d182b769 with the pinned SDK.
  * PhxBringup (MIT) — the shared/async increment (selector 23 + the version
    fence + the DCN backing lease). Source is THIS branch's src/phxbringup +
    src/amd. Its live control is dedb2bc (the #28 boot), which must rebuild
    byte-for-byte; 1027188 (the earlier #30 candidate) stays as a transitional
    control so the pre-#28 comparison is not lost.

Neither bundle's delta is required for the other to load: PhxAccel reaches the
fence only through optional kernel platform functions, and PhxBringup's
selector 23 is additive to the user ABI.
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

# ---- pins --------------------------------------------------------------------------------------------------------
SDK_COMMIT = "3f750085caa17ec3a7880f11c11bf4f48cd6a164"

ACCEL_CONTROL_COMMIT = "d182b7695fe24b061cce08361838ab41d8fea2cf"   # the loaded B20053A6 PhxAccel
ACCEL_CONTROL_SHA = "8e677b77caa23f404e3a011ca0648fd839bd6ab9264d8697e27f8e2e70997564"
ACCEL_CONTROL_UUID = "B20053A6-6825-3EDF-90AA-3254C1436A68"
ACCEL_CANDIDATE_SHA = "a5b6b1d714fe39755885312a96e9e3989ac7760e948c8d0f8e6336a4ea60b605"
ACCEL_CANDIDATE_UUID = "C9263DB0-F122-3CDA-9030-39218C1C96B4"

BRINGUP_CONTROL_COMMIT = "dedb2bc"      # the #28 live boot
BRINGUP_CONTROL_SHA = "961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa"
BRINGUP_CONTROL_UUID = "449631D4-A524-375E-8957-D40671EC73DA"
BRINGUP_TRANSITIONAL_COMMIT = "1027188"  # the earlier #30 candidate, kept for the pre-#28 comparison
BRINGUP_TRANSITIONAL_SHA = "0e5458a6772b190206e9b596456017a3950ce152bce8ebf39c660b4f9f5304ac"
BRINGUP_TRANSITIONAL_UUID = "6E0918C4-D3F8-340A-8C05-BD3487D146EC"
BRINGUP_CANDIDATE_SHA = "6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9"
BRINGUP_CANDIDATE_UUID = "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1"

# PhxAccel needs PhxTelemetry.h from src/phxbringup (the telemetry ABI is shared, not a link dependency).
ACCEL_PATHS = ["src/phxaccel"]
ACCEL_EXTRA_PATHS = ["src/phxbringup/PhxTelemetry.h"]
BRINGUP_PATHS = ["src/phxbringup", "src/amd"]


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


def binary(kext):
    return Path(kext) / "Contents/MacOS" / Path(kext).stem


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


def identity(kext):
    b = binary(kext)
    return {"sha256": sha(b), "uuid": uuid(b), "info_plist": sha(Path(kext) / "Contents/Info.plist"),
            "imports": imports(b)}


def import_delta(before, after):
    added = sorted(set(after) - set(before))
    dropped = sorted(set(before) - set(after))
    return added, dropped


def stage_sdk(sdk_repo):
    sdk = WORK / "sdk"
    sdk.mkdir(parents=True)
    archive = subprocess.Popen(["git", "-C", sdk_repo, "archive", SDK_COMMIT], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(sdk)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError("MacKernelSDK archive failed")
    return sdk


def build_accel(tree, sdk):
    run(["sh", str(tree / "src/phxaccel/build.sh"), str(sdk)])
    return tree / "src/phxaccel/build/PhxAccel.kext"


def build_bringup(tree, sdk):
    run(["sh", str(tree / "src/phxbringup/v2/build.sh"), str(sdk)])
    return tree / "src/phxbringup/build/v2-private/PhxBringup.kext"


def expect(what, got, want_sha, want_uuid):
    if got["sha256"] != want_sha or got["uuid"] != want_uuid:
        raise RuntimeError(f"{what} drifted: {got['sha256']} {got['uuid']} "
                           f"(recorded {want_sha} {want_uuid})")


def write_patch(name, old, new, paths):
    text = git("diff", old, new, "--", *paths)
    path = WORK / name
    path.write_text(text)
    return {"file": name, "bytes": len(text.encode()), "sha256": hashlib.sha256(text.encode()).hexdigest(),
            "files": sorted(line[6:] for line in text.splitlines() if line.startswith("+++ b/"))}


def build():
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    sdk = stage_sdk(ARGS.sdk_repo)

    # ---- PhxAccel: the live control, then THIS branch as the DCN direct-scan candidate ---------------------------
    extract(ACCEL_CONTROL_COMMIT, WORK / "accel-control", *ACCEL_PATHS)
    accel_control = identity(build_accel(WORK / "accel-control", sdk))
    expect("PhxAccel control (B20053A6)", accel_control, ACCEL_CONTROL_SHA, ACCEL_CONTROL_UUID)

    accel_candidate_tree = WORK / "accel-candidate"
    extract("HEAD", accel_candidate_tree, *ACCEL_PATHS)
    extract("HEAD", accel_candidate_tree, *ACCEL_EXTRA_PATHS)   # PhxTelemetry.h beside src/phxaccel
    accel_candidate = identity(build_accel(accel_candidate_tree, sdk))
    expect("PhxAccel candidate", accel_candidate, ACCEL_CANDIDATE_SHA, ACCEL_CANDIDATE_UUID)
    accel_added, accel_dropped = import_delta(accel_control["imports"], accel_candidate["imports"])
    accel_patch = write_patch("phxaccel.patch", ACCEL_CONTROL_COMMIT, "HEAD", ACCEL_PATHS)

    # ---- PhxBringup: the live #28 control, the transitional control, then THIS branch ---------------------------
    extract(BRINGUP_CONTROL_COMMIT, WORK / "bringup-control", *BRINGUP_PATHS)
    bringup_control = identity(build_bringup(WORK / "bringup-control", sdk))
    expect("PhxBringup control (dedb2bc / 449631D4)", bringup_control, BRINGUP_CONTROL_SHA, BRINGUP_CONTROL_UUID)

    extract(BRINGUP_TRANSITIONAL_COMMIT, WORK / "bringup-transitional", *BRINGUP_PATHS)
    bringup_transitional = identity(build_bringup(WORK / "bringup-transitional", sdk))
    expect("PhxBringup transitional control (1027188)", bringup_transitional, BRINGUP_TRANSITIONAL_SHA,
           BRINGUP_TRANSITIONAL_UUID)

    bringup_candidate_tree = WORK / "bringup-candidate"
    extract("HEAD", bringup_candidate_tree, *BRINGUP_PATHS)
    bringup_candidate = identity(build_bringup(bringup_candidate_tree, sdk))
    expect("PhxBringup candidate", bringup_candidate, BRINGUP_CANDIDATE_SHA, BRINGUP_CANDIDATE_UUID)
    run(["codesign", "--verify", "--deep", "--strict",
         str(bringup_candidate_tree / "src/phxbringup/build/v2-private/PhxBringup.kext")])
    bringup_added, bringup_dropped = import_delta(bringup_control["imports"], bringup_candidate["imports"])
    bringup_patch = write_patch("phxbringup.patch", BRINGUP_CONTROL_COMMIT, "HEAD", BRINGUP_PATHS)

    manifest = {
        "generated_by": "tools/build36_surface_package.py",
        "scope": "offline source/build evidence only; nothing installed, loaded, rebooted or pushed",
        "not_deployable": "candidate bundles; the hardware A/B in docs/BUILD36-DCN-ZC.md decides",
        "pins": {"sdk_commit": SDK_COMMIT,
                 "accel_control_commit": ACCEL_CONTROL_COMMIT,
                 "bringup_control_commit": BRINGUP_CONTROL_COMMIT,
                 "bringup_transitional_commit": BRINGUP_TRANSITIONAL_COMMIT,
                 "candidate_source": "HEAD of this branch"},
        "increments": {
            "phxaccel_dcn_direct_scan": {
                "paths": ACCEL_PATHS + ACCEL_EXTRA_PATHS,
                "patch": accel_patch,
                "control": {k: v for k, v in accel_control.items() if k != "imports"},
                "candidate": {k: v for k, v in accel_candidate.items() if k != "imports"},
                "imports": {"control": len(accel_control["imports"]),
                            "candidate": len(accel_candidate["imports"]),
                            "added": accel_added, "dropped": accel_dropped},
                "kext": "build/phx30/accel-candidate/src/phxaccel/build/PhxAccel.kext",
            },
            "phxbringup_shared_async": {
                "paths": BRINGUP_PATHS,
                "patch": bringup_patch,
                "control": {k: v for k, v in bringup_control.items() if k != "imports"},
                "transitional_control": {k: v for k, v in bringup_transitional.items() if k != "imports"},
                "candidate": {k: v for k, v in bringup_candidate.items() if k != "imports"},
                "imports": {"control": len(bringup_control["imports"]),
                            "target": len(bringup_candidate["imports"]),
                            "added": bringup_added, "dropped": bringup_dropped},
                "kext": "build/phx30/bringup-candidate/src/phxbringup/build/v2-private/PhxBringup.kext",
            },
        },
        "switches": {"debug.phx_surfshare": 0, "debug.phxfb_zerocopy": 0, "debug.phxfb_hwcursor": 0},
        "real_hardware": "not run",
    }
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (WORK / "README.txt").write_text(README.format(
        accel_control=accel_control, accel_candidate=accel_candidate,
        accel_added=len(accel_added), accel_dropped=len(accel_dropped),
        bringup_control=bringup_control, bringup_transitional=bringup_transitional,
        bringup_candidate=bringup_candidate, bringup_added=len(bringup_added),
        bringup_dropped=len(bringup_dropped)))
    print((WORK / "README.txt").read_text())
    print("build36-surface-package: OK")


README = """build36 v2 surface packages (offline)
-------------------------------------
PhxAccel  (native DCN direct scan; PolyForm-NC)
  control    {accel_control[sha256]}  {accel_control[uuid]}
  candidate  {accel_candidate[sha256]}  {accel_candidate[uuid]}
  import delta: +{accel_added} -{accel_dropped}   (telemetry + HW cursor symbols; see manifest imports)
PhxBringup (shared/async + DCN backing lease; MIT)
  control (#28 live)  {bringup_control[sha256]}  {bringup_control[uuid]}
  transitional        {bringup_transitional[sha256]}  {bringup_transitional[uuid]}
  candidate           {bringup_candidate[sha256]}  {bringup_candidate[uuid]}
  import delta vs #28 control: +{bringup_added} -{bringup_dropped}

Each increment is its own bundle and its own patch (phxaccel.patch, phxbringup.patch
in this directory). They are installed and reverted separately; neither needs the other
to load. Both gates default OFF; nothing here is deployable until the A/B passes.

Replace/restore each kext independently (after a full EFI backup):
  PhxAccel:   build/phx30/accel-candidate/src/phxaccel/build/PhxAccel.kext
  PhxBringup: build/phx30/bringup-candidate/src/phxbringup/build/v2-private/PhxBringup.kext

Rollback targets are distinct artefacts -- do not confuse them:
  PhxBringup -> the #28 live 449631D4 (rebuilds from dedb2bc with this SDK),
                NOT the older build-36 EFI 701B7D47; see docs/V2-STARTUP.md.
  PhxAccel   -> the live B20053A6 (rebuilds from d182b769), never a mixed pair.

A/B (coordinator, hardware; docs/BUILD36-DCN-ZC.md):
  both gates 0 -> record copy path -> sysctl -w debug.phx_surfshare=1 debug.phxfb_zerocopy=1
  -> same workload. Accept: phxfb_zc_presented rises, head 0 latch counters rise, CPU scanout
  copies/time for the target window are 0, picture normal, no new GPU/UMA fault/hang/reset,
  debug.phxfb_zc_page_mismatch stays 0, debug.phxfb_zc_scaled_refused rises only if a scaled
  desktop is attempted (it is refused, not CPU-scaled, until #29 installs its transaction).
  Then debug.phxfb_zerocopy=0 (HOME + copy-present normal), then debug.phx_surfshare=0.
"""


def verify_only():
    manifest = json.loads((WORK / "manifest.json").read_text())
    bad = []
    for name, inc in manifest["increments"].items():
        kext = ROOT / inc["kext"]
        if not kext.exists():
            bad.append(f"{name}: {inc['kext']} missing")
            continue
        got = identity(kext)
        want = inc["candidate"]
        if got["sha256"] != want["sha256"] or got["uuid"] != want["uuid"]:
            bad.append(f"{name}: {got['sha256']} {got['uuid']} != {want['sha256']} {want['uuid']}")
        else:
            print(f"{name}: OK {got['sha256']} {got['uuid']}")
        patch = WORK / inc["patch"]["file"]
        if not patch.exists() or hashlib.sha256(patch.read_bytes()).hexdigest() != inc["patch"]["sha256"]:
            bad.append(f"{name}: patch {inc['patch']['file']} does not match its manifest hash")
    if bad:
        for line in bad:
            print("FAIL " + line)
        return 1
    print("build36-surface-package: manifest reads back OK")
    return 0


ARGS = None


def main():
    global ARGS
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk-repo", help="MacKernelSDK git checkout (SDK_COMMIT is extracted)")
    parser.add_argument("--verify-only", action="store_true",
                        help="re-read build/phx30/manifest.json and re-hash the built bundles")
    ARGS = parser.parse_args()
    if ARGS.verify_only:
        return verify_only()
    if not ARGS.sdk_repo:
        parser.error("--sdk-repo is required unless --verify-only")
    build()
    return 0


if __name__ == "__main__":
    sys.exit(main())
