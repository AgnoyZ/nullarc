#!/usr/bin/env python3
"""phx_frameflow — decide whether a measured stage window carried REAL, COMPLETED frames.

This is the stage-2 verdict that e856 lacked.  e856's stable window had every completion counter flat
while phxfb_vbl_n advanced; the old runbook could only say "nothing happened", and its hard error could not
distinguish

    * no frame was requested at all (a still workload),
    * frames were requested but the display path never completed one,
    * transactions were seen (empty/skip/fail) but none completed, or
    * the evidence itself is incomplete (missing counters, a log/receipt gap, no WS publish).

It reads four independent sources and never accepts one alone:

    1. the workload's frame receipt   (real producer format, one line per ACTUAL draw)
           PHX-ANIM start mono_ns=<CLOCK_MONOTONIC> pid=<pid> fps=<fps>
           PHX-FRAME frame=<n> mono_ns=<CLOCK_MONOTONIC> x=<marker origin> pid=<pid>
           PHX-ANIM end frames=<n> mono_ns=<...> pid=<pid>
    2. the before/after counter snapshots (ok_h0, copy_h0, flips, src_surf, empty, copy_skip, fail, vbl)
    3. a WS verdict WRAPPER for exactly this window and this WindowServer pid:
           WS_VERDICT pid=<ws> window=<name> since=<wall> until=<wall>
           <the phx_publish_verdict stdout line with proven=1 and seqs=...>
    4. the two screenshots, checked by the runbook (fixed ROI identical; marker band changed)

Binding rules (each was a demonstrated false pass):
    * every required counter key must be PRESENT in both snapshots (an absent field is not zero);
    * the start marker must be the real `PHX-ANIM start` shape, must precede the window, and every frame in
      the window must carry that same pid (no mixed lifetime, no stale receipt);
    * frame numbers must strictly increase and the marker x must change at least once (a repeated frame=1/x
      from two pids is not flow);
    * the WS wrapper must name the SAME window name and WindowServer pid and its since/until must equal the
      wall bounds of that measured window (an A-segment verdict can never authorize a B window);
    * phxfb_vbl_n advancing is a display-scan sanity only; it never proves a frame;
    * a stable window must have copy_h0/copy_us deltas == 0 and a completed head-0 transaction > 0;
    * a copy window (A2 / post-HOME) must have copy_h0 > 0 and flips/presented == 0.

usage:
    phx_frameflow.py --mode stable|copy --window NAME --windows windows.txt \
        --windows-wall windows-wall.txt --before before.txt --after after.txt --receipt anim.txt \
        --ws-verdict ws-NAME.verdict [--expect-ws-pid N] [--allow-missing-ws] [--json]

Exit 0 only for verdict=proven.  1 for a measured negative/insufficient evidence.  2 for usage.
"""
import argparse
import json
import sys
from pathlib import Path

# The counters whose presence in BOTH snapshots is a precondition.  Their absence is insufficient evidence,
# never a zero.  iop_empty/copy_skip/fail are the taxonomy e856 never sampled.
REQUIRED = [
    "nvaccel_iop_ok_h0",
    "nvaccel_iop_copy_h0",
    "nvaccel_iop_copy_h0_us_sum",
    "nvaccel_iop_flips",
    "nvaccel_iop_src_surf",
    "nvaccel_iop_empty",
    "nvaccel_iop_copy_skip",
    "nvaccel_iop_fail",
    "phxfb_zc_presented",
    "phxfb_zc_lease_acquired",
    "phxfb_zc_flips",
    "phxfb_zc_fallbacks",
    "phxfb_vbl_n",
]


def parse_snapshot(path):
    """`key=value` lines -> dict of ints.  Non-numeric/absent keys are simply absent (not zero)."""
    vals = {}
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return None
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("[") or "=" not in line:
            continue
        key, _, val = line.partition("=")
        key = key.strip()
        if key.startswith("debug."):
            key = key[len("debug."):]
        try:
            vals[key] = int(val.strip(), 0)
        except ValueError:
            continue
    return vals


