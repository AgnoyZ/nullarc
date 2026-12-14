#!/usr/bin/env python3
"""phx_capacity_diag — attribute an EXPORT NoResources refusal WITHOUT guessing provider version.

The ABI contract (src/phxbringup/PhxNativeABI.h) says `reserved[4]` is diagnostic-only on refusals:
    [0] reason   1 = no free share entry, 2 = backing at kShareMaxRefs, 3 = per-client BoTable full
    [1] occupancy of that bound
    [2] your cap for that bound
    [3] (reason 1 only, NEW provider) how many of [1] are still LIVE rather than revoked-but-unreleased

The key compatibility rule this tool enforces:

    reserved[3] == 0 is NOT proof that zero entries are live.

An older provider leaves the whole reserved block zero (the kernel copies the caller's zeroed input and never
writes a bound), so the plugin's older line has `reason=0 used=0 cap=0` and no `live=` field.  Even a newer
plugin line can carry `live=0` while `cap=0`; that means "the kernel did not report liveness", not "all entries
are revoked".  Worse, a new plugin talking to an OLD kernel prints `live=0 livecap=0` for every reason=1 refusal
because reserved[3] was never written, which is byte-identical to a genuine all-revoked count of 0.

So liveness is KNOWN only when the SAME line carries all of:
    reason==1, cap>0, a numeric used, a numeric live, AND livecap=1
`livecap=1` is the PHXN_HELLO_F_LIVEDIAG grant from this connection: the kernel explicitly promised it writes
reserved[3].  A line that merely contains `live=0` (e.g. an e856 line with a synthetic field inserted in the new
plugin's print position) is UNKNOWN.  The revoked backlog is never printed for an unknown sample.

It reads text logs (compact unified-log lines, JSON `eventMessage` records, or raw stderr) and never writes.

usage:
    phx_capacity_diag.py LOG [LOG ...] [--json] [--require-known] [--version]
Exit: 0 parsed; 3 with --require-known when a reason=1 refusal's liveness is unknown; 2 usage.
"""
import argparse
import json
import re
import sys
from pathlib import Path

VERSION = "phx_capacity_diag/1"
SOURCE = "tools/stage2_frameflow/phx_capacity_diag.py"
SCHEMA = 1

EVIDENCE = re.compile(r"phx surf-evidence:\s*(.*)$")
KV = re.compile(r"(?<!\S)([A-Za-z_][A-Za-z0-9_]*)=([^\s\"]+)")


def parse_kv(msg):
    return {m.group(1): m.group(2) for m in KV.finditer(msg)}


def classify(kv):
    """Return (provider, liveness) where provider is new|partial-old-liveness|old|unknown."""
    try:
        reason = int(kv.get("reason", "0"), 0)
    except ValueError:
        reason = 0
    cap = None
    try:
        cap = int(kv["cap"], 0) if "cap" in kv else None
    except ValueError:
        cap = None
    used = None
    try:
        used = int(kv["used"], 0) if "used" in kv else None
    except ValueError:
        used = None
    live = None
    if "live" in kv:
        try:
            live = int(kv["live"], 0)
        except ValueError:
            live = None
    livecap = None
    if "livecap" in kv:
        try:
            livecap = int(kv["livecap"], 0)
        except ValueError:
            livecap = None

    # A refusal before exportBacking has no proven bound: reason 0 (gate off / bad argument / no bound).
    if reason == 0 or (cap is None) or cap <= 0:
        return "old", "unknown"
    if reason not in (1, 2, 3):
        return "unknown", "unknown"
    if reason == 1:
        # Only reason 1 carries a meaningful live count, and only when the kernel GRANTED the live diagnostic.
        # livecap must be explicitly 1: `live=0` from a new plugin on an old kernel is byte-identical to a real
        # zero and must stay unknown. A missing livecap is the old provider.
        if livecap != 1 or live is None:
            return "partial-old-liveness", "unknown"
        if used is None or live < 0 or live > used:
            return "inconsistent", "unknown"
        return "new", "known"
    if reason == 2:
        # used is the target backing's reference count; "live entries" is not the story here.
        return "new", "not-applicable"
    return "new", "not-applicable"   # reason == 3: BoTable liveBos; liveness ratio is not a share backlog


