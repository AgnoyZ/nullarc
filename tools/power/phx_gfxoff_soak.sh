#!/bin/bash
# GFXOFF + SDMA0 soak harness for PhxBringup build 36.
#
# --dry-run (default) is 100% offline: it validates arguments and prints the
# plan with ZERO sysctl/GPU/MMIO/mesboot calls.
# --self-test is 100% offline: runs a self-contained mock test suite verifying
# CPPC_EPP=160 and CPPC_EPP=128 pass, CPPC_EPP=64 fails closed, and any
# non-zero fault delta aborts and restores debug.phx_gfxoff=0.
# --live requires root and real hardware.  It pre-flights the Phx fault
# counters == 0, WindowServer PID, PhxBringup build 36, SDMA0 unhalted state,
# safe CPPC_EPP (golden baseline 160 or 128, or safe conf value >= 96; never 64),
# and StapmCurrentLimit health, then arms debug.phx_gfxoff with --idle-ms and
# samples telemetry to CSV + JSON.  Any fault increment, gfxoff_errors > 0,
# WindowServer PID change, or SIGINT/SIGTERM immediately aborts, sets
# debug.phx_gfxoff=0, records the failure telemetry, and exits non-zero.
#
# Wave 9A W9-GFXOFF (Item 228): the SMU13 ThrottlerStatus preflight/soak gate is
# STRICT by default (any nonzero mask fails closed).  The explicit opt-in
# --allow-transient-edc-gfx[=N] tolerates only isolated EDC_GFX (bit 12 = 4096)
# pulses within N consecutive samples, and only when gfx/soc temperatures are
# safe, pm_errors == 0, all 7 fault counters == 0, SDMA0 stays unhalted, and no
# thermal/TDC/VR/PROCHOT/EDC_CPU/reserved bit is set.  Sustained EDC_GFX, any
# hard bit, SDMA halt/error, or any fault counter aborts immediately and restores
# debug.phx_gfxoff=0.
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SELF_PATH="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
DURATION=1800
IDLE_MS=500
SAMPLE_SEC=5
WITH_MIX=0
DRY_RUN=1
SELF_TEST=0
OUT_DIR=""
EXPECT_EPP="${PHX_SOAK_EXPECT_EPP:-}"
TUNE_CONF="${PHX_SOAK_TUNE_CONF:-/Library/Preferences/local.nullarc.phx-power-tune.conf}"
MIN_SAFE_EPP=96
MAX_SAFE_EPP=255
MIX_EVERY_SEC="${PHX_SOAK_MIX_EVERY_SEC:-60}"
# Wave 9A W9-GFXOFF policy knobs (defaults: strict, no baseline phase).
ALLOW_TRANSIENT_EDC_GFX=0
MAX_EDC_GFX_CONSEC=2
MAX_EDC_GFX_CONSEC_SET=0
MAX_SAFE_TEMP_C=90
BASELINE_SEC=0
# SMU 13.0.4 DriverIf 8 ThrottlerStatus masks (mirrors ip/throttler_diag.h).
# Hard: THM_CORE(4)..THM_SOC(6), TDC_VDD/SOC(7..8), PROCHOT_CPU/GFX(9..10), EDC_CPU(11), reserved(13..15).
THROTTLER_HARD_MASK=61424     # 0xEFF0
THROTTLER_EDC_GFX_BIT=4096    # bit 12
THROTTLER_BENIGN_MASK=15      # bits 0..3: SPL/FPPT/SPPT/SPPT_APU

SYSCTL_BIN="${PHX_SOAK_SYSCTL_BIN:-sysctl}"
PGREP_BIN="${PHX_SOAK_PGREP_BIN:-pgrep}"
IOREG_BIN="${PHX_SOAK_IOREG_BIN:-ioreg}"
PHXCTL_BIN="${PHX_SOAK_PHXCTL_BIN:-/Users/Shared/phx-v2/gpu/phxctl/phxctl}"
METAL_BIN="${PHX_SOAK_METAL_BIN:-$ROOT/build/ai/phx_mtl_audit}"
VCN_SCRIPT="${PHX_SOAK_VCN_SCRIPT:-$ROOT/tools/vcn/vcn_media_e2e.sh}"
SLEEP_BIN="${PHX_SOAK_SLEEP_BIN:-sleep}"
PYTHON_BIN="${PHX_SOAK_PYTHON_BIN:-python3}"

# Core 5 PhxBringup/PhxAccel fault counters (always required) + 2 optional VCN/HW-cursor counters
# (checked whenever exposed by the running kernel to enforce the full 7-fault guard).
FAULT_COUNTERS="debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults"
EXTRA_FAULT_COUNTERS="debug.phx_vcn_errors debug.phxfb_hwcur_errors"

usage() {
    cat <<'EOF'
Usage: tools/power/phx_gfxoff_soak.sh [--dry-run | --self-test | --live] [options]

  --dry-run                 Offline plan only; zero sysctl/GPU/MMIO calls (default)
  --self-test               Offline mock self-test (EPP=160/128 pass, EPP=64 reject,
                            fault-delta abort); zero live calls
  --live                    Run the soak on live hardware (root required)
  --duration <sec>          Soak duration in seconds (default 1800 = 30 min)
  --idle-ms <ms>            debug.phx_gfxoff_ms idle threshold (default 500)
  --sample-sec <sec>        CSV sample interval in seconds (default 5)
  --expect-epp <val>        Explicit expected debug.phx_cppc_epp value (must be in
                            [96, 255]; default accepts verified safe baseline {128, 160}
                            plus safe CPPC_EPP configured in phx-power-tune.conf)
  --tune-conf <path>        Override phx-power-tune.conf path for CPPC_EPP lookup
                            (default: /Library/Preferences/local.nullarc.phx-power-tune.conf)
  --with-mix                Alternate quiet idle with Wave32 Metal compute
                            (NVMTL_COMPUTE_WAVE_SIZE=32 + RADV_PERFTEST) and
                            VCN probe bursts
  --out-dir <dir>           Output directory for soak.csv, summary.json, mix.log
                            (default: build/gfxoff-soak-<UTC-stamp>)
  --baseline-sec <sec>      Optional GFXOFF-OFF baseline window before arming
                            (default 0; used for the idle-power A/B report)
  --allow-transient-edc-gfx[=N]
                            Opt-in bounded transient SMU13 EDC_GFX (bit 12)
                            tolerance: at most N consecutive samples (default 2,
                            max 10). Default remains strict (any nonzero fails).
                            Thermal/TDC/VR/PROCHOT/EDC_CPU/reserved bits ALWAYS
                            fail closed immediately.
  --max-edc-gfx-consec <N>  Set the opt-in consecutive EDC_GFX bound (1..10);
                            requires --allow-transient-edc-gfx
  --max-temp-c <C>          Max safe gfx/soc temperature in degrees C while
                            EDC_GFX is observed (default 90, range 50..105)

Live pre-flight: Phx fault counters == 0 (5 required + optional VCN/HW-cursor 7-fault
guard), WindowServer PID present, PhxBringup build 36, SDMA0 unhalted (sysctl
debug.phx_gfxoff_sdma_ok==1 or ioreg phx-sdma0-halted==0 or phxctl register check),
debug.phx_gfxoff_errors == 0, CPPC_EPP in safe baseline {128, 160} (or safe conf
value >= 96; never < 96 / 64), and StapmCurrentLimit / throttler telemetry sanity.
Live SDMA/GFXOFF keys are the actual PhxBringup build-36 sysctls
(debug.phx_gfxoff_sdma_ok, debug.phx_gfxoff_sdma_f32/cntl/cgcg/status/rb_cntl,
debug.phx_gfxoff_{state,entries,wakes,errors,reason}) plus ioreg
phx-sdma0-halted / phx-gfxoff-enabled / phx-gfxoff-entries.  There are no
debug.phx_sdma6_* sysctls on kKextBuild=36.

Abort triggers: any fault counter increment, gfxoff_errors > 0, WindowServer
PID change, SDMA0 not unhalted, throttler hard/thermal bit, sustained EDC_GFX
(opt-in mode), or strict-mode nonzero throttler, SIGINT/SIGTERM.  On abort/exit
the harness sets debug.phx_gfxoff=0 and writes summary.json with failure telemetry.
EOF
}

