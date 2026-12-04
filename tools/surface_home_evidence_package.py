#!/usr/bin/env python3
"""Build and verify the separately pinned HOME-evidence PhxAccel companion.

This is deliberately NOT the build36 surface package.  It never writes
build/phx30 or build/surface-pair: the old PhxAccel 9fc92152/8632A2AB,
PhxBringup 6fe41923/74942C6A and NVMTL/Mesa pair stay immutable controls, and
byte-identical copies of them are kept under this package's controls/ so a
recovery never depends on the new package's mutable contents.

    python3 -B tools/surface_home_evidence_package.py --build
    python3 -B tools/surface_home_evidence_package.py --verify-only
    python3 -B tools/surface_home_evidence_package.py --rebuild-check

The build materialises the pinned source commit with `git archive`, runs the
unchanged src/phxaccel/build.sh against the pinned MacKernelSDK, and fails if
the result does not reproduce the recorded executable SHA-256 and UUID.  The
manifests record the diagnostic patch, the import delta (only
_sysctl_handle_opaque is added), both signatures and every control hash.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "surface-home-evidence"
SCRATCH = ROOT / "build" / "surface-home-evidence-scratch"
OLD_PACKAGE = ROOT / "build" / "surface-pair"

SDK_COMMIT = "3f750085caa17ec3a7880f11c11bf4f48cd6a164"
OLD_ACCEL_SOURCE_COMMIT = "5c19f41"          # the old build36 PhxAccel source pin
OLD_ACCEL_SHA = "9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d"
OLD_ACCEL_UUID = "8632A2AB-2500-3241-876B-F95D46515B15"

NEW_ACCEL_SHA = "2ac3b5724aaead232c3a613ec394ba7baeef742e980edc2bb0d47f2b93857022"
NEW_ACCEL_UUID = "90644331-2EA0-3011-9F06-029C7C731D86"

BRINGUP_SHA = "6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9"
BRINGUP_UUID = "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1"

PAIR_CANDIDATE_NVMTL_SHA = "adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc"
PAIR_CANDIDATE_MESA_SHA = "28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1"
PAIR_ROLLBACK_NVMTL_SHA = "0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2"
PAIR_ROLLBACK_MESA_SHA = "2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782"

# path relative to build/surface-pair -> (destination under controls/, expected sha)
CONTROL_FILES = {
    "kernel/PhxAccel.kext": ("PhxAccel-9fc92152.kext", OLD_ACCEL_SHA, "binary"),
    "kernel/PhxBringup.kext": ("PhxBringup-6fe41923.kext", BRINGUP_SHA, "binary"),
    "pairs/1d66df7/NVMTLDriver.new": ("pairs/1d66df7/NVMTLDriver.new", PAIR_CANDIDATE_NVMTL_SHA, "file"),
    "pairs/1d66df7/libvulkan_radeon.dylib": (
        "pairs/1d66df7/libvulkan_radeon.dylib", PAIR_CANDIDATE_MESA_SHA, "file"),
    "pairs/e826c41/NVMTLDriver.new": ("pairs/e826c41/NVMTLDriver.new", PAIR_ROLLBACK_NVMTL_SHA, "file"),
    "pairs/e826c41/libvulkan_radeon.dylib": (
        "pairs/e826c41/libvulkan_radeon.dylib", PAIR_ROLLBACK_MESA_SHA, "file"),
}


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=None):
    return subprocess.run(cmd, cwd=cwd, check=True, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT)] + list(args), text=True)


def binary(kext):
    macos = Path(kext) / "Contents" / "MacOS"
    files = [p for p in macos.iterdir() if p.is_file()] if macos.is_dir() else []
    if len(files) != 1:
        raise RuntimeError("expected one executable in %s" % macos)
    return files[0]


def uuid(path):
    for line in run(["dwarfdump", "--uuid", str(path)]).splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    raise RuntimeError("no UUID in " + str(path))


def imports(path):
    out = subprocess.check_output(["/usr/bin/nm", "-arch", "x86_64", "-u", str(path)], text=True)
    return sorted(line.split()[-1] for line in out.splitlines() if line.split())


def verify_signature(kext):
    run(["codesign", "--verify", "--deep", "--strict", str(kext)])
    return True


def identity(kext):
    b = binary(kext)
    return {
        "executable": str(b),
        "sha256": sha(b),
        "uuid": uuid(b),
        "info_plist_sha256": sha(Path(kext) / "Contents" / "Info.plist"),
        "signature": "codesign --verify --deep --strict: ok",
        "imports": imports(b),
    }


def tree(sdk, commit, destination):
    if destination.exists():
        shutil.rmtree(destination)
    destination.mkdir(parents=True)
    archive = subprocess.Popen(
        ["git", "-C", str(ROOT), "archive", commit, "src/phxaccel", "src/phxbringup/PhxTelemetry.h"],
        stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError("git archive failed for " + commit)
    run(["sh", str(destination / "src/phxaccel/build.sh"), str(sdk)])
    return destination / "src/phxaccel/build/PhxAccel.kext"


def check_old_controls_unchanged():
    for rel, (dest, want, kind) in CONTROL_FILES.items():
        source = OLD_PACKAGE / rel
        if not source.exists():
            raise RuntimeError("immutable control missing: " + str(source))
        got = sha(binary(source)) if kind == "binary" else sha(source)
        if got != want:
            raise RuntimeError("immutable control drifted: %s %s" % (source, got))
    return identity(OLD_PACKAGE / "kernel" / "PhxAccel.kext")


def write_readme(m, path):
    identity_lines = "\n".join(
        "  %-40s %s" % (k, v) for k, v in m["candidate"].items()
        if k not in ("imports",))
    controls = "\n".join(
        "  %-46s %s  %s" % (k, v["sha256"][:16], v.get("uuid", "-"))
        for k, v in m["controls"].items())
    text = """PhxAccel HOME-evidence diagnostic companion (offline package)