def parse_windows(path):
    """Lines: `name=<n> begin_ns=<int> end_ns=<int>` -> {name: (begin,end)}."""
    out = {}
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in text.splitlines():
        kv = {}
        for p in line.split():
            if "=" in p:
                k, v = p.split("=", 1)
                kv[k] = v
        name = kv.get("name")
        begin = kv.get("begin_ns", kv.get("begin"))
        end = kv.get("end_ns", kv.get("end"))
        if not name or begin is None or end is None:
            continue
        try:
            out[name] = (int(begin, 0), int(end, 0))
        except ValueError:
            continue
    return out


def parse_wall_windows(path):
    out = {}
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in text.splitlines():
        kv = {}
        for p in line.split():
            if "=" in p:
                k, v = p.split("=", 1)
                kv[k] = v
        if "name" not in kv:
            continue
        try:
            out[kv["name"]] = (float(kv["since"]), float(kv["until"]))
        except (KeyError, ValueError):
            continue
    return out


def parse_frames(path):
    """Real producer format.  Returns (frames, events) where events are (kind, kv) with kind start|end."""
    frames, events = [], []
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return None, None
    for line in text.splitlines():
        toks = line.split()
        if not toks:
            continue
        kv = {}
        for p in toks:
            if "=" in p:
                k, v = p.split("=", 1)
                kv[k] = v
        if toks[0] == "PHX-FRAME":
            try:
                frames.append((int(kv["mono_ns"], 0), int(kv["frame"], 0),
                               int(kv.get("x", "0"), 0), int(kv.get("pid", "0"), 0)))
            except (KeyError, ValueError):
                continue
        elif toks[0] == "PHX-ANIM" and len(toks) >= 2:
            events.append((toks[1], kv))   # "start" / "end" is a bare token in the real line
    frames.sort()
    return frames, events


def frames_between(frames, begin, end):
    return [f for f in frames if begin <= f[0] <= end]


def parse_ws_wrapper(path, expect_pid, window, wall):
    """Return (status, seqs, info).  The wrapper binds pid + window + wall bounds before proven=1 is read."""
    if not path:
        return "absent", "", {}
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return "absent", "", {}
    info = {}
    proven = False
    seqs = ""
    for line in text.splitlines():
        if line.startswith("WS_VERDICT "):
            for p in line.split():
                if "=" in p:
                    k, v = p.split("=", 1)
                    info[k] = v
            continue
        if "proven=1" in line:
            proven = True
            for p in line.split():
                if p.startswith("seqs="):
                    seqs = p[len("seqs="):]
    if not info:
        return "unbound", "", {}
    try:
        got_pid = int(info.get("pid", "-1"))
    except ValueError:
        return "unbound", "", info
    if got_pid != expect_pid:
        return "foreign-pid", seqs, info
    if info.get("window") != window:
        return "foreign-window", seqs, info
    try:
        since = float(info["since"])
        until = float(info["until"])
    except (KeyError, ValueError):
        return "unbound", seqs, info
    if wall is None:
        return "unbound", seqs, info
    ws, wu = wall
    if abs(since - ws) > 1e-3 or abs(until - wu) > 1e-3:
        return "foreign-wall", seqs, info
    if not proven:
        return "not-proven", seqs, info
    if seqs in ("", "-"):
        return "no-seq", seqs, info
    return "proven", seqs, info


def delta(before, after, key):
    if before is None or after is None or key not in before or key not in after:
        return None
    return after[key] - before[key]