die_usage() { echo "ERROR: $*" >&2; usage >&2; exit 2; }
die_preflight() { echo "PREFLIGHT FAIL: $*" >&2; exit 1; }
log() { printf 'phx_gfxoff_soak: %s\n' "$*"; }

is_pos_int() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
    esac
    [ "$1" -gt 0 ]
}

is_nonneg_int() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
    esac
    return 0
}

is_safe_epp_value() {
    is_nonneg_int "$1" && [ "$1" -ge "$MIN_SAFE_EPP" ] && [ "$1" -le "$MAX_SAFE_EPP" ]
}

# Temperature telemetry is centi-degrees C (e.g. 4100 = 41.00 C). Missing/zero is unreadable and fails closed
# whenever a caller needs it as an EDC_GFX safety condition.
check_temp_safe() {
    local v="$1" label="$2"
    if ! is_nonneg_int "$v" || [ "$v" -le 0 ]; then
        echo "$label='${v:-missing}' unreadable"
        return 1
    fi
    if [ "$v" -gt $(( MAX_SAFE_TEMP_C * 100 )) ]; then
        echo "$label=$v centi-C exceeds safe threshold $(( MAX_SAFE_TEMP_C * 100 )) centi-C (${MAX_SAFE_TEMP_C}C)"
        return 1
    fi
    return 0
}

# Read CPPC_EPP from phx-power-tune.conf without ever sourcing the file.
read_conf_epp() {
    local conf_path="$1" line key val found=""
    [ -f "$conf_path" ] && [ -r "$conf_path" ] || return 0
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" = "CPPC_EPP" ] || continue
        found="$val"
    done < "$conf_path"
    printf '%s' "$found"
}

validate_cppc_epp() {
    local actual="$1" expect_override="$2" conf_path="$3" conf_epp=""
    if [ -z "$actual" ] || ! is_nonneg_int "$actual"; then
        echo "debug.phx_cppc_epp='${actual:-missing}' (missing or non-integer; safe baseline is 128 or 160, never 64)"
        return 1
    fi
    if [ "$actual" -lt "$MIN_SAFE_EPP" ] || [ "$actual" -gt "$MAX_SAFE_EPP" ]; then
        echo "debug.phx_cppc_epp=$actual (unsafe: must be in [$MIN_SAFE_EPP, $MAX_SAFE_EPP]; <$MIN_SAFE_EPP such as 64 trips throttler=1 @ 540MHz)"
        return 1
    fi
    if [ -n "$expect_override" ]; then
        if [ "$actual" != "$expect_override" ]; then
            echo "debug.phx_cppc_epp=$actual (expected $expect_override from --expect-epp)"
            return 1
        fi
        echo "debug.phx_cppc_epp=$actual (matched --expect-epp=$expect_override)"
        return 0
    fi
    conf_epp="$(read_conf_epp "$conf_path")"
    if [ -n "$conf_epp" ]; then
        if ! is_safe_epp_value "$conf_epp"; then
            echo "conf $conf_path has unsafe CPPC_EPP='$conf_epp' (must be in [$MIN_SAFE_EPP, $MAX_SAFE_EPP]; never 64)"
            return 1
        fi
        if [ "$actual" = "$conf_epp" ] || [ "$actual" = "128" ] || [ "$actual" = "160" ]; then
            echo "debug.phx_cppc_epp=$actual (safe; conf CPPC_EPP=$conf_epp, golden set {128, 160})"
            return 0
        fi
        echo "debug.phx_cppc_epp=$actual (does not match conf CPPC_EPP=$conf_epp or golden baseline {128, 160})"
        return 1
    fi
    if [ "$actual" = "128" ] || [ "$actual" = "160" ]; then
        echo "debug.phx_cppc_epp=$actual (matched verified golden baseline {128, 160})"
        return 0
    fi
    echo "debug.phx_cppc_epp=$actual (must be 128 or 160, or match safe CPPC_EPP in $conf_path; never 64)"
    return 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY_RUN=1; SELF_TEST=0; shift ;;
        --self-test) SELF_TEST=1; DRY_RUN=0; shift ;;
        --live) DRY_RUN=0; SELF_TEST=0; shift ;;
        --duration) [ $# -ge 2 ] || die_usage "--duration needs a value"; DURATION="$2"; shift 2 ;;
        --duration=*) DURATION="${1#--duration=}"; shift ;;
        --idle-ms) [ $# -ge 2 ] || die_usage "--idle-ms needs a value"; IDLE_MS="$2"; shift 2 ;;
        --idle-ms=*) IDLE_MS="${1#--idle-ms=}"; shift ;;
        --sample-sec) [ $# -ge 2 ] || die_usage "--sample-sec needs a value"; SAMPLE_SEC="$2"; shift 2 ;;
        --sample-sec=*) SAMPLE_SEC="${1#--sample-sec=}"; shift ;;
        --expect-epp) [ $# -ge 2 ] || die_usage "--expect-epp needs a value"; EXPECT_EPP="$2"; shift 2 ;;
        --expect-epp=*) EXPECT_EPP="${1#--expect-epp=}"; shift ;;
        --tune-conf) [ $# -ge 2 ] || die_usage "--tune-conf needs a value"; TUNE_CONF="$2"; shift 2 ;;
        --tune-conf=*) TUNE_CONF="${1#--tune-conf=}"; shift ;;
        --with-mix) WITH_MIX=1; shift ;;
        --out-dir) [ $# -ge 2 ] || die_usage "--out-dir needs a value"; OUT_DIR="$2"; shift 2 ;;
        --out-dir=*) OUT_DIR="${1#--out-dir=}"; shift ;;
        --baseline-sec) [ $# -ge 2 ] || die_usage "--baseline-sec needs a value"; BASELINE_SEC="$2"; shift 2 ;;
        --baseline-sec=*) BASELINE_SEC="${1#--baseline-sec=}"; shift ;;
        --allow-transient-edc-gfx) ALLOW_TRANSIENT_EDC_GFX=1; shift ;;
        --allow-transient-edc-gfx=*)
            ALLOW_TRANSIENT_EDC_GFX=1
            MAX_EDC_GFX_CONSEC="${1#--allow-transient-edc-gfx=}"
            MAX_EDC_GFX_CONSEC_SET=1
            shift ;;
        --max-edc-gfx-consec) [ $# -ge 2 ] || die_usage "--max-edc-gfx-consec needs a value"; MAX_EDC_GFX_CONSEC="$2"; MAX_EDC_GFX_CONSEC_SET=1; shift 2 ;;
        --max-edc-gfx-consec=*) MAX_EDC_GFX_CONSEC="${1#--max-edc-gfx-consec=}"; MAX_EDC_GFX_CONSEC_SET=1; shift ;;
        --max-temp-c) [ $# -ge 2 ] || die_usage "--max-temp-c needs a value"; MAX_SAFE_TEMP_C="$2"; shift 2 ;;
        --max-temp-c=*) MAX_SAFE_TEMP_C="${1#--max-temp-c=}"; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die_usage "unknown argument: $1" ;;
    esac
done

is_pos_int "$DURATION" || die_usage "--duration must be a positive integer"
is_nonneg_int "$IDLE_MS" || die_usage "--idle-ms must be a non-negative integer"
is_pos_int "$SAMPLE_SEC" || die_usage "--sample-sec must be a positive integer"
is_pos_int "$MIX_EVERY_SEC" || die_usage "PHX_SOAK_MIX_EVERY_SEC must be a positive integer"
is_nonneg_int "$BASELINE_SEC" || die_usage "--baseline-sec must be a non-negative integer"
is_pos_int "$MAX_EDC_GFX_CONSEC" || die_usage "--max-edc-gfx-consec must be a positive integer"
[ "$MAX_EDC_GFX_CONSEC" -le 10 ] || die_usage "--max-edc-gfx-consec must be <= 10 (bounded transient tolerance)"
if [ "$MAX_EDC_GFX_CONSEC_SET" = "1" ] && [ "$ALLOW_TRANSIENT_EDC_GFX" != "1" ]; then
    die_usage "--max-edc-gfx-consec requires --allow-transient-edc-gfx"
