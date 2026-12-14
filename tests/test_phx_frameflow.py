#!/usr/bin/env python3
"""Regression tests for the stage-2 frame-flow verdict and the refusal-attribution diagnostic.

Every case here is a counterexample that the frozen e856 runbook could not reject, or could reject for the wrong
reason.  The tests call the real CLIs (same argument shape as the runbook) and never touch a live gate, driver,
screenshot or process.

Covered:
  * real producer format `PHX-ANIM start ...` is understood (the old parser looked for `start=`, so it reported a
    missing workload start even when the workload had run);
  * two frames from pids 22/33 with the same frame number and the same x are rejected (a mixed lifetime is not
    flow), and an otherwise-positive counter set cannot rescue them;
  * an e856 A-segment WS verdict (seq 63971) cannot authorize a B window, and a foreign WS pid is rejected;
  * the e856 original B snapshot is rejected because it cannot supply empty/copy_skip/fail;
  * static frames, an edge-only receipt, a stale start marker and a missing VBL increment are each rejected with
    their own verdict;
  * a copy window and a stable window both require real completion (no-progress is distinct from no-submit);
  * capacity: `live=0` without `livecap=1` is UNKNOWN (rc 3 with --require-known), whether it is the original e856
    line or the same line with a synthetic live=0 inserted; only a real LIVEDIAG grant makes liveness KNOWN.
"""
import ctypes
import json
import os
import re
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FRAMEFLOW = ROOT / "tools" / "stage2_frameflow" / "phx_frameflow.py"
CAPDIAG = ROOT / "tools" / "stage2_frameflow" / "phx_capacity_diag.py"
RUNBOOK = (ROOT / "build/p0-a2-next-qualification/userspace-package/runbook/trial_plan.sh")
# The environment the frozen trial is launched from: Apple /usr/bin/python3 (3.9.6), not the MacPorts 3.12.
MINIMAL_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"

REQ = [
    "nvaccel_iop_ok_h0", "nvaccel_iop_copy_h0", "nvaccel_iop_copy_h0_us_sum", "nvaccel_iop_flips",
    "nvaccel_iop_src_surf", "nvaccel_iop_empty", "nvaccel_iop_copy_skip", "nvaccel_iop_fail",
    "phxfb_zc_presented", "phxfb_zc_lease_acquired", "phxfb_zc_flips", "phxfb_zc_fallbacks", "phxfb_vbl_n",
]


