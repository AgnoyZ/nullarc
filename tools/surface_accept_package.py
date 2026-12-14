#!/usr/bin/env python3
"""Build and freeze the Phase 1 selector-23 acceptance workload (tools/phx_surface_accept.mm) offline.

    python3 -B tools/surface_accept_package.py --build
    python3 -B tools/surface_accept_package.py --verify-only
    python3 -B tools/surface_accept_package.py --rebuild-check

`build/surface-accept/` then holds the executable, its source, a regression fixture, this manifest and a
FROZEN.sha256. `--build` compiles deterministically with the host clang, ad-hoc signs the binary, runs the
non-GPU `--self-check`, and refuses to freeze anything if that self-check fails.

Nothing here runs the GPU, opens PhxBringup, writes a sysctl, stages a kext or touches EFI/AuxKC/NVRAM. The
existing sealed packages (`build/surface-pair`, `build/surface-home-evidence`, `build/phx30`) are only read for
their recorded hashes and are left byte-for-byte untouched.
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
WORK = ROOT / "build" / "surface-accept"
SOURCE_COMMIT = None   # --source-commit: the repo commit whose sources this package freezes

SOURCE_FILES = [
    "tools/phx_surface_accept.mm",
    "src/uapi/phx_surf_share_c.h",
    "src/uapi/phx_surf_share_c.cpp",
    "src/uapi/phx_surf_share_client.h",
    "src/uapi/phx_surf_share_client.cpp",
    "src/uapi/phx_surf_span.h",
    "src/phxbringup/PhxNativeABI.h",
    "src/amd/phx_topology.h",
    "tests/test_phx_surface_accept.py",
]

FRAMEWORKS = ["Metal", "Foundation", "IOSurface", "IOKit", "CoreFoundation"]

CXX = os.environ.get("CXX", "clang++")


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=ROOT, capture=True, check=True):
    return subprocess.run(cmd, cwd=str(cwd), check=check, text=True,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.STDOUT if capture else None).stdout


def build_into(dest):
    """Compile the workload into `dest` with the exact commands recorded in the manifest."""
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    includes = ["-I" + str(ROOT / "src"), "-I" + str(ROOT / "src" / "uapi")]
    steps = [
        [CXX, "-std=c++17", "-O2"] + includes + ["-c", str(ROOT / "src/uapi/phx_surf_share_c.cpp"),
                                                 "-o", str(dest / "phx_ss_c.o")],
        [CXX, "-std=c++17", "-O2"] + includes + ["-c", str(ROOT / "src/uapi/phx_surf_share_client.cpp"),
                                                 "-o", str(dest / "phx_ss_client.o")],
        [CXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-fobjc-arc"] +
        includes + ["-c", str(ROOT / "tools/phx_surface_accept.mm"), "-o", str(dest / "phx_surface_accept.o")],
        [CXX] + sum((["-framework", f] for f in FRAMEWORKS), []) +
        [str(dest / "phx_surface_accept.o"), str(dest / "phx_ss_c.o"), str(dest / "phx_ss_client.o"),
         "-o", str(dest / "phx_surface_accept")],
    ]
    for cmd in steps:
        run(cmd)
    run(["codesign", "--force", "--sign", "-", str(dest / "phx_surface_accept")])
    run(["codesign", "--verify", "--strict", str(dest / "phx_surface_accept")])
    return dest / "phx_surface_accept"


def tool_uuid(binary):
    out = run(["dwarfdump", "--uuid", str(binary)])
    for line in out.splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    raise RuntimeError("no UUID in %s" % binary)


def self_check(binary):
    proc = subprocess.run([str(binary), "--self-check"], cwd=str(ROOT), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
    return proc.returncode, proc.stdout


def self_check_summary(out):
    for line in reversed(out.splitlines()):
        if line.startswith("phx_surface_accept self-check:") and "passed" in line:
            return line.split("self-check:", 1)[1].strip()
    return "unknown"


def retained_controls():
    """Record the sealed control packages by hash; never modify them."""
    controls = {}
    for rel in ("build/surface-pair/manifest.json", "build/surface-pair/FROZEN.sha256",
                "build/surface-home-evidence/manifest.json", "build/surface-home-evidence/FROZEN.sha256",
                "build/phx30/manifest.json",
                "build/surface-accept-3ac034bd/phx_surface_accept",
                "build/surface-accept-3ac034bd/manifest.json",
                "build/surface-accept-3ac034bd/FROZEN.sha256",
                "build/surface-accept-65511021/phx_surface_accept",
                "build/surface-accept-65511021/manifest.json",
                "build/surface-accept-65511021/FROZEN.sha256"):
        path = ROOT / rel
        if path.is_file():
            controls[rel] = sha(path)
    return controls


def write_readme(binary_info, summary):
    uid = binary_info["uuid"]
    readme = f"""Phase 1 selector-23 acceptance workload (offline-frozen; live path opt-in)