fi
is_pos_int "$MAX_SAFE_TEMP_C" && [ "$MAX_SAFE_TEMP_C" -ge 50 ] && [ "$MAX_SAFE_TEMP_C" -le 105 ] || \
    die_usage "--max-temp-c must be an integer in [50, 105]"
if [ -n "$EXPECT_EPP" ]; then
    is_safe_epp_value "$EXPECT_EPP" || die_usage "--expect-epp must be an integer in [$MIN_SAFE_EPP, $MAX_SAFE_EPP] (never 64)"
fi

run_self_test() {
    "$PYTHON_BIN" - "$SELF_PATH" <<'PY'
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

soak_sh = sys.argv[1]

FAKE_SYSCTL = r'''#!/usr/bin/env python3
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
    fault_key = os.environ.get("MOCK_TRIP_FAULT", "")
    if fault_key and name == fault_key and int(state.get("debug.phx_gfxoff_entries", "0")) >= 1:
        state[name] = "1"
        sf.write_text(json.dumps(state))
    if name in state:
        print(state[name])
        sys.exit(0)
    sys.exit(1)
sys.exit(1)
'''

def run_case(base: Path, name: str, epp: str, conf_text: str | None = None,
             trip_fault: str = "", extra_args: list[str] | None = None):
    cdir = base / name
    cdir.mkdir(parents=True, exist_ok=True)
    bdir = cdir / "bin"
    bdir.mkdir()
    sysctl = bdir / "sysctl"
    sysctl.write_text("#!" + sys.executable + "\n" + FAKE_SYSCTL)
    sysctl.chmod(0o755)
    pgrep = bdir / "pgrep"
    pgrep.write_text("#!/bin/bash\necho 4242\n")
    pgrep.chmod(0o755)
    ioreg = bdir / "ioreg"
    ioreg.write_text('#!/bin/bash\nprintf \'+-o PhxBringup\\n  {\\n    "phx-build" = 36\\n  }\\n\'\n')
    ioreg.chmod(0o755)
    sleep = bdir / "sleep"
    sleep.write_text("#!/bin/bash\nexit 0\n")
    sleep.chmod(0o755)

    state = {
        "debug.phx_pm_errors": "0",
        "debug.phx_hang_kills": "0",
        "debug.phx_soft_resets": "0",
        "debug.phx_uma_vram_faults": "0",
        "debug.phxfb_zc_faults": "0",
        "debug.phx_vcn_errors": "0",
        "debug.phxfb_hwcur_errors": "0",
        "debug.phx_cppc_epp": epp,
        "debug.phx_pm_stapm_cur_mw": "50",
        "debug.phx_pm_throttler": "0",
        "debug.phx_gfxoff_sdma_ok": "1",
        "debug.phx_gfxoff_errors": "0",
        "debug.phx_gfxoff_state": "0",
        "debug.phx_gfxoff_entries": "0",
        "debug.phx_gfxoff_wakes": "0",
        "debug.phx_gfxoff_reason": "0",
        "debug.phx_pm_socket_mw": "5000",
        "debug.phx_pm_apu_mw": "12000",
        "debug.phx_pm_vdd_mw": "6000",
        "debug.phx_pm_gfxclk": "800",
        "debug.phx_pm_busy": "0",
        "debug.phx_pm_gfx_temp": "4100",
        "debug.phx_pm_soc_temp": "3900",
        "debug.phx_pm_throttler_mask_seen": "0",
        "debug.phx_pm_edc_gfx_count": "0",
        "debug.phx_pm_edc_gfx_consec": "0",
        "debug.phx_pm_edc_gfx_max_consec": "0",
        "debug.phx_pm_throttler_hard_count": "0",
        "debug.phxfb_zc_flips": "10",
        "debug.phxfb_vbl_late_us_sum": "0",
        "debug.phx_gfxoff": "0",
        "debug.phx_gfxoff_ms": "500",
    }
    sf = cdir / "state.json"
    wf = cdir / "writes.log"
    sf.write_text(json.dumps(state))
    wf.write_text("")
    conf = cdir / "power-tune.conf"
    if conf_text is not None:
        conf.write_text(conf_text)
    out = cdir / "out"
    env = dict(os.environ,
               PHX_SOAK_SYSCTL_BIN=str(sysctl),
               PHX_SOAK_PGREP_BIN=str(pgrep),
               PHX_SOAK_IOREG_BIN=str(ioreg),
               PHX_SOAK_SLEEP_BIN=str(sleep),
               PHX_SOAK_PYTHON_BIN=sys.executable,
               PHX_SOAK_PHXCTL_BIN=str(cdir / "no-phxctl"),
               PHX_SOAK_TUNE_CONF=str(conf),
               MOCK_STATE=str(sf),
               MOCK_WRITES=str(wf),
               MOCK_TRIP_FAULT=trip_fault)
    cmd = ["/bin/bash", soak_sh, "--live", "--duration", "2", "--sample-sec", "1",
           "--out-dir", str(out)] + (extra_args or [])
    res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=20)
    writes = wf.read_text().splitlines()
    summary = json.loads((out / "summary.json").read_text()) if (out / "summary.json").exists() else None
    return res, writes, summary

with tempfile.TemporaryDirectory(prefix="phx_gfxoff_selftest_") as td:
    base = Path(td)
    # 1. Golden baseline CPPC_EPP=160 (ThinkBook 16 G6+ AHP) must PASS.
    r, w, s = run_case(base, "epp160", "160", conf_text="CPPC_EPP=160\n")
    assert r.returncode == 0, f"EPP=160 failed: {r.stdout}\n{r.stderr}"
    assert s and s["pass"] is True and s["config"]["cppc_epp"] == 160, s
    assert w[-1] == "debug.phx_gfxoff=0", w

    # 2. Legacy/generic golden baseline CPPC_EPP=128 must PASS.
    r, w, s = run_case(base, "epp128", "128", conf_text="CPPC_EPP=128\n")
    assert r.returncode == 0, f"EPP=128 failed: {r.stdout}\n{r.stderr}"
    assert s and s["pass"] is True and s["config"]["cppc_epp"] == 128, s
    assert w[-1] == "debug.phx_gfxoff=0", w

    # 3. Unsafe CPPC_EPP=64 must fail closed in preflight with zero sysctl writes.
    r, w, _ = run_case(base, "epp64", "64", conf_text="CPPC_EPP=160\n")
    assert r.returncode != 0, f"EPP=64 unexpectedly passed: {r.stdout}"
    assert w == [], f"EPP=64 mutated sysctls: {w}"

    # 4. Non-zero fault delta during soak must abort, disarm GFXOFF, and record pass=false.
    r, w, s = run_case(base, "fault", "160", conf_text="CPPC_EPP=160\n",
                       trip_fault="debug.phx_vcn_errors")
    assert r.returncode != 0, f"Fault delta did not abort: {r.stdout}"
    assert w and w[-1] == "debug.phx_gfxoff=0", w
    assert s and s["pass"] is False and "debug.phx_vcn_errors" in s["abort_reason"], s

print("phx_gfxoff_soak: self-test OK (EPP=160 pass, EPP=128 pass, EPP=64 fail-closed, fault-delta abort)")
PY
}

if [ "$SELF_TEST" = "1" ]; then
    run_self_test
    exit $?
fi