==============================================================

This package is separate from, and never overwrites, build/surface-pair or
build/phx30.  The old PhxAccel 9fc92152/8632A2AB, PhxBringup
6fe41923/74942C6A and NVMTL/Mesa pair are kept both in their original places
and as byte-identical copies under controls/ for an independent recovery.

Candidate identity
------------------
{identity}

Source commit: {source_commit}
SDK commit:    {sdk_commit}
Info.plist:    CFBundleVersion {version}
Patch:         phxaccel-home-diagnostic.patch ({patch_bytes} bytes)
Imports:       {imports_note}

Read-only HOME snapshot ABI (sysctl, no physical address exposed)
-----------------------------------------------------------------
debug.phxfb_zc_home_snapshot   48-byte opaque payload, authoritative/coherent
debug.phxfb_zc_home_epoch      monotonic attempt epoch (scalar mirror)
debug.phxfb_zc_home_outcome    1 unarmed, 2 already-home, 3 latched,
                               4 teardown-complete, 5 teardown-incomplete,
                               6 disable-complete, 7 timeout, 8 invalid
debug.phxfb_zc_home_vmid       HUBP_VMID0 (0xffffffff when readback invalid)
debug.phxfb_zc_home_addr_match 1 = programmed address == expected HOME address
debug.phxfb_zc_home_observed   1 = steady HOME was read back in this attempt
debug.phxfb_zc_home_terminal   1 = disable-complete, or unarmed with gate off
debug.phxfb_zc_home_flags      bit field documented in phx_dcn_home.h

Opaque payload offsets (little-endian): epoch u64 at 0; reason u32 at 8;
outcome u32 at 12; flags u32 at 16; vmid u32 at 20; teardown u32 at 24;
homeObserved u32 at 28; provenLatch u32 at 32; terminal u32 at 36;
reserved u32 at 40; total 48 bytes.  Read it with:

  sysctl -b debug.phxfb_zc_home_snapshot | xxd -g4

The scalar mirrors are only valid when debug.phxfb_zc_home_epoch is the same
before and after the group of reads; the opaque payload needs no retry.

Phase gate
----------
Do not enable Phase 2 (debug.phxfb_zerocopy=1) unless this diagnostic
candidate is loaded and debug.phxfb_zc_home_snapshot exists.  The old
9fc92152 candidate can only be used for a shared-surface trial: it has no
positive read-back of the HOME transition, so its Phase 3 cannot be observed.

Exact Phase 3 capture
---------------------
1. Take the pre-disable epoch and the head-0 copy control:

     before_epoch=$(sysctl -n debug.phxfb_zc_home_epoch)
     before_copies=$(sysctl -n debug.nvaccel_iop_copy_h0)
     before_us=$(sysctl -n debug.nvaccel_iop_copy_h0_us_sum)

2. Close the gate:  sudo sysctl -w debug.phxfb_zerocopy=0

