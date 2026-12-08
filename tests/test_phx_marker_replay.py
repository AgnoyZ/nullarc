#!/usr/bin/env python3
"""CPU-only replay of e791's archived producer.log through the fixed adjudicator.

This does not touch a GPU, kext, gate, NVRAM or the frozen package.  It proves, against the REAL capture
(pid 3728, surface 48, conn 15619 reg 3) and against a byte-for-byte copy with only the BEGIN gen=1 line
moved to before ARM 22825:

  * the original record still fails (rc 1) and now names the unbracketed FIRST generation, saying the count
    shortfall is not a missing EXPORT;
  * the marker-only-moved copy passes with one EXPORT and two bounded generations (rc 0);
  * the frozen e791 verdict binary already accepts the moved copy, so the defect was the probe's marker
    placement, not the frozen adjudicator.

Usage: python3 tests/test_phx_marker_replay.py [producer.log] [fixed-verdict]
Exit 0 on success, 1 on any mismatch, 2 when the archive/binary is unavailable.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_LOG = Path("/Users/zhazhatao/phx-live-evidence/e791-20261206T173833/phase1/producer.log")
DEFAULT_FIXED = ROOT / "build" / "phx_publish_verdict"
FROZEN = ROOT / "build" / "final-integration" / "package" / "tools" / "phx_publish_verdict"


def run(binary, log):
    return subprocess.run(
        [str(binary), "--mode", "producer", "--pid", "3728", "--surface", "48",
         "--min-generations", "2", "--require-boundaries", "--log", str(log)],
        capture_output=True, text=True, timeout=30)


def move_begin(log_text):
    lines = log_text.splitlines()
    begin = "PHX-SUBMIT-BEGIN gen=1"
    if begin not in lines:
        raise SystemExit("fixture has no %r line to move" % begin)
    out = []
    for line in lines:
        if line == begin:
            continue
        if "op=arm surface=48 plane=0 seq=22825" in line:
            out.append(begin)
        out.append(line)
    return "\n".join(out) + "\n"


def main():
    log = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_LOG
    fixed = Path(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_FIXED
    if not log.is_file() or not fixed.is_file():
        print("skip: real archive or fixed verdict binary is absent (%s, %s)" % (log, fixed))
        return 2
    text = log.read_text()
    moved_text = move_begin(text)
    if sorted(text.splitlines()) != sorted(moved_text.splitlines()):
        print("FAIL: the control changed more than the BEGIN gen=1 position")
        return 1
    if text == moved_text:
        print("FAIL: the control did not actually move the BEGIN gen=1 marker")
        return 1

    failures = 0
    with tempfile.TemporaryDirectory(prefix="phx-marker-replay.") as td:
        moved = Path(td) / "moved.log"
        moved.write_text(moved_text)

        r = run(fixed, log)
        ok = (r.returncode == 1 and "bounded_gens=1" in r.stdout
              and "unbounded-generation1" in r.stdout
              and "not a missing EXPORT" in r.stdout)
        print("  [%s] original real log: rc=%d, unbounded generation 1 named, not an EXPORT gap"
              % ("PASS" if ok else "FAIL", r.returncode))
        if not ok:
            print(r.stdout)
            failures += 1

        r = run(fixed, moved)
        ok = (r.returncode == 0 and "proven=1" in r.stdout and "bounded_gens=2" in r.stdout)
        print("  [%s] marker-only-moved control: rc=%d, two bounded generations from one EXPORT"
              % ("PASS" if ok else "FAIL", r.returncode))
        if not ok:
            print(r.stdout)
            failures += 1

        if FROZEN.is_file():
            r = run(FROZEN, moved)
            ok = (r.returncode == 0 and "proven=1" in r.stdout and "bounded_gens=2" in r.stdout)
            print("  [%s] frozen e791 verdict already accepts the moved control (the defect was the probe order)"
                  % ("PASS" if ok else "FAIL"))
            if not ok:
                print(r.stdout)
                failures += 1

    print("marker replay: %s" % ("OK" if not failures else "%d FAILED" % failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