if [ "$DRY_RUN" = "1" ]; then
    echo "phx_gfxoff_soak: DRY-RUN (offline; zero sysctl/GPU/MMIO/mesboot calls)"
    echo "  duration_s=$DURATION idle_ms=$IDLE_MS sample_sec=$SAMPLE_SEC with_mix=$WITH_MIX baseline_sec=$BASELINE_SEC"
    if [ "$ALLOW_TRANSIENT_EDC_GFX" = "1" ]; then
        echo "  throttler_policy: opt-in transient EDC_GFX allowed (max_consec=$MAX_EDC_GFX_CONSEC, max_temp_c=$MAX_SAFE_TEMP_C; hard thermal/TDC/PROCHOT/EDC_CPU bits always abort)"
    else
        echo "  throttler_policy: strict (any nonzero debug.phx_pm_throttler fails closed; use --allow-transient-edc-gfx[=N] to opt in)"
    fi
    echo "  csv_fields: gfxoff_entries,gfxoff_refusals,gfxoff_errors,gfxoff_active,socket_mw,apu_mw,gfxclk,busy,gfx_temp,zc_flips,vbl_late_us,windowserver_pid,phx_pm_errors,phx_hang_kills,phx_soft_resets,phx_uma_vram_faults,phxfb_zc_faults,phx_vcn_errors,phxfb_hwcur_errors,throttler,throttler_mask_seen,edc_gfx_count,edc_gfx_consec,edc_gfx_max_consec,throttler_hard_count,vdd_mw,soc_temp,sdma_ok"
    echo "  preflight: 7-fault guard==0 (5 core + optional VCN/HW-cursor), WindowServer PID, PhxBringup build 36, SDMA0 unhalted, CPPC_EPP in {128,160} or safe $TUNE_CONF (>=96, never 64), StapmCurrentLimit/throttler"
    echo "  live_keys: sysctl debug.phx_gfxoff_sdma_ok + debug.phx_gfxoff_* + debug.phx_pm_throttler{,_mask_seen} + debug.phx_pm_edc_gfx_{count,consec,max_consec} + debug.phx_pm_throttler_hard_count; ioreg phx-sdma0-halted/phx-gfxoff-enabled/phx-gfxoff-entries"
    if [ "$WITH_MIX" = "1" ]; then
        echo "  mix: quiet idle + Wave32 Metal compute (NVMTL_COMPUTE_WAVE_SIZE=32, RADV_PERFTEST=cswave32) + VCN probe bursts every ${MIX_EVERY_SEC}s"
    fi
    echo "  abort: fault increment, gfxoff_errors>0, WindowServer PID change, SDMA0 halted, throttler hard/sustained EDC_GFX (or any nonzero in strict mode), SIGINT/SIGTERM -> sysctl -w debug.phx_gfxoff=0"
    echo "phx_gfxoff_soak: dry-run OK"
    exit 0
fi

have_cmd() {
    if [ "${1#/}" != "$1" ]; then
        [ -x "$1" ]
    else
        command -v "$1" >/dev/null 2>&1
    fi
}

sysctl_val() {
    local v
    v="$("$SYSCTL_BIN" -n "$1" 2>/dev/null | head -n1)"
    printf '%s' "$v" | tr -d '[:space:]'
}

pgrep_ws() {
    "$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 | tr -d '[:space:]'
}

phxctl_reg_read() {
    local reg="$1" out line val
    have_cmd "$PHXCTL_BIN" || return 1
    out="$("$PHXCTL_BIN" regs "$reg" 2>/dev/null)" || return 1
    line="$(printf '%s\n' "$out" | head -n1)"
    val="$(printf '%s\n' "$line" | sed -n 's/.*: *\(0x[0-9a-fA-F][0-9a-fA-F]*\).*/\1/p')"
    [ -n "$val" ] || return 1
    printf '%s\n' "$val"
}

check_sdma_unhalted() {
    local ioreg_text="${1:-}" ok f32 cntl cgcg ioreg_halted
    ok="$(sysctl_val debug.phx_gfxoff_sdma_ok)"
    if [ "$ok" = "1" ]; then
        echo "sysctl debug.phx_gfxoff_sdma_ok=1"
        return 0
    fi
    if [ "$ok" = "0" ]; then
        echo "sysctl debug.phx_gfxoff_sdma_ok=0 (SDMA0 halted)"
        return 1
    fi
    # Stage S2 reconciliation: kKextBuild=36 has no debug.phx_sdma6_* sysctls. The ioreg property
    # phx-sdma0-halted is the same sdmaOk snapshot (0 unhalted, 1 halted, -1 / 0xFFFF... sentinel unsampled).
    if [ -n "$ioreg_text" ]; then
        ioreg_halted="$(printf '%s\n' "$ioreg_text" | sed -n 's/.*"phx-sdma0-halted" = \([0-9-][0-9]*\).*/\1/p' | head -n1)"
        if [ "$ioreg_halted" = "0" ]; then
            echo "ioreg phx-sdma0-halted=0 (SDMA0 unhalted)"
            return 0
        fi
        if [ "$ioreg_halted" = "1" ]; then
            echo "ioreg phx-sdma0-halted=1 (SDMA0 halted)"
            return 1
        fi
    fi
    if have_cmd "$PHXCTL_BIN"; then
        f32="$(phxctl_reg_read 0xF89A)" || return 1
        cntl="$(phxctl_reg_read 0x127C)" || return 1
        cgcg="$(phxctl_reg_read 0x12BC)" || return 1
        case "$f32$cntl$cgcg" in *[!0-9a-fA-FxX]*) return 1 ;; esac
        if [ $(( f32 & 1 )) -eq 0 ] && [ $(( cntl & 0x10000000 )) -ne 0 ] && [ $(( cgcg & 2 )) -ne 0 ]; then
            echo "phxctl SDMA0 unhalted: F32=$f32 CNTL=$cntl CGCG=$cgcg"
            return 0
        fi
        echo "phxctl SDMA0 halted/not ready: F32=$f32 CNTL=$cntl CGCG=$cgcg"
        return 1
    fi
    echo "cannot determine SDMA0 unhalted state (debug.phx_gfxoff_sdma_ok='$ok', phxctl unavailable)"
    return 1
}

# Preflight SMU13 ThrottlerStatus policy. Strict default: any nonzero mask fails closed. Opt-in: benign
# power-limit status bits (0..3) and isolated transient EDC_GFX (bit 12) within the consecutive bound are
# tolerated only when temperatures are safe and no hard bit (thermal/TDC/VR/PROCHOT/EDC_CPU/reserved) is set.
preflight_throttler_check() {
    local mask="$1" consec gfx_temp soc_temp msg
    if [ -z "$mask" ]; then
        die_preflight "debug.phx_pm_throttler missing (cannot verify PM throttle state)"
    fi
    if ! is_nonneg_int "$mask" || [ "$mask" -gt 65535 ]; then
        die_preflight "debug.phx_pm_throttler='$mask' (not a valid 16-bit ThrottlerStatus mask)"
    fi
    if [ $(( mask & THROTTLER_HARD_MASK )) -ne 0 ]; then
        die_preflight "debug.phx_pm_throttler=$mask has thermal/TDC/PROCHOT/EDC_CPU/reserved hard bit(s) (fail-closed)"
    fi
    if [ "$ALLOW_TRANSIENT_EDC_GFX" != "1" ]; then
        if [ "$mask" -ne 0 ]; then
            die_preflight "debug.phx_pm_throttler=$mask (must be 0 before soak; strict mode; use --allow-transient-edc-gfx for bounded transient EDC_GFX)"
        fi
        log "preflight: throttler strict mask=0"
        return 0
    fi
    if [ $(( mask & THROTTLER_EDC_GFX_BIT )) -ne 0 ]; then
        consec="$(sysctl_val debug.phx_pm_edc_gfx_consec)"
        if is_nonneg_int "$consec" && [ "$consec" -gt "$MAX_EDC_GFX_CONSEC" ]; then
            die_preflight "sustained EDC_GFX at preflight: debug.phx_pm_edc_gfx_consec=$consec > $MAX_EDC_GFX_CONSEC (mask=$mask)"
        fi
        gfx_temp="$(sysctl_val debug.phx_pm_gfx_temp)"
        soc_temp="$(sysctl_val debug.phx_pm_soc_temp)"
        msg="$(check_temp_safe "$gfx_temp" debug.phx_pm_gfx_temp)" || \
            die_preflight "EDC_GFX at preflight with unsafe temperature: $msg"
        msg="$(check_temp_safe "$soc_temp" debug.phx_pm_soc_temp)" || \
            die_preflight "EDC_GFX at preflight with unsafe temperature: $msg"
        log "preflight: transient EDC_GFX tolerated (mask=$mask consec=${consec:-unknown} max=$MAX_EDC_GFX_CONSEC gfx_temp=$gfx_temp soc_temp=$soc_temp)"
    else
        log "preflight: throttler mask=$mask (benign power-limit bits only under opt-in transient EDC_GFX policy)"
    fi
}

