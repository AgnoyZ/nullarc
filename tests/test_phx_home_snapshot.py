#!/usr/bin/env python3
"""Deterministic host drills for tools/phx_home_snapshot.py.

No sysctl, kextstat, GPU, MMIO or privileged operation runs here: every
boundary is a scripted payload, counter, identity listing or failing
subprocess result.  The copy window must reject a stale request that was
invalidated during the end counter/identity reads, and it must require exact
loaded Accel/Bringup UUIDs rather than accepting an empty or partial listing.
"""
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import phx_home_snapshot as snap  # noqa: E402

ACCEL_UUID = "F0192E61-008C-380D-A220-B7C25391B11B"
BRINGUP_UUID = "74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1"
EXPECTED = {snap.ACCEL_ID: ACCEL_UUID, snap.BRINGUP_ID: BRINGUP_UUID}
IDENTITIES = (
    "com.luuumi.PhxAccel (0.3) " + ACCEL_UUID,
    "org.drip.PhxBringup (1.0.0) " + BRINGUP_UUID,
)


def payload(request=5, generation=7, state=2, source=1, epoch=9, reason=0,
            outcome=6, flags=(1 << 2) | (1 << 12), vmid=0, teardown=3,
            observed=1, proven=1, terminal=1):
    header = struct.pack("<qqIIII", request, generation, state, source, 0, 0)
    home = struct.pack("<qIIIIIIIII", epoch, reason, outcome, flags, vmid, teardown,
                       observed, proven, terminal, 0)
    return (header + home).ljust(80, b"\0")


def decoded(**kwargs):
    return snap.decode(payload(**kwargs))


def kextstat_text(accel_uuid=ACCEL_UUID, bringup_uuid=BRINGUP_UUID,
                  accel=True, bringup=True):
    lines = ["Executing: /usr/bin/kmutil showloaded --list-only",
             "No variant specified, falling back to release"]
    if bringup:
        lines.append("   95    0 0xffffff8004295000 0x2c000 0x2c000    "
                     "org.drip.PhxBringup (1.0.0) %s <19 9>" % bringup_uuid)
    if accel:
        lines.append("  120    0 0xffffff80042c1000 0x12000 0x12000    "
                     "com.luuumi.PhxAccel (0.3) %s <1>" % accel_uuid)
    return "\n".join(lines) + "\n"


class Result:
    def __init__(self, returncode=0, stdout="", stderr=""):
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr


def counters(copy=10, copy_us=1000, flips=3, presented=2, heads=7):
    values = {snap.COPY_OID: copy, snap.COPY_US_OID: copy_us,
              snap.FLIP_OID: flips, snap.PRESENTED_OID: presented}
    for oid in snap.HEAD_OK_OIDS:
        values[oid] = heads
    return values


def run_window(*, snapshots, base=None, after=None, gate=(0, 0),
               identity_results=None, expect_request=5, expected=EXPECTED):
    """Patch every live read and call copy_window.  Return the call order."""
    base = counters() if base is None else base
    after = counters(copy=15, copy_us=1400) if after is None else after
    queues = {oid: [base[oid], after[oid]] for oid in base}
    queues[snap.GATE_OID] = list(gate)
    pending_snapshots = list(snapshots)
    pending_identities = list(identity_results if identity_results is not None
                              else [IDENTITIES, IDENTITIES])
    events = []

    def read_int(name):
        events.append("counter:" + name)
        queue = queues[name]
        return queue.pop(0) if len(queue) > 1 else queue[0]

    def read_snapshot():
        events.append("snapshot")
        return pending_snapshots.pop(0)

    def read_identities(_expected):
        events.append("identity")
        result = pending_identities.pop(0)
        if isinstance(result, Exception):
            raise result
        return result

    with mock.patch.object(snap, "read_sysctl_int", side_effect=read_int), \
         mock.patch.object(snap, "read_snapshot", side_effect=read_snapshot), \
         mock.patch.object(snap, "read_loaded_identities", side_effect=read_identities), \
         mock.patch.object(snap.time, "sleep", return_value=None), \
         mock.patch("builtins.print", return_value=None):
        snap.copy_window(2.0, expect_request, expected)
    return events


