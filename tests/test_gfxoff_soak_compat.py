#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline unit tests for phx_gfxoff_soak.sh & verify-gfxoff-soak.sh CPPC_EPP=160 compatibility
and fail-closed soak guards (Wave 7B / P12-3 / Item 202).

100% offline: uses temporary mock binaries, state JSON, and temp config files only.
Zero live sysctl writes, zero MMIO, zero host mutations.
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOAK_SH = ROOT / "tools/power/phx_gfxoff_soak.sh"
VERIFY_SH = ROOT / "tools/verify-gfxoff-soak.sh"

MOCK_SYSCTL = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

sf = Path(os.environ["MOCK_STATE"])
wf = Path(os.environ["MOCK_WRITES"])
state = json.loads(sf.read_text())
args = sys.argv[1:]
if args[:1] == ["-w"]:
    for item in args[1:]:
        k, v = item.split("=", 1)
        state[k] = v
        if k == "debug.phx_gfxoff" and v == "1":
            state["debug.phx_gfxoff_state"] = "2"
        if k == "debug.phx_gfxoff" and v == "0":
            state["debug.phx_gfxoff_state"] = "0"
        with wf.open("a") as fh:
            fh.write(item + "\n")
    sf.write_text(json.dumps(state))
    sys.exit(0)
if args[:1] == ["-n"] and len(args) == 2:
    name = args[1]
    if name == "debug.phx_gfxoff_entries" and state.get("debug.phx_gfxoff") == "1":
        state[name] = str(int(state.get(name, "0")) + 1)
        sf.write_text(json.dumps(state))
    trip = os.environ.get("MOCK_TRIP_FAULT", "")
    if trip and name == trip and int(state.get("debug.phx_gfxoff_entries", "0")) >= 1:
        state[name] = "1"
        sf.write_text(json.dumps(state))
    if name in state:
        print(state[name])
        sys.exit(0)
    sys.exit(1)