# ---- Pre-flight (read-only) ----------------------------------------------
for tool in "$SYSCTL_BIN" "$PGREP_BIN" "$IOREG_BIN" "$PYTHON_BIN"; do
    have_cmd "$tool" || die_preflight "required command not found: $tool"
done

for c in $FAULT_COUNTERS; do
    v="$(sysctl_val "$c")"
    [ "$v" = "0" ] || die_preflight "$c='${v:-missing}' (must be 0 before soak)"
done

ACTIVE_EXTRA_FAULTS=""
for c in $EXTRA_FAULT_COUNTERS; do
    v="$(sysctl_val "$c")"
    if [ -n "$v" ]; then
        [ "$v" = "0" ] || die_preflight "$c='$v' (must be 0 before soak)"
        ACTIVE_EXTRA_FAULTS="$ACTIVE_EXTRA_FAULTS $c"
    fi
done

WS_PID="$(pgrep_ws)"
case "$WS_PID" in
    ''|*[!0-9]*) die_preflight "WindowServer PID not found (pgrep -x WindowServer)" ;;
esac

bringup_ioreg="$("$IOREG_BIN" -r -w0 -c PhxBringup 2>/dev/null)"
if ! printf '%s\n' "$bringup_ioreg" | grep -Eq '"phx-build" = 36([^0-9]|$)'; then
    die_preflight "PhxBringup build 36 not found in ioreg"
fi

sdma_info="$(check_sdma_unhalted "$bringup_ioreg")" || die_preflight "SDMA0 unhalted state check failed: $sdma_info"
log "preflight: $sdma_info"
ioreg_gfxoff_enabled="$(printf '%s\n' "$bringup_ioreg" | sed -n 's/.*"phx-gfxoff-enabled" = \([^,}]*\).*/\1/p' | head -n1 | tr -d '[:space:]')"
ioreg_gfxoff_entries="$(printf '%s\n' "$bringup_ioreg" | sed -n 's/.*"phx-gfxoff-entries" = \([0-9][0-9]*\).*/\1/p' | head -n1)"
if [ -n "$ioreg_gfxoff_enabled" ] || [ -n "$ioreg_gfxoff_entries" ]; then
    log "preflight: ioreg phx-gfxoff-enabled=${ioreg_gfxoff_enabled:-missing} phx-gfxoff-entries=${ioreg_gfxoff_entries:-missing}"
fi

CPPC_EPP="$(sysctl_val debug.phx_cppc_epp)"
epp_msg="$(validate_cppc_epp "$CPPC_EPP" "$EXPECT_EPP" "$TUNE_CONF")" || die_preflight "$epp_msg"
log "preflight: $epp_msg"

# Optional STAPM / throttler preflight sanity (fail closed on active throttler or collapsed STAPM < 25 W).
STAPM_CUR_W="$(sysctl_val debug.phx_pm_stapm_cur_mw)"
if [ -n "$STAPM_CUR_W" ] && is_nonneg_int "$STAPM_CUR_W" && [ "$STAPM_CUR_W" -gt 0 ] && [ "$STAPM_CUR_W" -lt 25 ]; then
    die_preflight "debug.phx_pm_stapm_cur_mw=${STAPM_CUR_W}W (< 25W; EC STAPM cliff active)"
fi
PM_THROTTLER="$(sysctl_val debug.phx_pm_throttler)"
preflight_throttler_check "$PM_THROTTLER"

GFXOFF_ERRORS_BASE="$(sysctl_val debug.phx_gfxoff_errors)"
[ -n "$GFXOFF_ERRORS_BASE" ] || GFXOFF_ERRORS_BASE=0
if [ "$GFXOFF_ERRORS_BASE" != "0" ]; then
    die_preflight "debug.phx_gfxoff_errors=$GFXOFF_ERRORS_BASE (must be 0 before soak)"
fi

if [ "$WITH_MIX" = "1" ]; then
    have_cmd "$METAL_BIN" || die_preflight "--with-mix requires executable $METAL_BIN (build build/ai/phx_mtl_audit)"
    have_cmd "$VCN_SCRIPT" || die_preflight "--with-mix requires executable $VCN_SCRIPT"
fi

if [ -z "$OUT_DIR" ]; then
    OUT_DIR="$ROOT/build/gfxoff-soak-$(date -u '+%Y%m%d-%H%M%SZ')"
fi
mkdir -p "$OUT_DIR" || die_preflight "cannot create output directory $OUT_DIR"
CSV_OUT="$OUT_DIR/soak.csv"
JSON_OUT="$OUT_DIR/summary.json"
MIX_LOG="$OUT_DIR/mix.log"

BASE_ENTRIES="$(sysctl_val debug.phx_gfxoff_entries)"
BASE_WAKES="$(sysctl_val debug.phx_gfxoff_wakes)"
BASE_ZC="$(sysctl_val debug.phxfb_zc_flips)"

CSV_HEADER="timestamp,elapsed_s,phase,gfxoff_entries,gfxoff_refusals,gfxoff_errors,gfxoff_active,gfxoff_state,gfxoff_wakes,gfxoff_reason,socket_mw,apu_mw,gfxclk,busy,gfx_temp,zc_flips,vbl_late_us,windowserver_pid,phx_pm_errors,phx_hang_kills,phx_soft_resets,phx_uma_vram_faults,phxfb_zc_faults,phx_vcn_errors,phxfb_hwcur_errors,throttler,throttler_mask_seen,edc_gfx_count,edc_gfx_consec,edc_gfx_max_consec,throttler_hard_count,vdd_mw,soc_temp,sdma_ok"
printf '%s\n' "$CSV_HEADER" > "$CSV_OUT" || die_preflight "cannot write $CSV_OUT"

START_EPOCH="$(date +%s)"
SOAK_START_EPOCH="$START_EPOCH"
ABORT_REASON=""
FINALIZED=0
ARMED=0
SHELL_EDC_CONSEC=0
LAST_WS_PID="$WS_PID"
LAST_SOCKET_MW=""
LAST_APU_MW=""
LAST_GFXCLK=""
LAST_BUSY=""
LAST_GFX_TEMP=""