=====================================================================

Executable : phx_surface_accept
SHA-256    : {binary_info['sha256']}
UUID       : {uid}
Signature  : ad-hoc (codesign --force --sign -; codesign --verify --strict OK)
Sources    : src/ (copied verbatim below this file)
Source commit: {SOURCE_COMMIT or 'unrecorded'}
Fixture    : tests/test_phx_surface_accept.py
Build      : python3 -B tools/surface_accept_package.py --build
Self-check : {summary} (non-GPU; no driver, no sysctl, no Metal device)

WHAT IT DOES (live, --live)
  * producer creates a real IOSurface and Metal renders/clears it; completion is polled against a bounded
    timeout (no unbounded waitUntilCompleted). The surface is pre-filled with a CPU sentinel, so the expected
    pixels can only be there because the GPU wrote them. The BGRA surface declares kIOSurfaceBytesPerElement=4,
    so a driver private-image fallback reads the real element size. A created Metal texture is NOT a zero-copy
    claim: the default 641x361 row pitch can be served from a private image with copies;
  * a second, independently exec'd process receives ONLY a Mach port holding the surface reference, names it
    through IOSurfaceLookupFromMachPort, and reads two distinguishable generations of the same object back
    pixel-exact with pitch/bounds-aware checks;
  * a no-right negative control: one child has neither port nor id; another knows the REAL target surface id
    and carries the REAL valid export cookie, opens the real selector-23 client, but never received the surface
    object. Only the IOSurface right is missing, so the kernel must refuse IMPORT as phx::Status NotFound (4) -
    not Unsupported (7, gate off) and not an I/O error. The separate "holds the object, bad cookie" control
    stays in the consumer (StaleHandle 5);
  * selector 23 through the PRODUCTION client (src/uapi/phx_surf_share_c.cpp over phx::share::Client): a
    geometry-negative EXPORT (BadArgument 3), the real EXPORT, a foreign-cookie IMPORT (StaleHandle 5), the real
    IMPORT in the consumer (kept valid through BOTH generation readbacks), and READY (NotFound 4, proving the
    grant was held). Consumer check failures propagate through its exit code.

WHAT IT CANNOT ESTABLISH STANDALONE (reported as an explicit missing observation)
  ARM/READY/COMPOSITE require a sequence the SAME N48N connection actually submitted
  (IOAccelPhxNativeClient::recentTicket). A Metal command-buffer completion is not an N48N scheduler submit, and
  this standalone process performs no RADV submit, so ARM is refused StaleHandle (5) and that fence leg is SKIP.

PREREQUISITES (Phase 1, all off by default)
  1. PhxBringup v2 build 36 with selector 23 loaded, and read-only Hello advertises SURFSHARE.
  2. `sudo sysctl -w debug.phx_surfshare=1` (runtime only; needs owner authorization) and read back 1.
  3. Keep `debug.phxfb_zerocopy=0` for the whole Phase 1 trial.
  4. Stage the userspace pair per docs/V2-SURFACE-TRIAL-PACKAGE.md Phase 1.