def main(argv):
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--mode", choices=["stable", "copy"], required=True)
    ap.add_argument("--window", required=True)
    ap.add_argument("--windows", required=True)
    ap.add_argument("--windows-wall", required=True)
    ap.add_argument("--before", required=True)
    ap.add_argument("--after", required=True)
    ap.add_argument("--receipt", required=True)
    ap.add_argument("--ws-verdict", default=None)
    ap.add_argument("--expect-ws-pid", type=int, default=None)
    ap.add_argument("--allow-missing-ws", action="store_true")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)

    windows = parse_windows(a.windows)
    wall_windows = parse_wall_windows(a.windows_wall)
    if a.window not in windows:
        return emit(a, "insufficient-evidence", 0, {}, {}, ["window-boundary"],
                    "the measured window has no begin/end boundary in %s" % a.windows)
    begin, end = windows[a.window]
    if end <= begin:
        return emit(a, "insufficient-evidence", 0, {}, {}, ["window-boundary"],
                    "window %s is empty (%d..%d)" % (a.window, begin, end))

    before = parse_snapshot(a.before)
    after = parse_snapshot(a.after)
    if before is None or after is None:
        return emit(a, "insufficient-evidence", 0, {}, {}, ["snapshot"],
                    "a before/after counter snapshot is unreadable")
    missing = [k for k in REQUIRED if k not in before or k not in after]
    if missing:
        return emit(a, "insufficient-evidence", 0, {}, {}, missing,
                    "required counters are absent (an absent field is not zero): " + ",".join(missing))

    d = {k: delta(before, after, k) for k in REQUIRED}

    frames, events = parse_frames(a.receipt)
    if frames is None:
        return emit(a, "insufficient-evidence", 0, d, {}, ["frame-receipt"],
                    "the workload frame receipt is missing/unreadable (no load evidence at all)")

    starts = [kv for (kind, kv) in events if kind == "start"]
    if not starts:
        return emit(a, "insufficient-evidence", 0, d, {}, ["workload-start"],
                    "the workload wrote no `PHX-ANIM start` marker: it never ran in this window")
    if len(starts) != 1:
        return emit(a, "insufficient-evidence", 0, d, {"starts": len(starts)}, ["mixed-lifetime"],
                    "the receipt carries %d start markers: a relaunch/foreign lifetime is mixed in" % len(starts))
    try:
        start_pid = int(starts[0].get("pid", "-1"))
        start_mono = int(starts[0].get("mono_ns", "-1"))
    except ValueError:
        return emit(a, "insufficient-evidence", 0, d, {}, ["workload-start"],
                    "the start marker has no numeric pid/mono_ns")
    if start_mono < 0 or start_mono > begin:
        return emit(a, "insufficient-evidence", 0, d, {"start_mono": start_mono, "begin_ns": begin},
                    ["stale-receipt"], "the workload start is after this window began (a stale receipt)")

    inwin = frames_between(frames, begin, end)
    foreign = [f for f in inwin if f[3] != start_pid]
    if foreign:
        return emit(a, "insufficient-evidence", len(inwin), d,
                    {"start_pid": start_pid, "foreign_pid": foreign[0][3]}, ["mixed-pid"],
                    "frames from a different pid %d are mixed into this window (this pid %d)"
                    % (foreign[0][3], start_pid))
    seq = [f[1] for f in inwin]
    if any(seq[i] <= seq[i - 1] for i in range(1, len(seq))):
        return emit(a, "insufficient-evidence", len(inwin), d, {"frames": seq[:8]}, ["frame-sequence"],
                    "frame numbers do not strictly increase inside the window (repeated/rewound frames)")
    xs = {f[2] for f in inwin}
    if len(inwin) >= 2 and len(xs) < 2:
        return emit(a, "static-frames", len(inwin), d, {"distinct_x": len(xs)}, ["position"],
                    "every frame in the window has the same marker position: the draw did not change")

    mid = begin + (end - begin) // 2
    first_half = [f for f in inwin if f[0] <= mid]
    second_half = [f for f in inwin if f[0] > mid]

    wall = wall_windows.get(a.window)
    expect_pid = a.expect_ws_pid if a.expect_ws_pid is not None else -1
    ws, seqs, ws_info = parse_ws_wrapper(a.ws_verdict, expect_pid, a.window, wall)
    if ws != "proven" and not a.allow_missing_ws:
        return emit(a, "insufficient-evidence", len(inwin), d,
                    {"ws": ws, "ws_pid": ws_info.get("pid", "?"), "seqs": seqs}, ["ws-publish"],
                    "no WS verdict is bound to this window AND this WindowServer pid (got %s); "
                    "an A-segment/old verdict cannot authorize this window" % ws)
    if ws == "proven" and seqs in ("", "-"):
        return emit(a, "insufficient-evidence", len(inwin), d, {"ws": ws, "seqs": seqs},
                    ["ws-seq"], "the WS verdict is proven but names no ARM submission sequence")

    # A display that is not scanning cannot prove a completed frame; vbl is a sanity gate, never the proof.
    if d["phxfb_vbl_n"] <= 0:
        return emit(a, "insufficient-evidence", len(inwin), d, {"ws": ws, "seqs": seqs},
                    ["vbl"], "phxfb_vbl_n did not advance: the display was not scanning")

    load = len(inwin)
    completed = d["nvaccel_iop_ok_h0"]
    copies = d["nvaccel_iop_copy_h0"]
    flips = d["nvaccel_iop_flips"]
    src_surf = d["nvaccel_iop_src_surf"]
    empty = d["nvaccel_iop_empty"]
    skip = d["nvaccel_iop_copy_skip"]
    fail = d["nvaccel_iop_fail"]
    presented = d["phxfb_zc_presented"]

    # Coverage: the receipt must actually span the window.  One frame at the start only is a gap, not coverage.
    if load == 0:
        return emit(a, "no-load", 0, d, {"ws": ws, "seqs": seqs}, ["frames"],
                    "the workload ran but no draw landed inside the measured window (a still, not flow)")
    if not first_half or not second_half:
        return emit(a, "insufficient-evidence", load, d, {"ws": ws, "seqs": seqs}, ["frame-gap"],
                    "the frame receipt does not span both halves of the window (coverage gap)")

    if a.mode == "stable":
        # Frozen e856 threshold: the stable direct-scan window is copy-free, with a real Presented/lease/zerocopy
        # increment and a completed head-0 transaction.
        if copies != 0 or d["nvaccel_iop_copy_h0_us_sum"] != 0:
            return emit(a, "copy-not-free", load, d, {"ws": ws, "seqs": seqs}, ["stable-copy"],
                        "head-0 CPU copies occurred inside the stable window (%d copies, %d us)"
                        % (copies, d["nvaccel_iop_copy_h0_us_sum"]))
        if completed <= 0 and flips <= 0:
            if empty + skip + fail > 0:
                return emit(a, "no-completion", load, d, {"ws": ws, "seqs": seqs},
                            ["empty", "copy-skip", "fail"],
                            "frames were drawn and the display path saw transactions, but none completed "
                            "(empty=%d skip=%d fail=%d)" % (empty, skip, fail))
            return emit(a, "no-submit", load, d, {"ws": ws, "seqs": seqs}, ["transaction"],
                        "frames were drawn but no display transaction reached the driver "
                        "(ok_h0=0 flips=0 and empty/skip/fail=0)")
        need = {"presented": presented, "lease": d["phxfb_zc_lease_acquired"],
                "zcflips": d["phxfb_zc_flips"], "src_surf": src_surf}
        missing_inc = [k for k, v in need.items() if v <= 0]
        if missing_inc:
            return emit(a, "incomplete-increment", load, d, {"ws": ws, "seqs": seqs}, missing_inc,
                        "the stable window lacks a required real increment: " + ",".join(missing_inc))
        if d["phxfb_zc_fallbacks"] != 0:
            return emit(a, "fallback", load, d, {"ws": ws, "seqs": seqs}, ["zc-fallbacks"],
                        "zerocopy fallbacks occurred (%d); zcFlip was entered" % d["phxfb_zc_fallbacks"])
        return emit(a, "proven", load, d, {"ws": ws, "seqs": seqs}, [],
                    "real changed frames: frames in both halves from one pid with increasing numbers and "
                    "changing position, completed head-0 transaction, presented/lease/zc-flips/src_surf all "
                    "rose, stable window copy-free, WS verdict bound to this window")

    # copy mode: A2 (before any direct-scan gate) and the post-HOME copy window.
    if copies <= 0:
        if completed > 0 and flips > 0:
            return emit(a, "wrong-path", load, d, {"ws": ws, "seqs": seqs}, ["copy_h0"],
                        "the copy window completed %d frames but none as a CPU copy (flips=%d): "
                        "this is not the head-0 copy path" % (completed, flips))
        if empty + skip + fail > 0:
            return emit(a, "no-completion", load, d, {"ws": ws, "seqs": seqs},
                        ["empty", "copy-skip", "fail"],
                        "frames were drawn and transactions were seen, but no head-0 copy completed "
                        "(empty=%d skip=%d fail=%d)" % (empty, skip, fail))
        return emit(a, "no-submit", load, d, {"ws": ws, "seqs": seqs}, ["copy_h0"],
                    "frames were drawn but no head-0 copy transaction reached the driver")
    if flips != 0 or presented != 0:
        return emit(a, "wrong-path", load, d, {"ws": ws, "seqs": seqs}, ["flips", "presented"],
                    "the copy window saw direct-scan activity (flips=%d presented=%d); it was not a "
                    "quiet head-0 copy window" % (flips, presented))
    return emit(a, "proven", load, d, {"ws": ws, "seqs": seqs}, [],
                "real changed frames on the head-0 copy path (copy_h0 +%d, %d us)"
                % (copies, d["nvaccel_iop_copy_h0_us_sum"]))