write_summary() {
    local rc="$1"
    [ -f "$CSV_OUT" ] || return 0
    SOAK_ABORT_REASON="$ABORT_REASON" \
    SOAK_RC="$rc" \
    SOAK_DURATION="$DURATION" \
    SOAK_IDLE_MS="$IDLE_MS" \
    SOAK_SAMPLE_SEC="$SAMPLE_SEC" \
    SOAK_WITH_MIX="$WITH_MIX" \
    SOAK_BASELINE_SEC="$BASELINE_SEC" \
    SOAK_ALLOW_TRANSIENT_EDC_GFX="$ALLOW_TRANSIENT_EDC_GFX" \
    SOAK_MAX_EDC_GFX_CONSEC="$MAX_EDC_GFX_CONSEC" \
    SOAK_MAX_SAFE_TEMP_C="$MAX_SAFE_TEMP_C" \
    SOAK_WS_PID="$WS_PID" \
    SOAK_CPPC_EPP="$CPPC_EPP" \
    SOAK_STAPM_CUR_W="$STAPM_CUR_W" \
    SOAK_BASE_ENTRIES="$BASE_ENTRIES" \
    SOAK_BASE_WAKES="$BASE_WAKES" \
    SOAK_BASE_ZC="$BASE_ZC" \
    "$PYTHON_BIN" - "$CSV_OUT" "$JSON_OUT" <<'PY'
import csv, json, os, sys

csv_path, json_path = sys.argv[1], sys.argv[2]
with open(csv_path, newline="") as fh:
    rows = list(csv.DictReader(fh))

def num(row, key):
    v = (row.get(key) or "").strip()
    if v == "":
        return None
    try:
        return int(v)
    except ValueError:
        try:
            return float(v)
        except ValueError:
            return None

def series(key):
    return [num(r, key) for r in rows if num(r, key) is not None]

def env_int(key):
    v = (os.environ.get(key) or "").strip()
    try:
        return int(v)
    except ValueError:
        return None

def avg(vals):
    return round(sum(vals) / len(vals), 3) if vals else None

def phase_vals(subset, key):
    return [num(r, key) for r in subset if num(r, key) is not None]

fault_keys = ["phx_pm_errors", "phx_hang_kills", "phx_soft_resets",
              "phx_uma_vram_faults", "phxfb_zc_faults"]
optional_fault_keys = ["phx_vcn_errors", "phxfb_hwcur_errors"]
faults = {}
for key in fault_keys:
    vals = series(key)
    faults[key] = {"max": max(vals) if vals else None,
                   "last": vals[-1] if vals else None,
                   "all_zero": all(v == 0 for v in vals) and bool(vals)}
for key in optional_fault_keys:
    vals = series(key)
    if vals:
        faults[key] = {"max": max(vals),
                       "last": vals[-1],
                       "all_zero": all(v == 0 for v in vals)}

entries = series("gfxoff_entries")
wakes = series("gfxoff_wakes")
zc = series("zc_flips")
errors = series("gfxoff_errors")
base_entries = env_int("SOAK_BASE_ENTRIES")
base_wakes = env_int("SOAK_BASE_WAKES")
base_zc = env_int("SOAK_BASE_ZC")
entries_delta = (entries[-1] - base_entries) if entries and base_entries is not None else None
wakes_delta = (wakes[-1] - base_wakes) if wakes and base_wakes is not None else None
zc_delta = (zc[-1] - base_zc) if zc and base_zc is not None else None
active_samples = sum(1 for r in rows if (r.get("gfxoff_active") or "").strip() == "1")
ws_vals = [r.get("windowserver_pid") for r in rows]
ws_expected = os.environ.get("SOAK_WS_PID", "")
ws_ok = bool(ws_vals) and all(v == ws_expected for v in ws_vals)
minmax = {}
for key in ("socket_mw", "apu_mw", "vdd_mw", "gfxclk", "busy", "gfx_temp", "soc_temp", "vbl_late_us"):
    vals = series(key)
    minmax[key] = {
        "avg": round(sum(vals) / len(vals), 3) if vals else None,
        "min": min(vals) if vals else None,
        "max": max(vals) if vals else None,
        "last": vals[-1] if vals else None,
    }

# ---- SMU13 ThrottlerStatus bit histogram + transient/sustained diagnostics --------------------------------
bit_names = ["spl", "fppt", "sppt", "sppt_apu", "thm_core", "thm_gfx", "thm_soc",
             "tdc_vdd", "tdc_soc", "prochot_cpu", "prochot_gfx", "edc_cpu", "edc_gfx"]
bit_hist = {name: 0 for name in bit_names}
bit_hist["reserved_13_15"] = 0
mask_hist = {}
throttler_vals = [int(v) for v in series("throttler")]
mask_or = 0
hard_samples = 0
edc_samples = 0
run = 0
max_run = 0
for m in throttler_vals:
    mask_hist[str(m)] = mask_hist.get(str(m), 0) + 1
    mask_or |= m
    for i, name in enumerate(bit_names):
        if m & (1 << i):
            bit_hist[name] += 1
    if m & 0xE000:
        bit_hist["reserved_13_15"] += 1
    if m & 61424:
        hard_samples += 1
    if m & 4096:
        edc_samples += 1
        run += 1
        if run > max_run:
            max_run = run
    else:
        run = 0
mask_seen_kernel = series("throttler_mask_seen")
edc_count_kernel = series("edc_gfx_count")
edc_consec_kernel = series("edc_gfx_consec")
edc_max_kernel = series("edc_gfx_max_consec")
hard_count_kernel = series("throttler_hard_count")
kernel_mask_last = int(mask_seen_kernel[-1]) if mask_seen_kernel else None
kernel_edc_count_last = int(edc_count_kernel[-1]) if edc_count_kernel else None
kernel_edc_consec_last = int(edc_consec_kernel[-1]) if edc_consec_kernel else None
kernel_edc_max = int(max(edc_max_kernel)) if edc_max_kernel else None
kernel_hard_count_last = int(hard_count_kernel[-1]) if hard_count_kernel else None

allow_transient = os.environ.get("SOAK_ALLOW_TRANSIENT_EDC_GFX") == "1"
max_edc_consec = env_int("SOAK_MAX_EDC_GFX_CONSEC")
if max_edc_consec is None:
    max_edc_consec = 2
strict_throttler_ok = allow_transient or all(m == 0 for m in throttler_vals)
hard_ok = hard_samples == 0
if allow_transient:
    edc_ok = (max_run <= max_edc_consec and
              (kernel_edc_max is None or kernel_edc_max <= max_edc_consec))
else:
    edc_ok = edc_samples == 0
throttler_ok = bool(throttler_vals) and strict_throttler_ok and hard_ok and edc_ok
throttler_summary = {
    "policy": "opt-in-transient-edc-gfx" if allow_transient else "strict",
    "allow_transient_edc_gfx": allow_transient,
    "max_edc_gfx_consec": max_edc_consec,
    "max_temp_c": env_int("SOAK_MAX_SAFE_TEMP_C"),
    "samples": len(throttler_vals),
    "mask_seen_or": mask_or,
    "mask_seen_kernel_last": kernel_mask_last,
    "hard_bit_samples": hard_samples,
    "edc_gfx_samples": edc_samples,
    "max_consecutive_edc_gfx_csv": max_run,
    "kernel_edc_gfx_count_last": kernel_edc_count_last,
    "kernel_edc_gfx_consec_last": kernel_edc_consec_last,
    "kernel_edc_gfx_max_consec": kernel_edc_max,
    "kernel_hard_count_last": kernel_hard_count_last,
    "bit_histogram": bit_hist,
    "mask_histogram": mask_hist,
    "ok": throttler_ok,
}

# ---- idle-power A/B report (baseline GFXOFF-OFF vs soak window) -------------------------------------------
baseline_rows = [r for r in rows if (r.get("phase") or "").strip() == "baseline"]
soak_rows = [r for r in rows if (r.get("phase") or "").strip() != "baseline"]
idle_rows = [r for r in rows if (r.get("phase") or "").strip() == "idle"]
ab_keys = ("socket_mw", "apu_mw", "vdd_mw", "gfxclk", "busy", "gfx_temp", "soc_temp")
baseline_avg = {k: avg(phase_vals(baseline_rows, k)) for k in ab_keys}
soak_avg = {k: avg(phase_vals(soak_rows, k)) for k in ab_keys}
idle_avg = {k: avg(phase_vals(idle_rows, k)) for k in ab_keys}
delta_soak = {
    k: (round(soak_avg[k] - baseline_avg[k], 3)
        if soak_avg[k] is not None and baseline_avg[k] is not None else None)
    for k in ab_keys
}
delta_idle = {
    k: (round(idle_avg[k] - baseline_avg[k], 3)
        if idle_avg[k] is not None and baseline_avg[k] is not None else None)
    for k in ab_keys
}
idle_power_ab = {
    "ready": bool(baseline_rows) and bool(soak_rows),
    "baseline_samples": len(baseline_rows),
    "soak_samples": len(soak_rows),
    "idle_samples": len(idle_rows),
    "baseline": baseline_avg,
    "soak": soak_avg,
    "idle": idle_avg,
    "delta_soak_minus_baseline": delta_soak,
    "delta_idle_minus_baseline": delta_idle,
    "gfxoff_entries_delta": entries_delta,
    "gfxoff_wakes_delta": wakes_delta,
    "gfxoff_errors_max": max(errors) if errors else None,
    "throttler_bit_histogram": bit_hist,
}

abort_reason = os.environ.get("SOAK_ABORT_REASON", "")
rc = env_int("SOAK_RC")
rc = 0 if rc is None else rc
errors_max = max(errors) if errors else None
pass_soak = (
    rc == 0 and abort_reason == "" and bool(rows) and ws_ok and
    all(f["all_zero"] for f in faults.values()) and
    errors_max == 0 and entries_delta is not None and entries_delta > 0 and
    throttler_ok
)
summary = {
    "tool": "phx-gfxoff-soak",
    "abort_reason": abort_reason,
    "exit_code": rc,
    "pass": pass_soak,
    "config": {
        "duration_s": env_int("SOAK_DURATION"),
        "idle_ms": env_int("SOAK_IDLE_MS"),
        "sample_sec": env_int("SOAK_SAMPLE_SEC"),
        "with_mix": os.environ.get("SOAK_WITH_MIX") == "1",
        "baseline_sec": env_int("SOAK_BASELINE_SEC"),
        "allow_transient_edc_gfx": allow_transient,
        "max_edc_gfx_consec": max_edc_consec,
        "max_temp_c": env_int("SOAK_MAX_SAFE_TEMP_C"),
        "expected_windowserver_pid": ws_expected,
        "cppc_epp": env_int("SOAK_CPPC_EPP"),
        "stapm_cur_w": env_int("SOAK_STAPM_CUR_W"),
    },
    "csv": csv_path,
    "samples": len(rows),
    "first_timestamp": rows[0].get("timestamp") if rows else None,
    "last_timestamp": rows[-1].get("timestamp") if rows else None,
    "gfxoff": {
        "entries_base": base_entries,
        "entries_last": entries[-1] if entries else None,
        "entries_delta": entries_delta,
        "wakes_base": base_wakes,
        "wakes_last": wakes[-1] if wakes else None,
        "wakes_delta": wakes_delta,
        "errors_max": errors_max,
        "errors_last": errors[-1] if errors else None,
        "active_samples": active_samples,
        "state_last": rows[-1].get("gfxoff_state") if rows else None,
        "reason_last": rows[-1].get("gfxoff_reason") if rows else None,
        "sdma_ok_last": rows[-1].get("sdma_ok") if rows else None,
    },
    "power": minmax,
    "throttler": throttler_summary,
    "idle_power_ab": idle_power_ab,
    "zc_flips_delta": zc_delta,
    "fault_counters": faults,
    "windowserver_pid_stable": ws_ok,
    "windowserver_pid_seen": sorted(set(v for v in ws_vals if v is not None)),
}
with open(json_path, "w") as fh:
    json.dump(summary, fh, indent=2, sort_keys=True)
    fh.write("\n")
PY
}