3. Re-read until the new epoch reports disable-complete.  Record exactly
   when that first happened:

     epoch=$(sysctl -n debug.phxfb_zc_home_epoch)
     outcome=$(sysctl -n debug.phxfb_zc_home_outcome)
     observed=$(sysctl -n debug.phxfb_zc_home_observed)
     terminal=$(sysctl -n debug.phxfb_zc_home_terminal)
     vmid=$(sysctl -n debug.phxfb_zc_home_vmid)
     addr_match=$(sysctl -n debug.phxfb_zc_home_addr_match)

   Require epoch > before_epoch, outcome = 6, observed = 1, terminal = 1,
   vmid = 0 and addr_match = 1.  outcome 5 (teardown-incomplete) proves the
   latch but NOT copy-present safety; outcome 1 (unarmed) is a shared-only
   result, not a proven disable of an armed pipe.

4. Copy-present control/delta, same head-0 workload.  Start the window only
   after step 3 first reported outcome 6; keep heads 1-4 quiet and require
   the zero-copy flip/presented counters not to rise.  Wait exactly 2.0 s
   (>= two refresh intervals at any supported panel rate), then:

     after_copies=$(sysctl -n debug.nvaccel_iop_copy_h0)
     after_us=$(sysctl -n debug.nvaccel_iop_copy_h0_us_sum)
     flips_before=... ; flips_after=...

   Require (after_copies - before_copies) > 0 and
   (after_us - before_us) > 0, with no new phxfb_zc_flips/presented.  These
   two counters are incremented only after the CPU copy loop completed a
   head-0 frame; debug.nvaccel_iop_src_surf/ok_h0 also count zero-copy flips
   and suppressed frames, and nvaccel_iop_flip_home counts failed attempts,
   so they cannot establish copies themselves.

Rollback
--------
Shared-surface only (Phase 2 never enabled; direct scan never started):
  debug.phxfb_zerocopy stayed 0.  The HOME snapshot is absent or outcome 1
  (unarmed) with terminal 1.  Quit the sharing clients, set
  debug.phx_surfshare=0, run the surface-pair trial-stage recover, and
  relaunch.  No HOME transition is required, and no direct-scan teardown is
  being claimed.  Restore the old PhxAccel control only if the diagnostic
  kext was installed.

After a direct-scan trial:
  require outcome 6 + terminal 1 + the copy delta above, then quit the
  sharing clients, set debug.phx_surfshare=0, run the surface-pair recover,
  relaunch, and restore the old PhxAccel 9fc92152/8632A2AB (or the live
  B20053A6 control) from controls/.  PhxBringup 6fe41923/74942C6A and the
  NVMTL/Mesa candidate/rollback pairs are separate controls and are not
  rebuilt or overwritten by this package.

Controls (byte-identical copies made from build/surface-pair at pack time)
--------------------------------------------------------------------------
{controls}

Verify
------
  python3 -B tools/surface_home_evidence_package.py --verify-only
  python3 -B tools/surface_home_evidence_package.py --rebuild-check

