#!/usr/bin/env python3
"""Decode one coherent PhxHomeRequestSnapshot and, optionally, run the Phase 3
copy-present window.

Read-only: this tool only calls `sysctl -b/-n` and `kextstat`; it never writes
a sysctl, loads a kext, touches EFI/AuxKC/NVRAM, runs a GPU workload or
reboots.  The gate transition itself is a separate operator command.

    python3 -B tools/phx_home_snapshot.py                     # one decoded snapshot
    python3 -B tools/phx_home_snapshot.py --json
    python3 -B tools/phx_home_snapshot.py --require-disable
    python3 -B tools/phx_home_snapshot.py --window 2.0
    python3 -B tools/phx_home_snapshot.py --payload-hex <160 hex chars>

The opaque payload is 80 bytes and is read exactly once per invocation; the
scalar OIDs are not used for any decision.  The request id identifies the
explicit disable write, and `state=complete` requires a latch plus teardown
proof for that exact request (never a bare unarmed pipe).
"""
import argparse
import json
import struct
import subprocess
import sys
import time

SNAPSHOT_OID = "debug.phxfb_zc_home_snapshot"
COPY_OID = "debug.nvaccel_iop_copy_h0"
COPY_US_OID = "debug.nvaccel_iop_copy_h0_us_sum"
FLIP_OID = "debug.phxfb_zc_flips"
PRESENTED_OID = "debug.phxfb_zc_presented"
HEAD_OK_OIDS = ["debug.nvaccel_iop_ok_h%d" % h for h in (1, 2, 3, 4)]

SNAPSHOT_SIZE = 80
HEADER = struct.Struct("<qqIIII")          # request, generation, state, source, reserved, reserved2
HOME = struct.Struct("<qIIIIIIIII")        # epoch, reason, outcome, flags, vmid, teardown,
                                           # homeObserved, provenLatch, terminal, reserved

STATE_NAMES = {0: "none", 1: "pending", 2: "complete", 3: "failed", 4: "unarmed"}
SOURCE_NAMES = {0: "none", 1: "direct", 2: "reverified"}
REASON_NAMES = {0: "disable", 1: "sleep", 2: "fault", 3: "refusal", 4: "stop", 5: "platform"}
OUTCOME_NAMES = {
    0: "none", 1: "unarmed", 2: "already-home", 3: "latched",
    4: "teardown-complete", 5: "teardown-incomplete", 6: "disable-complete",
    7: "timeout", 8: "invalid",
}
FLAG_ADDRESS_MATCHED = 1 << 2


def decode(payload):
    if len(payload) != SNAPSHOT_SIZE:
        raise ValueError("snapshot is %d bytes, expected %d" % (len(payload), SNAPSHOT_SIZE))
    request, generation, state, source, reserved, reserved2 = HEADER.unpack_from(payload, 0)
    epoch, reason, outcome, flags, vmid, teardown, observed, proven, terminal, _ = HOME.unpack_from(payload, 32)
    return {
        "request": request,
        "generation": generation,
        "state": state,
        "state_name": STATE_NAMES.get(state, "unknown"),
        "source": source,
        "source_name": SOURCE_NAMES.get(source, "unknown"),
        "reserved": reserved,
        "reserved2": reserved2,
        "epoch": epoch,
        "reason": reason,
        "reason_name": REASON_NAMES.get(reason, "unknown"),
        "outcome": outcome,
        "outcome_name": OUTCOME_NAMES.get(outcome, "unknown"),
        "flags": flags,
        "vmid": vmid,
        "teardown": teardown,
        "observed": observed,
        "proven_latch": proven,
        "terminal": terminal,
        "addr_match": 1 if flags & FLAG_ADDRESS_MATCHED else 0,
    }


def read_sysctl_bytes(name):
    return subprocess.run(["sysctl", "-b", name], check=True,
                          stdout=subprocess.PIPE).stdout


def read_sysctl_int(name):
    out = subprocess.run(["sysctl", "-n", name], check=True, text=True,
                         stdout=subprocess.PIPE).stdout.strip()
    return int(out, 0)


def read_snapshot(payload_hex=None):
    if payload_hex:
        return decode(bytes.fromhex(payload_hex))
    return decode(read_sysctl_bytes(SNAPSHOT_OID))


def require_disable(s):
    problems = []
    if s["state"] != 2:
        problems.append("state=%s (need complete=2)" % s["state_name"])
    if s["reason"] != 0:
        problems.append("reason=%s (need disable=0)" % s["reason_name"])
    if s["outcome"] not in (2, 6):
        problems.append("outcome=%s (need disable-complete=6 or already-home=2)" % s["outcome_name"])
    if s["observed"] != 1:
        problems.append("observed=%d (need 1)" % s["observed"])
    if s["proven_latch"] != 1:
        problems.append("proven_latch=%d (need 1)" % s["proven_latch"])
    if s["terminal"] != 1:
        problems.append("terminal=%d (need 1)" % s["terminal"])
    if s["vmid"] != 0:
        problems.append("vmid=%d (need 0)" % s["vmid"])
    if s["addr_match"] != 1:
        problems.append("addr_match=%d (need 1)" % s["addr_match"])
    if s["teardown"] != 3:
        problems.append("teardown=%d (need contexts+aperture=3)" % s["teardown"])
    return problems


