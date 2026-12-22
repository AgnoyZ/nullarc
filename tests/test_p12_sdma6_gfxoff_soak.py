#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 9A W9-GFXOFF offline tests for the SMU13 EDC_GFX transient policy, A/B report, and live key probe.

Covers:
  * strict default preflight rejects EDC_GFX (4096) / SPL (1);
  * opt-in --allow-transient-edc-gfx[=N] accepts isolated EDC_GFX with safe temps and consecutive <= N;
  * sustained EDC_GFX (consecutive run past N, shell or kernel counter) aborts + restores debug.phx_gfxoff=0;
  * thermal / PROCHOT / TDC / EDC_CPU / reserved hard bits always fail closed immediately;
  * EDC_GFX with unsafe/unreadable gfx or soc temperature fails closed;
  * baseline GFXOFF-OFF vs soak A/B report (socket_mw, apu_mw, vdd_mw, gfxoff entries/wakes/errors,
    throttler bit histogram) from both summary.json and tools/bench/p12_sdma6_gfxoff_soak.py;
  * live key probe uses actual build-36 sysctls (debug.phx_gfxoff_sdma_*) + ioreg phx-sdma0-halted,
    never debug.phx_sdma6_*, and is strictly read-only;
  * ioreg phx-sdma0-halted fallback in preflight.

100% offline: temp mocks only, zero live sysctl writes, zero GPU/MMIO work.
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
REPORT_PY = ROOT / "tools/bench/p12_sdma6_gfxoff_soak.py"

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
            on = os.environ.get("MOCK_SOCKET_ON", "")
            if on:
                state["debug.phx_pm_socket_mw"] = on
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
    if name == "debug.phx_pm_throttler" and os.environ.get("MOCK_THROTTLER_SEQ"):
        seq = json.loads(os.environ["MOCK_THROTTLER_SEQ"])
        idx = int(state.get("_throttler_idx", "0"))
        val = seq[min(idx, len(seq) - 1)]
        state["_throttler_idx"] = str(idx + 1)
        sf.write_text(json.dumps(state))
        print(val)
        sys.exit(0)
    if name == "debug.phx_gfxoff_sdma_ok" and os.environ.get("MOCK_SDMA_FALLBACK") == "1":
        if state.get("debug.phx_gfxoff") == "1":
            print("1")
            sys.exit(0)
        sys.exit(1)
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


