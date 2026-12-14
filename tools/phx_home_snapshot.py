#!/usr/bin/env python3
"""Decode one coherent PhxHomeRequestSnapshot and, optionally, run the Phase 3
copy-present window.

Read-only: this tool only calls `sysctl -b/-n` and `kextstat -l`; it never
writes a sysctl, loads a kext, touches EFI/AuxKC/NVRAM, runs a GPU workload or
reboots.  The gate transition itself is a separate operator command.

    python3 -B tools/phx_home_snapshot.py                     # one decoded snapshot
    python3 -B tools/phx_home_snapshot.py --json
    python3 -B tools/phx_home_snapshot.py --require-disable
    python3 -B tools/phx_home_snapshot.py --window 2.0 \
        --expect-manifest build/surface-home-evidence/manifest.json
    python3 -B tools/phx_home_snapshot.py --window 2.0 \
        --expect-accel-uuid <uuid> --expect-bringup-uuid <uuid>
    python3 -B tools/phx_home_snapshot.py --payload-hex <160 hex chars>

The opaque payload is 80 bytes and is read exactly once per invocation; the
scalar OIDs are not used for any decision.  The request id identifies the
explicit disable write, and `state=complete` requires a latch plus teardown
proof for that exact request (never a bare unarmed pipe).

The copy window refuses to run without exact expected loaded identities: both
the diagnostic PhxAccel bundle and the PhxBringup bundle must be present with
the expected identifiers and UUIDs.  An empty or partial `kextstat` listing is
a failure, not a stable identity.  After the final counter and identity read
the tool reads one coherent explicit-disable snapshot; any invalidation during
the preceding reads (sleep/wake, stop, re-enable, newer request) therefore
fails the window instead of accepting a stale request.
"""
import argparse
import json
import re
import struct
import subprocess
import sys
import time
from pathlib import Path

SNAPSHOT_OID = "debug.phxfb_zc_home_snapshot"
GATE_OID = "debug.phxfb_zerocopy"
COPY_OID = "debug.nvaccel_iop_copy_h0"
COPY_US_OID = "debug.nvaccel_iop_copy_h0_us_sum"
FLIP_OID = "debug.phxfb_zc_flips"
PRESENTED_OID = "debug.phxfb_zc_presented"
HEAD_OK_OIDS = ["debug.nvaccel_iop_ok_h%d" % h for h in (1, 2, 3, 4)]

ACCEL_ID = "com.luuumi.PhxAccel"
BRINGUP_ID = "org.drip.PhxBringup"
IDENTITY_RE = re.compile(
    r"\s(%s|%s)\s+\(([^)]+)\)\s+([0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-"
    r"[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12})(?:\s|$)" % (re.escape(ACCEL_ID), re.escape(BRINGUP_ID)))
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-"
                     r"[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")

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
FLAG_GATE_OFF = 1 << 12


class IdentityError(RuntimeError):
    """The loaded kext set cannot prove the expected Accel/Bringup pair."""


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
        "gate_off": 1 if flags & FLAG_GATE_OFF else 0,
    }