EXACT INVOCATION
  ./phx_surface_accept --live
  ./phx_surface_accept --live --surface 641x361
  ./phx_surface_accept --self-check          # non-GPU, no driver, always safe

EXIT CODES
  0   every attempted check passed AND the selector-23 fence (ARM/READY/COMPOSITE) was established
  1   a required check failed. Includes: SURFSHARE not advertised or capability withheld; any positive EXPORT or
      IMPORT not Ok; a negative control refused for the wrong reason (I/O, gate-off, or Ok); a GPU completion,
      mach_msg, pipe or child-wait timeout; any consumer-side check failure; an ARM accepted without a submit
  20  both ends' authorization (EXPORT plus IMPORT on the real ids/cookies) and the pixel phases are proven, and
      the ONLY missing observation is the same-connection real RADV/N48N ticket (ARM refused StaleHandle)
  2   usage/argument error
  3   the process-wide deadline (180 s, SIGALRM) expired, e.g. a synchronous Metal/IOKit call never returned.
      The handler writes nothing (a full stderr pipe cannot defeat it); exit 3 alone reports it

CLEANUP AND BOUNDS
  * Only a positive pid this process itself forked is waited on or signalled. A failed fork (pid < 0) never
    reaches waitpid/kill, so waitpid(-1)'s ECHILD == -1 cannot look like success and kill(-1, SIGKILL) is never
    issued; a timed-out child is killed and reaped by its exact pid.
  * The consumer handshake read is bounded: a child that never names its Mach service is killed and reaped after
    10 s instead of blocking the parent in a bare read.
  * SIGPIPE is ignored, so a consumer that closed its end (EPIPE) is still reaped.
  * If the first GPU generation does not complete within its 10 s bound, the surface is withheld: no port is
    sent and the consumer is stopped.
  * Every Metal completion, mach_msg, pipe read and child wait is bounded by 10 s; the whole process by 180 s.
    A timeout is exit 1 (or the outer 180 s deadline exits 3), never an implicit pass.
  * StaleHandle is matched exactly (5): PhxSurfaceShare.cpp writes the raw phx::Status, so a wire NotFound (4)
    is rejected for a bad cookie or a missing ticket. NotFound is accepted only for the no-right IMPORT and the
    no-version READY.

FALSE-PASS AND TIMEOUT PATHS (checked, never silently passed)
  * Missing SURFSHARE is exit 1, not a SKIP and never 20.
  * A failed positive EXPORT or IMPORT is exit 1; the consumer always runs live and its non-zero exit reaches
    the parent.
  * Each negative control asserts the exact phx::Status refusal and rejects Unsupported (gate off) or IO_ERROR,
    so a gated/old kext cannot masquerade as an authorization proof.
  * Ordinary Metal or CPU completion can never make the selector-23 ARM/READY/COMPOSITE leg pass.

DISPOSITION OF EXIT 20
  Do not record Phase 1 as accepted from this tool alone. It proves independent PIDs, authorized same-surface
  receipt, pitch-exact GPU generations, the no-right negative controls, and real selector-23 EXPORT/IMPORT. The
  fence (submit -> Ready -> composite -> latch) still needs the production RADV winsys submitter to record its
  submit on its own connection; that is the documented missing observation.