on_exit() {
    local rc=$?
    [ "$FINALIZED" = "1" ] && return
    FINALIZED=1
    if [ "$ARMED" = "1" ]; then
        "$SYSCTL_BIN" -w debug.phx_gfxoff=0 >/dev/null 2>&1 || true
        ARMED=0
        log "restored debug.phx_gfxoff=0"
    fi
    if write_summary "$rc"; then
        if grep -q '"pass": true' "$JSON_OUT" 2>/dev/null; then
            log "summary: $JSON_OUT (pass=true)"
        else
            log "summary: $JSON_OUT (pass=false)"
        fi
    else
        log "WARN: failed writing summary $JSON_OUT"
    fi
    if [ -n "$ABORT_REASON" ]; then
        echo "phx_gfxoff_soak: FAILED: $ABORT_REASON (rc=$rc csv=$CSV_OUT json=$JSON_OUT)" >&2
    fi
    exit "$rc"
}

handle_signal() {
    ABORT_REASON="signal-$1"
    log "signal $1 received: aborting soak"
    exit "$2"
}

abort_soak() {
    ABORT_REASON="$1"
    log "ABORT: $ABORT_REASON"
    for c in $FAULT_COUNTERS $ACTIVE_EXTRA_FAULTS; do
        log "  telemetry $c=$(sysctl_val "$c")"
    done
    log "  telemetry gfxoff_state=$(sysctl_val debug.phx_gfxoff_state) entries=$(sysctl_val debug.phx_gfxoff_entries) wakes=$(sysctl_val debug.phx_gfxoff_wakes) errors=$(sysctl_val debug.phx_gfxoff_errors) reason=$(sysctl_val debug.phx_gfxoff_reason) sdma_ok=$(sysctl_val debug.phx_gfxoff_sdma_ok)"
    log "  telemetry windowserver_pid=$(pgrep_ws) expected=$WS_PID socket_mw=$(sysctl_val debug.phx_pm_socket_mw) apu_mw=$(sysctl_val debug.phx_pm_apu_mw) vdd_mw=$(sysctl_val debug.phx_pm_vdd_mw) gfxclk=$(sysctl_val debug.phx_pm_gfxclk) gfx_temp=$(sysctl_val debug.phx_pm_gfx_temp) soc_temp=$(sysctl_val debug.phx_pm_soc_temp) throttler=$(sysctl_val debug.phx_pm_throttler)"
    exit 1
}

sample_and_check() {
    local phase="$1" now elapsed ts
    local entries refusals errors active state wakes reason
    local socket_mw apu_mw gfxclk busy gfx_temp zc_flips vbl_late ws_now
    local pm_err hang_kills soft_resets uma_faults zc_faults vcn_err hwcur_err c v
    local throttler mask_seen edc_count edc_consec edc_max_consec hard_count vdd_mw soc_temp sdma_ok
    local eff_consec tmsg
    now="$(date +%s)"
    elapsed=$((now - START_EPOCH))
    ts="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"

    entries="$(sysctl_val debug.phx_gfxoff_entries)"
    errors="$(sysctl_val debug.phx_gfxoff_errors)"
    refusals="$errors"
    state="$(sysctl_val debug.phx_gfxoff_state)"
    active=0
    [ "$state" = "2" ] && active=1
    wakes="$(sysctl_val debug.phx_gfxoff_wakes)"
    reason="$(sysctl_val debug.phx_gfxoff_reason)"
    socket_mw="$(sysctl_val debug.phx_pm_socket_mw)"
    apu_mw="$(sysctl_val debug.phx_pm_apu_mw)"
    vdd_mw="$(sysctl_val debug.phx_pm_vdd_mw)"
    gfxclk="$(sysctl_val debug.phx_pm_gfxclk)"
    busy="$(sysctl_val debug.phx_pm_busy)"
    gfx_temp="$(sysctl_val debug.phx_pm_gfx_temp)"
    soc_temp="$(sysctl_val debug.phx_pm_soc_temp)"
    zc_flips="$(sysctl_val debug.phxfb_zc_flips)"
    vbl_late="$(sysctl_val debug.phxfb_vbl_late_us_sum)"
    ws_now="$(pgrep_ws)"
    pm_err="$(sysctl_val debug.phx_pm_errors)"
    hang_kills="$(sysctl_val debug.phx_hang_kills)"
    soft_resets="$(sysctl_val debug.phx_soft_resets)"
    uma_faults="$(sysctl_val debug.phx_uma_vram_faults)"
    zc_faults="$(sysctl_val debug.phxfb_zc_faults)"
    vcn_err="$(sysctl_val debug.phx_vcn_errors)"
    hwcur_err="$(sysctl_val debug.phxfb_hwcur_errors)"
    throttler="$(sysctl_val debug.phx_pm_throttler)"
    mask_seen="$(sysctl_val debug.phx_pm_throttler_mask_seen)"
    edc_count="$(sysctl_val debug.phx_pm_edc_gfx_count)"
    edc_consec="$(sysctl_val debug.phx_pm_edc_gfx_consec)"
    edc_max_consec="$(sysctl_val debug.phx_pm_edc_gfx_max_consec)"
    hard_count="$(sysctl_val debug.phx_pm_throttler_hard_count)"
    sdma_ok="$(sysctl_val debug.phx_gfxoff_sdma_ok)"

    LAST_SOCKET_MW="$socket_mw"; LAST_APU_MW="$apu_mw"; LAST_GFXCLK="$gfxclk"
    LAST_BUSY="$busy"; LAST_GFX_TEMP="$gfx_temp"; LAST_WS_PID="$ws_now"

    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$ts" "$elapsed" "$phase" "$entries" "$refusals" "$errors" "$active" "$state" \
        "$wakes" "$reason" "$socket_mw" "$apu_mw" "$gfxclk" "$busy" "$gfx_temp" \
        "$zc_flips" "$vbl_late" "$ws_now" "$pm_err" "$hang_kills" "$soft_resets" \
        "$uma_faults" "$zc_faults" "$vcn_err" "$hwcur_err" \
        "$throttler" "$mask_seen" "$edc_count" "$edc_consec" "$edc_max_consec" "$hard_count" \
        "$vdd_mw" "$soc_temp" "$sdma_ok" >> "$CSV_OUT"

    if [ "$ws_now" != "$WS_PID" ]; then
        abort_soak "WindowServer PID changed $WS_PID->${ws_now:-missing}"
    fi
    for pair in "debug.phx_pm_errors=$pm_err" "debug.phx_hang_kills=$hang_kills" \
                "debug.phx_soft_resets=$soft_resets" "debug.phx_uma_vram_faults=$uma_faults" \
                "debug.phxfb_zc_faults=$zc_faults"; do
        c="${pair%%=*}"
        v="${pair#*=}"
        [ "$v" = "0" ] || abort_soak "fault counter $c=${v:-missing}"
    done
    for c in $ACTIVE_EXTRA_FAULTS; do
        v=""
        case "$c" in
            debug.phx_vcn_errors) v="$vcn_err" ;;
            debug.phxfb_hwcur_errors) v="$hwcur_err" ;;
        esac
        [ "$v" = "0" ] || abort_soak "fault counter $c=${v:-missing}"
    done
    case "$errors" in
        ''|*[!0-9]*) abort_soak "gfxoff_errors unreadable/empty ('$errors')" ;;
    esac
    if [ "$errors" -gt 0 ]; then
        abort_soak "gfxoff_errors=$errors"
    fi
    # SDMA0 must stay unhalted while GFXOFF is enabled; fail closed on 0 or unsampled (-1).
    if [ -n "$sdma_ok" ] && [ "$sdma_ok" != "1" ]; then
        abort_soak "SDMA0 not unhalted: debug.phx_gfxoff_sdma_ok=$sdma_ok"
    fi
    # SMU13 ThrottlerStatus policy (strict default; opt-in bounded transient EDC_GFX).
    if [ -z "$throttler" ] || ! is_nonneg_int "$throttler" || [ "$throttler" -gt 65535 ]; then
        abort_soak "debug.phx_pm_throttler unreadable/invalid ('${throttler:-missing}')"
    fi
    if [ $(( throttler & THROTTLER_HARD_MASK )) -ne 0 ]; then
        abort_soak "throttler hard bit(s) set: mask=$throttler (thermal/TDC/PROCHOT/EDC_CPU/reserved; fail-closed)"
    fi
    if [ "$ALLOW_TRANSIENT_EDC_GFX" != "1" ]; then
        if [ "$throttler" -ne 0 ]; then
            abort_soak "throttler nonzero mask=$throttler (strict mode; must be 0)"
        fi
        SHELL_EDC_CONSEC=0
    elif [ $(( throttler & THROTTLER_EDC_GFX_BIT )) -ne 0 ]; then
        SHELL_EDC_CONSEC=$(( SHELL_EDC_CONSEC + 1 ))
        eff_consec="$SHELL_EDC_CONSEC"
        if is_nonneg_int "$edc_consec" && [ "$edc_consec" -gt "$eff_consec" ]; then
            eff_consec="$edc_consec"
        fi
        if [ "$eff_consec" -gt "$MAX_EDC_GFX_CONSEC" ]; then
            abort_soak "sustained EDC_GFX: consec=$eff_consec > max=$MAX_EDC_GFX_CONSEC (mask=$throttler)"
        fi
        tmsg="$(check_temp_safe "$gfx_temp" debug.phx_pm_gfx_temp)" || \
            abort_soak "EDC_GFX with unsafe/unreadable gfx_temp: $tmsg (mask=$throttler)"
        tmsg="$(check_temp_safe "$soc_temp" debug.phx_pm_soc_temp)" || \
            abort_soak "EDC_GFX with unsafe/unreadable soc_temp: $tmsg (mask=$throttler)"
    else
        SHELL_EDC_CONSEC=0
        # Hard bits were already rejected; any remaining bit outside the benign power-limit status mask is
        # unexpected and fails closed.
        if [ $(( throttler & ~THROTTLER_BENIGN_MASK & 0xFFFF )) -ne 0 ]; then
            abort_soak "throttler unexpected bit(s): mask=$throttler"
        fi
    fi
}

