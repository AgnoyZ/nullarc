#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# tools/bench/p12_sdma6_gfxoff_soak.py — Wave 9A W9-GFXOFF report + read-only live key probe.
#
# This tool complements tools/power/phx_gfxoff_soak.sh (the live GFXOFF/SDMA6 soak harness):
#   * --report <soak.csv> [--summary summary.json] builds the clean idle-power A/B report
#     (socket_mw, apu_mw, vdd_mw, gfxoff entries/wakes/errors, SMU13 throttler bit histogram);
#   * --check-keys performs a strictly READ-ONLY probe of the actual PhxBringup build-36
#     sysctls/ioreg keys (debug.phx_gfxoff_sdma_* / debug.phx_pm_throttler* / ioreg
#     phx-sdma0-halted, phx-gfxoff-enabled) and reports missing/legacy names;
#   * no live mutation: no sysctl -w, no MMIO, no GPU work, no host writes.
#
# Run with --self-test for an offline synthetic check.
from __future__ import annotations

import argparse
import csv
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional

# SMU 13.0.4 DriverIf 8 ThrottlerStatus bits (mirror of core/ip/throttler_diag.h and the soak script).
HARD_MASK = 0xEFF0          # bits 4..11 thermal/TDC/PROCHOT/EDC_CPU + reserved 13..15
EDC_GFX_BIT = 0x1000        # bit 12
POWER_LIMIT_MASK = 0x000F   # bits 0..3 SPL/FPPT/SPPT/SPPT_APU
BIT_NAMES = (
    "spl", "fppt", "sppt", "sppt_apu",
    "thm_core", "thm_gfx", "thm_soc",
    "tdc_vdd", "tdc_soc",
    "prochot_cpu", "prochot_gfx",
    "edc_cpu", "edc_gfx",
)
AB_KEYS = ("socket_mw", "apu_mw", "vdd_mw", "gfxclk", "busy", "gfx_temp", "soc_temp")

# Actual PhxBringup build-36 keys. debug.phx_sdma6_* does NOT exist on kKextBuild=36.
LIVE_SYSCTL_KEYS = (
    "debug.phx_gfxoff",
    "debug.phx_gfxoff_ms",
    "debug.phx_gfxoff_state",
    "debug.phx_gfxoff_entries",
    "debug.phx_gfxoff_wakes",
    "debug.phx_gfxoff_errors",
    "debug.phx_gfxoff_reason",
    "debug.phx_gfxoff_sdma_ok",
    "debug.phx_gfxoff_sdma_f32",
    "debug.phx_gfxoff_sdma_cntl",
    "debug.phx_gfxoff_sdma_cgcg",
    "debug.phx_gfxoff_sdma_status",
    "debug.phx_gfxoff_sdma_rb_cntl",
    "debug.phx_gfxoff_sdma_unhalt",
    "debug.phx_pm_throttler",
    "debug.phx_pm_throttler_mask_seen",
    "debug.phx_pm_edc_gfx_count",
    "debug.phx_pm_edc_gfx_consec",
    "debug.phx_pm_edc_gfx_max_consec",
    "debug.phx_pm_throttler_hard_count",
    "debug.phx_pm_socket_mw",
    "debug.phx_pm_apu_mw",
    "debug.phx_pm_vdd_mw",
    "debug.phx_pm_gfx_temp",
    "debug.phx_pm_soc_temp",
    "debug.phx_pm_gfxclk",
    "debug.phx_pm_busy",
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phxfb_hwcur_errors",
    "debug.phx_cppc_epp",
)
LIVE_IOREG_KEYS = (
    "phx-build",
    "phx-sdma0-halted",
    "phx-gfxoff-enabled",
    "phx-gfxoff-entries",
)


def _num(value: Any) -> Optional[float]:
    if value is None:
        return None
    text = str(value).strip()
    if text == "":
        return None
    try:
        return int(text)
    except ValueError:
        try:
            return float(text)
        except ValueError:
            return None


def _avg(values: List[float]) -> Optional[float]:
    return round(sum(values) / len(values), 3) if values else None


def _phase_vals(rows: List[Dict[str, str]], key: str) -> List[float]:
    out: List[float] = []
    for row in rows:
        v = _num(row.get(key))
        if v is not None:
            out.append(v)
    return out


