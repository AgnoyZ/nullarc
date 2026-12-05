#!/usr/bin/env python3
"""Offline fixture for tools/phx_surface_accept.mm (the Phase 1 selector-23 acceptance workload).

It builds the workload and runs only `--self-check`: the pure pattern/pitch/bounds logic, a CPU-fixture
two-process run of the exact Mach-port/IOSurface handoff, and targeted cleanup guards (a failed fork never
waits on or signals a non-positive pid, only the started child is cleaned up, a silent Mach-name handshake is
bounded, EPIPE still reaps, and a failed first GPU frame withholds the surface). No Metal device, no GPU, no
PhxBringup user client and no kernel gate is touched, so this proves the plumbing and the verifier, never GPU or
selector-23 acceptance (which remain the opt-in `--live` run on the real machine).
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "build" / "phx_surface_accept"
if not BIN.is_file():
    # also works from the frozen package layout (build/surface-accept/), where the binary sits beside tests/
    packaged = ROOT / "phx_surface_accept"
    if packaged.is_file():
        BIN = packaged

REQUIRED = [
    "consumer names the surface only through the OS Mach port",
    "authorized receipt is the same IOSurface object/ID",
    "consumer reads the second GPU generation on the same object/backing",
    "a process without the port cannot name a surface",
    "verifier rejects a caller that ignores the real pitch",
    "plumbing: the BGRA fixture declares bytesPerElement=4, not the default 1",
    "a failed fork (pid < 0) is never waited on",
    "a failed fork (pid < 0) is never signalled",
    "wait_child times out, kills and reaps only the child it was given",
    "the other started child was not signalled or reaped",
    "read_all_timeout bounds a silent Mach-name handshake",
    "start_consumer times out and reaps a child that never names its Mach service",
    "EPIPE on a closed pipe still allows the child to be reaped",
    "a failed first GPU frame withholds the surface handoff",
    "StaleHandle refusal rejects wire NotFound",
    "a recorded StaleHandle mismatch (wire NotFound) exits 1, never 20",
    "export span: default 641x361 rounds the 947264 B allocation up to a 4 KiB page span (950272)",
    "export span: 640x360 stays the page-aligned 921600 B allocation",
    "export span refuses visible rows that do not fit the aligned allocation",
    "export span refuses a zero or non-power-of-two alignment",
    "export span refuses an alignment round-up that overflows",
]


def main():
    if sys.platform != "darwin":
        print("skip: phx_surface_accept needs macOS IOSurface/Metal frameworks")
        return 0
    if not BIN.is_file():
        if not (ROOT / "Makefile").is_file():
            print("FAIL phx_surface_accept is missing and this is not the repo tree")
            return 1
        subprocess.run(["make", "-s", "build/phx_surface_accept"], cwd=ROOT, check=True)
    proc = subprocess.run([str(BIN), "--self-check"], cwd=ROOT, capture_output=True, text=True, timeout=180)
    sys.stdout.write(proc.stdout)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr)
        print("phx_surface_accept self-check FAILED (exit %d)" % proc.returncode)
        return 1
    problems = []
    if "[FAIL]" in proc.stdout:
        problems.append("a self-check line FAILED")
    if "0 failed" not in proc.stdout:
        problems.append("self-check did not report 0 failed")
    for phrase in REQUIRED:
        if phrase not in proc.stdout:
            problems.append("missing expected line: " + phrase)
    if problems:
        for p in problems:
            print("FAIL " + p)
        return 1
    print("phx_surface_accept self-check: OK (offline; GPU/selector-23 live path not run)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