Nothing here installs, loads, writes EFI/AuxKC/NVRAM/sysctl, runs a GPU
workload, restarts WindowServer or reboots.
""".format(identity=identity_lines, source_commit=m["pins"]["source_commit"],
           sdk_commit=m["pins"]["sdk_commit"], version=m["candidate"]["version"],
           patch_bytes=m["pins"]["diagnostic_patch"]["bytes"],
           imports_note=m["imports_delta"]["note"], controls=controls)
    path.write_text(text)


def build(args):
    sdk = Path(args.mksdk).expanduser().resolve()
    if not (sdk / "Headers").is_dir() or not (sdk / "Library/x86_64").is_dir():
        raise SystemExit("MacKernelSDK not found at %s; pass --mksdk" % sdk)
    commit = args.commit or git("rev-parse", "HEAD").strip()
    old_identity = check_old_controls_unchanged()

    if WORK.exists():
        shutil.rmtree(WORK)
    if SCRATCH.exists():
        shutil.rmtree(SCRATCH)
    SCRATCH.mkdir(parents=True)
    kext = tree(sdk, commit, SCRATCH / "tree")
    got = identity(kext)
    if got["sha256"] != NEW_ACCEL_SHA or got["uuid"] != NEW_ACCEL_UUID:
        raise RuntimeError("candidate drifted: %s %s (recorded %s %s)" %
                           (got["sha256"], got["uuid"], NEW_ACCEL_SHA, NEW_ACCEL_UUID))
    verify_signature(kext)

    WORK.mkdir(parents=True)
    kernel = WORK / "kernel" / "PhxAccel.kext"
    kernel.parent.mkdir(parents=True)
    shutil.copytree(kext, kernel, symlinks=False)

    controls = {}
    for rel, (dest_rel, want, kind) in CONTROL_FILES.items():
        source = OLD_PACKAGE / rel
        dest = WORK / "controls" / dest_rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        if kind == "binary":
            shutil.copytree(source, dest, symlinks=False)
            got_sha = sha(binary(dest))
            got_uuid = uuid(binary(dest))
            verify_signature(dest)
            controls[dest_rel] = {"sha256": got_sha, "uuid": got_uuid, "source": str(source)}
        else:
            shutil.copy2(source, dest)
            got_sha = sha(dest)
            controls[dest_rel] = {"sha256": got_sha, "source": str(source)}
        if got_sha != want:
            raise RuntimeError("control copy drifted: %s" % dest)

    patch = git("diff", OLD_ACCEL_SOURCE_COMMIT, commit, "--", "src/phxaccel")
    patch_path = WORK / "phxaccel-home-diagnostic.patch"
    patch_path.write_text(patch)
    added = sorted(set(got["imports"]) - set(old_identity["imports"]))
    dropped = sorted(set(old_identity["imports"]) - set(got["imports"]))
    if added != ["_sysctl_handle_opaque"] or dropped:
        raise RuntimeError("unexpected import delta: +%s -%s" % (added, dropped))

    manifest = {
        "schema": 1,
        "generated_by": "tools/surface_home_evidence_package.py",
        "scope": "offline HOME-evidence PhxAccel companion plus immutable controls; "
                 "nothing installed, loaded, rebooted or written outside build/",
        "pins": {
            "source_commit": commit,
            "old_accel_source_commit": OLD_ACCEL_SOURCE_COMMIT,
            "sdk_commit": SDK_COMMIT,
            "sdk_path": str(sdk),
            "old_package": str(OLD_PACKAGE),
            "diagnostic_patch": {
                "file": "phxaccel-home-diagnostic.patch",
                "bytes": len(patch.encode()),
                "sha256": hashlib.sha256(patch.encode()).hexdigest(),
                "files": sorted(line[6:] for line in patch.splitlines() if line.startswith("+++ b/")),
            },
        },
        "candidate": {
            "version": "0.2",
            "executable_sha256": got["sha256"],
            "uuid": got["uuid"],
            "info_plist_sha256": got["info_plist_sha256"],
            "signature": got["signature"],
            "source_paths": ["src/phxaccel", "src/phxbringup/PhxTelemetry.h"],
            "build_command": "src/phxaccel/build.sh <MacKernelSDK>",
            "imports": got["imports"],
        },
        "imports_delta": {
            "added": added,
            "dropped": dropped,
            "note": "only _sysctl_handle_opaque is added (the opaque HOME snapshot); the live "
                    "BootKernelExtensions.kc exports it",
        },
        "controls": controls,
        "abi": {
            "snapshot": "debug.phxfb_zc_home_snapshot (48-byte opaque, coherent under fZcLock)",
            "scalars": ["debug.phxfb_zc_home_epoch", "debug.phxfb_zc_home_outcome",
                        "debug.phxfb_zc_home_vmid", "debug.phxfb_zc_home_addr_match",
                        "debug.phxfb_zc_home_observed", "debug.phxfb_zc_home_terminal",
                        "debug.phxfb_zc_home_flags"],
            "outcomes": {"1": "unarmed", "2": "already-home", "3": "latched",
                         "4": "teardown-complete", "5": "teardown-incomplete",
                         "6": "disable-complete", "7": "timeout", "8": "invalid"},
            "copy_counters": ["debug.nvaccel_iop_copy_h0", "debug.nvaccel_iop_copy_h0_us_sum"],
            "copy_window_seconds": 2.0,
            "phase_gate": "Phase 2 requires this candidate and the HOME snapshot; the old "
                          "9fc92152 candidate is shared-surface only because its Phase 3 HOME "
                          "cannot be observed",
        },
        "rollback": {
            "shared_only": "outcome 1 (unarmed) + terminal 1 or no snapshot; quit clients, "
                           "debug.phx_surfshare=0, surface-pair recover; no direct-scan teardown claimed",
            "after_direct_scan": "require outcome 6 + terminal 1 + head-0 copy delta; then quit "
                                 "clients, debug.phx_surfshare=0, surface-pair recover, restore old "
                                 "PhxAccel 9fc92152/8632A2AB (or live B20053A6) from controls/",
        },
        "verification": {
            "this_offline_pass": [
                "make test-surface-pair (36 drills)",
                "tools/surface_pair_package.py --verify-only",
                "tools/build36_surface_package.py --verify-only",
                "tools/surface_home_evidence_package.py --verify-only",
                "tools/surface_home_evidence_package.py --rebuild-check",
                "test_phx_dcn_home (unarmed/invalid/timeout/success/repeat/epoch + head-0 copy)",
            ],
            "pending_hardware": [
                "load this candidate with the pinned PhxBringup and observe outcome 6 + copy delta",
                "phase 1 two-process pixel readback after the shared-surface trial",
            ],
        },
        "files": {},
    }
    write_readme(manifest, WORK / "README.txt")
    files = {}
    for path in sorted(WORK.rglob("*")):
        if path.is_file() and path.name not in ("manifest.json", "FROZEN.sha256"):
            files[str(path.relative_to(WORK))] = sha(path)
    manifest["files"] = files
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    frozen = []
    for path in sorted(WORK.rglob("*")):
        if path.is_file() and path.name != "FROZEN.sha256":
            frozen.append("%s  %s" % (sha(path), path.relative_to(WORK)))
    (WORK / "FROZEN.sha256").write_text("\n".join(frozen) + "\n")
    print("package: %s" % WORK)
    print("  candidate %s %s" % (got["sha256"][:16], got["uuid"]))
    print("  controls  %d files" % len(controls))
    return 0


def verify_only():
    manifest_path = WORK / "manifest.json"
    if not manifest_path.is_file():
        raise SystemExit("no package at %s; build it first" % WORK)
    m = json.loads(manifest_path.read_text())
    problems = []
    for rel, want in m["files"].items():
        path = WORK / rel
        if not path.is_file():
            problems.append("missing " + rel)
        elif sha(path) != want:
            problems.append("drifted " + rel)
    candidate = WORK / "kernel" / "PhxAccel.kext"
    if not candidate.is_dir():
        problems.append("candidate kext missing")
    else:
        b = binary(candidate)
        if sha(b) != m["candidate"]["executable_sha256"]:
            problems.append("candidate executable drifted")
        if uuid(b) != m["candidate"]["uuid"]:
            problems.append("candidate UUID drifted")
        try:
            verify_signature(candidate)
        except subprocess.CalledProcessError:
            problems.append("candidate signature invalid")
    for rel, info in m["controls"].items():
        path = WORK / "controls" / rel
        if not path.exists():
            problems.append("control missing: " + rel)
            continue
        got = sha(binary(path)) if path.is_dir() else sha(path)
        if got != info["sha256"]:
            problems.append("control drifted: " + rel)
        if path.is_dir():
            try:
                verify_signature(path)
            except subprocess.CalledProcessError:
                problems.append("control signature invalid: " + rel)
    try:
        check_old_controls_unchanged()
    except Exception as exc:  # noqa: BLE001
        problems.append(str(exc))
    frozen = WORK / "FROZEN.sha256"
    if frozen.is_file():
        for line in frozen.read_text().splitlines():
            want, rel = line.split("  ", 1)
            path = WORK / rel
            if not path.is_file() or sha(path) != want:
                problems.append("FROZEN mismatch: " + rel)
    if problems:
        print("FAIL\n  " + "\n  ".join(problems), file=sys.stderr)
        return 1
    print("surface-home-evidence: manifest reads back OK (%d files, %d controls)" %
          (len(m["files"]), len(m["controls"])))
    print("  candidate %s %s" % (m["candidate"]["executable_sha256"][:16], m["candidate"]["uuid"]))
    return 0


def rebuild_check(args):
    m = json.loads((WORK / "manifest.json").read_text())
    sdk = Path(args.mksdk).expanduser().resolve()
    if SCRATCH.exists():
        shutil.rmtree(SCRATCH)
    SCRATCH.mkdir(parents=True)
    kext = tree(sdk, m["pins"]["source_commit"], SCRATCH / "rebuild")
    got = identity(kext)
    if got["sha256"] != m["candidate"]["executable_sha256"] or got["uuid"] != m["candidate"]["uuid"]:
        print("FAIL rebuild drifted: %s %s" % (got["sha256"], got["uuid"]), file=sys.stderr)
        return 1
    verify_signature(kext)
    print("surface-home-evidence: rebuild reproduces %s %s" % (got["sha256"], got["uuid"]))
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--rebuild-check", action="store_true")
    ap.add_argument("--commit")
    ap.add_argument("--mksdk", default=str(ROOT / "build" / "phx30" / "sdk"))
    args = ap.parse_args()
    if args.verify_only:
        return verify_only()
    if args.rebuild_check:
        return rebuild_check(args)
    if args.build:
        return build(args)
    ap.error("choose --build, --verify-only or --rebuild-check")


if __name__ == "__main__":
    sys.exit(main())
