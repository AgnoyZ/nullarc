#!/usr/bin/env python3
"""Offline regression for the A2 target preflight parser and the Stage-A ordering.

The p0-20261207T131819 live round refused with ``A2_TARGETS_MISSING ... rows=0`` although the
same stage.log held two display-sized ``published`` rows and 59 display composites.  Two defects:

  1. The timestamp regex required a ``+HHMM`` offset, but ``log stream --style compact`` writes
     offsetless records (``2026-12-07 21:35:32.763 Db WindowServer[204:7259] ...``), so every line
     was dropped and the count was 0.
  2. Liveness looked for ``outcome=composite`` in ``phx submit-evidence``.  That outcome does not
     exist (the enum is gpu-failed / no-dirty-records / no-share-target / many-share-targets /
     no-receipt / mismatched-receipt / surface-out-failed / publish-refused / published); the
     successful COMPOSITE is a ``phx surf-evidence`` ``op=composite ... result=0`` row.  The gate
     could therefore never be satisfied.

This test extracts the shipped ``PYA2`` program from BOTH frozen scripts (and asserts they are the
same source), runs it against real-format lines, and pins the Stage-A ordering: the baseline is
prepared with ``debug.phx_surfshare=0`` and the gate is opened only for the measured A2 window.

No live command is run: no gate, kext, IOSurface, WindowServer, sysctl or log stream is touched.
Exit 0 on success, 1 on failure, 2 when the frozen package is unavailable.
"""
import datetime
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNBOOK = ROOT / "build/p0-a2-next-qualification/userspace-package/runbook/trial_plan.sh"
DISPLAY_ONCE = ROOT / "build/p0-a2-next-qualification/staged/display_once.sh"
REAL_LOG = Path("/Users/zhazhatao/phx-live-evidence/p0-20261207T131819/display-trial/a2bc/stage.log")

# Verbatim records from p0-20261207T131819/display-trial/a2bc/stage.log.  The first two are offsetless
# (log stream --style compact); the parser must read them, not return rows=0.
REAL_COMPACT_LINES = [
    "2026-12-07 21:35:32.763 Db WindowServer[204:7259] [com.phx.PhxBringup:surface-submit] phx "
    "submit-evidence: pid=204 outcome=no-share-target n=27026 dirty=1 targets=0 target_surface=0 "
    "target_plane=0 target_gen=0 receipt_surface=0 receipt_plane=0 receipt_gen=0 conn=0 epoch=0 seq=0 "
    "surface=4 _surf=1 _vramOn=0 _hostOn=1 _plane=0 _ssGeneration=0",
    "2026-12-07 21:35:34.530 Db WindowServer[204:3e7] [com.phx.PhxBringup:surface-share] phx "
    "surf-evidence: pid=204 op=export surface=4 plane=0 fmt=1 2560x1600 pitch=10240 len=16384000 bo=112 "
    "conn=70659 epoch=6",
    "2026-12-07 21:35:34.626 Db WindowServer[204:715a] [com.phx.PhxBringup:surface-submit] phx "
    "submit-evidence: pid=204 outcome=published n=1 dirty=1 targets=1 target_surface=4 target_plane=0 "
    "target_gen=1 receipt_surface=4 receipt_plane=0 receipt_gen=1 conn=70659 epoch=6 seq=65076 surface=4 "
    "_surf=1 _vramOn=0 _hostOn=1 _plane=0 _ssGeneration=1",
    "2026-12-07 21:35:34.626 Db WindowServer[204:715a] [com.phx.PhxBringup:surface-share] phx "
    "surf-evidence: pid=204 op=composite surface=4 plane=0 seq=65076 result=0 state=3 status=0 conn=70659 "
    "epoch=6",
    "2026-12-07 21:35:34.626 Db WindowServer[204:715a] [com.phx.PhxBringup:surface-share] phx "
    "surf-evidence: pid=204 op=composite surface=4 plane=0 seq=65076 result=-2 state=0 status=9 conn=70659 "
    "epoch=6",
]

