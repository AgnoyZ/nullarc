#!/usr/bin/env python3
"""OFFLINE-ONLY wrapper around the sealed tools/phx_home_snapshot.py.

The real tool's `--window 2.0` sleeps in-process, so the offline fake log stream never sees a shell `sleep`
call and cannot place a publish chain inside the HOME copy window.  This wrapper runs the real tool unchanged
and, only for `--window N`, appends three marks inside that window (N/4, N/2, 3N/4) so the fake continuous log
emits its chains while the tool is actually counting.  It does not alter the tool's bytes, its bounds, or its
verdict; it only drives the mock producer.

It is never used on hardware: the runbook's real path calls tools/phx_home_snapshot.py directly.
"""
import json
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REAL = os.path.join(os.path.dirname(HERE), "tools", "phx_home_snapshot.py")


def marks_schedule(seconds):
    """Default: three marks spread inside the counted window.  `home_mark_phase=baseline` puts them while the
    tool is still reading its baseline counters (before the evidence interval begins), modeling frames that
    exist only before the true stable segment."""
    root = os.environ["PHX_FAKE_ROOT"]
    phase = "spread"
    try:
        with open(os.path.join(root, "scenario.json")) as f:
            phase = json.load(f).get("home_mark_phase", "spread")
    except (OSError, ValueError):
        pass
    if phase == "baseline":
        return (0.05, 0.15, 0.25)
    return (seconds / 4.0, seconds / 2.0, 3.0 * seconds / 4.0)


def emit_marks(seconds):
    root = os.environ["PHX_FAKE_ROOT"]
    t0 = time.monotonic()
    for target in marks_schedule(seconds):
        time.sleep(max(0.0, target - (time.monotonic() - t0)))
        with open(os.path.join(root, "window-marks"), "a") as f:
            f.write("%.6f\n" % time.time())


def main():
    args = sys.argv[1:]
    seconds = None
    if "--window" in args:
        i = args.index("--window")
        if i + 1 < len(args):
            seconds = float(args[i + 1])
    proc = subprocess.Popen([sys.executable, "-B", REAL] + args)
    if seconds is not None and seconds > 0:
        threading.Thread(target=emit_marks, args=(seconds,), daemon=True).start()
    sys.exit(proc.wait())


if __name__ == "__main__":
    main()