def make_exec(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


def base_state() -> dict[str, str]:
    return {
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
        "debug.phx_pm_throttler_mask_seen": "0",
        "debug.phx_pm_edc_gfx_count": "0",
        "debug.phx_pm_edc_gfx_consec": "0",
        "debug.phx_pm_edc_gfx_max_consec": "0",
        "debug.phx_pm_throttler_hard_count": "0",
        "debug.phx_gfxoff_sdma_ok": "1",
        "debug.phx_gfxoff_errors": "0",
        "debug.phx_gfxoff_state": "0",
        "debug.phx_gfxoff_entries": "0",
        "debug.phx_gfxoff_wakes": "0",
        "debug.phx_gfxoff_reason": "0",
        "debug.phx_pm_socket_mw": "15000",
        "debug.phx_pm_apu_mw": "12000",
        "debug.phx_pm_vdd_mw": "6000",
        "debug.phx_pm_gfxclk": "800",
        "debug.phx_pm_busy": "0",
        "debug.phx_pm_gfx_temp": "4100",
        "debug.phx_pm_soc_temp": "3900",
        "debug.phxfb_zc_flips": "10",
        "debug.phxfb_vbl_late_us_sum": "0",
        "debug.phx_gfxoff": "0",
        "debug.phx_gfxoff_ms": "500",
    }


DEFAULT_IOREG = ('#!/bin/bash\nprintf \'+-o PhxBringup\\n  {\\n    "phx-build" = 36\\n'
                 '    "phx-sdma0-halted" = 0\\n    "phx-gfxoff-enabled" = No\\n'
                 '    "phx-gfxoff-entries" = 0\\n  }\\n\'\n')


class P12Sdma6GfxoffSoakTest(unittest.TestCase):
    def _setup(
        self,
        tmp: Path,
        state_overrides: dict[str, str] | None = None,
        throttler_seq: list[int] | None = None,
        ioreg_body: str = DEFAULT_IOREG,
        sdma_fallback: bool = False,
        socket_on: str = "",
        real_sleep: bool = True,
    ):
        bdir = tmp / "bin"
        bdir.mkdir(parents=True, exist_ok=True)
        sysctl = make_exec(bdir / "sysctl", "#!" + sys.executable + "\n" + MOCK_SYSCTL)
        pgrep = make_exec(bdir / "pgrep", "#!/bin/bash\necho 4242\n")
        ioreg = make_exec(bdir / "ioreg", ioreg_body)
        state = base_state()
        if state_overrides:
            for k, v in state_overrides.items():
                if v is None:
                    state.pop(k, None)
                else:
                    state[k] = v
        sf = tmp / "state.json"
        wf = tmp / "writes.log"
        sf.write_text(json.dumps(state), encoding="utf-8")
        wf.write_text("", encoding="utf-8")
        conf = tmp / "power-tune.conf"
        conf.write_text("CPPC_EPP=160\n", encoding="utf-8")
        env = dict(
            os.environ,
            PHX_SOAK_SYSCTL_BIN=str(sysctl),
            PHX_SOAK_PGREP_BIN=str(pgrep),
            PHX_SOAK_IOREG_BIN=str(ioreg),
            PHX_SOAK_PYTHON_BIN=sys.executable,
            PHX_SOAK_PHXCTL_BIN=str(tmp / "no-phxctl"),
            PHX_SOAK_TUNE_CONF=str(conf),
            MOCK_STATE=str(sf),
            MOCK_WRITES=str(wf),
        )
        if real_sleep:
            sleep = make_exec(bdir / "sleep", "#!/bin/bash\n/bin/sleep 0.2\n")
            env["PHX_SOAK_SLEEP_BIN"] = str(sleep)
        if throttler_seq is not None:
            env["MOCK_THROTTLER_SEQ"] = json.dumps(throttler_seq)
        if sdma_fallback:
            env["MOCK_SDMA_FALLBACK"] = "1"
        if socket_on:
            env["MOCK_SOCKET_ON"] = socket_on
        return env, wf

    def _run_soak(self, tmp: Path, env: dict, *extra_args: str, duration: str = "2"):
        out = tmp / "out"
        cmd = ["/bin/bash", str(SOAK_SH), "--live", "--duration", duration,
               "--sample-sec", "1", "--out-dir", str(out)] + list(extra_args)
        res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
        summary = json.loads((out / "summary.json").read_text()) if (out / "summary.json").exists() else None
        return res, out, summary

    # ---- strict vs opt-in policy ---------------------------------------------------------------------
    def test_strict_default_rejects_edc_gfx_and_hard_bits_fail_closed_even_opt_in(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(tmp, state_overrides={"debug.phx_pm_throttler": "4096"})
            res, _, _ = self._run_soak(tmp, env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("phx_pm_throttler=4096", res.stderr)
            self.assertEqual(wf.read_text(), "")

        for mask in (16, 32, 64, 128, 256, 512, 1024, 2048, 8192):
            with self.subTest(mask=mask):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    env, wf = self._setup(tmp, state_overrides={"debug.phx_pm_throttler": str(mask)})
                    res, _, _ = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2")
                    self.assertNotEqual(res.returncode, 0, f"hard mask {mask} did not fail closed")
                    self.assertIn("hard bit", res.stderr)
                    self.assertEqual(wf.read_text(), "")

    def test_opt_in_transient_edc_gfx_allowed_and_histogram_reported(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            # Preflight reads 4096 (consec 1 <= 2); soak samples alternate 0/4096 so the run never exceeds 1.
            seq = [4096, 0, 4096, 0, 4096, 0, 4096, 0, 4096, 0, 4096, 0, 4096, 0]
            env, wf = self._setup(
                tmp,
                state_overrides={
                    "debug.phx_pm_edc_gfx_consec": "1",
                    "debug.phx_pm_throttler_mask_seen": "4096",
                    "debug.phx_pm_edc_gfx_count": "1",
                },
                throttler_seq=seq,
            )
            # Duration is wall-clock; under loaded CI a sample can take several seconds (many mock
            # sysctl subprocesses), so allow enough time for at least two 0/4096 samples.
            res, out, summary = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2", duration="15")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            writes = wf.read_text().splitlines()
            self.assertIn("debug.phx_gfxoff=1", writes)
            self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
            self.assertIsNotNone(summary)
            self.assertTrue(summary["pass"], summary)
            self.assertEqual(summary["config"]["allow_transient_edc_gfx"], True)
            self.assertEqual(summary["config"]["max_edc_gfx_consec"], 2)
            th = summary["throttler"]
            self.assertEqual(th["policy"], "opt-in-transient-edc-gfx")
            self.assertTrue(th["ok"])
            self.assertGreater(th["edc_gfx_samples"], 0)
            self.assertLessEqual(th["max_consecutive_edc_gfx_csv"], 2)
            self.assertGreaterEqual(th["bit_histogram"]["edc_gfx"], 1)
            self.assertEqual(th["hard_bit_samples"], 0)
            self.assertIn("4096", th["mask_histogram"])
            csv_header = (out / "soak.csv").read_text().splitlines()[0].split(",")
            for col in ("throttler", "edc_gfx_consec", "vdd_mw", "soc_temp", "sdma_ok"):
                self.assertIn(col, csv_header)

    def test_opt_in_sustained_edc_gfx_aborts_and_restores_gate(self):
        # Shell consecutive run: preflight 0, then every soak sample 4096 -> consec 3 > max 2.
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(tmp, throttler_seq=[0, 4096])
            # Needs 3 samples (consec 3 > max 2); keep enough wall-clock budget under CI load.
            res, out, summary = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2", duration="20")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("sustained EDC_GFX", res.stderr)
            writes = wf.read_text().splitlines()
            self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
            self.assertIsNotNone(summary)
            self.assertFalse(summary["pass"])
            self.assertIn("sustained EDC_GFX", summary["abort_reason"])
            self.assertFalse(summary["throttler"]["ok"])

        # Kernel consecutive counter alone exceeds the bound (mask 4096 with edc_consec=3).
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(
                tmp,
                state_overrides={"debug.phx_pm_edc_gfx_consec": "3"},
                throttler_seq=[0, 4096],
            )
            res, _, summary = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2", duration="15")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("sustained EDC_GFX", res.stderr)
            self.assertEqual(wf.read_text().splitlines()[-1], "debug.phx_gfxoff=0")
            self.assertFalse(summary["pass"])

    def test_edc_gfx_unsafe_temp_and_runtime_hard_bit_fail_closed(self):
        # Preflight EDC_GFX with gfx_temp above 90 C fails closed before any write.
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(
                tmp,
                state_overrides={"debug.phx_pm_throttler": "4096", "debug.phx_pm_gfx_temp": "9500"},
            )
            res, _, _ = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unsafe temperature", res.stderr)
            self.assertEqual(wf.read_text(), "")

        # Unreadable soc_temp fails closed when EDC_GFX is present.
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(
                tmp,
                state_overrides={"debug.phx_pm_throttler": "4096", "debug.phx_pm_soc_temp": None},
            )
            res, _, _ = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unsafe temperature", res.stderr)
            self.assertEqual(wf.read_text(), "")

        # Runtime PROCHOT_GFX bit (1024) aborts immediately even under the opt-in flag.
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, wf = self._setup(tmp, throttler_seq=[0, 1024])
            res, _, summary = self._run_soak(tmp, env, "--allow-transient-edc-gfx=2", duration="10")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("hard bit", res.stderr)
            self.assertEqual(wf.read_text().splitlines()[-1], "debug.phx_gfxoff=0")
            self.assertFalse(summary["pass"])

    # ---- baseline A/B report + report tool -----------------------------------------------------------
    def test_baseline_ab_report_and_python_report_tool(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, _ = self._setup(tmp, socket_on="14000")
            res, out, summary = self._run_soak(
                tmp, env, "--baseline-sec", "2", "--allow-transient-edc-gfx", duration="2"
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIsNotNone(summary)
            self.assertTrue(summary["pass"], summary)
            ab = summary["idle_power_ab"]
            self.assertTrue(ab["ready"])
            self.assertGreater(ab["baseline_samples"], 0)
            self.assertGreater(ab["soak_samples"], 0)
            self.assertEqual(ab["baseline"]["socket_mw"], 15000)
            self.assertEqual(ab["idle"]["socket_mw"], 14000)
            self.assertEqual(ab["delta_idle_minus_baseline"]["socket_mw"], -1000.0)
            self.assertIn("vdd_mw", ab["baseline"])
            self.assertIn("apu_mw", ab["baseline"])
            self.assertEqual(summary["gfxoff"]["errors_max"], 0)
            self.assertGreater(summary["gfxoff"]["entries_delta"], 0)
            self.assertIn("edc_gfx", summary["throttler"]["bit_histogram"])

            rep = subprocess.run(
                [sys.executable, "-B", str(REPORT_PY), "--report", str(out / "soak.csv"),
                 "--summary", str(out / "summary.json")],
                capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(rep.returncode, 0, rep.stderr)
            report = json.loads(rep.stdout)
            self.assertEqual(report["baseline"]["socket_mw"], 15000)
            self.assertEqual(report["idle"]["socket_mw"], 14000)
            self.assertEqual(report["delta_idle_minus_baseline"]["socket_mw"], -1000.0)
            self.assertIn("vdd_mw", report["soak"])
            self.assertIn("apu_mw", report["soak"])
            self.assertGreater(report["gfxoff"]["entries_delta"], 0)
            self.assertEqual(report["gfxoff"]["errors_max"], 0)
            self.assertIn("edc_gfx", report["throttler"]["bit_histogram"])

    # ---- live key probe + ioreg fallback --------------------------------------------------------------
    def test_live_key_probe_is_readonly_and_uses_build36_keys(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            log = tmp / "calls.log"
            sysctl = make_exec(
                tmp / "sysctl",
                "#!/usr/bin/env python3\n"
                "import sys\n"
                "from pathlib import Path\n"
                f"Path({str(log)!r}).open('a').write(' '.join(sys.argv[1:]) + '\\n')\n"
                "if sys.argv[1] == '-n' and sys.argv[2] == 'debug.phx_gfxoff_sdma_ok':\n"
                "    print('1'); sys.exit(0)\n"
                "if sys.argv[1] == '-n' and sys.argv[2] == 'debug.phx_pm_throttler':\n"
                "    print('0'); sys.exit(0)\n"
                "sys.exit(1)\n",
            )
            ioreg = make_exec(tmp / "ioreg", DEFAULT_IOREG)
            res = subprocess.run(
                [sys.executable, "-B", str(REPORT_PY), "--check-keys",
                 "--sysctl-bin", str(sysctl), "--ioreg-bin", str(ioreg)],
                capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(res.stdout)["key_probe"]
            self.assertTrue(data["read_only"])
            self.assertEqual(data["sysctl"]["debug.phx_gfxoff_sdma_ok"], "1")
            self.assertEqual(data["sysctl"]["debug.phx_pm_throttler"], "0")
            self.assertEqual(data["ioreg"]["phx-build"], "36")
            self.assertEqual(data["ioreg"]["phx-sdma0-halted"], "0")
            self.assertTrue(data["sdma_unhalted"])
            self.assertIn("debug.phx_sdma6_*", data["legacy_keys_absent"])
            self.assertIn("debug.phx_gfxoff_sdma_ok", data["sysctl"])
            self.assertNotIn("debug.phx_gfxoff_sdma_ok", data["missing_sysctl"])
            calls = log.read_text().splitlines()
            self.assertTrue(calls)
            self.assertTrue(all(c.startswith("-n ") for c in calls), calls)
            self.assertFalse(any("debug.phx_sdma6_" in c for c in calls), calls)

            # Ioreg fallback: sysctl sdma_ok missing, ioreg phx-sdma0-halted=0 -> unhalted.
            sysctl2 = make_exec(tmp / "sysctl2", "#!/bin/bash\nexit 1\n")
            res2 = subprocess.run(
                [sys.executable, "-B", str(REPORT_PY), "--check-keys",
                 "--sysctl-bin", str(sysctl2), "--ioreg-bin", str(ioreg)],
                capture_output=True, text=True, timeout=20,
            )
            data2 = json.loads(res2.stdout)["key_probe"]
            self.assertTrue(data2["sdma_unhalted"])
            self.assertIn("debug.phx_gfxoff_sdma_ok", data2["missing_sysctl"])

    def test_soak_preflight_ioreg_sdma_fallback_and_no_legacy_sysctl_names(self):
        source = SOAK_SH.read_text(encoding="utf-8")
        self.assertIn("debug.phx_gfxoff_sdma_ok", source)
        self.assertIn("phx-sdma0-halted", source)
        self.assertNotIn("sysctl_val debug.phx_sdma6", source)
        self.assertNotIn("sysctl debug.phx_sdma6", source)
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            # sysctl sdma_ok is missing before arming; ioreg phx-sdma0-halted=0 proves unhalted.
            env, wf = self._setup(tmp, sdma_fallback=True)
            res, _, summary = self._run_soak(tmp, env, duration="2")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("ioreg phx-sdma0-halted=0", res.stdout + res.stderr)
            self.assertTrue(summary["pass"], summary)
            self.assertEqual(wf.read_text().splitlines()[-1], "debug.phx_gfxoff=0")


if __name__ == "__main__":
    unittest.main(verbosity=2)