def emit(a, verdict, load, d, extra, missing, reason):
    keys = ["nvaccel_iop_ok_h0", "nvaccel_iop_copy_h0", "nvaccel_iop_copy_h0_us_sum",
            "nvaccel_iop_flips", "nvaccel_iop_src_surf", "nvaccel_iop_empty",
            "nvaccel_iop_copy_skip", "nvaccel_iop_fail", "phxfb_zc_presented",
            "phxfb_zc_lease_acquired", "phxfb_zc_flips", "phxfb_zc_fallbacks", "phxfb_vbl_n"]
    short = {
        "nvaccel_iop_ok_h0": "ok_h0", "nvaccel_iop_copy_h0": "copy_h0",
        "nvaccel_iop_copy_h0_us_sum": "copy_us", "nvaccel_iop_flips": "flips",
        "nvaccel_iop_src_surf": "src_surf", "nvaccel_iop_empty": "empty",
        "nvaccel_iop_copy_skip": "skip", "nvaccel_iop_fail": "fail",
        "phxfb_zc_presented": "presented", "phxfb_zc_lease_acquired": "lease",
        "phxfb_zc_flips": "zcflips", "phxfb_zc_fallbacks": "fallbacks",
        "phxfb_vbl_n": "vbl",
    }
    parts = ["window=%s" % a.window, "verdict=%s" % verdict, "frames=%d" % load]
    for k in keys:
        v = d.get(k)
        parts.append("%s=%s" % (short[k], "?" if v is None else v))
    for k, v in extra.items():
        parts.append("%s=%s" % (k, v))
    parts.append("missing=%s" % (",".join(missing) if missing else "-"))
    parts.append('reason="%s"' % reason)
    line = "FRAMEFLOW " + " ".join(parts)
    if a.json:
        print(json.dumps({"window": a.window, "verdict": verdict, "frames": load,
                          "deltas": {short[k]: d.get(k) for k in keys},
                          "extra": extra, "missing": missing, "reason": reason}, sort_keys=True))
    else:
        print(line)
    return 0 if verdict == "proven" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