def read_sysctl_bytes(name):
    try:
        proc = subprocess.run(["sysctl", "-b", name], check=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except subprocess.CalledProcessError as exc:
        raise SystemExit("sysctl -b %s failed (exit %d): %s" %
                         (name, exc.returncode, (exc.stderr or b"").decode(errors="replace").strip()))
    except OSError as exc:
        raise SystemExit("sysctl -b %s could not run: %s" % (name, exc))
    return proc.stdout


def read_sysctl_int(name):
    try:
        out = subprocess.run(["sysctl", "-n", name], check=True, text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout.strip()
    except subprocess.CalledProcessError as exc:
        raise SystemExit("sysctl -n %s failed (exit %d): %s" %
                         (name, exc.returncode, (exc.stderr or "").strip()))
    except OSError as exc:
        raise SystemExit("sysctl -n %s could not run: %s" % (name, exc))
    try:
        return int(out, 0)
    except ValueError:
        raise SystemExit("sysctl -n %s returned a non-integer: %r" % (name, out))


def read_snapshot(payload_hex=None):
    if payload_hex:
        return decode(bytes.fromhex(payload_hex))
    return decode(read_sysctl_bytes(SNAPSHOT_OID))


def validate_expected(accel, bringup):
    for ident, value in ((ACCEL_ID, accel), (BRINGUP_ID, bringup)):
        if not value:
            raise SystemExit("expected loaded identities are required: pass --expect-manifest "
                             "<manifest.json> or both --expect-accel-uuid and --expect-bringup-uuid")
        if not UUID_RE.match(value):
            raise SystemExit("expected %s UUID is not a UUID: %r" % (ident, value))
    return {ACCEL_ID: accel.upper(), BRINGUP_ID: bringup.upper()}


def expected_from_manifest(path):
    """Read the exact candidate and packaged PhxBringup UUIDs from a sealed
    diagnostic manifest.  A different, compatible live PhxBringup is never
    inferred here; the operator must pass its UUID explicitly for that trial.
    """
    try:
        manifest = json.loads(Path(path).read_text())
    except (OSError, ValueError) as exc:
        raise SystemExit("cannot read expected-identity manifest %s: %s" % (path, exc))
    accel = manifest.get("candidate", {}).get("uuid")
    bringups = [info.get("uuid") for name, info in manifest.get("controls", {}).items()
                if name.startswith("PhxBringup-") and name.endswith(".kext")]
    if len(bringups) != 1:
        raise SystemExit("manifest %s has %d PhxBringup controls, expected exactly one" %
                         (path, len(bringups)))
    return validate_expected(accel, bringups[0])


def parse_loaded_identities(text, expected):
    found = {}
    for line in text.splitlines():
        match = IDENTITY_RE.search(line)
        if not match:
            continue
        ident, version, uuid = match.group(1), match.group(2).strip(), match.group(3).upper()
        if ident in found:
            raise IdentityError("%s appears more than once in the loaded kext listing" % ident)
        found[ident] = (version, uuid)
    for ident, want_uuid in expected.items():
        if ident not in found:
            raise IdentityError("%s is not loaded" % ident)
        version, uuid = found[ident]
        if uuid != want_uuid:
            raise IdentityError("%s UUID %s does not match expected %s" % (ident, uuid, want_uuid))
    return tuple("%s (%s) %s" % (ident, found[ident][0], found[ident][1])
                 for ident in (ACCEL_ID, BRINGUP_ID))


def read_loaded_identities(expected):
    try:
        result = subprocess.run(["kextstat", "-l"], check=False, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except OSError as exc:
        raise IdentityError("kextstat -l could not run: %s" % exc)
    if result.returncode != 0:
        raise IdentityError("kextstat -l failed (exit %d): %s" %
                            (result.returncode, (result.stderr or "").strip() or "no output"))
    if not result.stdout.strip():
        raise IdentityError("kextstat -l returned an empty listing")
    return parse_loaded_identities(result.stdout, expected)


def require_disable(s, expect_request=None, require_gate_off=False):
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
    if expect_request is not None and s["request"] != expect_request:
        problems.append("request=%d (expected %d)" % (s["request"], expect_request))
    if require_gate_off and s["gate_off"] != 1:
        problems.append("gate_off=%d (the proof was not observed with debug.phxfb_zerocopy=0)"
                        % s["gate_off"])
    return problems


def print_snapshot(s, as_json=False):
    if as_json:
        print(json.dumps(s, sort_keys=True))
        return
    print("request=%d generation=%d state=%s source=%s" %
          (s["request"], s["generation"], s["state_name"], s["source_name"]))
    print("reason=%s outcome=%s observed=%d proven_latch=%d terminal=%d gate_off=%d" %
          (s["reason_name"], s["outcome_name"], s["observed"], s["proven_latch"],
           s["terminal"], s["gate_off"]))
    print("vmid=%d addr_match=%d teardown=%d flags=0x%x epoch=%d" %
          (s["vmid"], s["addr_match"], s["teardown"], s["flags"], s["epoch"]))


def counter_snapshot():
    values = {
        "copy": read_sysctl_int(COPY_OID),
        "copy_us": read_sysctl_int(COPY_US_OID),
        "flips": read_sysctl_int(FLIP_OID),
        "presented": read_sysctl_int(PRESENTED_OID),
    }
    for oid in HEAD_OK_OIDS:
        values[oid] = read_sysctl_int(oid)
    for name, value in values.items():
        if value < 0:
            raise SystemExit("copy-window counter %s is negative (%d)" % (name, value))
    return values


def copy_window(seconds, expect_request, expected):
    if not expected:
        raise SystemExit("refusing the copy window: exact expected loaded identities are required "
                         "(pass --expect-manifest or --expect-accel-uuid/--expect-bringup-uuid)")

    # Start boundary: the coherent explicit proof, the exact loaded pair and
    # the gate scalar all have to agree before any workload is sampled.
    start = read_snapshot()
    problems = require_disable(start, expect_request, require_gate_off=True)
    if problems:
        raise SystemExit("refusing the copy window: " + "; ".join(problems))
    gate_start = read_sysctl_int(GATE_OID)
    if gate_start != 0:
        raise SystemExit("refusing the copy window: debug.phxfb_zerocopy=%d, need 0" % gate_start)
    try:
        identities_start = read_loaded_identities(expected)
    except IdentityError as exc:
        raise SystemExit("refusing the copy window: " + str(exc))
    base = counter_snapshot()

    time.sleep(seconds)

    # Final counter and identity reads happen BEFORE the end proof.  Any
    # invalidation, re-enable, stop or newer request during those reads is
    # caught by the end snapshot instead of accepting the stale start proof.
    now = counter_snapshot()
    try:
        identities_end = read_loaded_identities(expected)
    except IdentityError as exc:
        raise SystemExit("copy-present window FAILED: " + str(exc))
    gate_end = read_sysctl_int(GATE_OID)
    end = read_snapshot()

    problems = require_disable(end, expect_request, require_gate_off=True)
    if end["request"] != start["request"]:
        problems.append("request changed during the window (%d -> %d)" %
                        (start["request"], end["request"]))
    if end["generation"] != start["generation"]:
        problems.append("generation changed during the window (%d -> %d)" %
                        (start["generation"], end["generation"]))
    if identities_end != identities_start:
        problems.append("loaded kext identity changed during the window")
    if gate_end != 0:
        problems.append("debug.phxfb_zerocopy=%d at the end, need 0" % gate_end)

    names = ("copy", "copy_us", "flips", "presented") + tuple(HEAD_OK_OIDS)
    for name in names:
        if now[name] < base[name]:
            problems.append("%s moved backwards (%d -> %d)" % (name, base[name], now[name]))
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

    print("window %.1fs request=%d generation=%d gate=0->0" %
          (seconds, start["request"], start["generation"]))
    print("copy_h0 +%d, copy_h0_us_sum +%d us, flips +%d, presented +%d" %
          (delta_copy, delta_us, delta_flips, delta_presented))
    print("other heads: " + ", ".join("%s +%d" % (oid.rsplit("_", 1)[-1], d)
                                      for oid, d in other_heads.items()))
    print("identities: " + " | ".join(identities_start))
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
    parser.add_argument("--expect-manifest", metavar="PATH",
                        help="with --window, read the exact candidate and packaged PhxBringup UUIDs")
    parser.add_argument("--expect-accel-uuid", metavar="UUID",
                        help="with --window, the exact loaded com.luuumi.PhxAccel UUID")
    parser.add_argument("--expect-bringup-uuid", metavar="UUID",
                        help="with --window, the exact loaded org.drip.PhxBringup UUID")
    args = parser.parse_args()

    if args.window is not None:
        if args.payload_hex:
            parser.error("--window reads the live sysctl; drop --payload-hex")
        if args.window <= 0:
            parser.error("--window must be positive")
        if args.expect_manifest and (args.expect_accel_uuid or args.expect_bringup_uuid):
            parser.error("use --expect-manifest or the two UUID options, not both")
        if args.expect_manifest:
            expected = expected_from_manifest(args.expect_manifest)
        else:
            expected = validate_expected(args.expect_accel_uuid, args.expect_bringup_uuid)
        copy_window(args.window, args.expect_request, expected)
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
        problems = require_disable(s, require_gate_off=True)
        if problems:
            raise SystemExit("disable proof FAILED: " + "; ".join(problems))
        print("disable proof OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