def load_rows(csv_path: Path) -> List[Dict[str, str]]:
    with csv_path.open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def build_report(csv_path: Path, summary_path: Optional[Path] = None) -> Dict[str, Any]:
    rows = load_rows(csv_path)
    summary: Dict[str, Any] = {}
    if summary_path is not None and summary_path.exists():
        summary = json.loads(summary_path.read_text(encoding="utf-8"))

    baseline_rows = [r for r in rows if (r.get("phase") or "").strip() == "baseline"]
    soak_rows = [r for r in rows if (r.get("phase") or "").strip() != "baseline"]
    idle_rows = [r for r in rows if (r.get("phase") or "").strip() == "idle"]

    baseline = {k: _avg(_phase_vals(baseline_rows, k)) for k in AB_KEYS}
    soak = {k: _avg(_phase_vals(soak_rows, k)) for k in AB_KEYS}
    idle = {k: _avg(_phase_vals(idle_rows, k)) for k in AB_KEYS}
    delta_soak = {
        k: (round(soak[k] - baseline[k], 3) if soak[k] is not None and baseline[k] is not None else None)
        for k in AB_KEYS
    }
    delta_idle = {
        k: (round(idle[k] - baseline[k], 3) if idle[k] is not None and baseline[k] is not None else None)
        for k in AB_KEYS
    }

    bit_hist = {name: 0 for name in BIT_NAMES}
    bit_hist["reserved_13_15"] = 0
    mask_hist: Dict[str, int] = {}
    hard_samples = 0
    edc_samples = 0
    mask_or = 0
    run = 0
    max_run = 0
    throttler_vals = [int(v) for v in _phase_vals(rows, "throttler")]
    for mask in throttler_vals:
        mask_hist[str(mask)] = mask_hist.get(str(mask), 0) + 1
        mask_or |= mask
        for i, name in enumerate(BIT_NAMES):
            if mask & (1 << i):
                bit_hist[name] += 1
        if mask & 0xE000:
            bit_hist["reserved_13_15"] += 1
        if mask & HARD_MASK:
            hard_samples += 1
        if mask & EDC_GFX_BIT:
            edc_samples += 1
            run += 1
            max_run = max(max_run, run)
        else:
            run = 0

    cfg = summary.get("config", {}) if isinstance(summary, dict) else {}
    allow_transient = bool(cfg.get("allow_transient_edc_gfx", False))
    max_consec = cfg.get("max_edc_gfx_consec")
    if not isinstance(max_consec, int):
        max_consec = 2
    kernel_max = _num(summary.get("throttler", {}).get("kernel_edc_gfx_max_consec")) if isinstance(summary, dict) else None
    strict_ok = allow_transient or all(m == 0 for m in throttler_vals)
    edc_ok = (max_run <= max_consec and (kernel_max is None or int(kernel_max) <= max_consec)) \
        if allow_transient else (edc_samples == 0)
    throttler_ok = bool(throttler_vals) and hard_samples == 0 and strict_ok and edc_ok

    gfxoff = summary.get("gfxoff", {}) if isinstance(summary, dict) else {}
    entries = _phase_vals(rows, "gfxoff_entries")
    wakes = _phase_vals(rows, "gfxoff_wakes")
    errors = _phase_vals(rows, "gfxoff_errors")
    entries_delta = gfxoff.get("entries_delta")
    if entries_delta is None and entries:
        entries_delta = entries[-1] - entries[0]
    wakes_delta = gfxoff.get("wakes_delta")
    if wakes_delta is None and wakes:
        wakes_delta = wakes[-1] - wakes[0]

    return {
        "tool": "p12-sdma6-gfxoff-soak-report",
        "csv": str(csv_path),
        "summary": str(summary_path) if summary_path is not None else None,
        "pass": summary.get("pass") if isinstance(summary, dict) else None,
        "abort_reason": summary.get("abort_reason") if isinstance(summary, dict) else None,
        "samples": len(rows),
        "baseline_samples": len(baseline_rows),
        "soak_samples": len(soak_rows),
        "idle_samples": len(idle_rows),
        "baseline": baseline,
        "soak": soak,
        "idle": idle,
        "delta_soak_minus_baseline": delta_soak,
        "delta_idle_minus_baseline": delta_idle,
        "gfxoff": {
            "entries_delta": entries_delta,
            "wakes_delta": wakes_delta,
            "errors_max": max(errors) if errors else None,
            "entries_last": entries[-1] if entries else None,
            "wakes_last": wakes[-1] if wakes else None,
        },
        "throttler": {
            "policy": "opt-in-transient-edc-gfx" if allow_transient else "strict",
            "allow_transient_edc_gfx": allow_transient,
            "max_edc_gfx_consec": max_consec,
            "samples": len(throttler_vals),
            "mask_seen_or": mask_or,
            "hard_bit_samples": hard_samples,
            "edc_gfx_samples": edc_samples,
            "max_consecutive_edc_gfx": max_run,
            "bit_histogram": bit_hist,
            "mask_histogram": mask_hist,
            "ok": throttler_ok,
        },
        "live_key_family": "debug.phx_gfxoff_sdma_* + ioreg phx-sdma0-halted (debug.phx_sdma6_* does not exist on build 36)",
    }


def _run_read(cmd: List[str]) -> Optional[str]:
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if res.returncode != 0:
        return None
    return res.stdout