class LoadedIdentityTests(unittest.TestCase):
    def identities(self, text, returncode=0, stderr=""):
        with mock.patch.object(snap.subprocess, "run",
                               return_value=Result(returncode, text, stderr)):
            return snap.read_loaded_identities(EXPECTED)

    def test_exact_pair_accepted(self):
        self.assertEqual(self.identities(kextstat_text()), IDENTITIES)

    def test_empty_listing_rejected(self):
        with self.assertRaisesRegex(snap.IdentityError, "empty listing"):
            self.identities("")

    def test_only_headers_rejected(self):
        with self.assertRaisesRegex(snap.IdentityError, "PhxAccel is not loaded"):
            self.identities("Executing: kmutil\nNo variant specified\n")

    def test_partial_pair_rejected(self):
        with self.assertRaisesRegex(snap.IdentityError, "PhxBringup is not loaded"):
            self.identities(kextstat_text(bringup=False))
        with self.assertRaisesRegex(snap.IdentityError, "PhxAccel is not loaded"):
            self.identities(kextstat_text(accel=False))

    def test_unexpected_uuid_rejected(self):
        wrong = "00000000-1111-2222-3333-444444444444"
        with self.assertRaisesRegex(snap.IdentityError, "does not match expected"):
            self.identities(kextstat_text(accel_uuid=wrong))
        with self.assertRaisesRegex(snap.IdentityError, "does not match expected"):
            self.identities(kextstat_text(bringup_uuid=wrong))

    def test_failed_invocation_rejected(self):
        with self.assertRaisesRegex(snap.IdentityError, "kextstat -l failed"):
            self.identities("", returncode=1, stderr="kmutil: boom")

    def test_missing_kextstat_rejected(self):
        with mock.patch.object(snap.subprocess, "run",
                               side_effect=FileNotFoundError("kextstat")):
            with self.assertRaisesRegex(snap.IdentityError, "could not run"):
                snap.read_loaded_identities(EXPECTED)

    def test_missing_sysctl_rejected(self):
        with mock.patch.object(snap.subprocess, "run",
                               side_effect=FileNotFoundError("sysctl")):
            with self.assertRaisesRegex(SystemExit, "could not run"):
                snap.read_sysctl_int("debug.example")

    def test_duplicate_identifier_rejected(self):
        text = kextstat_text() + "  121 0 0 0 0 com.luuumi.PhxAccel (0.3) %s <1>\n" % ACCEL_UUID
        with self.assertRaisesRegex(snap.IdentityError, "more than once"):
            self.identities(text)

    def test_expected_identity_validation(self):
        self.assertEqual(snap.validate_expected(ACCEL_UUID.lower(), BRINGUP_UUID.lower()),
                         EXPECTED)
        with self.assertRaises(SystemExit):
            snap.validate_expected("", BRINGUP_UUID)
        with self.assertRaises(SystemExit):
            snap.validate_expected("not-a-uuid", BRINGUP_UUID)


class ManifestExpectedTests(unittest.TestCase):
    def write(self, manifest):
        directory = tempfile.TemporaryDirectory(prefix="phx-home-snapshot-")
        self.addCleanup(directory.cleanup)
        path = Path(directory.name) / "manifest.json"
        path.write_text(json.dumps(manifest))
        return path

    def test_manifest_pair(self):
        path = self.write({
            "candidate": {"uuid": ACCEL_UUID},
            "controls": {"PhxBringup-6fe41923.kext": {"uuid": BRINGUP_UUID}},
        })
        self.assertEqual(snap.expected_from_manifest(path), EXPECTED)

    def test_manifest_without_bringup_rejected(self):
        path = self.write({"candidate": {"uuid": ACCEL_UUID}, "controls": {}})
        with self.assertRaisesRegex(SystemExit, "PhxBringup controls"):
            snap.expected_from_manifest(path)

    def test_manifest_with_two_bringups_rejected(self):
        path = self.write({
            "candidate": {"uuid": ACCEL_UUID},
            "controls": {"PhxBringup-a.kext": {"uuid": BRINGUP_UUID},
                         "PhxBringup-b.kext": {"uuid": BRINGUP_UUID}},
        })
        with self.assertRaisesRegex(SystemExit, "PhxBringup controls"):
            snap.expected_from_manifest(path)


