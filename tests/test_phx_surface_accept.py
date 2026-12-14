#!/usr/bin/env python3
"""Offline fixture for tools/phx_surface_accept.mm (the Phase 1 selector-23 acceptance workload).

It builds the workload and runs only `--self-check`: the pure pattern/pitch/bounds logic, a CPU-fixture
two-process run of the exact Mach-port/IOSurface handoff, and targeted cleanup guards (a failed fork never
waits on or signals a non-positive pid, only the started child is cleaned up, a silent Mach-name handshake is
bounded, EPIPE still reaps, and a failed first GPU frame withholds the surface). No Metal device, no GPU, no
PhxBringup user client and no kernel gate is touched, so this proves the plumbing and the verifier, never GPU or
selector-23 acceptance (which remain the opt-in `--live` run on the real machine).
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def check_probe_marker_order():
    """Static regression guard for the REAL probe's generation-boundary call order.

    The live failure (e791, pid 3728) was that BEGIN gen=1 was printed after gen1's gpu_clear, so the
    whole first chain sat outside its submit..ACK interval and a complete two-generation publish counted
    as one.  A unit test cannot run the GPU path, so this reads the exact source statements: every BEGIN
    must precede its generation's gpu_clear commit and its surface handoff, and each marker must be
    flushed immediately.  A failed submission must still close its interval with ACK result=0.
    """
    src = (ROOT / "tools" / "phx_surface_accept.mm").read_text()
    problems = []

    def pos(label, pattern):
        m = re.search(pattern, src)
        if not m:
            problems.append("missing source statement: " + label)
            return None
        return m

    def flushed(m):
        return m is not None and "fflush(stderr)" in src[m.end():m.end() + 120]

    b1 = pos("BEGIN gen=1", r'fprintf\(stderr, "PHX-SUBMIT-BEGIN gen=1\\n"\)')
    s1 = pos("gen1 gpu_clear", r"gpu_clear\(queue, newTexture, kPatterns\[0\]")
    h1 = pos("gen1 surface handoff", r"send_surface\(&con, newSurf, 1\)")
    a1 = pos("ACK gen=1", r'fprintf\(stderr, "PHX-SUBMIT-ACK gen=1 result=%d\\n"')
    b2 = pos("BEGIN gen=2", r'fprintf\(stderr, "PHX-SUBMIT-BEGIN gen=2\\n"\)')
    s2 = pos("gen2 gpu_clear", r"gpu_clear\(queue, newTexture, kPatterns\[1\]")
    a2 = pos("ACK gen=2", r'fprintf\(stderr, "PHX-SUBMIT-ACK gen=2 result=%d\\n"')
    f1 = pos("failed gen1 ACK", r'fprintf\(stderr, "PHX-SUBMIT-ACK gen=1 result=0\\n"\)')
    f2 = pos("failed gen2 ACK", r'fprintf\(stderr, "PHX-SUBMIT-ACK gen=2 result=0\\n"\)')

    if all(x is not None for x in (b1, s1, h1, a1, b2, s2, a2)):
        if not b1.start() < s1.start():
            problems.append("BEGIN gen=1 is not before gen1 gpu_clear")
        if not s1.start() < h1.start() < a1.start():
            problems.append("gen1 ACK does not close after its gpu_clear and handoff")
        if not b2.start() < s2.start() < a2.start():
            problems.append("BEGIN gen=2 is not before gen2 gpu_clear and its ACK")
        if not b1.start() < b2.start():
            problems.append("generation markers are not in gen1, gen2 order")
    for label, m in (("BEGIN gen=1", b1), ("BEGIN gen=2", b2)):
        if not flushed(m):
            problems.append(label + " is not flushed immediately")
    for label, m in (("failed gen1 ACK", f1), ("failed gen2 ACK", f2)):
        if not flushed(m):
            problems.append(label + " is not flushed immediately")
    return problems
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
    "ready: a readable plugin reporting no live connection is distinguished and refused",
    "ready: a clear/re-adopt during the wait re-selects the new lifetime and passes on its sample",
    "ready: a late old-lifetime sample cannot pass for the new lifetime",
]


def main():
    marker_problems = check_probe_marker_order()
    if marker_problems:
        for p in marker_problems:
            print("FAIL probe marker order: " + p)
        return 1
    print("  [PASS] probe marker order: each BEGIN precedes its gpu_clear/handoff, each ACK closes it, all flushed")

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

    # The REAL entry's readiness decision (same wait_adopt_in_log/wait_warmup_in_log as --two-phase) against the five
    # coordinator counterexamples: only the control may pass. Its strictness is the fix; running only the control
    # would hide every regression.
    fixtures = ROOT / "tests" / "fixtures" / "ready-strict"
    cases = [
        ("control.log", 4171, 0, "warmup=passed"),
        ("foreign-reg.log", 4171, 1, "foreign-reg"),
        ("no-client.log", 4171, 1, "no-client"),
        ("changed.log", 4171, 1, "registration-changed"),
        ("missing-deadline.log", 4171, 1, "missing-deadline"),
    ]
    failures = 0
    for name, pid, want_rc, want_text in cases:
        path = fixtures / name
        if not path.is_file():
            print("FAIL ready-check fixture missing: %s" % path)
            failures += 1
            continue
        r = subprocess.run([str(BIN), "--ready-check", str(path), str(pid)], cwd=ROOT,
                           capture_output=True, text=True, timeout=30)
        ok = r.returncode == want_rc and want_text in r.stdout
        print("  [%s] ready-check %s rc=%d" % ("PASS" if ok else "FAIL", name, r.returncode))
        if not ok:
            sys.stdout.write(r.stdout)
            sys.stderr.write(r.stderr)
            failures += 1

    # The plugin's live view has three states: unreachable (log-only), readable-with-no-connection (refuse), and a
    # named registration that must equal the capture's.
    r = subprocess.run([str(BIN), "--ready-check", str(fixtures / "control.log"), "4171", "--plugin", "none"],
                       cwd=ROOT, capture_output=True, text=True, timeout=30)
    ok = r.returncode == 1 and "plugin=none" in r.stdout
    print("  [%s] ready-check plugin=none is refused" % ("PASS" if ok else "FAIL"))
    failures += 0 if ok else 1
    r = subprocess.run([str(BIN), "--ready-check", str(fixtures / "control.log"), "4171", "--plugin", "live=11779/3/5"],
                       cwd=ROOT, capture_output=True, text=True, timeout=30)
    ok = r.returncode == 0 and "identity=plugin" in r.stdout
    print("  [%s] ready-check plugin identity agrees with the adopt" % ("PASS" if ok else "FAIL"))
    failures += 0 if ok else 1

    # Real archived negatives (skipped when the local evidence tree is absent): e779 must select the live registration
    # and still refuse (no warm-up evidence), and e754's gate-already-on capture can never be a gate-off adopt.
    e779 = Path("/Users/zhazhatao/phx-live-evidence/e779-20261206T151742/phase1/producer.log")
    if e779.is_file():
        r = subprocess.run([str(BIN), "--ready-check", str(e779), "4171"], cwd=ROOT, capture_output=True,
                           text=True, timeout=30)
        ok = r.returncode == 1 and "conn=11779 reg=3 epoch=5" in r.stdout and "no-evidence" in r.stdout
        print("  [%s] ready-check e779 archive: live registration, still NOT-READY" % ("PASS" if ok else "FAIL"))
        failures += 0 if ok else 1
    e754 = ROOT / "build" / "e754-a6b1496-live" / "raw" / "41-probe-640-a.err"
    if e754.is_file():
        r = subprocess.run([str(BIN), "--ready-check", str(e754), "6385"], cwd=ROOT, capture_output=True,
                           text=True, timeout=30)
        ok = r.returncode == 1 and "capable=1" in r.stdout
        print("  [%s] ready-check e754 capture: gate already on, never a gate-off adopt" % ("PASS" if ok else "FAIL"))
        failures += 0 if ok else 1
    if failures:
        print("phx_surface_accept ready-check: %d FAILED" % failures)
        return 1
    print("phx_surface_accept ready-check: OK (five strict cases, plugin states, archived negatives)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