def probe_live_keys(sysctl_bin: str = "sysctl", ioreg_bin: str = "ioreg") -> Dict[str, Any]:
    """Strictly read-only probe of the actual PhxBringup sysctls/ioreg keys."""
    sysctl: Dict[str, Optional[str]] = {}
    missing_sysctl: List[str] = []
    for key in LIVE_SYSCTL_KEYS:
        out = _run_read([sysctl_bin, "-n", key])
        val = out.strip().splitlines()[0].strip() if out and out.strip() else None
        sysctl[key] = val
        if val is None:
            missing_sysctl.append(key)

    ioreg: Dict[str, Optional[str]] = {k: None for k in LIVE_IOREG_KEYS}
    ioreg_text = _run_read([ioreg_bin, "-r", "-w0", "-c", "PhxBringup"]) or ""
    for key in LIVE_IOREG_KEYS:
        m = re.search(r'"%s"\s*=\s*([^,}\n]+)' % re.escape(key), ioreg_text)
        if m:
            ioreg[key] = m.group(1).strip().strip('"')
    missing_ioreg = [k for k, v in ioreg.items() if v is None]

    sdma_ok = sysctl.get("debug.phx_gfxoff_sdma_ok")
    ioreg_halted = ioreg.get("phx-sdma0-halted")
    sdma_unhalted: Optional[bool]
    if sdma_ok == "1" or ioreg_halted == "0":
        sdma_unhalted = True
    elif sdma_ok == "0" or ioreg_halted == "1":
        sdma_unhalted = False
    else:
        sdma_unhalted = None

    return {
        "tool": "p12-sdma6-gfxoff-soak-key-probe",
        "read_only": True,
        "sysctl": sysctl,
        "ioreg": ioreg,
        "missing_sysctl": missing_sysctl,
        "missing_ioreg": missing_ioreg,
        "sdma_unhalted": sdma_unhalted,
        "legacy_keys_absent": ["debug.phx_sdma6_*"],
        "sdma_key_family": "debug.phx_gfxoff_sdma_* + ioreg phx-sdma0-halted",
    }


def _self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="p12_sdma6_gfxoff_selftest_") as td:
        tmp = Path(td)
        csv_path = tmp / "soak.csv"
        header = ("timestamp,elapsed_s,phase,gfxoff_entries,gfxoff_refusals,gfxoff_errors,gfxoff_active,"
                  "gfxoff_state,gfxoff_wakes,gfxoff_reason,socket_mw,apu_mw,gfxclk,busy,gfx_temp,"
                  "zc_flips,vbl_late_us,windowserver_pid,phx_pm_errors,phx_hang_kills,phx_soft_resets,"
                  "phx_uma_vram_faults,phxfb_zc_faults,phx_vcn_errors,phxfb_hwcur_errors,throttler,"
                  "throttler_mask_seen,edc_gfx_count,edc_gfx_consec,edc_gfx_max_consec,"
                  "throttler_hard_count,vdd_mw,soc_temp,sdma_ok")
        lines = [header,
                 "t0,0,baseline,0,0,0,0,0,0,0,15000,12000,800,10,4000,10,0,4242,0,0,0,0,0,0,0,0,0,0,0,0,0,8000,3900,1",
                 "t1,1,idle,2,0,0,1,2,1,0,14000,11500,800,5,4050,10,0,4242,0,0,0,0,0,0,0,4096,4096,1,1,1,0,7500,3920,1",
                 "t2,2,idle,3,0,0,1,2,2,0,14100,11600,800,4,4040,10,0,4242,0,0,0,0,0,0,0,1,4097,1,0,1,0,7550,3910,1"]
        csv_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        rep = build_report(csv_path)
        assert rep["baseline"]["socket_mw"] == 15000
        assert rep["idle"]["socket_mw"] == 14050
        assert rep["throttler"]["bit_histogram"]["edc_gfx"] == 1
        assert rep["throttler"]["bit_histogram"]["spl"] == 1
        assert rep["throttler"]["edc_gfx_samples"] == 1
        assert rep["throttler"]["max_consecutive_edc_gfx"] == 1
        assert rep["gfxoff"]["entries_delta"] == 3
        assert rep["gfxoff"]["wakes_delta"] == 2
    print("p12_sdma6_gfxoff_soak: self-test OK")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--report", type=Path, help="soak.csv from tools/power/phx_gfxoff_soak.sh")
    ap.add_argument("--summary", type=Path, help="optional summary.json from the same run")
    ap.add_argument("--check-keys", action="store_true", help="strictly read-only live key probe")
    ap.add_argument("--sysctl-bin", default="sysctl")
    ap.add_argument("--ioreg-bin", default="ioreg")
    ap.add_argument("--out", type=Path, help="write JSON report to this file instead of stdout")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        return _self_test()
    if not args.report and not args.check_keys:
        ap.error("choose --report <soak.csv>, --check-keys, or --self-test")

    out: Dict[str, Any] = {}
    if args.report:
        out.update(build_report(args.report, args.summary))
    if args.check_keys:
        out["key_probe"] = probe_live_keys(args.sysctl_bin, args.ioreg_bin)
    text = json.dumps(out, indent=2, sort_keys=True) + "\n"
    if args.out:
        args.out.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