def diag_line(path, lineno, msg):
    kv = parse_kv(msg)
    provider, liveness = classify(kv)
    try:
        reason = int(kv.get("reason", "0"), 0)
    except ValueError:
        reason = 0
    rec = {
        "file": str(path),
        "line": lineno,
        "pid": kv.get("pid"),
        "surface": kv.get("surface"),
        "plane": kv.get("plane"),
        "result": kv.get("result"),
        "status": kv.get("status"),
        "reason": reason,
        "used": kv.get("used"),
        "live": kv.get("live"),
        "livecap": kv.get("livecap"),
        "cap": kv.get("cap"),
        "conn": kv.get("conn"),
        "epoch": kv.get("epoch"),
        "provider": provider,
        "liveness": liveness,
    }
    if provider == "new" and liveness == "known":
        try:
            rec["revoked_backlog"] = int(kv["used"], 0) - int(kv["live"], 0)
        except (KeyError, ValueError):
            rec["revoked_backlog"] = None
    return rec


def scan(path):
    out = []
    try:
        text = Path(path).read_text(errors="replace")
    except OSError as exc:
        return [{"file": str(path), "error": str(exc)}], text if False else ""
    for i, line in enumerate(text.splitlines(), 1):
        m = EVIDENCE.search(line)
        if not m:
            continue
        msg = m.group(1)
        if "op=export-refused" not in msg:
            continue
        out.append(diag_line(path, i, msg))
    return out, text


def summarize(records):
    s = {"entry_full": 0, "ref_full": 0, "botable_full": 0, "other_reason": 0,
         "unknown_liveness": 0, "max_used": None, "min_live": None, "max_backlog": None,
         "providers": {}}
    for r in records:
        if "error" in r:
            continue
        p = r["provider"]
        s["providers"][p] = s["providers"].get(p, 0) + 1
        reason = r["reason"]
        if reason == 1:
            s["entry_full"] += 1
            if r["liveness"] == "unknown":
                s["unknown_liveness"] += 1
            if r["used"] is not None:
                try:
                    u = int(r["used"], 0)
                    s["max_used"] = u if s["max_used"] is None else max(s["max_used"], u)
                except ValueError:
                    pass
            if r.get("revoked_backlog") is not None:
                s["max_backlog"] = r["revoked_backlog"] if s["max_backlog"] is None \
                    else max(s["max_backlog"], r["revoked_backlog"])
                if r["live"] is not None:
                    try:
                        lv = int(r["live"], 0)
                        s["min_live"] = lv if s["min_live"] is None else min(s["min_live"], lv)
                    except ValueError:
                        pass
        elif reason == 2:
            s["ref_full"] += 1
        elif reason == 3:
            s["botable_full"] += 1
        else:
            s["other_reason"] += 1
    return s


def main(argv):
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("logs", nargs="*")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--require-known", action="store_true")
    ap.add_argument("--version", action="store_true")
    a = ap.parse_args(argv)
    if a.version:
        print("%s source=%s schema=%d" % (VERSION, SOURCE, SCHEMA))
        return 0
    if not a.logs:
        ap.print_usage(sys.stderr)
        return 2

    records, errors = [], []
    for path in a.logs:
        recs, _ = scan(path)
        for r in recs:
            if "error" in r:
                errors.append(r)
            else:
                records.append(r)

    s = summarize(records)
    if a.json:
        print(json.dumps({"version": VERSION, "source": SOURCE, "schema": SCHEMA,
                          "records": records, "summary": s, "errors": errors}, sort_keys=True))
    else:
        for r in records:
            live = r["live"] if r["liveness"] == "known" else "unknown"
            extra = ""
            if r.get("revoked_backlog") is not None:
                extra = " backlog=%d" % r["revoked_backlog"]
            print("CAPACITY file=%s line=%d surface=%s reason=%d used=%s live=%s livecap=%s cap=%s "
                  "provider=%s liveness=%s%s"
                  % (r["file"], r["line"], r["surface"], r["reason"], r["used"], live,
                     r["livecap"] if r["livecap"] is not None else "none", r["cap"],
                     r["provider"], r["liveness"], extra))
        for e in errors:
            print("CAPACITY_ERROR file=%s error=%s" % (e["file"], e["error"]))
        print("CAPACITY_SUMMARY refusals=%d entry_full=%d ref_full=%d botable_full=%d other=%d "
              "unknown_liveness=%d max_used=%s min_live=%s max_backlog=%s providers=%s"
              % (len(records), s["entry_full"], s["ref_full"], s["botable_full"], s["other_reason"],
                 s["unknown_liveness"], s["max_used"], s["min_live"], s["max_backlog"],
                 ",".join("%s:%d" % (k, v) for k, v in sorted(s["providers"].items())) or "-"))
        if records and s["unknown_liveness"]:
            print("CAPACITY_NOTE reason=1 liveness is unknown on at least one line: reserved[3]=0 (or live=0 without "
                  "livecap=1) must not be read as live=0. An old kernel never writes the field, and a new plugin "
                  "on it prints the same zero. This is not a revoked-backlog measurement.")
    if errors:
        return 2
    if a.require_known and s["unknown_liveness"]:
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