def kext_lines():
    out = subprocess.run(["kextstat", "-l"], check=False, text=True,
                         stdout=subprocess.PIPE).stdout
    return [line.strip() for line in out.splitlines()
            if "com.luuumi.PhxAccel" in line or "org.drip.PhxBringup" in line]


def print_snapshot(s, as_json=False):
    if as_json:
        print(json.dumps(s, sort_keys=True))
        return
    print("request=%d generation=%d state=%s source=%s" %
          (s["request"], s["generation"], s["state_name"], s["source_name"]))
    print("reason=%s outcome=%s observed=%d proven_latch=%d terminal=%d" %
          (s["reason_name"], s["outcome_name"], s["observed"], s["proven_latch"], s["terminal"]))
    print("vmid=%d addr_match=%d teardown=%d flags=0x%x epoch=%d" %
          (s["vmid"], s["addr_match"], s["teardown"], s["flags"], s["epoch"]))


def copy_window(seconds, expect_request=None):
    before = read_snapshot()
    problems = require_disable(before)
    if problems:
        raise SystemExit("refusing the copy window: " + "; ".join(problems))
    if expect_request is not None and before["request"] != expect_request:
        raise SystemExit("refusing the copy window: request=%d, expected %d" %
                         (before["request"], expect_request))
    identities_before = kext_lines()

    # Both the copy and the flip/presented baselines are taken after the
    # terminal HOME, over the same window as the workload.
    base = {
        "copy": read_sysctl_int(COPY_OID),
        "copy_us": read_sysctl_int(COPY_US_OID),
        "flips": read_sysctl_int(FLIP_OID),
        "presented": read_sysctl_int(PRESENTED_OID),
    }
    for oid in HEAD_OK_OIDS:
        base[oid] = read_sysctl_int(oid)

    time.sleep(seconds)

    after = read_snapshot()
    problems = require_disable(after)
    if after["request"] != before["request"] or after["generation"] != before["generation"]:
        problems.append("snapshot request/generation changed during the window")
    identities_after = kext_lines()
    if identities_after != identities_before:
        problems.append("kext identity changed during the window")

    now = {
        "copy": read_sysctl_int(COPY_OID),
        "copy_us": read_sysctl_int(COPY_US_OID),
        "flips": read_sysctl_int(FLIP_OID),
        "presented": read_sysctl_int(PRESENTED_OID),
    }
    for oid in HEAD_OK_OIDS:
        now[oid] = read_sysctl_int(oid)

    delta_copy = now["copy"] - base["copy"]
    delta_us = now["copy_us"] - base["copy_us"]
    delta_flips = now["flips"] - base["flips"]
    delta_presented = now["presented"] - base["presented"]
    if delta_copy <= 0:
        problems.append("head-0 completed copies did not rise (%d)" % delta_copy)
    if delta_us <= 0:
        problems.append("head-0 copy time did not rise (%d us)" % delta_us)
    if delta_flips != 0:
        problems.append("zero-copy flips rose during the copy window (%d)" % delta_flips)
    if delta_presented != 0:
        problems.append("zero-copy presented rose during the copy window (%d)" % delta_presented)
    other_heads = {oid: now[oid] - base[oid] for oid in HEAD_OK_OIDS}
    for oid, delta in other_heads.items():
        if delta != 0:
            problems.append("%s moved (%d); the window was not a quiet head 0" % (oid, delta))

    print("window %.1fs request=%d generation=%d" % (seconds, before["request"], before["generation"]))
    print("copy_h0 +%d, copy_h0_us_sum +%d us, flips +%d, presented +%d" %
          (delta_copy, delta_us, delta_flips, delta_presented))
    print("other heads: " + ", ".join("%s +%d" % (oid.rsplit("_", 1)[-1], d)
                                      for oid, d in other_heads.items()))
    print("identities: " + (" | ".join(identities_before) if identities_before else "(kextstat unavailable)"))
    if problems:
        raise SystemExit("copy-present window FAILED: " + "; ".join(problems))
    print("copy-present window OK")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--json", action="store_true", help="print the decoded fields as JSON")
    parser.add_argument("--field", help="print one decoded field")
    parser.add_argument("--require-disable", action="store_true",
                        help="exit nonzero unless this is a complete explicit-disable proof")
    parser.add_argument("--window", type=float, metavar="SECONDS",
                        help="read one snapshot, then require a same-request copy-present window")
    parser.add_argument("--payload-hex", help="decode this captured payload instead of reading sysctl")
    parser.add_argument("--expect-request", type=int,
                        help="with --window, require this exact explicit-disable request id")
    args = parser.parse_args()

    if args.window is not None:
        if args.payload_hex:
            parser.error("--window reads the live sysctl; drop --payload-hex")
        if args.window <= 0:
            parser.error("--window must be positive")
        copy_window(args.window, args.expect_request)
        return 0

    s = read_snapshot(args.payload_hex)
    if args.field:
        key = args.field.strip()
        if key not in s:
            parser.error("unknown field %r (fields: %s)" % (key, ", ".join(sorted(s))))
        print(s[key])
        return 0
    print_snapshot(s, args.json)
    if args.require_disable:
        problems = require_disable(s)
        if problems:
            raise SystemExit("disable proof FAILED: " + "; ".join(problems))
        print("disable proof OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