"""
    (WORK / "README.txt").write_text(readme)


def build():
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    with tempfile.TemporaryDirectory(prefix="phx-surface-accept-build-") as tmp:
        built = build_into(tmp)
        rc, out = self_check(built)
        if rc != 0:
            sys.stderr.write(out)
            raise SystemExit("refusing to freeze: --self-check failed (exit %d)" % rc)
        summary = self_check_summary(out)
        shutil.copy2(built, WORK / "phx_surface_accept")
    os.chmod(WORK / "phx_surface_accept", 0o755)

    sources = {}
    for rel in SOURCE_FILES:
        dest = WORK / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / rel, dest)
        sources[rel] = sha(dest)

    binary = WORK / "phx_surface_accept"
    binary_info = {"sha256": sha(binary), "bytes": binary.stat().st_size, "uuid": tool_uuid(binary)}

    write_readme(binary_info, summary)

    manifest = {
        "schema": 1,
        "generated_by": "tools/surface_accept_package.py",
        "scope": "offline build + non-GPU self-check; no GPU, driver, sysctl, kext, EFI/AuxKC/NVRAM or reboot",
        "source_commit": SOURCE_COMMIT,
        "tool": {
            **binary_info,
            "path": "phx_surface_accept",
            "codesign": "ad-hoc; codesign --verify --strict OK",
            "frameworks": FRAMEWORKS,
            "modes": {"--self-check": "pure logic + CPU-fixture two-process plumbing (no GPU, no driver)",
                      "--live": "opt-in real GPU + selector 23; fails if SURFSHARE is withheld and requires "
                                "debug.phx_surfshare=1",
                      "--negative-live": "internal: real surface id + real valid cookie, no surface object; "
                                         "expects NotFound"},
        },
        "build": {
            "compiler": CXX,
            "compiler_version": run([CXX, "--version"]).splitlines()[0],
            "os": run(["sw_vers", "-productVersion"]).strip(),
            "sources": sources,
            "reproduce": f"python3 -B tools/surface_accept_package.py --package {WORK} --source-commit "
                         f"{SOURCE_COMMIT or '<sha>'} --rebuild-check",
        },
        "self_check": {"ran": True, "ok": True, "summary": summary},
        "phase1": {
            "prerequisites": ["PhxBringup v2 build 36 selector 23 loaded with Hello SURFSHARE",
                              "sudo sysctl -w debug.phx_surfshare=1 (authorized, runtime only)",
                              "debug.phxfb_zerocopy=0 for the whole trial",
                              "userspace pair staged per docs/V2-SURFACE-TRIAL-PACKAGE.md"],
            "invocation": "./phx_surface_accept --live",
            "exit_codes": {"0": "all attempted checks passed and the selector-23 fence was established",
                           "1": "a required check failed (missing capability, failed positive EXPORT/IMPORT, "
                                "wrong-reason negative control, timeout, consumer failure, or ARM without a submit)",
                           "20": "both ends' authorization and pixel phases proven; the only missing observation "
                                 "is the same-connection real RADV/N48N submit ticket",
                           "2": "usage/argument error",
                           "3": "the 180 s process-wide deadline expired in a synchronous Metal/IOKit call; its "
                                "handler writes nothing, so a full stderr pipe cannot defeat it"},
            "timeouts": "Metal completion, mach_msg send/receive, pipe reads and child waits are bounded by 10 s; "
                        "the whole process by 180 s (SIGALRM, exit 3, no output in the handler). Only a positive "
                        "pid this process forked is ever waited on or signalled; the consumer handshake read is "
                        "bounded; SIGPIPE is ignored so EPIPE still reaps; a failed first GPU frame withholds the "
                        "surface",
        },
        "establishes": [
            "two independent PIDs (producer and exec'd consumer)",
            "authorized receipt of the same IOSurface object/ID over a Mach port right",
            "GPU-only writes of two distinguishable generations with bounded, completed command buffers",
            "pitch/bounds-aware pixel-exact cross-process readback of both generations",
            "a no-right negative control, plus a real-target-id + real-cookie selector-23 negative that must be "
            "refused NotFound (only the IOSurface right missing)",
            "real selector-23 EXPORT/IMPORT (grant retained through both readbacks), a geometry-negative EXPORT "
            "(BadArgument) and a held-object/bad-cookie IMPORT refusal (exact StaleHandle 5; wire NotFound 4 is "
            "rejected, and the exit decision proves such a mismatch cannot yield 20)",
            "cleanup bounds: a failed fork never waits on or signals a non-positive pid, only the started child "
            "is cleaned up, the consumer handshake read is bounded, EPIPE still reaps, and a failed first GPU "
            "frame withholds the surface",
        ],
        "does_not_establish": [
            "selector-23 ARM/READY/COMPOSITE: needs a real N48N submit ticket on the same connection; a Metal "
            "completion is not one and this standalone workload performs no RADV submit (fence leg is SKIP)",
            "a zero-copy texture path: a row pitch the DRM-linear path refuses (default 641x361) falls back to a "
            "private image with copies, and this workload proves the Metal bytes, not zero-copy",
            "a real DCN scanout, HUBP latch, or Phase 2/3 HOME proof",
            "ordinary copy-present behavior after disable (PhxAccel diagnostic candidate, Phase 3)",
        ],
        "retained_controls": retained_controls(),
    }
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    packaged = sorted(p for p in WORK.rglob("*") if p.is_file()
                      and p.name not in ("manifest.json", "FROZEN.sha256"))
    files = {str(p.relative_to(WORK)): sha(p) for p in packaged}
    manifest["files"] = files
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (WORK / "FROZEN.sha256").write_text(
        "".join(f"{digest}  {name}\n" for name, digest in files.items()))

    print(f"surface-accept: frozen {len(files)} files")
    print(f"  tool {binary_info['sha256']}  {binary_info['uuid']}")
    print(f"  package {WORK}")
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
              if p.is_file() and p.name not in ("manifest.json", "FROZEN.sha256")}
    extra = sorted(actual - set(listed))
    if extra:
        problems.append(f"unlisted packaged files: {extra}")

    binary = WORK / "phx_surface_accept"
    tool = manifest.get("tool", {})
    if not binary.is_file() or sha(binary) != tool.get("sha256"):
        problems.append("executable missing or drifted")
    elif subprocess.run(["codesign", "--verify", "--strict", str(binary)],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        problems.append("executable signature invalid")
    else:
        rc, out = self_check(binary)
        if rc != 0 or "[FAIL]" in out:
            problems.append("packaged --self-check failed")
        elif "0 failed" not in out:
            problems.append("packaged --self-check did not report 0 failed")
    if problems:
        for p in problems:
            print("FAIL " + p)
        return 1
    print(f"surface-accept: manifest reads back OK ({len(listed)} files) and --self-check passes")
    return 0


def rebuild_check():
    manifest_path = WORK / "manifest.json"
    if not manifest_path.exists():
        print(f"FAIL missing {manifest_path}", file=sys.stderr)
        return 1
    manifest = json.loads(manifest_path.read_text())
    want = manifest.get("tool", {}).get("sha256")
    with tempfile.TemporaryDirectory(prefix="phx-surface-accept-rebuild-") as tmp:
        built = build_into(tmp)
        got = sha(built)
        if got != want:
            print(f"FAIL rebuild drifted: {got} != {want}")
            return 1
        rc, out = self_check(built)
        if rc != 0:
            sys.stderr.write(out)
            print("FAIL rebuilt binary --self-check failed")
            return 1
    print(f"surface-accept: rebuild-check OK ({want})")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--rebuild-check", action="store_true")
    ap.add_argument("--package", help="package directory (default build/surface-accept)")
    ap.add_argument("--source-commit", help="repo commit whose sources this package freezes")
    args = ap.parse_args()
    global WORK, SOURCE_COMMIT
    if args.package:
        WORK = Path(args.package).expanduser().resolve()
    SOURCE_COMMIT = args.source_commit
    if args.build:
        return build()
    if args.verify_only:
        return verify_only()
    if args.rebuild_check:
        return rebuild_check()
    ap.error("choose --build, --verify-only or --rebuild-check")


if __name__ == "__main__":
    sys.exit(main())