class Fixture:
    def __init__(self, d: Path):
        self.d = d
        self.base = dict.fromkeys(REQ, 0)
        self.base["phxfb_vbl_n"] = 100
        (d / "windows.txt").write_text("name=W begin_ns=1000 end_ns=2000\n")
        (d / "windows-wall.txt").write_text("name=W since=10.000000 until=12.000000\n")
        self.snap("before.txt")
        self.ws("ws-W.txt", 204, "W", "10.000000", "12.000000")
        self.ws("ws-A.txt", 204, "A", "9.000000", "9.900000")
        self.ws("ws-pid.txt", 999, "W", "10.000000", "12.000000")
        self.ws("ws-no.txt", 204, "W", "10.000000", "12.000000", proven=False)
        self.receipt("anim-pos.txt", [
            "PHX-ANIM start mono_ns=900 pid=22 fps=30.0",
            "PHX-FRAME frame=1 mono_ns=1100 x=10 pid=22",
            "PHX-FRAME frame=2 mono_ns=1500 x=100 pid=22",
            "PHX-FRAME frame=3 mono_ns=1900 x=200 pid=22",
            "PHX-ANIM end frames=3 mono_ns=2050 pid=22",
        ])
        self.receipt("anim-mixed.txt", [
            "PHX-ANIM start mono_ns=900 pid=22 fps=30.0",
            "PHX-FRAME frame=1 mono_ns=1100 x=10 pid=22",
            "PHX-FRAME frame=1 mono_ns=1500 x=10 pid=33",
        ])
        self.receipt("anim-static.txt", [
            "PHX-ANIM start mono_ns=900 pid=22 fps=30.0",
            "PHX-FRAME frame=1 mono_ns=1100 x=10 pid=22",
            "PHX-FRAME frame=2 mono_ns=1500 x=10 pid=22",
        ])
        self.receipt("anim-edge.txt", [
            "PHX-ANIM start mono_ns=900 pid=22 fps=30.0",
            "PHX-FRAME frame=1 mono_ns=1010 x=10 pid=22",
        ])
        self.receipt("anim-stale.txt", [
            "PHX-ANIM start mono_ns=1500 pid=22 fps=30.0",
            "PHX-FRAME frame=1 mono_ns=1600 x=10 pid=22",
            "PHX-FRAME frame=2 mono_ns=1900 x=200 pid=22",
        ])

    def snap(self, name, **over):
        v = dict(self.base)
        v.update(over)
        lines = ["[%s epoch=10.000000 mono_begin_ns=500]" % name]
        lines += ["%s=%d" % (k, v[k]) for k in REQ if k in v]
        lines.append("[anchor-end epoch=12.000000 mono_end_ns=900]")
        (self.d / name).write_text("\n".join(lines) + "\n")

    def ws(self, name, pid, window, since, until, proven=True, seqs="63971,63972"):
        (self.d / name).write_text(
            "WS_VERDICT pid=%s window=%s since=%s until=%s\n"
            "VERDICT proven=%d seqs=%s reason=\"x\"\n" % (pid, window, since, until, 1 if proven else 0, seqs))

    def receipt(self, name, lines):
        (self.d / name).write_text("\n".join(lines) + "\n")

    def run(self, *, mode="stable", after="after-pos.txt", receipt="anim-pos.txt", ws="ws-W.txt", expect_pid=204,
            extra=()):
        cmd = [str(FRAMEFLOW), "--mode", mode, "--window", "W",
               "--windows", str(self.d / "windows.txt"),
               "--windows-wall", str(self.d / "windows-wall.txt"),
               "--before", str(self.d / "before.txt"), "--after", str(self.d / after),
               "--receipt", str(self.d / receipt)]
        if ws:
            cmd += ["--ws-verdict", str(self.d / ws), "--expect-ws-pid", str(expect_pid)]
        cmd += list(extra)
        return subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


POS = dict(nvaccel_iop_ok_h0=3, nvaccel_iop_flips=3, nvaccel_iop_src_surf=3, phxfb_zc_presented=3,
           phxfb_zc_lease_acquired=3, phxfb_zc_flips=3, phxfb_vbl_n=606)


class FrameFlowTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))
        self.f.snap("after-pos.txt", **POS)
        self.f.snap("after-copy.txt", nvaccel_iop_copy_h0=5, nvaccel_iop_copy_h0_us_sum=50, phxfb_vbl_n=606)
        self.f.snap("after-noprog.txt", nvaccel_iop_empty=2, nvaccel_iop_copy_skip=1, phxfb_vbl_n=606)
        self.f.snap("after-novbl.txt", **{**POS, "phxfb_vbl_n": 100})
        # e856's original snapshot has no empty/copy_skip/fail.
        lines = [l for l in (self.f.d / "after-pos.txt").read_text().splitlines()
                 if not l.startswith(("nvaccel_iop_empty=", "nvaccel_iop_copy_skip=", "nvaccel_iop_fail="))]
        (self.f.d / "after-e856.txt").write_text("\n".join(lines) + "\n")

    def tearDown(self):
        self.tmp.cleanup()

    def test_real_start_and_changing_frames_prove_stable(self):
        r = self.f.run()
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("verdict=proven", r.stdout)
        self.assertIn("frames=3", r.stdout)

    def test_mixed_pid_same_frame_same_x_is_rejected(self):
        r = self.f.run(receipt="anim-mixed.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("missing=mixed-pid", r.stdout)

    def test_a_segment_ws_verdict_cannot_authorize_b(self):
        r = self.f.run(ws="ws-A.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("ws=foreign-window", r.stdout)

    def test_foreign_ws_pid_is_rejected(self):
        r = self.f.run(ws="ws-pid.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("ws=foreign-pid", r.stdout)

    def test_not_proven_ws_verdict_is_rejected(self):
        r = self.f.run(ws="ws-no.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("ws=not-proven", r.stdout)

    def test_e856_missing_taxonomy_is_insufficient(self):
        r = self.f.run(after="after-e856.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("missing=nvaccel_iop_empty,nvaccel_iop_copy_skip", r.stdout)

    def test_static_frames_rejected(self):
        r = self.f.run(receipt="anim-static.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("verdict=static-frames", r.stdout)

    def test_edge_only_receipt_is_a_coverage_gap(self):
        r = self.f.run(receipt="anim-edge.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("missing=frame-gap", r.stdout)

    def test_stale_start_rejected(self):
        r = self.f.run(receipt="anim-stale.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("missing=stale-receipt", r.stdout)

    def test_no_vbl_increment_is_insufficient(self):
        r = self.f.run(after="after-novbl.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("missing=vbl", r.stdout)

    def test_no_progress_is_no_completion_not_zero(self):
        r = self.f.run(after="after-noprog.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("verdict=no-completion", r.stdout)
        self.assertIn("empty=2 skip=1", r.stdout)

    def test_copy_window_proves_and_rejects_direct_scan(self):
        r = self.f.run(mode="copy", after="after-copy.txt")
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("copy_h0=5", r.stdout)
        bad = self.f.run(mode="copy", after="after-pos.txt")
        self.assertEqual(bad.returncode, 1, bad.stdout)
        self.assertIn("verdict=wrong-path", bad.stdout)
        self.assertIn("missing=copy_h0", bad.stdout)

    def test_stable_window_rejects_copy(self):
        r = self.f.run(after="after-copy.txt")
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("verdict=copy-not-free", r.stdout)


class CapacityTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def check(self, line, want_rc, want):
        p = self.d / "log.txt"
        p.write_text(line + "\n")
        r = subprocess.run([str(CAPDIAG), "--require-known", str(p)], text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(r.returncode, want_rc, r.stdout)
        for w in want:
            self.assertIn(w, r.stdout)

    def test_original_e856_refusal_is_unknown(self):
        self.check("phx surf-evidence: pid=204 op=export-refused surface=170 plane=0 result=-1 status=2 "
                   "reason=1 used=64 cap=64 conn=51459 epoch=6", 3, ["live=unknown", "liveness=unknown"])

    def test_synthetic_live_zero_without_livecap_is_unknown(self):
        # The coordinator's counterexample: same e856 line, with live=0 inserted in the new plugin's print
        # position but no LIVEDIAG grant.  This must NOT become known/backlog=64.
        self.check("phx surf-evidence: pid=204 op=export-refused surface=170 plane=0 result=-1 status=2 "
                   "reason=1 used=64 live=0 cap=64 conn=51459 epoch=6", 3,
                   ["live=unknown", "liveness=unknown"])

    def test_livecap_grants_known_even_when_live_is_zero(self):
        self.check("phx surf-evidence: pid=204 op=export-refused surface=170 plane=0 result=-1 status=2 "
                   "reason=1 used=64 live=0 livecap=1 cap=64 conn=51459 epoch=6", 0,
                   ["provider=new", "liveness=known", "backlog=64"])

    def test_livecap_with_live_12_reports_backlog_52(self):
        self.check("phx surf-evidence: pid=204 op=export-refused surface=170 plane=0 result=-1 status=2 "
                   "reason=1 used=64 live=12 livecap=1 cap=64 conn=51459 epoch=6", 0,
                   ["backlog=52", "min_live=12"])

    def test_no_livecap_even_with_live_is_unknown(self):
        self.check("phx surf-evidence: pid=204 op=export-refused surface=170 plane=0 result=-1 status=2 "
                   "reason=1 used=64 live=12 cap=64 conn=51459 epoch=6", 3, ["live=unknown"])


class MonotonicDomainTests(unittest.TestCase):
    """The runbook's window anchors must be system CLOCK_MONOTONIC whatever python3 PATH resolves.

    The frozen trial is launched from an environment whose PATH contains only /usr/bin:/bin:/usr/sbin:/sbin.
    Apple's /usr/bin/python3 (3.9.6) reports time.monotonic_ns() as nanoseconds since interpreter start
    (~milliseconds), which ws_anim_scaled's clock_gettime(CLOCK_MONOTONIC) receipt cannot be compared with;
    phx_frameflow then reports stale-receipt. These cases extract the SHIPPED mono_ns/anchor functions and run
    them under the minimal PATH, checking the values against libc clock_gettime(6) -- not against
    time.monotonic_ns, which is the very call being removed.
    """

    @staticmethod
    def _function(text, name):
        m = re.search(r"^%s\(\)\s*\{" % re.escape(name), text, re.MULTILINE)
        if not m:
            raise AssertionError("runbook lost the %s function" % name)
        end = text.index("\n}\n", m.start()) + len("\n}\n")
        return text[m.start():end]

    @staticmethod
    def _libc_mono_ns():
        class TS(ctypes.Structure):
            _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]
        libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
        ts = TS()
        if libc.clock_gettime(6, ctypes.byref(ts)) != 0:
            raise AssertionError("clock_gettime(CLOCK_MONOTONIC) failed")
        return ts.tv_sec * 1_000_000_000 + ts.tv_nsec

    def test_shipped_anchors_use_libsystem_clock_gettime(self):
        text = RUNBOOK.read_text()
        for name in ("mono_ns", "anchor"):
            body = self._function(text, name)
            self.assertNotIn("time.monotonic", body,
                             "%s must not use the PATH-dependent time.monotonic_ns domain" % name)
            self.assertIn("libSystem.B.dylib", body, "%s must read Darwin libSystem" % name)
            self.assertIn("clock_gettime(6", body, "%s must call clock_gettime(CLOCK_MONOTONIC)" % name)

    def test_anchors_are_in_the_system_monotonic_domain_under_minimal_path(self):
        text = RUNBOOK.read_text()
        script = "#!/bin/bash\nset -euo pipefail\n"
        script += self._function(text, "mono_ns") + "\n"
        script += self._function(text, "anchor") + "\n"
        script += "mono_ns\nanchor\n"
        with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False) as f:
            f.write(script)
            path = f.name
        try:
            # /usr/bin/python3 (3.9.6) is selected by the minimal PATH; the prefixed PATH also exercises
            # /opt/local/bin/python3 (3.12) when it is installed. Both must be the same kernel clock domain.
            for search in (MINIMAL_PATH, "/opt/local/bin:" + MINIMAL_PATH):
                with self.subTest(path=search):
                    before = self._libc_mono_ns()
                    r = subprocess.run(["bash", path], text=True, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, env={**os.environ, "PATH": search},
                                       timeout=30)
                    after = self._libc_mono_ns()
                    self.assertEqual(r.returncode, 0, r.stdout)
                    mono = int(r.stdout.split()[0])
                    m = re.search(r"mono_ns=(\d+)", r.stdout)
                    epoch = re.search(r"epoch=([0-9]+\.?[0-9]*)", r.stdout)
                    self.assertIsNotNone(m, r.stdout)
                    self.assertIsNotNone(epoch, r.stdout)
                    anchor_mono = int(m.group(1))
                    # A process-relative clock is ~milliseconds; the system CLOCK_MONOTONIC is since boot.
                    self.assertGreater(mono, 1_000_000_000, "mono_ns is not the system CLOCK_MONOTONIC")
                    self.assertGreater(anchor_mono, 1_000_000_000, "anchor mono_ns is process-relative")
                    # Both readings must agree with the same libc clock taken around the subprocess.
                    tolerance = 10_000_000_000  # 10 s covers interpreter startup and scheduling
                    self.assertLessEqual(abs(mono - before), tolerance)
                    self.assertLessEqual(abs(mono - after), tolerance)
                    self.assertLessEqual(abs(anchor_mono - mono), 5_000_000_000)
                    # The anchor's wall clock is a real epoch time (2017+), not a relative counter.
                    self.assertGreater(float(epoch.group(1)), 1_700_000_000)
        finally:
            os.unlink(path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