OLD_STAMP = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)([+-]\d{4})\s")
NEW_STAMP = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)([+-]\d{4})?\s")


def extract_pya2(path: Path) -> str:
    text = path.read_text()
    head = "<<'PYA2'\n"
    start = text.index(head) + len(head)
    end = text.index("\nPYA2", start)
    return text[start:end]


def ts(delta_seconds: float) -> str:
    when = datetime.datetime.now() - datetime.timedelta(seconds=delta_seconds)
    return when.strftime("%Y-%m-%d %H:%M:%S.") + ("%03d" % (when.microsecond // 1000))


def export(surface: int, w: int, h: int, delta: float) -> str:
    return (f"{ts(delta)} Db WindowServer[204:3e7] [com.phx.PhxBringup:surface-share] phx surf-evidence: "
            f"pid=204 op=export surface={surface} plane=0 fmt=1 {w}x{h} pitch=10240 len=16384000 bo=112 "
            f"conn=70659 epoch=6")


def published(surface: int, seq: int, delta: float) -> str:
    return (f"{ts(delta)} Db WindowServer[204:715a] [com.phx.PhxBringup:surface-submit] phx submit-evidence: "
            f"pid=204 outcome=published n=1 dirty=1 targets=1 target_surface={surface} target_plane=0 "
            f"target_gen=1 receipt_surface={surface} receipt_plane=0 receipt_gen=1 conn=70659 epoch=6 "
            f"seq={seq} surface={surface} _surf=1 _vramOn=0 _hostOn=1 _plane=0 _ssGeneration=1")


def composite(surface: int, seq: int, result: int, delta: float, status: int = 0) -> str:
    state = 3 if result == 0 else 0
    return (f"{ts(delta)} Db WindowServer[204:7259] [com.phx.PhxBringup:surface-share] phx surf-evidence: "
            f"pid=204 op=composite surface={surface} plane=0 seq={seq} result={result} state={state} "
            f"status={status} conn=70659 epoch=6")


class PreflightParse(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not RUNBOOK.is_file() or not DISPLAY_ONCE.is_file():
            raise unittest.SkipTest("p0-a2-next-qualification package is not present")
        cls.plan = extract_pya2(RUNBOOK)
        cls.once = extract_pya2(DISPLAY_ONCE)
        cls.tmp = tempfile.TemporaryDirectory()
        cls.prog = Path(cls.tmp.name) / "a2_target_preflight.py"
        cls.prog.write_text(cls.plan)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_preflight(self, lines, recent=2.0, display=15.0):
        log = Path(self.tmp.name) / "stage.log"
        log.write_text("\n".join(lines) + "\n")
        proc = subprocess.run([sys.executable, "-I", str(self.prog), str(log), "204",
                               str(recent), str(display)],
                              capture_output=True, text=True, timeout=30)
        return proc.returncode, proc.stdout + proc.stderr

    def test_both_scripts_embed_the_same_program(self):
        self.assertEqual(self.plan, self.once, "trial_plan.sh and display_once.sh diverged")

    def test_offsetless_compact_lines_parse(self):
        # The old regex dropped every compact line; the shipped one reads them.
        old = sum(1 for line in REAL_COMPACT_LINES if OLD_STAMP.match(line))
        new = sum(1 for line in REAL_COMPACT_LINES if NEW_STAMP.match(line))
        self.assertEqual(old, 0, "regression fixture no longer models the offsetless bug")
        self.assertEqual(new, len(REAL_COMPACT_LINES))

    def test_real_log_lines_reach_ok(self):
        # Verbatim p0-20261207T131819 lines: the display-sized published row and a successful
        # composite must be found even though the records carry no timezone offset.
        rc, out = self.run_preflight(REAL_COMPACT_LINES, recent=10 ** 9, display=10 ** 9)
        self.assertEqual(rc, 0, out)
        self.assertIn("A2_TARGETS_OK", out)
        self.assertIn("live=", out)
        self.assertNotIn("rows=0", out)

    def test_recent_chain_passes_with_surf_composite_liveness(self):
        # The published row is old enough to be outside the 2 s liveness window, but a successful
        # op=composite result=0 row is recent.  There is no outcome=composite anywhere.
        lines = [export(4, 2560, 1600, 30),
                 published(4, 65076, 3.0),
                 composite(4, 65076, 0, 0.5)]
        rc, out = self.run_preflight(lines)
        self.assertEqual(rc, 0, out)
        self.assertIn("A2_TARGETS_OK", out)
        self.assertIn("live=composite", out)
        self.assertNotIn("outcome=composite", out)

    def test_recent_published_row_alone_passes(self):
        lines = [export(4, 2560, 1600, 30), published(4, 65076, 0.5)]
        rc, out = self.run_preflight(lines)
        self.assertEqual(rc, 0, out)
        self.assertIn("live=published", out)

    def test_dead_path_is_stale_not_missing(self):
        # A display-sized row exists but nothing published/composited inside the recent window.
        lines = [export(4, 2560, 1600, 30),
                 published(4, 65076, 10.0),
                 composite(4, 65076, -2, 0.5, status=9)]
        rc, out = self.run_preflight(lines)
        self.assertEqual(rc, 1, out)
        self.assertIn("A2_TARGETS_STALE", out)
        self.assertNotIn("A2_TARGETS_MISSING", out)

    def test_menu_bar_target_is_not_display_sized(self):
        lines = [export(9, 138, 60, 5), published(9, 65076, 0.5)]
        rc, out = self.run_preflight(lines)
        self.assertEqual(rc, 1, out)
        self.assertIn("A2_TARGETS_MISSING", out)
        self.assertNotIn("rows=0", out)

    def test_offset_form_still_parses(self):
        offset = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S.") + \
            ("%03d" % (datetime.datetime.now().microsecond // 1000))
        line = (f"{offset}+0800 Db WindowServer[204:715a] [com.phx.PhxBringup:surface-submit] phx "
                f"submit-evidence: pid=204 outcome=published n=1 dirty=1 targets=1 target_surface=4 "
                f"target_plane=0 target_gen=1 receipt_surface=4 receipt_plane=0 receipt_gen=1 conn=70659 "
                f"epoch=6 seq=65076 surface=4 _surf=1 _vramOn=0 _hostOn=1 _plane=0 _ssGeneration=1")
        rc, out = self.run_preflight([export(4, 2560, 1600, 30), line])
        self.assertEqual(rc, 0, out)
        self.assertIn("A2_TARGETS_OK", out)


class StageOrdering(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not RUNBOOK.is_file():
            raise unittest.SkipTest("p0-a2-next-qualification package is not present")
        text = RUNBOOK.read_text()
        start = text.index("stage_a() {")
        end = text.index("\nstage_b() {", start)
        cls.stage = text[start:end]

    def idx(self, needle):
        return self.stage.index(needle)

    def test_baseline_runs_with_gate_closed(self):
        gate = self.idx("enable debug.phx_surfshare")
        self.assertLess(self.idx('require_gate debug.phx_surfshare 0'), gate)
        self.assertLess(self.idx('launch_still "${WORKLOAD_SECS:-300}"'), gate)
        self.assertLess(self.idx("nap 8"), gate)
        self.assertLess(self.idx('capture "$OUT/p1-panel.png"'), gate)
        self.assertLess(self.idx("nap 5"), gate)

    def test_window_starts_before_the_gate_and_preflight(self):
        snap = self.idx('snap "$OUT/p1-before.txt" a2-before')
        gate = self.idx("enable debug.phx_surfshare")
        pre = self.idx('a2_target_preflight "$ws"')
        window = self.idx('nap "$WINDOW_SECS"')
        after = self.idx('snap "$OUT/p1-after.txt" a2-after')
        self.assertLess(snap, gate)
        self.assertLess(gate, pre)
        self.assertLess(pre, window)
        self.assertLess(window, after)

    def test_gate_opened_once(self):
        self.assertEqual(self.stage.count("enable debug.phx_surfshare"), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