class CopyWindowTests(unittest.TestCase):
    def test_valid_window_fences_on_the_last_snapshot(self):
        events = run_window(snapshots=[decoded(), decoded()])
        self.assertEqual(events[-1], "snapshot")
        self.assertIn("identity", events)
        self.assertLess(events.index("counter:" + snap.COPY_OID), len(events) - 1)

    def test_no_expected_identities_refused_before_any_read(self):
        with self.assertRaisesRegex(SystemExit, "expected loaded identities"):
            snap.copy_window(2.0, 5, None)

    def test_invalidation_during_end_reads_rejected(self):
        # The start proof is valid; an invalidation (sleep/wake, stop or a
        # newer write) lands before the end snapshot, after the counters and
        # identities were read.  The stale start request must not be accepted.
        stale_after = decoded(request=0, generation=8, state=0, source=0,
                              reason=0, outcome=0, flags=0, vmid=0xFFFFFFFF,
                              teardown=0, observed=0, proven=0, terminal=0)
        with self.assertRaisesRegex(SystemExit, "copy-present window FAILED"):
            run_window(snapshots=[decoded(), stale_after])

    def test_newer_request_rejected(self):
        with self.assertRaisesRegex(SystemExit, "request changed"):
            run_window(snapshots=[decoded(), decoded(request=6, generation=8)])

    def test_generation_change_rejected(self):
        with self.assertRaisesRegex(SystemExit, "generation changed"):
            run_window(snapshots=[decoded(), decoded(generation=8)])

    def test_expect_request_mismatch_rejected(self):
        with self.assertRaisesRegex(SystemExit, "expected 5"):
            run_window(snapshots=[decoded(request=6), decoded(request=6)])

    def test_gate_on_at_start_rejected(self):
        with self.assertRaisesRegex(SystemExit, "need 0"):
            run_window(snapshots=[decoded(), decoded()], gate=(1, 0))

    def test_gate_on_at_end_rejected(self):
        with self.assertRaisesRegex(SystemExit, "at the end"):
            run_window(snapshots=[decoded(), decoded()], gate=(0, 1))

    def test_gate_off_flag_required(self):
        flags = (1 << 2)  # address match, no gate-off bit
        with self.assertRaisesRegex(SystemExit, "gate_off=0"):
            run_window(snapshots=[decoded(flags=flags), decoded(flags=flags)])

    def test_identity_error_at_end_rejected(self):
        boom = snap.IdentityError("org.drip.PhxBringup is not loaded")
        with self.assertRaisesRegex(SystemExit, "PhxBringup is not loaded"):
            run_window(snapshots=[decoded(), decoded()],
                       identity_results=[IDENTITIES, boom])

    def test_identity_change_rejected(self):
        changed = (IDENTITIES[0], "org.drip.PhxBringup (1.0.0) 00000000-0000-0000-0000-000000000000")
        with self.assertRaisesRegex(SystemExit, "identity changed"):
            run_window(snapshots=[decoded(), decoded()],
                       identity_results=[IDENTITIES, changed])

    def test_no_copy_delta_rejected(self):
        with self.assertRaisesRegex(SystemExit, "copies did not rise"):
            run_window(snapshots=[decoded(), decoded()],
                       after=counters(copy=10, copy_us=1000))

    def test_zero_us_delta_rejected(self):
        with self.assertRaisesRegex(SystemExit, "copy time did not rise"):
            run_window(snapshots=[decoded(), decoded()],
                       after=counters(copy=15, copy_us=1000))

    def test_flip_or_presented_growth_rejected(self):
        with self.assertRaisesRegex(SystemExit, "flips rose"):
            run_window(snapshots=[decoded(), decoded()],
                       after=counters(copy=15, copy_us=1400, flips=4))
        with self.assertRaisesRegex(SystemExit, "presented rose"):
            run_window(snapshots=[decoded(), decoded()],
                       after=counters(copy=15, copy_us=1400, presented=3))

    def test_other_head_activity_rejected(self):
        after = counters(copy=15, copy_us=1400)
        after[snap.HEAD_OK_OIDS[2]] = 8
        with self.assertRaisesRegex(SystemExit, "quiet head 0"):
            run_window(snapshots=[decoded(), decoded()], after=after)

    def test_counter_moved_backwards_rejected(self):
        after = counters(copy=15, copy_us=1400)
        after[snap.PRESENTED_OID] = 1
        with self.assertRaisesRegex(SystemExit, "moved backwards"):
            run_window(snapshots=[decoded(), decoded()], after=after)

    def test_require_disable_rejects_incomplete_teardown(self):
        problems = snap.require_disable(decoded(teardown=1), require_gate_off=True)
        self.assertTrue(any("teardown=1" in p for p in problems))


if __name__ == "__main__":
    unittest.main()