run_mix_compute() {
    log "mix: Wave32 Metal compute burst"
    if ! NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="cswave32" \
         "$METAL_BIN" --wave --mps >>"$MIX_LOG" 2>&1; then
        abort_soak "wave32-metal-compute-burst-failed"
    fi
    log "mix: Wave32 Metal compute burst complete"
}

run_mix_vcn() {
    log "mix: VCN probe burst"
    if ! "$VCN_SCRIPT" --live --expect-pool-mib 128 >>"$MIX_LOG" 2>&1; then
        abort_soak "vcn-probe-burst-failed"
    fi
    log "mix: VCN probe burst complete"
}
trap 'on_exit' EXIT
trap 'handle_signal INT 130' INT
trap 'handle_signal TERM 143' TERM

# ---- Optional GFXOFF-OFF baseline phase (A/B reference) ----------------------------------------------------
if [ "$BASELINE_SEC" -gt 0 ]; then
    log "baseline phase: ${BASELINE_SEC}s with debug.phx_gfxoff=0 (idle-power A/B reference)"
    sample_and_check "baseline"
    BASE_START_EPOCH="$(date +%s)"
    while :; do
        now="$(date +%s)"
        elapsed=$((now - BASE_START_EPOCH))
        [ "$elapsed" -ge "$BASELINE_SEC" ] && break
        sleep_for="$SAMPLE_SEC"
        remaining=$((BASELINE_SEC - elapsed))
        [ "$remaining" -lt "$sleep_for" ] && sleep_for="$remaining"
        if [ "$sleep_for" -gt 0 ]; then
            "$SLEEP_BIN" "$sleep_for" || true
        fi
        now="$(date +%s)"
        elapsed=$((now - BASE_START_EPOCH))
        [ "$elapsed" -ge "$BASELINE_SEC" ] && break
        sample_and_check "baseline"
    done
    log "baseline phase complete"
fi

log "preflight OK: ws_pid=$WS_PID build=36 sdma=ok cppc_epp=$CPPC_EPP throttler_policy=$([ "$ALLOW_TRANSIENT_EDC_GFX" = "1" ] && echo "opt-in-transient-edc-gfx(max=$MAX_EDC_GFX_CONSEC,max_temp_c=$MAX_SAFE_TEMP_C)" || echo strict)"
log "arming debug.phx_gfxoff_ms=$IDLE_MS then debug.phx_gfxoff=1 (duration=${DURATION}s sample=${SAMPLE_SEC}s baseline=${BASELINE_SEC}s out=$OUT_DIR)"
if ! "$SYSCTL_BIN" -w "debug.phx_gfxoff_ms=$IDLE_MS" >/dev/null 2>&1; then
    ABORT_REASON="arm-gfxoff-ms-failed"
    die_preflight "failed writing debug.phx_gfxoff_ms=$IDLE_MS"
fi
if ! "$SYSCTL_BIN" -w debug.phx_gfxoff=1 >/dev/null 2>&1; then
    ABORT_REASON="arm-gfxoff-failed"
    die_preflight "failed writing debug.phx_gfxoff=1"
fi
ARMED=1
SOAK_START_EPOCH="$(date +%s)"

next_burst=$((SOAK_START_EPOCH + MIX_EVERY_SEC))
while :; do
    now="$(date +%s)"
    elapsed=$((now - SOAK_START_EPOCH))
    [ "$elapsed" -ge "$DURATION" ] && break
    if [ "$WITH_MIX" = "1" ] && [ "$now" -ge "$next_burst" ]; then
        run_mix_compute
        sample_and_check "mix-compute"
        run_mix_vcn
        sample_and_check "mix-vcn"
        next_burst=$(( $(date +%s) + MIX_EVERY_SEC ))
    else
        sample_and_check "idle"
    fi
    now="$(date +%s)"
    elapsed=$((now - SOAK_START_EPOCH))
    [ "$elapsed" -ge "$DURATION" ] && break
    sleep_for="$SAMPLE_SEC"
    remaining=$((DURATION - elapsed))
    [ "$remaining" -lt "$sleep_for" ] && sleep_for="$remaining"
    if [ "$sleep_for" -gt 0 ]; then
        "$SLEEP_BIN" "$sleep_for" || true
    fi
done

log "soak window complete: duration=${DURATION}s samples=$(($(wc -l < "$CSV_OUT") - 1)) out=$OUT_DIR"
exit 0