sys.exit(1)
'''


def _make_exec(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class GfxoffSoakCompatTest(unittest.TestCase):
    def _setup_mock(
        self,
        tmp: Path,
        overrides: dict[str, str] | None = None,
        conf_text: str | None = None,
        trip_fault: str = "",
    ):
        bdir = tmp / "bin"
        bdir.mkdir(parents=True, exist_ok=True)
        sysctl = _make_exec(bdir / "sysctl", "#!" + sys.executable + "\n" + MOCK_SYSCTL)
        pgrep = _make_exec(bdir / "pgrep", "#!/bin/bash\necho 4242\n")
        ioreg = _make_exec(
            bdir / "ioreg",
            '#!/bin/bash\nprintf \'+-o PhxBringup\\n  {\\n    "phx-build" = 36\\n  }\\n\'\n',
        )
        sleep = _make_exec(bdir / "sleep", "#!/bin/bash\nexit 0\n")

        state = {
            "debug.phx_pm_errors": "0",
            "debug.phx_hang_kills": "0",
            "debug.phx_soft_resets": "0",
            "debug.phx_uma_vram_faults": "0",
            "debug.phxfb_zc_faults": "0",
            "debug.phx_vcn_errors": "0",
            "debug.phxfb_hwcur_errors": "0",
            "debug.phx_cppc_epp": "160",
            "debug.phx_pm_stapm_cur_mw": "50",
            "debug.phx_pm_throttler": "0",
            "debug.phx_gfxoff_sdma_ok": "1",
            "debug.phx_gfxoff_errors": "0",
            "debug.phx_gfxoff_state": "0",
            "debug.phx_gfxoff_entries": "0",
            "debug.phx_gfxoff_wakes": "0",
            "debug.phx_gfxoff_reason": "0",
            "debug.phx_pm_socket_mw": "4800",
            "debug.phx_pm_apu_mw": "11500",
            "debug.phx_pm_gfxclk": "800",
            "debug.phx_pm_busy": "0",
            "debug.phx_pm_gfx_temp": "4100",
            "debug.phxfb_zc_flips": "10",
            "debug.phxfb_vbl_late_us_sum": "0",
            "debug.phx_gfxoff": "0",
            "debug.phx_gfxoff_ms": "500",
        }
        if overrides:
            state.update(overrides)
        sf = tmp / "state.json"
        wf = tmp / "writes.log"
        sf.write_text(json.dumps(state), encoding="utf-8")
        wf.write_text("", encoding="utf-8")

        conf = tmp / "local.nullarc.phx-power-tune.conf"
        if conf_text is not None:
            conf.write_text(conf_text, encoding="utf-8")

        env = dict(
            os.environ,
            PHX_SOAK_SYSCTL_BIN=str(sysctl),
            PHX_SOAK_PGREP_BIN=str(pgrep),
            PHX_SOAK_IOREG_BIN=str(ioreg),
            PHX_SOAK_SLEEP_BIN=str(sleep),
            PHX_SOAK_PYTHON_BIN=sys.executable,
            PHX_SOAK_PHXCTL_BIN=str(tmp / "no-phxctl"),
            PHX_SOAK_TUNE_CONF=str(conf),
            PHX_VERIFY_SYSCTL_BIN=str(sysctl),
            PHX_VERIFY_PGREP_BIN=str(pgrep),
            PHX_VERIFY_IOREG_BIN=str(ioreg),
            PHX_VERIFY_SLEEP_BIN=str(sleep),
            PHX_VERIFY_PYTHON_BIN=sys.executable,
            PHX_VERIFY_KILL_SWITCH=str(tmp / "no-kill"),
            PHX_VERIFY_PENDING_MARK=str(tmp / "no-pending"),
            MOCK_STATE=str(sf),
            MOCK_WRITES=str(wf),
            MOCK_TRIP_FAULT=trip_fault,
        )
        return env, wf, conf

    def test_builtin_self_test_passes(self):
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--self-test"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("self-test OK", r.stdout)

    def test_soak_accepts_golden_epp_160_and_128_and_conf_value(self):
        cases = [
            ("epp160_no_conf", "160", None),
            ("epp128_no_conf", "128", None),
            ("epp160_with_conf160", "160", "CPPC_EPP=160 # ThinkBook golden\n"),
            ("epp128_with_conf160", "128", "CPPC_EPP=160\n"),
            ("epp144_matches_conf", "144", "CPPC_EPP=144\n"),
        ]
        for label, epp, conf_text in cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(
                        tmp, overrides={"debug.phx_cppc_epp": epp}, conf_text=conf_text
                    )
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "2",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    writes = wf.read_text().splitlines()
                    self.assertIn("debug.phx_gfxoff=1", writes)
                    self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
                    summary = json.loads((out / "summary.json").read_text())
                    self.assertTrue(summary["pass"], summary)
                    self.assertEqual(summary["config"]["cppc_epp"], int(epp))

    def test_soak_rejects_unsafe_epp_64_and_bad_conf_and_stapm_cliff(self):
        bad_cases = [
            ("epp64", {"debug.phx_cppc_epp": "64"}, "CPPC_EPP=160\n", "unsafe"),
            ("epp95", {"debug.phx_cppc_epp": "95"}, None, "unsafe"),
            ("epp256", {"debug.phx_cppc_epp": "256"}, None, "unsafe"),
            ("conf_epp64", {"debug.phx_cppc_epp": "160"}, "CPPC_EPP=64\n", "unsafe CPPC_EPP='64'"),
            ("stapm_cliff_20w", {"debug.phx_pm_stapm_cur_mw": "20"}, "CPPC_EPP=160\n", "STAPM cliff"),
            ("throttler_active", {"debug.phx_pm_throttler": "1"}, "CPPC_EPP=160\n", "phx_pm_throttler=1"),
        ]
        for label, overrides, conf_text, expect_err in bad_cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(tmp, overrides=overrides, conf_text=conf_text)
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "2",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0, f"{label} unexpectedly passed")
                    self.assertIn(expect_err, r.stderr)
                    self.assertEqual(wf.read_text(), "", f"{label} must fail closed before writes")

    def test_soak_expect_epp_flag_validation(self):
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--dry-run", "--expect-epp", "64"],
            capture_output=True,
            text=True,
            timeout=15,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("--expect-epp", r.stderr)

    def test_soak_aborts_on_all_7_fault_counters(self):
        all_7 = (
            "debug.phx_pm_errors",
            "debug.phx_hang_kills",
            "debug.phx_soft_resets",
            "debug.phx_uma_vram_faults",
            "debug.phxfb_zc_faults",
            "debug.phx_vcn_errors",
            "debug.phxfb_hwcur_errors",
        )
        for counter in all_7:
            with self.subTest(counter=counter):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(
                        tmp, conf_text="CPPC_EPP=160\n", trip_fault=counter
                    )
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "10",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0, f"{counter} fault did not abort")
                    writes = wf.read_text().splitlines()
                    self.assertTrue(writes and writes[-1] == "debug.phx_gfxoff=0", writes)
                    summary = json.loads((out / "summary.json").read_text())
                    self.assertFalse(summary["pass"])
                    self.assertIn(counter, summary["abort_reason"])

    def test_verify_soak_accepts_epp160_and_rejects_epp64_and_stapm_cliff(self):
        # EPP=160 passes
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out = tmp / "out"
            env, wf, _ = self._setup_mock(tmp, overrides={"debug.phx_cppc_epp": "160"})
            r = subprocess.run(
                [
                    "/bin/bash",
                    str(VERIFY_SH),
                    "--live",
                    "--baseline-sec",
                    "0",
                    "--idle-sec",
                    "2",
                    "--sample-sec",
                    "1",
                    "--out-dir",
                    str(out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(wf.read_text().splitlines()[-1], "debug.phx_gfxoff=0")

        # EPP=64 and STAPM cliff fail closed
        for label, overrides in (
            ("epp64", {"debug.phx_cppc_epp": "64"}),
            ("stapm_20w", {"debug.phx_pm_stapm_cur_mw": "20"}),
        ):
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    env, wf, _ = self._setup_mock(tmp, overrides=overrides)
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(VERIFY_SH),
                            "--live",
                            "--baseline-sec",
                            "0",
                            "--idle-sec",
                            "2",
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0)
                    self.assertEqual(wf.read_text(), "")


if __name__ == "__main__":
    unittest.main(verbosity=2)
