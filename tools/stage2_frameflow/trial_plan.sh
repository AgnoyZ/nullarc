#!/bin/bash
# Same-boot production-publish / shared-direct-scan / HOME runbook (offline-testable).
#
# DEFAULT IS A NO-WRITE PLAN.  `plan` never writes a sysctl, never launches a workload and never captures,
# even if --execute/--authorized are supplied: it prints the ordered commands to <out>/plan.txt.  `--execute`
# additionally requires `--authorized`.  Every live command goes through run(), which records and (only in
# live mode) executes it.
#
# Commands (the staged live entry is `live`; partial stage entries were removed):
#   plan       read-only; prints the ordered commands, even if execute flags are supplied
#   preflight  read-only identity/gate/map checks
#   live       preflight -> check_backups -> stage-a -> stage-b -> stage-c(home) -> restore
#              stage-a  surfshare=1, same-WindowServer-PID production publish (shared adjudicator) and the
#                       head-0 copy baseline under the SAME workload
#              stage-b  flip=1 then zerocopy=1 under the same workload; the shared claim, with a hard error
#                       when nvaccel_iop_flips and copy_h0 are BOTH zero (that would mean the stage did nothing)
#              stage-c  explicit disable (zerocopy 1->0), one coherent 80-byte snapshot, same-request window
#   restore    recovery entry: identity first (gates may be nonzero), HOME if zerocopy is 1, then flip=0,
#              surfshare=0; verifies all gates read 0
#   recover    recovery entry: verify all three original backup sets, then the SEALED stager's recover, then
#              the AuxKC/system-disk originals; retryable, hashes checked, nothing deleted before its backup
#              is verified
#
# Gate semantics (src/phxaccel/accel/nvrm-accel.cpp): nvAccelIopFlip returns false for PhxAMDFB when
# !gIopFlip || !gPhxZeroCopy, so flip=1/zerocopy=0 does NOT produce descriptor flips and is NOT a stage.
# Descriptor-only is an offline negative (the e754 51/54 data); the live claim is flip=1 AND zerocopy=1.
#
# Identity: loaded PhxBringup 09AAD236, PhxAccel 9E22053C; in-memory control 2428F4C0 is a fourth, different
# thing from the three on-disk original sets (userspace TRIAL_BK, AuxKC/system-disk AUXKC_BK, ESP EFI_BK).
set -Eeuo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
# The capture gate's executable paths and its probe pin are resolved HERE, from
# this package, and are not supplied by the caller.  The old package needed six
# external CAPTURE_* variables; this entry derives all of them itself and
# verifies each executable against PINS.sha256 before any gate write.
# STAGE_ROOT is only a location (default /tmp); it never selects an executable.
CAPTURE_DIR=$HERE/../capture
CAPTURE_PREFLIGHT=$CAPTURE_DIR/lib/preflight_capture.sh
CAPTURE_HELPER=$CAPTURE_DIR/lib/capture_gate.sh
IMAGE_CHECK=$CAPTURE_DIR/bin/phx_image_check
CAPTURE_PROBE=$CAPTURE_DIR/bin/phx_capture_probe
CAPTURE_PROBE_SHA=$(awk -v p="capture/bin/phx_capture_probe" '$2==p {print $1; exit}' "$HERE/../PINS.sha256" 2>/dev/null || true)
STAGE_ROOT=${STAGE_ROOT:-/tmp}
OUT=${OUT:-$HERE/run-$(date '+%Y%m%dT%H%M%S')}
SYSROOT=${SYSROOT:-}                 # empty on the real host; the rehearsal sets a private root
# The sealed tools shipped with this package are the ONLY accepted binaries.  There is no fallback to a
# worktree build/ tree or to an older frozen package: a missing packaged tool is refused at load time, and
# every tool that would execute is pin-checked in preflight.  PHX_SANDBOX=1 exempts only the byte pin (the
# offline rehearsal substitutes stand-ins); the path must still resolve inside this package on a live leg.
PKGTOOL=${PKGTOOL:-$HERE/../tools}
pick() {
  local p="$PKGTOOL/$1"
  [ -x "$p" ] || { echo "REFUSED: packaged tool is missing or not executable: $p" >&2; exit 4; }
  printf '%s' "$p"
}
IMGDIFF=${IMGDIFF:-$(pick imgdiff)}
ROI_PROBE=${ROI_PROBE:-$(pick roi_probe)}
PATTERN=${PATTERN:-$(pick phx_e754_pattern)}
OWNER_CAPTURE_WAIT_SECS=${OWNER_CAPTURE_WAIT_SECS:-300}
OWNER_TOKEN=${OWNER_TOKEN:-$(date '+%Y%m%dT%H%M%S').$$}
SNAP_TOOL=${SNAP_TOOL:-$(pick phx_home_snapshot.py)}
VERDICT=${VERDICT:-$(pick phx_publish_verdict)}
TIMEBASE=${TIMEBASE:-$(pick phx_log_timebase.py)}
# The stage-2 workload: the SAME fixed e754 panel plus an out-of-ROI moving marker and a per-draw monotonic
# receipt.  It replaces ws_still_scaled because a still cannot produce a display transaction in a later window.
STILL=${STILL:-$(pick ws_anim_scaled)}
# New stage-2 verdicts.  Both are source-shipped, versioned Python tools pinned in PINS.sha256:
#   phx_frameflow.py     real-frame decision (frames + counters + WS seq; never timers/VBL)
#   phx_capacity_diag.py refusal attribution that refuses to read reserved[3]=0 as live=0
FRAMEFLOW=${FRAMEFLOW:-$(pick phx_frameflow.py)}
CAPDIAG=${CAPDIAG:-$(pick phx_capacity_diag.py)}
STAGER=${STAGER:-$HERE/../trial-stage.sh}
PROBE=${PROBE:-$(pick phx_surface_accept)}
MAP_TOOL=${MAP_TOOL:-$HERE/../tools/phx_ws_map.py}
CANDIDATE_PKG=${CANDIDATE_PKG:-$HERE/..}
# The sealed package pins the PRE-SIGN bytes.  The installed/staged files and the images WindowServer maps
# are the stager's isolated re-signing of those bytes, so the map identity must come from an independently
# reproduced raw->post-sign record, never from the pre-sign manifest pin.  Missing/!mismatched record refuses.
SIGN_IDENTITY=${SIGN_IDENTITY:-$HERE/../signing/sign-identity.json}
PHX_SANDBOX=${PHX_SANDBOX:-0}
DITTO=${DITTO:-ditto}
MV_CMD=${MV_CMD:-mv}
CODESIGN=${CODESIGN:-codesign}
SETTLE_SECS=${SETTLE_SECS:-2}
WINDOW_SECS=${WINDOW_SECS:-4}

EXPECT_BRINGUP=09AAD236-F75D-30FA-815C-2580EC3C879B
EXPECT_ACCEL=9E22053C-721A-314B-AC99-6D0A7EBBC404
CONTROL_BRINGUP=2428F4C0-25FA-3973-85E9-2030064D6F6D

TRIAL_BK=${TRIAL_BK:-/Users/zhazhatao/phx-trial-backups/REQUIRED}
AUXKC_BK=${AUXKC_BK:-/Users/zhazhatao/phx-auxkc-backups/REQUIRED}
EFI_BK=${EFI_BK:-/Users/zhazhatao/phx-efi-backups/REQUIRED}

ROI_X=${ROI_X:-1024}; ROI_Y=${ROI_Y:-544}; ROI_W=${ROI_W:-512}; ROI_H=${ROI_H:-512}
GATES=(debug.phx_surfshare debug.nvaccel_iop_flip debug.phxfb_zerocopy)

AUTH=0; EXEC=0; CMD="${1:-plan}"; [ $# -gt 0 ] && shift || true
while [ $# -gt 0 ]; do
  case "$1" in
    --authorized) AUTH=1 ;;
    --execute) EXEC=1 ;;
    --out) OUT=$2; shift ;;
    --trial-backup) TRIAL_BK=$2; shift ;;
    --auxkc-backup) AUXKC_BK=$2; shift ;;
    --efi-backup) EFI_BK=$2; shift ;;
    --sysroot) SYSROOT=$2; shift ;;
    -h|--help) sed -n '2,40p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 64 ;;
  esac
  shift
done
# Derived only AFTER the argument loop, so --sysroot can never leave AUX_EXT/AUX_KC pointing at the
# live system paths while the rehearsal thinks it is writing a private root.
AUX_EXT="$SYSROOT/Library/Extensions/PhxAccel.kext"
AUX_KC="$SYSROOT/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
# The WindowServer maps the PhxGPU image (CoreTypes.bundle) and the staging tool keeps the same image under
# /Library/GPUBundles as hard links.  Both names are checked as one device+inode group, and both derive from
# SYSROOT only after argument parsing.
PG_LIB="System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
NV_TARGET_PG="$SYSROOT/$PG_LIB/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
NV_TARGET_GB="$SYSROOT/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
MESA_TARGET_PG="$SYSROOT/$PG_LIB/nvmtl/libvulkan_radeon.dylib"
MESA_TARGET_GB="$SYSROOT/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"
if [ "$CMD" = plan ]; then
  # A plan must stay a plan even if execute flags are accidentally added.
  if [ "$EXEC" = 1 ]; then echo "PLAN: ignoring --execute (plan never writes)"; fi
  EXEC=0
fi
if [ "$EXEC" = 1 ] && [ "$AUTH" != 1 ]; then
  echo "REFUSED: --execute requires --authorized" >&2; exit 4
fi
STRICT=0
[ "$EXEC" = 1 ] && [ "$AUTH" = 1 ] && STRICT=1
LIVE=0
case "$CMD" in live|restore|recover) LIVE=$STRICT ;; esac
OFFLINE=0
case "$CMD" in
  offline-full|offline-stage-a)
    [ "${PHX_OFFLINE:-0}" = 1 ] || { echo "REFUSED: $CMD requires PHX_OFFLINE=1 (set by the offline entry)" >&2; exit 4; }
    if [ "$EXEC" = 1 ] || [ "$AUTH" = 1 ]; then echo "REFUSED: offline commands never execute or change state" >&2; exit 4; fi
    for v in PHX_OFFLINE_STATE PHX_OFFLINE_GATE_LOG; do
      [ -n "${!v:-}" ] || { echo "REFUSED: $CMD requires $v" >&2; exit 4; }
    done
    OFFLINE=1; STRICT=0; LIVE=0 ;;
esac

mkdir -p "$OUT"
PLAN="$OUT/plan.txt"; : > "$PLAN"
: > "$OUT/assertions.txt"; : > "$OUT/failures.txt"
: > "$OUT/windows.txt"; : > "$OUT/windows-wall.txt"; : > "$OUT/frameflow.txt"

say() { printf '=== %s ===\n' "$*"; }
note() { printf '%s\n' "$*" | tee -a "$OUT/notes.txt" >/dev/null; }
die() {
  echo "REFUSED: $*" >&2
  printf 'FAILED[%s] %s\n' "${PHASE:-startup}" "$*" >>"$OUT/failures.txt"
  exit 4
}
soft() { # a plan records what it would refuse; execute refuses
  if [ "$STRICT" = 1 ]; then die "$*"; else echo "PLAN: would refuse: $*" | tee -a "$OUT/preflight.txt"; fi
}
check_tool() { # check_tool <path> <what> <exec|file>
  local p=$1 what=$2 kind=${3:-exec}
  if [ "$kind" = file ]; then
    [ -f "$p" ] || soft "$what is missing: $p"
  else
    [ -x "$p" ] || soft "$what is missing/not executable: $p"
  fi
}
check_external() { # a packaged pin for a tool that intentionally stays outside the package
  local pins=$HERE/EXTERNAL.sha256 line sha p n=0
  [ -f "$pins" ] || return 0
  while IFS= read -r line || [ -n "$line" ]; do
    [[ "$line" =~ ^([0-9a-fA-F]{64})[[:space:]]+(/.+)$ ]] || continue
    sha=${BASH_REMATCH[1]}; p=${BASH_REMATCH[2]}; n=$((n + 1))
    [ -x "$p" ] || { soft "external dependency is missing or not executable: $p"; continue; }
    if [ "$PHX_SANDBOX" = 1 ]; then
      echo "SANDBOX_EXTERNAL path=$p sha256=$(sha_of "$p") pin=$sha (configured stand-in; not the sealed stager)" \
        | tee -a "$OUT/assertions.txt"
      continue
    fi
    [ "$(sha_of "$p")" = "$sha" ] || soft "external dependency pin mismatch: $p"
  done <"$pins"
  [ "$n" -eq 0 ] || echo "EXTERNAL_PINS $n checked" | tee -a "$OUT/assertions.txt"
}
check_pins() {
  local pins=$HERE/../PINS.sha256
  [ -f "$pins" ] || return 0
  local f; f=$(mktemp "${TMPDIR:-/tmp}/phx-pins.XXXXXX")
  if ( cd "$HERE/.." && shasum -a 256 -c PINS.sha256 >"$f" 2>&1 ); then
    echo "PINS_OK $(grep -c 'OK$' "$f") packaged tools verified" | tee -a "$OUT/assertions.txt"
  else
    cat "$f" >>"$OUT/preflight.txt"
    rm -f "$f"
    soft "packaged tool pins do not verify (see preflight.txt)"
    return 0
  fi
  rm -f "$f"
}
pin_sha() { awk -v p="$1" '$2==p {print $1; exit}' "$HERE/../PINS.sha256" 2>/dev/null; }
capture_pin() { awk -v p="$1" '$2==p {print $1; exit}' "$HERE/../PINS.sha256" 2>/dev/null; }
verify_capture_paths() { # the capture executables must be this package's pinned bytes, BEFORE any gate
  local rel f want got
  for rel in capture/lib/preflight_capture.sh capture/lib/capture_gate.sh capture/bin/phx_image_check capture/bin/phx_capture_probe; do
    f=$HERE/../$rel
    [ -f "$f" ] || die "capture path is missing: $f"
    [ -x "$f" ] || die "capture path is not executable: $f"
    want=$(capture_pin "$rel")
    [ -n "$want" ] || die "no package pin for $rel"
    got=$(sha_of "$f")
    [ "$got" = "$want" ] || die "capture path does not match its package pin: $f ($got != $want)"
  done
  [ -n "$CAPTURE_PROBE_SHA" ] || die "the capture probe has no pin in PINS.sha256"
  echo "CAPTURE_PATHS_OK helper=$CAPTURE_HELPER preflight=$CAPTURE_PREFLIGHT image_check=$IMAGE_CHECK probe=$CAPTURE_PROBE probe_sha=$CAPTURE_PROBE_SHA" \
    | tee -a "$OUT/assertions.txt"
}
check_actual_tool() { # <path> <package-relative pin> <what>: the binary about to execute must be sealed
  local path=$1 rel=$2 what=$3 want got
  [ -e "$path" ] || { soft "the $what is missing: $path"; return 0; }
  # On a live leg nothing outside this package may execute, regardless of its bytes: that excludes a
  # worktree build/ binary and an older frozen package's binary even when their SHA happens to be pinned.
  if [ "$STRICT" = 1 ] && [ "$PHX_SANDBOX" != 1 ]; then
    case "$path" in
      "$HERE/../"*) : ;;
      *) soft "the $what is outside this package on a live leg: $path" ;;
    esac
  fi
  want=$(pin_sha "$rel")
  got=$(sha_of "$path")
  if [ "$PHX_SANDBOX" = 1 ]; then
    echo "SANDBOX_TOOL $what path=$path sha256=$got pin=${want:-none} (stand-in; not claimed as the sealed binary)" \
      | tee -a "$OUT/assertions.txt"
    return 0
  fi
  [ -n "$want" ] || { soft "no sealed pin for the $what ($rel)"; return 0; }
  [ "$got" = "$want" ] || soft "the $what about to execute is not the sealed binary: $path ($got != $want)"
}
load_candidate_pins() { # the candidate identity comes from the SEALED 09AAD236 package, not from a printout
  local mf=$CANDIDATE_PKG/manifest.json
  CAND_NVMTL_SHA=""; CAND_MESA_SHA=""; CAND_NVMTL_UUID=""; CAND_MESA_UUID=""
  local raw_nv="" raw_me=""
  [ -f "$mf" ] || { soft "sealed candidate package manifest is missing: $mf"; return 0; }
  raw_nv=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["userspace"]["candidate-nvmtl"]["sha256"])' "$mf" 2>/dev/null || true)
  raw_me=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["userspace"]["candidate-mesa"]["sha256"])' "$mf" 2>/dev/null || true)
  CAND_NVMTL_SHA=$raw_nv; CAND_MESA_SHA=$raw_me
  local nvf=$CANDIDATE_PKG/userspace/candidate/NVMTLDriver.new
  local mef=$CANDIDATE_PKG/userspace/candidate/libvulkan_radeon.dylib
  [ -f "$nvf" ] || soft "sealed candidate NVMTLDriver.new is missing: $nvf"
  [ -f "$mef" ] || soft "sealed candidate libvulkan_radeon.dylib is missing: $mef"
  if [ -f "$nvf" ] && [ -n "$raw_nv" ] && [ "$(sha_of "$nvf")" != "$raw_nv" ]; then
    soft "sealed candidate NVMTL bytes do not match its manifest pin"
  fi
  if [ -f "$mef" ] && [ -n "$raw_me" ] && [ "$(sha_of "$mef")" != "$raw_me" ]; then
    soft "sealed candidate Mesa bytes do not match its manifest pin"
  fi
  if [ -f "$nvf" ]; then CAND_NVMTL_UUID=$(uuid_of "$nvf"); fi
  if [ -f "$mef" ]; then CAND_MESA_UUID=$(uuid_of "$mef"); fi
  if [ -z "$raw_nv" ] || [ -z "$raw_me" ]; then
    soft "sealed candidate pins are incomplete"; return 0
  fi
  [ -n "$CAND_NVMTL_UUID" ] || soft "cannot read the sealed candidate NVMTL UUID"
  [ -n "$CAND_MESA_UUID" ] || soft "cannot read the sealed candidate Mesa UUID"
  if [ "$PHX_SANDBOX" = 1 ]; then
    # The fake backend and the rehearsal hard links hold the PRE-SIGN sealed bytes, so the sandbox keeps the
    # pre-sign identity; the post-sign path is exercised by signing_identity_rehearsal.sh.
    echo "SIGN_IDENTITY sandbox=1 pre-sign pins kept (not the live expectation)" | tee -a "$OUT/assertions.txt"
  else
    [ -f "$SIGN_IDENTITY" ] || { soft "no independently reproduced post-sign identity: $SIGN_IDENTITY"; return 0; }
    local si_nv si_nvu si_me si_meu si_raw_nv si_raw_me
    si_nv=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["nvmtl"]["post_sign_sha256"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    si_nvu=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["nvmtl"]["uuid"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    si_me=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["mesa"]["post_sign_sha256"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    si_meu=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["mesa"]["uuid"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    si_raw_nv=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["nvmtl"]["raw_sha256"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    si_raw_me=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["mesa"]["raw_sha256"])' "$SIGN_IDENTITY" 2>/dev/null || true)
    if [ -z "$si_nv" ] || [ -z "$si_nvu" ] || [ -z "$si_me" ] || [ -z "$si_meu" ]; then
      soft "post-sign identity record is incomplete: $SIGN_IDENTITY"; return 0
    fi
    # The record must describe exactly the sealed bytes this run verified, or it is not evidence for this pair.
    [ "$si_raw_nv" = "$raw_nv" ] || soft "post-sign record NVMTL raw pin does not match the sealed manifest"
    [ "$si_raw_me" = "$raw_me" ] || soft "post-sign record Mesa raw pin does not match the sealed manifest"
    [ "$si_nvu" = "$CAND_NVMTL_UUID" ] || soft "post-sign record NVMTL UUID does not match the sealed bytes"
    [ "$si_meu" = "$CAND_MESA_UUID" ] || soft "post-sign record Mesa UUID does not match the sealed bytes"
    CAND_NVMTL_SHA=$si_nv; CAND_MESA_SHA=$si_me
    echo "SIGN_IDENTITY raw_nvmtl=$raw_nv post_nvmtl=$si_nv raw_mesa=$raw_me post_mesa=$si_me source=$SIGN_IDENTITY" \
      | tee -a "$OUT/assertions.txt"
  fi
  echo "CANDIDATE_PINS nvmtl=$CAND_NVMTL_SHA/$CAND_NVMTL_UUID mesa=$CAND_MESA_SHA/$CAND_MESA_UUID source=$mf" \
    | tee -a "$OUT/assertions.txt"
}
run() { # every state-changing command goes through here
  printf '%s\n' "$*" >>"$PLAN"
  if [ "$STRICT" = 1 ]; then "$@"; else echo "DRY: $*"; fi
}
ro() { printf 'READONLY: %s\n' "$*" >>"$PLAN"; "$@"; }
retry() { # retry <n> <cmd...>
  local n=$1; shift
  local i=0
  while :; do
    if "$@"; then return 0; fi
    i=$((i + 1))
    [ "$i" -lt "$n" ] || return 1
    sleep 1
  done
}
ws_pid() { pgrep -x WindowServer | head -1; }
gate() {
  if [ "$OFFLINE" = 1 ]; then
    local v; v=$(cat "$PHX_OFFLINE_STATE/${1#debug.}" 2>/dev/null || true)
    case "$v" in 0|1) printf '%s\n' "$v" ;; *) printf '0\n' ;; esac
    return 0
  fi
  sysctl -n "$1" 2>/dev/null || echo ABSENT
}
gate_write() { # gate_write <name> <0|1>: the only gate writer; offline records only
  local name=$1 value=$2
  case "$value" in 0|1) : ;; *) die "gate_write: bad value '$value' for $name" ;; esac
  if [ "$OFFLINE" = 1 ]; then
    printf '%s=%s\n' "$name" "$value" >>"$PHX_OFFLINE_GATE_LOG"
    printf '%s' "$value" >"$PHX_OFFLINE_STATE/${name#debug.}"
    echo "OFFLINE_GATE_WRITE $name=$value"
    return 0
  fi
  run sysctl -w "$name=$value"
}
require_gate() { # require_gate <name> <value>
  local g; g=$(gate "$1")
  echo "$1=$g" | tee -a "$OUT/gates.txt"
  if [ "$STRICT" = 1 ]; then
    [ "$g" = "$2" ] || die "$1 is $g, want $2"
  else
    echo "PLAN: would require $1=$2 (now $g)"
  fi
}
uuid_of() { dwarfdump --uuid "$1" 2>/dev/null | awk '/^UUID:/{print $2; exit}'; }
sha_of() { shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'; }
mode_octal() { # the receipt records "-rwxr-xr-x"; stat %Lp prints "755".  Normalise both.
  local m=$1
  case "$m" in -*) : ;; *) printf '%s' "$m"; return 0 ;; esac
  python3 - "$m" <<'PYMODE'
import sys
bits = 0
for i, ch in enumerate(sys.argv[1][1:10]):
    if ch in "rwxXst":
        bits |= 1 << (8 - i)
print("%o" % bits)
PYMODE
}
boot_epoch() { sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*sec = \([0-9][0-9]*\),.*/\1/p' | head -1; }
epoch_now() { python3 -c 'import time;print("%.6f" % time.time())'; }
snap_epoch() { # <snapshot file|log-window file>: the measured epoch this file anchors
  local first; first=$(sed -n '1p' "$1" 2>/dev/null || true)
  case "$first" in
    *" epoch="*) printf '%s' "${first##*epoch=}" | sed 's/].*//' ;;
    *) case "$first" in [0-9]*) printf '%s' "$first" ;; *) printf '' ;; esac ;;
  esac
}
iso_epoch() { # "YYYY-MM-DD HH:MM:SS" (log compact style) -> epoch; fractional seconds are cut first
  date -j -f "%Y-%m-%d %H:%M:%S" "${1:0:19}" +%s 2>/dev/null || true
}
lstart_epoch() { date -j -f "%a %b %d %T %Y" "$1" +%s 2>/dev/null || true; }

# ---- one explicit time standard for unified-log evidence ------------------------------------------------------
# The e847 registration capture was offsetless (log show --style compact) while the frozen filter demanded a
# numeric offset; kept=0 was a judge/log-format mismatch, not a missing adopt.  This package captures JSON with
# an explicit IANA timezone and binds every offsetless record it might read to a verified capture-timezone
# proof.  There is no UTC/local default: if the proof cannot be made, the stage refuses.
CAPTURE_TZ=""
ensure_capture_timebase() {
  local proof=$OUT/capture-timezone.txt tz
  if [ -n "${CAPTURE_TZ:-}" ] && [ -s "$proof" ]; then return 0; fi
  if [ "$STRICT" != 1 ] && [ "$OFFLINE" != 1 ]; then
    echo "DRY: $TIMEBASE proof --out $proof"
    return 0
  fi
  if { [ "$OFFLINE" = 1 ] || [ "$PHX_SANDBOX" = 1 ]; } && [ -n "${PHX_CAPTURE_TZ:-}" ]; then
    "$TIMEBASE" proof --out "$proof" --tz "$PHX_CAPTURE_TZ" || die "cannot bind a verified capture timezone"
  else
    "$TIMEBASE" proof --out "$proof" || \
      die "cannot bind a verified capture timezone; refusing to read offsetless timestamps by guessing UTC/local"
  fi
  tz=$(sed -n 's/^CAPTURE_TZ=//p' "$proof" | head -1)
  [ -n "$tz" ] || die "capture-timezone proof $proof carries no CAPTURE_TZ"
  CAPTURE_TZ=$tz
  echo "CAPTURE_TIMEBASE tz=$CAPTURE_TZ proof=$proof (offsetless records are interpreted only in this verified zone)" \
    | tee -a "$OUT/assertions.txt"
}
workload_alive() { [ -n "$STILL_PID" ] && kill -0 "$STILL_PID" 2>/dev/null; }
require_workload_alive() { # <what>
  if [ "$STRICT" != 1 ]; then echo "PLAN: would require the round's workload alive: $1"; return 0; fi
  workload_alive || die "$1: the workload this round started is not running (its publish cannot stand in)"
}

# ---- cleanup / recovery on error or interruption ---------------------------------------------------------------
STILL_PID=""; LOG_PID=""; CHANGED_SS=0; CHANGED_FLIP=0; CHANGED_ZC=0; CLEANED=0; HOME_OK=-1
HOME_PRIOR=""; HOME_REQ=""
# The workload receipt is a SESSION INPUT, not evidence written by the runbook: it must be a console-uid-owned,
# append-only file in a directory the console user owns, separate from the root-owned evidence root.  It is created
# under /tmp (world-traversable, sticky) so a restrictive umask on the evidence root cannot make it unreachable; the
# runbook only creates/chowns it, proves the console user can append, and archives it with its inode and hash.
RECEIPT_DIR=""
RECEIPT_FILE=""
RECEIPT_UID=""; RECEIPT_INO=""; RECEIPT_TWO_UID=0; RECEIPT_ARCHIVED=0
stop_still() {
  if [ -n "$STILL_PID" ]; then
    kill "$STILL_PID" 2>/dev/null || true
    wait "$STILL_PID" 2>/dev/null || true
    echo "stopped the workload this round started (pid $STILL_PID)" >>"$OUT/recovery.txt"
    STILL_PID=""
  fi
}
stop_log() {
  if [ -n "$LOG_PID" ]; then
    kill "$LOG_PID" 2>/dev/null || true
    wait "$LOG_PID" 2>/dev/null || true
    LOG_PID=""
    epoch_now >"$OUT/log-window-end"
    echo "capture window: $(cat "$OUT/log-window-start" 2>/dev/null || echo ?) .. $(cat "$OUT/log-window-end" 2>/dev/null || echo ?)" >>"$OUT/ws-verdict.txt"
  fi
}
home_proof_ok() { # home_proof_ok <file-with-hex>
  [ -s "$1" ] || return 1
  python3 -B "$SNAP_TOOL" --payload-hex "$(cat "$1")" --require-disable >/dev/null 2>&1
}
cleanup() {
  local rc=$?
  trap - EXIT INT TERM ERR
  if [ "$OFFLINE" = 1 ]; then
    [ "$CLEANED" = 1 ] && exit "$rc"
    CLEANED=1
    PHASE=${PHASE:-unknown}
    stop_still
    stop_log
    receipt_archive
    if [ "$rc" != 0 ]; then
      {
        echo "phase=$PHASE rc=$rc"
        echo "gates_at_failure: surfshare=$(gate debug.phx_surfshare) flip=$(gate debug.nvaccel_iop_flip) zc=$(gate debug.phxfb_zerocopy)"
        echo "offline_simulated_cleanup=1 (same order as the live cleanup: zerocopy, flip, surfshare)"
      } >"$OUT/failure.txt"
      if [ "$CHANGED_ZC" = 1 ]; then gate_write debug.phxfb_zerocopy 0 >>"$OUT/recovery.txt" 2>&1 || true; fi
      if [ "$CHANGED_FLIP" = 1 ]; then gate_write debug.nvaccel_iop_flip 0 >>"$OUT/recovery.txt" 2>&1 || true; fi
      if [ "$CHANGED_SS" = 1 ]; then gate_write debug.phx_surfshare 0 >>"$OUT/recovery.txt" 2>&1 || true; fi
      local rg; rg="$(gate debug.phx_surfshare)/$(gate debug.nvaccel_iop_flip)/$(gate debug.phxfb_zerocopy)"
      {
        echo "gates_after_offline_cleanup=$rg"
        case "$rg" in 0/0/0) echo "cleanup_gates_verified=1" ;; *) echo "cleanup_gates_verified=0" ;; esac
      } >>"$OUT/recovery.txt"
    fi
    exit "$rc"
  fi
  [ "$LIVE" = 1 ] || exit "$rc"
  [ "$CLEANED" = 1 ] && exit "$rc"
  CLEANED=1
  PHASE=${PHASE:-unknown}
  CW=$(sed -n 's/^copy_window=//p' "$OUT/copy-window.txt" 2>/dev/null | tail -1 || true)
  stop_still
  stop_log
  receipt_archive
  if [ "$rc" = 0 ]; then exit 0; fi
  {
    echo "phase=$PHASE rc=$rc"
    echo "gates_at_failure: surfshare=$(gate debug.phx_surfshare) flip=$(gate debug.nvaccel_iop_flip) zc=$(gate debug.phxfb_zerocopy)"
  } >"$OUT/failure.txt"
  # Same explicit disable/HOME route for every gate this round changed, in the safe order.
  if [ "$CHANGED_ZC" = 1 ]; then
    # One coherent disable request: write 0 only if it is still 1, then prove the request that exists.
    HOME_PRIOR=$(cat "$OUT/home-prior-request.txt" 2>/dev/null || true)
    case "$HOME_PRIOR" in ''|*[!0-9]*) HOME_PRIOR=$(gate debug.phxfb_zc_home_request) ;; esac
    case "$HOME_PRIOR" in ''|*[!0-9]*) HOME_PRIOR="" ;; esac
    if [ "$(gate debug.phxfb_zerocopy)" = 1 ]; then
      sysctl -w debug.phxfb_zerocopy=0 >>"$OUT/recovery.txt" 2>&1 || true
    fi
    local hex=""
    hex=$(sysctl -b debug.phxfb_zc_home_snapshot 2>/dev/null | xxd -p | tr -d '\n' || true)
    if [ -n "$hex" ]; then
      echo "$hex" >"$OUT/recovery-home.hex"
      if home_proof_ok "$OUT/recovery-home.hex"; then
        HOME_REQ=$(python3 -B "$SNAP_TOOL" --payload-hex "$hex" --field request 2>/dev/null || true)
        case "$HOME_REQ" in ''|*[!0-9]*) HOME_OK=0 ;; *)
          if [ -n "$HOME_PRIOR" ] && [ "$HOME_REQ" -gt "$HOME_PRIOR" ]; then HOME_OK=1; else HOME_OK=0; fi ;;
        esac
      else
        HOME_OK=0
      fi
    else
      HOME_OK=0
    fi
  fi
  if [ "$CHANGED_FLIP" = 1 ]; then run sysctl -w debug.nvaccel_iop_flip=0 >>"$OUT/recovery.txt" 2>&1 || true; fi
  if [ "$CHANGED_SS" = 1 ]; then run sysctl -w debug.phx_surfshare=0 >>"$OUT/recovery.txt" 2>&1 || true; fi
  {
    case "$HOME_OK" in
      1) echo "home_ok=1"; echo "home_unproven=0" ;;
      0) echo "home_ok=0"; echo "home_unproven=1" ;;
      *) echo "home_ok=unknown"; echo "home_unproven=-1" ;;
    esac
    echo "home_request=${HOME_REQ:-unknown} prior_home_request=${HOME_PRIOR:-unknown}"
    echo "copy_window=${CW:-not-run}"
    echo "gates_after_cleanup: surfshare=$(gate debug.phx_surfshare) flip=$(gate debug.nvaccel_iop_flip) zc=$(gate debug.phxfb_zerocopy)"
    echo "workload_started_this_round=${STILL_PID:-none}"
    local rg; rg="$(gate debug.phx_surfshare)/$(gate debug.nvaccel_iop_flip)/$(gate debug.phxfb_zerocopy)"
    case "$rg" in
      0/0/0) echo "cleanup_gates_verified=1" ;;
      *) echo "RESIDUAL_GATE surfshare/flip/zc=$rg (close it before anything else)" ;;
    esac
  } >>"$OUT/recovery.txt"
  if [ "$HOME_OK" = 0 ]; then
    {
      echo "FOREGROUND REFERENCE (HOME unproven; do not background this):"
      echo "  sudo sysctl -w debug.phxfb_zerocopy=0"
      echo "  sudo sysctl -b debug.phxfb_zc_home_snapshot | xxd -p"
      echo "  python3 -B $SNAP_TOOL --payload-hex <160 hex> --require-disable"
      echo "  sudo sysctl -w debug.nvaccel_iop_flip=0; sudo sysctl -w debug.phx_surfshare=0"
    } >>"$OUT/recovery.txt"
  fi
  echo "cleanup: phase=$PHASE rc=$rc home_ok=$HOME_OK (1=proven, 0=failed, -1=not attempted; see $OUT/recovery.txt)" >&2
  exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# One clock domain for every window and receipt, independent of which python3 the caller's PATH resolves.
# Darwin CLOCK_MONOTONIC is read through libSystem and the return code is checked. Apple's /usr/bin/python3
# (3.9.6) reports time.monotonic_ns() as time since interpreter start (~milliseconds), which is not comparable
# with ws_anim_scaled's clock_gettime(CLOCK_MONOTONIC) and made phx_frameflow.py report stale-receipt.
mono_ns() {
  python3 -c '
import ctypes
class _phx_ts(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]
_libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
_ts = _phx_ts()
if _libc.clock_gettime(6, ctypes.byref(_ts)) != 0:
    raise SystemExit("clock_gettime(CLOCK_MONOTONIC) failed")
print(_ts.tv_sec * 1000000000 + _ts.tv_nsec)
'
}
anchor() {
  python3 -c '
import ctypes, time
class _phx_ts(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]
_libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
_ts = _phx_ts()
if _libc.clock_gettime(6, ctypes.byref(_ts)) != 0:
    raise SystemExit("clock_gettime(CLOCK_MONOTONIC) failed")
print("epoch=%.6f mono_ns=%d" % (time.time(), _ts.tv_sec * 1000000000 + _ts.tv_nsec))
'
}
snap() { # snap <file> <tag>; one wall+mmonotonic anchor before and after the sequential sysctl reads
  if [ "$OFFLINE" = 1 ]; then
    {
      echo "[$2 epoch=0 mono_begin_ns=0]"
      for k in "${GATES[@]}" debug.phxfb_zc_home_request debug.nvaccel_iop_copy_h0 \
               debug.nvaccel_iop_copy_h0_us_sum debug.nvaccel_iop_flips; do
        printf '%s=0\n' "${k#debug.}"
      done
      echo "ws_pid=offline"
      echo "ws_lstart=offline"
      echo "[anchor-end epoch=0 mono_end_ns=0]"
    } >"$1" 2>&1
    return 0
  fi
  {
    local a0 a1
    a0=$(anchor); a0=${a0/mono_ns=/mono_begin_ns=}
    printf '[%s %s]\n' "$2" "$a0"
    for k in "${GATES[@]}" \
             debug.phxfb_zc_flips debug.phxfb_zc_presented debug.phxfb_zc_lease_acquired \
             debug.phxfb_zc_lease_released debug.phxfb_zc_present_unconfirmed \
             debug.phxfb_zc_present_unresolved debug.phxfb_zc_present_refused \
             debug.phxfb_zc_page_mismatch debug.phxfb_zc_scaled_release_deferred \
             debug.phxfb_zc_faults debug.phxfb_zc_fallbacks \
             debug.nvaccel_iop_ok debug.nvaccel_iop_copy_h0 debug.nvaccel_iop_copy_h0_us_sum \
             debug.nvaccel_iop_flips debug.nvaccel_iop_flip_home debug.nvaccel_iop_ok_h0 \
             debug.nvaccel_iop_ok_h1 debug.nvaccel_iop_ok_h2 debug.nvaccel_iop_ok_h3 \
             debug.nvaccel_iop_ok_h4 debug.nvaccel_iop_src_surf debug.nvaccel_iop_src_res \
             debug.nvaccel_iop_empty debug.nvaccel_iop_copy_skip debug.nvaccel_iop_blank \
             debug.nvaccel_iop_fail debug.nvaccel_surface_gpu_timeouts \
             debug.phxfb_vbl_n debug.phx_uma_vram_faults debug.phx_hang_kills \
             debug.phx_wait_timeouts debug.phx_soft_resets debug.phx_pm_errors \
             debug.phxfb_zc_home_request; do
      printf '%s=%s\n' "${k#debug.}" "$(gate "$k")"
    done
    echo "ws_pid=$(ws_pid)"
    echo "ws_lstart=$(ps -o lstart= -p "$(ws_pid)" 2>/dev/null | sed 's/^ *//;s/ *$//')"
    ps -o pid,lstart,etime -p "$(ws_pid)" 2>/dev/null | tail -n +2 || true
    a1=$(anchor); a1=${a1/mono_ns=/mono_end_ns=}
    printf '[anchor-end %s]\n' "$a1"
  } >"$1" 2>&1
  chmod a+r "$1"
}
snap_epoch() { sed -n '1s/.* epoch=\([0-9][0-9.]*\).*/\1/p' "$1" 2>/dev/null | head -1; }
snap_wall() { sed -n '1s/.* epoch=\([0-9][0-9.]*\).*/\1/p' "$1" 2>/dev/null | head -1; }
snap_mono_begin() { sed -n '1s/.* mono_begin_ns=\([0-9][0-9]*\).*/\1/p' "$1" 2>/dev/null | head -1; }
snap_mono_end() { sed -n 's/.* mono_end_ns=\([0-9][0-9]*\).*/\1/p' "$1" 2>/dev/null | tail -1; }
# strict field reader: exactly one `key=<digits>` line, else failure.  This is the calibration the frozen delta()
# lacked: it concatenated both sides and could turn a missing-before value into 0.
read_field() { # <file> <key>
  local f=$1 k=$2 n v
  [ -f "$f" ] || return 1
  n=$(grep -c "^$k=" "$f" 2>/dev/null || true)
  [ "$n" = 1 ] || return 1
  v=$(sed -n "s/^$k=//p" "$f")
  case "$v" in ''|*[!0-9]*) return 1 ;; esac
  printf '%s' "$v"
}
counter() { read_field "$1" "$2"; }
delta() { # <before> <after> <key>: both sides must be present and numeric, or it fails (never 0)
  local a b
  a=$(read_field "$1" "$3") || return 1
  b=$(read_field "$2" "$3") || return 1
  printf '%s' "$((b - a))"
}
field_both() { # <before> <after> <key>: print `before/after` or fail
  local a b
  a=$(read_field "$1" "$3") || return 1
  b=$(read_field "$2" "$3") || return 1
  printf '%s/%s' "$a" "$b"
}
assert_delta() { # assert_delta <before> <after> <key> <op> <value> <what>
  local d
  if ! d=$(delta "$1" "$2" "$3"); then
    die "$6: $3 is MISSING or NON-NUMERIC in one or both snapshots ($1, $2); an absent field is not zero"
  fi
  case "$4" in
    gt) [ "$d" -gt "$5" ] || die "$6: $3 delta=$d, want > $5" ;;
    eq) [ "$d" -eq "$5" ] || die "$6: $3 delta=$d, want == $5" ;;
    ge) [ "$d" -ge "$5" ] || die "$6: $3 delta=$d, want >= $5" ;;
    *) die "assert_delta: bad op $4" ;;
  esac
  echo "ASSERT $6: $3 delta=$d $4 $5 (both snapshots present)" | tee -a "$OUT/assertions.txt"
}
window_record() { # <name> <before-snap> <after-snap>: conservative monotonic intersection + WS wall window
  local name=$1 before=$2 after=$3 b e
  b=$(snap_mono_end "$before"); e=$(snap_mono_begin "$after")
  case "$b$e" in ''|*[!0-9]*) die "window $name: a snapshot has no monotonic anchor ($before/$after)" ;; esac
  if [ "$b" -ge "$e" ]; then
    die "window $name is empty after the conservative monotonic intersection ($b >= $e): the two snapshots overlap"
  fi
  printf 'name=%s begin_ns=%s end_ns=%s\n' "$name" "$b" "$e" >>"$OUT/windows.txt"
  python3 - "$name" "$before" "$after" "$OUT/windows-wall.txt" <<'PYWIN'
import re, sys
name, before, after, out = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
def first(path, key):
    for line in open(path, errors="replace"):
        m = re.search(key + r"=([0-9][0-9.]*)", line)
        if m: return m.group(1)
    return None
def endmono(path):
    last = None
    for line in open(path, errors="replace"):
        m = re.search(r"mono_end_ns=([0-9]+)", line)
        if m: last = m.group(1)
    return last
# Each snapshot carries its own (wall, monotonic) pair in one Python call, so the mapping uses that snapshot's
# own anchor.  Counter interval = [before.mono_end, after.mono_begin]; WS window is the same interval mapped to
# wall time.  This is the conservative intersection, not the snapshot file's first timestamp.
bw, bm0, bm1 = first(before, "epoch"), first(before, "mono_begin_ns"), endmono(before)
aw, am0 = first(after, "epoch"), first(after, "mono_begin_ns")
if None in (bw, bm0, bm1, aw, am0):
    sys.exit("missing anchor")
since = float(bw) + (int(bm1) - int(bm0)) / 1e9
until = float(aw)
if until <= since:
    sys.exit("empty wall window")
with open(out, "a") as f:
    f.write("name=%s since=%.6f until=%.6f\n" % (name, since, until))
PYWIN
  [ $? = 0 ] || die "window $name: cannot map the monotonic intersection to the WS wall clock"
  echo "WINDOW $name mono=[$(snap_mono_end "$before"),$(snap_mono_begin "$after")] wall=$(grep "^name=$name " "$OUT/windows-wall.txt" | tail -1)" \
    | tee -a "$OUT/assertions.txt"
}
window_record_bounds() { # <name> <begin_ns> <end_ns> <since> <until>: exact measured copy-count interval
  local name=$1 b=$2 e=$3 since=$4 until=$5
  case "$b$e" in ''|*[!0-9]*) die "window $name: measured bounds are not numeric" ;; esac
  [ "$b" -lt "$e" ] || die "window $name is empty after the measured bounds ($b >= $e)"
  python3 -c 'import sys;sys.exit(0 if float(sys.argv[1]) < float(sys.argv[2]) else 1)' "$since" "$until" \
    || die "window $name has empty measured wall bounds ($since .. $until)"
  printf 'name=%s begin_ns=%s end_ns=%s\n' "$name" "$b" "$e" >>"$OUT/windows.txt"
  printf 'name=%s since=%s until=%s\n' "$name" "$since" "$until" >>"$OUT/windows-wall.txt"
  echo "WINDOW $name mono=[$b,$e] wall=name=$name since=$since until=$until (the tool's actual counted HOME interval; the coherent request+generation proofs bracket it and no frame/WS evidence is taken after it)" \
    | tee -a "$OUT/assertions.txt"
  echo "HOME_WINDOW_BOUNDS mono_begin_ns=$b mono_end_ns=$e since=$since until=$until (same-request counted interval)" \
    | tee -a "$OUT/assertions.txt"
}
window_wall() { # <name>: prints `since until`
  local s u
  s=$(sed -n "s/^name=$1 since=\([0-9][0-9.]*\) until=.*/\1/p" "$OUT/windows-wall.txt" 2>/dev/null | tail -1)
  u=$(sed -n "s/^name=$1 since=[0-9][0-9.]* until=\([0-9][0-9.]*\).*/\1/p" "$OUT/windows-wall.txt" 2>/dev/null | tail -1)
  case "$s$u" in ''|*[!0-9.]*) return 1 ;; esac
  printf '%s %s\n' "$s" "$u"
}
# ---- stage-2 per-window WS verdict wrappers --------------------------------------------------------------------
# A WS verdict is only usable when it is bound to (a) the same WindowServer pid (same lifetime), (b) the same named
# window, and (c) exactly that window's wall bounds.  phx_frameflow refuses a bare VERDICT line because the e856
# A-segment verdict (seq 63971) could otherwise authorize a B window.  The wrapper records that binding.
prepare_registration() { # <registration log> <ws pid>: one boot/WS-lifetime filter for every window this run
  local reg=$1 ws=$2 b epws
  b=$(boot_epoch); epws=$(lstart_epoch "${WS_LSTART:-}")
  if [ "$STRICT" = 1 ]; then
    [ -n "$b" ] || die "cannot read this boot's time; registration evidence cannot be bounded"
    [ -n "$epws" ] || die "cannot read WindowServer's start time; registration evidence cannot be bounded"
  fi
  case "$b" in ''|*[!0-9]*) b=0 ;; esac
  case "$epws" in ''|*[!0-9]*) epws=0 ;; esac
  WS_REGSINCE=$(( b > epws ? b : epws ))
  WS_FILTER="$OUT/ws-registration-filtered.log"
  ensure_capture_timebase
  local fargs=(--log "$reg" --out "$WS_FILTER" --pid "$ws" --since "$WS_REGSINCE"
               --tz-proof "$OUT/capture-timezone.txt")
  [ -n "${BOOT_UUID:-}" ] && fargs+=(--boot-uuid "$BOOT_UUID")
  if ! "$TIMEBASE" filter-registration "${fargs[@]}" >"$OUT/registration-filter.txt" 2>&1; then
    cat "$OUT/registration-filter.txt" | tee -a "$OUT/assertions.txt"
    die "registration filter refused or failed: $(tail -1 "$OUT/registration-filter.txt")"
  fi
  cat "$OUT/registration-filter.txt" | tee -a "$OUT/assertions.txt"
  local kept; kept=$(sed -n 's/^REGISTRATION_FILTER kept=\([0-9]*\).*/\1/p' "$OUT/registration-filter.txt" | head -1)
  if [ "$STRICT" = 1 ] && [ "${kept:-0}" = 0 ]; then
    die "no adopt for WindowServer pid $ws survives this boot/WindowServer lifetime: insufficient evidence"
  fi
}
budget_marker() { # <normalized log> <ws pid> <until> <in|before>: a bounded exhaustion marker bound to this lifetime
  # A marker is only attributable when its (pid, conn, epoch) agrees with the latest adopt for that pid.  `in` requires
  # the marker inside this window; `before` accepts one earlier in the same lifetime (the window is then UNKNOWN by
  # budget, never a hardware failure).  An old plugin has no marker at all and stays in the generic branch.
  python3 - "$1" "$2" "$3" "$4" "${5:-0}" <<'PYBUD'
import datetime, re, sys
path, pid, until, where = sys.argv[1], int(sys.argv[2]), float(sys.argv[3]), sys.argv[4]
adopt_conn = adopt_epoch = None
markers = []
stamp_pat = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)([+-]\d{4})\s")
for line in open(path, errors="replace"):
    m = stamp_pat.match(line)
    if not m:
        continue
    epoch_s = datetime.datetime.strptime(m.group(1) + m.group(2), "%Y-%m-%d %H:%M:%S.%f%z").timestamp()
    a = re.search(r"op=adopt conn=(\d+) reg=\d+ epoch=(\d+)", line)
    if a and ("pid=%d " % pid) in line:
        adopt_conn, adopt_epoch = a.group(1), a.group(2)
    e = re.search(r"op=evidence-budget state=exhausted surface=\d+ conn=(\d+) epoch=(\d+)", line)
    if e and ("pid=%d " % pid) in line:
        markers.append((epoch_s, e.group(1), e.group(2), line.strip()))
for epoch_s, conn, epoch, line in markers:
    if adopt_conn is not None and (conn, epoch) != (adopt_conn, adopt_epoch):
        continue
    if epoch_s > until:
        continue
    if where == "in" and epoch_s < float(sys.argv[5] if len(sys.argv) > 5 else 0):
        continue
    print(line)
    sys.exit(0)
sys.exit(1)
PYBUD
}
ws_verdict_window() { # <name> <ws pid>: write $OUT/ws-<name>.verdict bound to this window's wall bounds
  local name=$1 ws=$2 since until norm out rc=0
  read -r since until < <(window_wall "$name") || die "window $name has no wall bounds; cannot bind a WS verdict"
  python3 -c 'import sys;sys.exit(0 if float(sys.argv[1]) < float(sys.argv[2]) else 1)' "$since" "$until" \
    || die "window $name has empty wall bounds ($since .. $until)"
  norm="$OUT/${name}.log.normalized"
  if ! "$TIMEBASE" normalize --log "$OUT/stage.log" --out "$norm" \
        --tz-proof "$OUT/capture-timezone.txt" >"$OUT/normalize-$name.txt" 2>&1; then
    cat "$OUT/normalize-$name.txt" | tee -a "$OUT/assertions.txt"
    die "cannot normalize the continuous publish log for window $name: $(tail -1 "$OUT/normalize-$name.txt")"
  fi
  cat "$OUT/normalize-$name.txt" | tee -a "$OUT/assertions.txt"
  local args=(--mode ws --pid "$ws" --surface any --min-generations 1 --log "$norm"
              --since "$since" --until "$until" --allow-export-outside-window
              --registration-since "$WS_REGSINCE" --registration-latest)
  [ -s "$OUT/p1-registration.log" ] && args+=(--registration-log "$WS_FILTER")
  out=$("$VERDICT" "${args[@]}" 2>&1) || rc=$?
  {
    printf 'WS_VERDICT pid=%s window=%s since=%.6f until=%.6f\n' "$ws" "$name" "$since" "$until"
    printf '%s\n' "$out"
  } >"$OUT/ws-$name.verdict"
  printf '%s\n' "$out" | tee -a "$OUT/ws-verdict.txt"
  if [ "$rc" != 0 ]; then
    # A reused surface can spend the production per-(surface, connection, epoch) unified-log budget (32 lines) before
    # the measured window.  The plugin/dev backend then emits ONE bounded `op=evidence-budget state=exhausted` line
    # on the same channel.  That line means "the log stopped recording", not "the driver/hardware failed" and not
    # "no publish happened".  It is a distinct, fail-closed verdict.  An old plugin has no such marker: budget
    # exhaustion is then indistinguishable from a real gap, and this must never be called a hardware failure.
    local marker
    if marker=$(budget_marker "$norm" "$ws" "$until" in "$since"); then
      printf 'WS_BUDGET window=%s scope=in-window detail=%s\n' "$name" "$marker" | tee -a "$OUT/ws-verdict.txt"
      die "WindowServer publish evidence for window $name stopped at the bounded logging budget inside the window (reused surface spent its per-(surface,connection,epoch) lines): WS publish is UNKNOWN, not a hardware/driver failure and not a pass; re-run with fewer reused surfaces"
    fi
    if marker=$(budget_marker "$norm" "$ws" "$until" before); then
      case "$out" in
        *"proven=0"*)
          printf 'WS_BUDGET window=%s scope=earlier-in-lifetime detail=%s\n' "$name" "$marker" | tee -a "$OUT/ws-verdict.txt"
          die "WindowServer publish evidence for window $name is UNKNOWN: the bounded logging budget for this (pid, connection, epoch) was already exhausted earlier in the same WindowServer lifetime, so this window cannot prove publish and must not be read as a hardware/driver failure; re-run with fewer reused surfaces"
          ;;
      esac
    fi
    die "WindowServer publish evidence for window $name is not a complete chain: $(printf '%s' "$out" | tail -1) (no evidence-budget marker was attributable to this WindowServer lifetime; a plugin predating that marker cannot distinguish budget exhaustion from no publish, so do not read this as a hardware failure)"
  fi
  case "$out" in *"proven=1 "*) : ;; *) die "WindowServer verdict for window $name did not print proven=1" ;; esac
  echo "ASSERT WS_VERDICT window=$name pid=$ws since=$since until=$until proven=1 (bound wrapper)" \
    | tee -a "$OUT/assertions.txt"
}
frameflow_window() { # <name> <stable|copy> <before snap> <after snap> <ws pid>
  local name=$1 mode=$2 before=$3 after=$4 ws=$5 out rc=0
  out=$("$FRAMEFLOW" --mode "$mode" --window "$name" \
          --windows "$OUT/windows.txt" --windows-wall "$OUT/windows-wall.txt" \
          --before "$before" --after "$after" --receipt "$RECEIPT_FILE" \
          --ws-verdict "$OUT/ws-$name.verdict" --expect-ws-pid "$ws" 2>&1) || rc=$?
  printf '%s\n' "$out" | tee -a "$OUT/frameflow.txt"
  [ "$rc" = 0 ] || die "frame-flow verdict for window $name is not proven: $(printf '%s' "$out" | tail -1)"
  echo "ASSERT FRAMEFLOW window=$name mode=$mode proven (real changed frames + counters + bound WS verdict)" \
    | tee -a "$OUT/assertions.txt"
}
capacity_scan() { # attribute refusals in the continuous log; unknown liveness is recorded, never read as zero
  local out rc=0
  out=$("$CAPDIAG" "$OUT/stage.log" 2>&1) || rc=$?
  printf '%s\n' "$out" | tee -a "$OUT/capacity.txt"
  [ "$rc" = 0 ] || die "capacity diagnostic could not parse the continuous log: $(printf '%s' "$out" | tail -1)"
  if printf '%s' "$out" | grep -q 'CAPACITY_SUMMARY refusals=0 '; then
    echo "CAPACITY_NOTE this run captured no EXPORT refusal; capacity remains unobserved, not 'not full'" \
      | tee -a "$OUT/capacity.txt"
  fi
  if printf '%s' "$out" | grep -q 'liveness=unknown'; then
    echo "CAPACITY_VERDICT liveness=unknown (old provider / no livecap grant): reserved[3] was NOT read as live=0" \
      | tee -a "$OUT/capacity.txt"
  else
    echo "CAPACITY_VERDICT liveness=known (livecap=1 on this connection)" | tee -a "$OUT/capacity.txt"
  fi
}

want_ws_unchanged() {
  local want now wantstart nowstart nowboot
  want=$(grep '^ws_pid=' "$1" 2>/dev/null | cut -d= -f2 || true); now=$(ws_pid || true)
  wantstart=$(sed -n 's/^ws_lstart=//p' "$1" 2>/dev/null | head -1 || true)
  nowstart=$(ps -o lstart= -p "$now" 2>/dev/null | sed 's/^ *//;s/ *$//' || true)
  nowboot=$(sysctl -n kern.bootsessionuuid 2>/dev/null || true)
  if [ "$STRICT" = 1 ]; then
    [ "$want" = "$now" ] || die "WindowServer PID changed $want -> $now"
    [ -z "$wantstart" ] || [ "$wantstart" = "$nowstart" ] || die "WindowServer start time changed ('$wantstart' -> '$nowstart')"
    [ -z "${BOOT_UUID:-}" ] || [ "$BOOT_UUID" = "$nowboot" ] || die "boot session changed (${BOOT_UUID} -> $nowboot)"
  else
    echo "PLAN: would require WindowServer PID/start unchanged (now $now / ${nowstart:-?})"
  fi
}

console_ids() {
  CONSOLE_UID=$(stat -f %u /dev/console)
  CONSOLE_USER=$(stat -f %Su /dev/console)
}
capture() { # capture <final png>: automatic intake -> private copy -> validate -> archive
  local final=$1 helper=$CAPTURE_HELPER image=$IMAGE_CHECK stage_root=$STAGE_ROOT
  local stage=${1##*/}; stage=${stage%-panel.png}
  [ -n "$helper" ] && [ -x "$helper" ] || die "automatic-capture helper is missing: $helper"
  [ -n "$image" ] && [ -x "$image" ] || die "the image checker is missing: $image"
  local cargs=(--final "$final" --out-root "$OUT" --roi "$ROI_X,$ROI_Y,$ROI_W,$ROI_H"
               --image-check "$image" --roi-probe "$ROI_PROBE" --pattern "$PATTERN"
               --stage-root "$stage_root" --stage "$stage" --token "$OWNER_TOKEN"
               --wait-secs "$OWNER_CAPTURE_WAIT_SECS")
  if [ "$OFFLINE" = 1 ] || { [ "$STRICT" = 1 ] && [ "$PHX_SANDBOX" = 1 ]; }; then
    [ -n "${PHX_CAPTURE_STANDIN:-}" ] || die "offline/sandbox capture requires PHX_CAPTURE_STANDIN"
    local standin=$PHX_CAPTURE_STANDIN
    # Offline-only: let a rehearsal give stage B a different synthetic image.
    # A live leg never reaches this branch and never accepts a stand-in.
    if [ "$stage" = p2 ] && [ -n "${PHX_CAPTURE_STANDIN_P2:-}" ]; then standin=$PHX_CAPTURE_STANDIN_P2; fi
    printf 'offline-capture %s standin=%s stage=%s token=%s\n' "$final" "$standin" "$stage" "$OWNER_TOKEN" >>"$PLAN"
    cargs+=(--offline --standin "$standin" --simulate-delay "${PHX_OWNER_SIMULATE_DELAY:-0}")
    [ "${PHX_OWNER_WAIT_ONLY:-0}" = 1 ] && cargs+=(--standin "")
    bash "$helper" "${cargs[@]}" || die "offline automatic capture/validation/archive failed for $final"
    return 0
  fi
  if [ "$STRICT" != 1 ]; then
    printf 'automatic-capture %s (macOS CLI screencapture only on the live leg)\n' "$final" >>"$PLAN"
    echo "PLAN: would run one /usr/sbin/screencapture -x for $stage directly into a printed inbox, then validate and archive that exact file"
    return 0
  fi
  [ -z "${PHX_CAPTURE_STANDIN:-}" ] || die "PHX_CAPTURE_STANDIN is set on a live leg; stand-ins are offline-only"
  printf 'automatic-capture %s via %s stage=%s token=%s\n' "$final" "$helper" "$stage" "$OWNER_TOKEN" >>"$PLAN"
  bash "$helper" "${cargs[@]}" \
    || die "the automatic capture was missing, late, ambiguous or did not validate; a missing image cannot pass (the capture is evidence, not optional)"
}
receipt_note() { printf '%s\n' "$*" | tee -a "$OUT/receipt.txt"; }
receipt_prepare() { # create/publish the session receipt and (live root) prove a DIFFERENT uid can append
  console_ids
  if [ -z "$RECEIPT_DIR" ]; then
    # Outside the evidence root, in a world-traversable sticky directory whose exact name is unpredictable.  A
    # restrictive umask on OUT must never make the console user unable to reach its own receipt.
    RECEIPT_DIR=$(mktemp -d /tmp/phx-anim-session.XXXXXXXX) || die "RECEIPT_UNWRITABLE: cannot create a session directory"
    RECEIPT_FILE="$RECEIPT_DIR/receipt.txt"
  fi
  [ -n "$RECEIPT_FILE" ] || die "internal: receipt path is not initialized"
  local runbook_uid; runbook_uid=$(id -u)
  local console_gid; console_gid=$(stat -f %g /dev/console)
  # The file is a session input owned by the console user.  It is never stored beside root-owned evidence: the
  # session directory is a separate, console-owned directory under the run root.
  if [ "$runbook_uid" = 0 ]; then
    chown "$CONSOLE_UID:$console_gid" "$RECEIPT_DIR" || die "RECEIPT_UNWRITABLE: cannot hand $RECEIPT_DIR to the console user"
    chmod 0700 "$RECEIPT_DIR"
    : >"$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: cannot create $RECEIPT_FILE"
    chown "$CONSOLE_UID:$console_gid" "$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: cannot hand $RECEIPT_FILE to the console user"
    chmod 0600 "$RECEIPT_FILE"
  else
    chmod 0700 "$RECEIPT_DIR" 2>/dev/null || true
    : >"$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: cannot create $RECEIPT_FILE"
    chmod 0600 "$RECEIPT_FILE" 2>/dev/null || true
  fi
  local uid mode nlink ino
  uid=$(stat -f %u "$RECEIPT_FILE"); mode=$(stat -f %Lp "$RECEIPT_FILE")
  nlink=$(stat -f %l "$RECEIPT_FILE" 2>/dev/null || echo 1); ino=$(stat -f %i "$RECEIPT_FILE")
  RECEIPT_UID=$uid; RECEIPT_INO=$ino
  # A genuine two-UID proof needs a root runbook and a DIFFERENT console user.  The sandbox and any same-UID
  # rehearsal prepare the file but are recorded as NOT PROVEN: a same-user run is never accepted as the proof.
  if [ "$PHX_SANDBOX" = 1 ] || [ "$OFFLINE" = 1 ] || [ "$runbook_uid" != 0 ]; then
    RECEIPT_TWO_UID=0
    local why=same-uid
    [ "$PHX_SANDBOX" = 1 ] && why=sandbox
    [ "$OFFLINE" = 1 ] && why=offline
    [ "$runbook_uid" != 0 ] && why=not-root
    local tok="PHX-RECEIPT-PROBE uid=$runbook_uid tok=$$"
    printf '%s\n' "$tok" >>"$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: the runbook uid $runbook_uid cannot append to $RECEIPT_FILE"
    grep -qxF "$tok" "$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: the local append did not reach $RECEIPT_FILE"
    : >"$RECEIPT_FILE"
    receipt_note "RECEIPT_TWO_UID not-proven reason=$why runbook_uid=$runbook_uid console_uid=$CONSOLE_UID console_user=$CONSOLE_USER owner_uid=$uid mode=$mode inode=$ino (the live STRICT leg runs as root and proves a different console uid can append; this rehearsal does not)"
    return 0
  fi
  [ "$CONSOLE_UID" != 0 ] || die "RECEIPT_UNWRITABLE: the console uid is 0 (same as the runbook); a same-UID run cannot prove the workload write path"
  [ "$uid" = "$CONSOLE_UID" ] || die "RECEIPT_UNWRITABLE: receipt owner uid $uid != console uid $CONSOLE_UID"
  [ "$mode" = 600 ] || die "RECEIPT_UNWRITABLE: receipt mode $mode != 600"
  [ "$nlink" = 1 ] || die "RECEIPT_UNWRITABLE: receipt has $nlink links (a shared inode is not a single-session receipt)"
  local writer_uid
  writer_uid=$(launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" /bin/sh -c 'id -u' 2>/dev/null || true)
  [ "$writer_uid" = "$CONSOLE_UID" ] || die "RECEIPT_UNWRITABLE: launchctl/sudo reported uid '$writer_uid', not the console uid $CONSOLE_UID (the workload write path is not the console user)"
  [ "$writer_uid" != "$runbook_uid" ] || die "RECEIPT_UNWRITABLE: the console subprocess uid equals the runbook uid ($runbook_uid); a same-UID run is not a two-UID proof"
  local probe="PHX-RECEIPT-PROBE uid=$writer_uid tok=$$"
  launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" /bin/sh -c 'printf "%s\n" "$1" >> "$2"' sh "$probe" "$RECEIPT_FILE" \
    || die "RECEIPT_UNWRITABLE: console user $CONSOLE_USER (uid $CONSOLE_UID) could not append to $RECEIPT_FILE"
  grep -qxF "$probe" "$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: the console-uid append did not reach $RECEIPT_FILE (path replaced or not flushed)"
  [ "$(stat -f %i "$RECEIPT_FILE")" = "$RECEIPT_INO" ] \
    || die "RECEIPT_UNWRITABLE: the receipt inode changed during the console-uid probe ($RECEIPT_INO -> $(stat -f %i "$RECEIPT_FILE"))"
  [ "$(wc -l <"$RECEIPT_FILE" | tr -d ' ')" = 1 ] || die "RECEIPT_UNWRITABLE: the console-uid probe left more than one line"
  # Truncate the probe on the SAME inode so the workload's start marker is the first line and the fifo is empty.
  : >"$RECEIPT_FILE" || die "RECEIPT_UNWRITABLE: cannot truncate the probe line"
  [ "$(stat -f %i "$RECEIPT_FILE")" = "$RECEIPT_INO" ] || die "RECEIPT_UNWRITABLE: truncation replaced the receipt inode"
  RECEIPT_TWO_UID=1
  receipt_note "RECEIPT_TWO_UID proven runbook_uid=$runbook_uid writer_uid=$writer_uid owner_uid=$uid mode=$mode inode=$RECEIPT_INO (a real launchctl-asuser/sudo console-uid append was observed on this exact inode)"
  printf 'ASSERT RECEIPT_TWO_UID proven runbook_uid=%s writer_uid=%s console_user=%s inode=%s\n' \
    "$runbook_uid" "$writer_uid" "$CONSOLE_USER" "$RECEIPT_INO" | tee -a "$OUT/assertions.txt"
}
receipt_wait_start() { # <workload log>: bounded wait for the console-uid workload's first ACTUAL draw marker
  local log=$1 tries=0
  while [ "$tries" -lt 100 ]; do
    if [ -s "$RECEIPT_FILE" ] && grep -q '^PHX-ANIM start ' "$RECEIPT_FILE" 2>/dev/null; then
      local uid2 ino2
      uid2=$(stat -f %u "$RECEIPT_FILE"); ino2=$(stat -f %i "$RECEIPT_FILE")
      [ "$uid2" = "$CONSOLE_UID" ] \
        || die "RECEIPT_UNWRITABLE: the start marker is in a receipt owned by uid $uid2, not the console uid $CONSOLE_UID"
      [ -z "$RECEIPT_INO" ] || [ "$ino2" = "$RECEIPT_INO" ] \
        || die "RECEIPT_UNWRITABLE: the workload replaced the receipt inode ($RECEIPT_INO -> $ino2)"
      receipt_note "RECEIPT_START proven owner_uid=$uid2 inode=$ino2 first=$(head -1 "$RECEIPT_FILE")"
      return 0
    fi
    workload_alive || die "RECEIPT_UNWRITABLE: the workload exited before writing PHX-ANIM start (log $log)"
    sleep 0.1; tries=$((tries+1))
  done
  die "RECEIPT_UNWRITABLE: no PHX-ANIM start within 10 s; the console user could not write the receipt (log $log)"
}
receipt_archive() { # end of round: copy the single session file into root-owned evidence with hash + inode
  [ "$RECEIPT_ARCHIVED" = 1 ] && return 0
  RECEIPT_ARCHIVED=1
  [ -f "$RECEIPT_FILE" ] || { receipt_note "RECEIPT_ARCHIVE missing reason=no-session-file path=$RECEIPT_FILE"; return 0; }
  local ino uid h lines
  ino=$(stat -f %i "$RECEIPT_FILE"); uid=$(stat -f %u "$RECEIPT_FILE")
  lines=$(wc -l <"$RECEIPT_FILE" | tr -d ' ')
  h=$(shasum -a 256 "$RECEIPT_FILE" | awk '{print $1}')
  cp "$RECEIPT_FILE" "$OUT/anim-receipt.txt" || { receipt_note "RECEIPT_ARCHIVE failed reason=copy"; return 0; }
  chmod 0600 "$OUT/anim-receipt.txt" 2>/dev/null || true
  [ "$(id -u)" = 0 ] && chown 0:0 "$OUT/anim-receipt.txt" 2>/dev/null || true
  [ "$(stat -f %i "$RECEIPT_FILE")" = "$ino" ] \
    || { receipt_note "RECEIPT_ARCHIVE failed reason=inode-changed-before-archive"; return 0; }
  receipt_note "RECEIPT_ARCHIVE session=$RECEIPT_FILE evidence=$OUT/anim-receipt.txt sha256=$h writer_uid=$uid inode=$ino lines=$lines two_uid_proven=$RECEIPT_TWO_UID"
}
launch_still() { # launch_still <seconds> <log>
  console_ids
  [ -n "$STILL_PID" ] && die "a workload from this round is already running (pid $STILL_PID)"
  # One receipt for the whole round: A2 -> B -> HOME share one workload lifetime, so exactly one start marker may
  # appear.  Every line is written from an ACTUAL drawRect, never from a timer tick.  The file is a console-uid
  # session input, not root evidence: create it, prove the console user (a DIFFERENT uid on the live leg) can
  # append, then hand the exact inode to the workload.
  receipt_prepare
  if [ "$STRICT" != 1 ]; then
    echo "DRY: launchctl asuser $CONSOLE_UID sudo -u $CONSOLE_USER env NVMTL_PHX_SURFSHARE=0 PHX_ANIM_RECEIPT=$RECEIPT_FILE $STILL $1 >$2"
    printf 'launchctl asuser %s sudo -u %s env NVMTL_PHX_SURFSHARE=0 PHX_ANIM_RECEIPT=%s %s %s >%s &\n' \
      "$CONSOLE_UID" "$CONSOLE_USER" "$RECEIPT_FILE" "$STILL" "$1" "$2" >>"$PLAN"
    return 0
  fi
  launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" \
    env NVMTL_PHX_SURFSHARE=0 PHX_ANIM_RECEIPT="$RECEIPT_FILE" "$STILL" "$1" >"$2" 2>&1 &
  STILL_PID=$!
  # Fail closed at the earliest point: the console-uid workload must show it can write this exact receipt.  A
  # workload that never draws would otherwise leave the whole frame-flow evidence empty for a permission reason.
  receipt_wait_start "$2"
}

# ---- gate helpers ----------------------------------------------------------------------------------------------
mark_changed() {
  case "$1" in
    debug.phx_surfshare) CHANGED_SS=1 ;;
    debug.nvaccel_iop_flip) CHANGED_FLIP=1 ;;
    debug.phxfb_zerocopy) CHANGED_ZC=1 ;;
  esac
}
enable() { # enable <name> ; records that this round changed it BEFORE the write
  mark_changed "$1"
  gate_write "$1" 1
  require_gate "$1" 1
}
disable() {
  mark_changed "$1"
  gate_write "$1" 0
  require_gate "$1" 0
}

# ---- preflight / identity --------------------------------------------------------------------------------------
preflight() { # preflight [--allow-gates]; --allow-gates is for the recovery entries only
  PHASE=preflight
  say "preflight (read-only)${1:+ $1}"
  local boot ws ino mesainode
  boot=$(ro sysctl -n kern.bootsessionuuid)
  ws=$(ws_pid)
  BOOT_UUID=$boot
  echo "boot=$boot ws_pid=$ws" | tee "$OUT/preflight.txt"
  [ -n "$ws" ] || soft "no WindowServer"
  if [ -n "$ws" ]; then
    [ "$ws" -gt 1 ] || soft "WindowServer pid $ws is not a real process"
    local proc; proc=$(ps -o comm= -p "$ws" 2>/dev/null || true)
    case "$proc" in *WindowServer*) : ;; *) soft "pid $ws is '$proc', not WindowServer (a probe publish must never stand in)" ;; esac
    WS_LSTART=$(ps -o lstart= -p "$ws" 2>/dev/null | sed 's/^ *//;s/ *$//' || true)
    [ -n "$WS_LSTART" ] || soft "cannot read WindowServer's start time (registration evidence needs its lifetime)"
    echo "ws_lstart=${WS_LSTART:-MISSING}" | tee -a "$OUT/preflight.txt"
  fi
  # Real dependencies of this entry: the e754 image-pixel ROI workload exists here, not at the old
  # /Users/.../phx-still path.  Every tool is checked by path; packaged pins are checked when present.
  check_tool "$STILL" "the ws_anim_scaled workload (e754 live, image-pixel ROI + out-of-ROI moving marker)"
  check_tool "$IMGDIFF" "imgdiff"
  check_tool "$ROI_PROBE" "roi_probe"
  check_tool "$PATTERN" "phx_e754_pattern"
  check_tool "$SNAP_TOOL" "phx_home_snapshot.py" file
  check_tool "$FRAMEFLOW" "phx_frameflow.py (real frame-flow verdict)" file
  check_tool "$CAPDIAG" "phx_capacity_diag.py (refusal attribution)" file
  check_tool "$VERDICT" "phx_publish_verdict"
  check_tool "$PROBE" "phx_surface_accept"
  check_tool "$MAP_TOOL" "the WindowServer map identity checker" file
  check_tool "$STAGER" "the accepted sealed recovery stager"
  check_pins
  check_external
  # The binaries that would actually execute (not whatever happens to be in build/) must be the sealed ones.
  check_actual_tool "$PROBE" "tools/phx_surface_accept" "probe"
  check_actual_tool "$VERDICT" "tools/phx_publish_verdict" "verdict CLI"
  check_actual_tool "$MAP_TOOL" "tools/phx_ws_map.py" "map checker"
  check_actual_tool "$STILL" "tools/ws_anim_scaled" "workload"
  check_actual_tool "$IMGDIFF" "tools/imgdiff" "imgdiff"
  check_actual_tool "$ROI_PROBE" "tools/roi_probe" "roi_probe"
  check_actual_tool "$PATTERN" "tools/phx_e754_pattern" "e754 pattern"
  check_actual_tool "$SNAP_TOOL" "tools/phx_home_snapshot.py" "HOME snapshot tool"
  check_actual_tool "$FRAMEFLOW" "tools/phx_frameflow.py" "frame-flow verdict"
  check_actual_tool "$CAPDIAG" "tools/phx_capacity_diag.py" "capacity diagnostic"
  load_candidate_pins
  echo "still=$STILL" | tee -a "$OUT/preflight.txt"
  echo "imgdiff=$IMGDIFF roi_probe=$ROI_PROBE verdict=$VERDICT" | tee -a "$OUT/preflight.txt"
  ro kextstat -l >"$OUT/kextstat.txt"
  grep -q "org.drip.PhxBringup .*$EXPECT_BRINGUP" "$OUT/kextstat.txt" || soft "loaded PhxBringup is not $EXPECT_BRINGUP"
  grep -q "com.luuumi.PhxAccel .*$EXPECT_ACCEL" "$OUT/kextstat.txt" || soft "loaded PhxAccel is not $EXPECT_ACCEL"
  echo "control (not under test): $CONTROL_BRINGUP" | tee -a "$OUT/preflight.txt"
  if ro nvram phxfb-boot >/dev/null 2>&1; then soft "phxfb-boot is still armed (one-shot not consumed)"; fi
  if [ "${1:-}" = --allow-gates ]; then
    echo "NOTE: recovery entry; the gates are not required to be 0 here (restore/HOME runs first)" \
      | tee -a "$OUT/notes.txt"
  else
    local g; for g in "${GATES[@]}"; do require_gate "$g" 0; done
  fi
  ro lsof -p "$ws" >"$OUT/ws-lsof.txt" 2>/dev/null || true
  # The lsof table is read entry by entry: exact executable/library paths, this WindowServer PID only, the
  # mapped device+inode/size against the staging hard-link group, and the sealed candidate SHA/UUID.
  local mrc=0
  ro python3 -B "$MAP_TOOL" --map "$OUT/ws-lsof.txt" --ws-pid "${ws:-0}" \
    --target "nvmtl=$NV_TARGET_PG,$NV_TARGET_GB" \
    --target "mesa=$MESA_TARGET_PG,$MESA_TARGET_GB" \
    --expect "nvmtl=$CAND_NVMTL_SHA:$CAND_NVMTL_UUID" \
    --expect "mesa=$CAND_MESA_SHA:$CAND_MESA_UUID" >"$OUT/ws-map-check.txt" 2>&1 || mrc=$?
  cat "$OUT/ws-map-check.txt" >>"$OUT/preflight.txt"
  if [ "$mrc" != 0 ]; then
    soft "the WindowServer map identity does not match the staged candidate (see ws-map-check.txt)"
  fi
  ro dwarfdump --uuid "$NV_TARGET_PG" >"$OUT/nvmtl-uuid.txt" 2>&1 || true
  ro dwarfdump --uuid "$MESA_TARGET_PG" >"$OUT/mesa-uuid.txt" 2>&1 || true
  {
    echo "loaded_Bringup=$EXPECT_BRINGUP"
    echo "loaded_Accel=$EXPECT_ACCEL"
    echo "in_memory_control_Bringup=$CONTROL_BRINGUP"
    echo "on_disk_PhxAccel=$(uuid_of "$AUX_EXT/Contents/MacOS/PhxAccel")"
    echo "on_disk_AuxKC=$(shasum -a 256 "$AUX_KC" 2>/dev/null | awk '{print $1}')"
    echo "nvmtl_disk_uuid=$(uuid_of "$NV_TARGET_PG")"
    echo "mesa_disk_uuid=$(uuid_of "$MESA_TARGET_PG")"
    echo "nvmtl_disk_sha256=$(sha_of "$NV_TARGET_PG")"
    echo "mesa_disk_sha256=$(sha_of "$MESA_TARGET_PG")"
    echo "nvmtl_candidate=$CAND_NVMTL_SHA/$CAND_NVMTL_UUID"
    echo "mesa_candidate=$CAND_MESA_SHA/$CAND_MESA_UUID"
    echo "trial_backup=$TRIAL_BK"
    echo "auxkc_backup=$AUXKC_BK"
    echo "efi_backup=$EFI_BK"
    echo "note=ESP originals, system-disk/AuxKC originals and the in-memory control are three different things"
  } | tee "$OUT/identity-split.txt"
  ro ioreg -rn PhxAMDFB -l >"$OUT/ioreg-amdfb.txt" 2>&1 || true
  snap "$OUT/preflight-snapshot.txt" preflight
  echo "PREFLIGHT_OK out=$OUT"
}

verify_metadata() { # verify_metadata <metadata.txt> <backup root> <tag>: bind the receipt to the bytes to install
  local meta=$1 root=$2 tag=$3
  : >"$OUT/$tag-modes.txt"
  if [ ! -f "$meta" ]; then
    soft "$tag: no metadata.txt ($meta); the original identity is not frozen"
    return 0
  fi
  local rc=0
  python3 - "$meta" "$root" "$tag" "$OUT/$tag-modes.txt" >"$OUT/metadata-verify.txt" 2>&1 <<'PYMETA' || rc=$?
import hashlib, os, re, subprocess, sys

meta, root, tag, modes_out = sys.argv[1], os.path.abspath(sys.argv[2]), sys.argv[3], sys.argv[4]
# The four frozen files this backup actually installs, and which facts each one must carry.
REQ = {
    "PhxAccel.kext/Contents/MacOS/PhxAccel": {"sha", "uuid", "mode"},
    "PhxAccel.kext/Contents/Info.plist": {"sha", "mode"},
    "PhxAccel.kext/Contents/_CodeSignature/CodeResources": {"sha"},
    "AuxiliaryKernelExtensions.kc": {"sha", "mode"},
}
SHA = re.compile(r"^([0-9a-fA-F]{64})\s+(/.+?)\s*$")
UUID = re.compile(r"^UUID:\s+([0-9A-Fa-f-]+)\s+\(([^)]*)\)\s+(/.+?)\s*$")
MODE = re.compile(r"^(/.+?)\s+mode=(-[rwxst-]+)\s+uid=(\d+)\s+gid=(\d+)\s+size=(\d+)(?:\s+inode=(\d+))?\s*$")
bad = []

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

def symbolic_to_octal(m):
    bits = 0
    for i, ch in enumerate(m[1:10]):
        if ch in "rwxXst":
            bits |= 1 << (8 - i)
    return "%o" % bits

def bind(abs_path):
    """The receipt's absolute path must name a file under THIS backup root; return its relative path."""
    p = os.path.normpath(abs_path)
    if not os.path.isabs(p):
        return None, "not absolute: %s" % abs_path
    if p != root and not p.startswith(root + os.sep):
        return None, "outside this backup root %s: %s" % (root, p)
    rel = os.path.relpath(p, root)
    if rel.startswith("..") or os.path.isabs(rel):
        return None, "does not bind under the root: %s" % abs_path
    return rel, None

sha_recs, uuid_recs, mode_recs = {}, {}, {}
for line in open(meta, errors="replace").read().splitlines():
    m = SHA.match(line)
    if m:
        rel, err = bind(m.group(2))
        if err: bad.append("sha line " + err); continue
        if rel in sha_recs: bad.append("duplicate sha entry for " + rel)
        sha_recs[rel] = m.group(1).lower(); continue
    m = UUID.match(line)
    if m:
        rel, err = bind(m.group(3))
        if err: bad.append("uuid line " + err); continue
        if rel in uuid_recs: bad.append("duplicate UUID entry for " + rel)
        uuid_recs[rel] = m.group(1).upper(); continue
    m = MODE.match(line)
    if m:
        rel, err = bind(m.group(1))
        if err: bad.append("mode line " + err); continue
        if rel in mode_recs: bad.append("duplicate mode entry for " + rel)
        mode_recs[rel] = (m.group(2), m.group(3), m.group(4), m.group(5)); continue

for rel, facts in sorted(REQ.items()):
    path = os.path.join(root, rel)
    if not os.path.isfile(path) or os.path.islink(path):
        bad.append("missing/not a regular file under the backup root: %s" % rel); continue
    if "sha" in facts:
        want = sha_recs.get(rel)
        if not want:
            bad.append("no sha256 line bound to %s" % rel)
        else:
            got = sha256(path)
            if got != want: bad.append("SHA MISMATCH %s (%s != %s)" % (rel, got, want))
    if "uuid" in facts:
        want = uuid_recs.get(rel)
        if not want:
            bad.append("no UUID line bound to %s" % rel)
        else:
            try:
                out = subprocess.run(["dwarfdump", "--uuid", path], stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, text=True, timeout=60).stdout
            except (OSError, subprocess.TimeoutExpired):
                out = ""
            m = re.search(r"^UUID:\s+([0-9A-Fa-f-]+)", out, re.M)
            got = m.group(1).upper() if m else ""
            if got != want: bad.append("UUID MISMATCH %s (got '%s', want '%s')" % (rel, got, want))
    if "mode" in facts:
        rec = mode_recs.get(rel)
        if not rec:
            bad.append("no mode/owner/size line bound to %s" % rel)
        else:
            sym, uid, gid, size = rec
            st = os.stat(path)
            got_mode = "%o" % (st.st_mode & 0o7777)
            if symbolic_to_octal(sym) != got_mode:
                bad.append("mode drift %s (%s -> %s)" % (rel, symbolic_to_octal(sym), got_mode))
            if str(st.st_uid) != uid or str(st.st_gid) != gid:
                bad.append("owner drift %s (%s:%s -> %d:%d)" % (rel, uid, gid, st.st_uid, st.st_gid))
            if str(st.st_size) != size:
                bad.append("size drift %s (%s -> %d)" % (rel, size, st.st_size))
            with open(modes_out, "a") as f:
                f.write("%s mode=%s uid=%s gid=%s path=%s\n" % (tag, got_mode, st.st_uid, st.st_gid, path))

extra_sha = set(sha_recs) - set(REQ)
if extra_sha: bad.append("sha entries outside the four install files: %s" % ",".join(sorted(extra_sha)))
extra_uuid = set(uuid_recs) - {k for k, v in REQ.items() if "uuid" in v}
if extra_uuid: bad.append("UUID entries outside the executable: %s" % ",".join(sorted(extra_uuid)))
extra_mode = set(mode_recs) - {k for k, v in REQ.items() if "mode" in v}
if extra_mode: bad.append("mode entries outside the three recorded files: %s" % ",".join(sorted(extra_mode)))

if bad:
    for b in bad: print("METADATA_REFUSED %s: %s" % (tag, b))
    print("METADATA_REFUSED %s: the receipt is not bound to the backup that would be installed" % tag)
    sys.exit(1)
print("METADATA_OK %s: sha=%d uuid=%d modes=%d root=%s" %
      (tag, len(sha_recs), len(uuid_recs), len(mode_recs), root))
PYMETA
  cat "$OUT/metadata-verify.txt" >>"$OUT/assertions.txt"
  if [ "$rc" != 0 ]; then
    soft "$tag: the frozen receipt does not bind to this backup; refuse before any write"
  else
    echo "$tag: 4 sha256 + 1 UUID + 3 mode/owner/size entries bound to $root" | tee -a "$OUT/assertions.txt"
  fi
}

verify_userspace_backup() { # the stager's own state.json names every original and its hash
  local urc=0
  python3 - "$TRIAL_BK" >"$OUT/userspace-verify.txt" 2>&1 <<'PY' || urc=$?
import hashlib, json, os, sys
root = sys.argv[1]
bad = 0
def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()
try:
    st = json.load(open(os.path.join(root, "state.json")))
except Exception as exc:
    print("STATE INVALID", exc); sys.exit(1)
targets = st.get("targets") or []
if not targets:
    print("NO TARGETS: state.json names no original, so nothing can be verified"); sys.exit(1)
for t in targets:
    rel = t.get("backup")
    b = os.path.join(root, rel) if rel else None
    if not b or not os.path.isfile(b):
        print("MISSING", rel); bad = 1; continue
    got = sha(b)
    if got != t.get("orig_sha256"):
        print("SHA MISMATCH", rel, got, t.get("orig_sha256")); bad = 1
    else:
        print("OK", t.get("id"), rel, got)
print("targets=%d bad=%d" % (len(targets), bad))
sys.exit(1 if bad else 0)
PY
  if [ "$urc" != 0 ]; then
    soft "the userspace stager backup does not match its own state.json (see userspace-verify.txt)"
  else
    echo "userspace: every state.json target's backup bytes match orig_sha256" | tee -a "$OUT/assertions.txt"
  fi
}

check_backups() {
  PHASE=check-backups
  say "three-set originals: verify the pre-trial receipts before any staging/recovery"
  local missing=0
  [ -f "$TRIAL_BK/state.json" ] || { missing=1; echo "MISSING userspace stager state: $TRIAL_BK/state.json" | tee -a "$OUT/assertions.txt"; }
  [ -d "$TRIAL_BK/backup" ] || { missing=1; echo "MISSING userspace backup dir: $TRIAL_BK/backup" | tee -a "$OUT/assertions.txt"; }
  [ -f "$AUXKC_BK/PhxAccel.kext/Contents/MacOS/PhxAccel" ] || { missing=1; echo "MISSING AuxKC PhxAccel: $AUXKC_BK" | tee -a "$OUT/assertions.txt"; }
  [ -f "$AUXKC_BK/PhxAccel.kext/Contents/Info.plist" ] || { missing=1; echo "MISSING AuxKC Info.plist: $AUXKC_BK" | tee -a "$OUT/assertions.txt"; }
  [ -f "$AUXKC_BK/PhxAccel.kext/Contents/_CodeSignature/CodeResources" ] || { missing=1; echo "MISSING AuxKC CodeResources: $AUXKC_BK" | tee -a "$OUT/assertions.txt"; }
  [ -f "$AUXKC_BK/AuxiliaryKernelExtensions.kc" ] || { missing=1; echo "MISSING AuxKC kc: $AUXKC_BK" | tee -a "$OUT/assertions.txt"; }
  [ -f "$AUXKC_BK/metadata.txt" ] || { missing=1; echo "MISSING AuxKC metadata.txt" | tee -a "$OUT/assertions.txt"; }
  # The site ESP backup is a full ESP/ tree + manifest.json + SHA256SUMS + old-PhxBringup.kext, NOT EFI_BK/OC.
  [ -f "$EFI_BK/manifest.json" ] || { missing=1; echo "MISSING ESP manifest: $EFI_BK/manifest.json" | tee -a "$OUT/assertions.txt"; }
  [ -f "$EFI_BK/SHA256SUMS" ] || { missing=1; echo "MISSING ESP SHA256SUMS" | tee -a "$OUT/assertions.txt"; }
  [ -d "$EFI_BK/ESP" ] || { missing=1; echo "MISSING ESP tree: $EFI_BK/ESP" | tee -a "$OUT/assertions.txt"; }
  [ -d "$EFI_BK/old-PhxBringup.kext" ] || { missing=1; echo "MISSING ESP old-PhxBringup.kext" | tee -a "$OUT/assertions.txt"; }
  if [ -f "$EFI_BK/ESP/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup" ]; then
    :
  elif [ -f "$EFI_BK/ESP/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup" ]; then
    :
  else
    missing=1; echo "MISSING ESP original PhxBringup binary (ESP/EFI/OC or ESP/OC)" | tee -a "$OUT/assertions.txt"
  fi
  if [ "$missing" = 1 ]; then
    if [ "$STRICT" = 1 ]; then
      die "three-set original backups are incomplete (ESP, AuxKC/system disk and userspace are separate sets)"
    fi
    echo "PLAN: would refuse until all three original sets verify" | tee -a "$OUT/assertions.txt"
    return 0
  fi
  : >"$OUT/auxkc-modes.txt"
  verify_metadata "$AUXKC_BK/metadata.txt" "$AUXKC_BK" auxkc
  verify_userspace_backup
  # A staged collection is the trial image, not the original; record it separately and require that it
  # is not accidentally the original under another name.
  if [ -f "$AUXKC_BK/staged-AuxiliaryKernelExtensions.kc" ]; then
    local ssha osha
    ssha=$(sha_of "$AUXKC_BK/staged-AuxiliaryKernelExtensions.kc")
    osha=$(sha_of "$AUXKC_BK/AuxiliaryKernelExtensions.kc")
    echo "staged_kc sha256=$ssha size=$(stat -f %z "$AUXKC_BK/staged-AuxiliaryKernelExtensions.kc" 2>/dev/null || echo ?)" \
      >>"$OUT/auxkc-staged.txt"
    [ "$ssha" != "$osha" ] || soft "the staged AuxKC is byte-identical to the original; the trial image is not what it claims"
    echo "AuxKC staged image recorded (sha256 $ssha, distinct from the original $osha)" | tee -a "$OUT/assertions.txt"
  fi
  if [ "$STRICT" = 1 ]; then
    if ! "$CODESIGN" --verify --strict "$AUXKC_BK/PhxAccel.kext" >"$OUT/auxkc-signature.txt" 2>&1; then
      die "the AuxKC backup kext's code signature does not verify (see auxkc-signature.txt)"
    fi
    echo "AuxKC backup kext signature verified (codesign --verify --strict)" | tee -a "$OUT/assertions.txt"
  else
    echo "DRY: $CODESIGN --verify --strict $AUXKC_BK/PhxAccel.kext"
  fi
  # Verify the ESP tree against its own manifest (paths are EFI/... relative to ESP/).
  if [ "$STRICT" = 1 ]; then
    ( cd "$EFI_BK/ESP" && shasum -a 256 -c "$EFI_BK/SHA256SUMS" >"$OUT/efi-hashcheck.txt" 2>&1 ) \
      || die "ESP SHA256SUMS verification failed (see $OUT/efi-hashcheck.txt)"
    echo "ESP: $(grep -c 'OK$' "$OUT/efi-hashcheck.txt") files verified" | tee -a "$OUT/assertions.txt"
  else
    echo "DRY: (cd $EFI_BK/ESP && shasum -a 256 -c $EFI_BK/SHA256SUMS)"
  fi
  echo "BACKUPS_OK (three distinct original sets verified; AuxKC metadata/SHA/UUID/modes checked)" \
    | tee -a "$OUT/assertions.txt"
}

# ---- WindowServer evidence -------------------------------------------------------------------------------------
start_log() { # start_log <file>
  if [ "$STRICT" != 1 ]; then
    echo "DRY: log stream --level debug --style compact --predicate 'subsystem == \"com.phx.PhxBringup\"' >$1 &"
    printf 'log stream --level debug --style compact --predicate ... >%s &\n' "$1" >>"$PLAN"
    return 0
  fi
  # The window starts BEFORE the stream is spawned, with sub-second precision: a line the stream flushes
  # immediately must still be inside the capture it belongs to.
  epoch_now >"$OUT/log-window-start"
  log stream --level debug --style compact --predicate 'subsystem == "com.phx.PhxBringup"' >"$1" 2>&1 &
  LOG_PID=$!
  sleep 1
}
stop_log() {
  if [ -n "$LOG_PID" ]; then
    kill "$LOG_PID" 2>/dev/null || true
    wait "$LOG_PID" 2>/dev/null || true
    LOG_PID=""
    epoch_now >"$OUT/log-window-end"
    echo "capture window: $(cat "$OUT/log-window-start" 2>/dev/null || echo ?) .. $(cat "$OUT/log-window-end" 2>/dev/null || echo ?)" >>"$OUT/ws-verdict.txt"
  fi
}
capture_registration() { # capture_registration <file> <ws pid>
  if [ "$STRICT" != 1 ]; then
    echo "DRY: log show --last 24h --debug --style json --timezone <verified> ... >$1"
    return 0
  fi
  ensure_capture_timebase
  # JSON carries a numeric offset, the boot UUID and the process id, so the filter does not have to infer any of
  # them.  --timezone is an explicit fixed-timezone output bound to the verified proof, never a UTC default.
  log show --last 24h --debug --style json --timezone "$CAPTURE_TZ" \
    --predicate 'subsystem == "com.phx.PhxBringup"' >"$1" 2>&1 || true
  {
    echo "REGISTRATION_CAPTURE format=json timezone=$CAPTURE_TZ file=$1"
    sed -n '1,6p' "$OUT/capture-timezone.txt" 2>/dev/null
  } >"$OUT/registration-timebase.txt"
  grep -q "pid=$2 op=adopt" "$1" 2>/dev/null || \
    echo "NOTE: no WindowServer adopt (pid $2) in the 24 h registration lookback; the publish log must carry it" \
      | tee -a "$OUT/notes.txt"
}
assert_ws_publish() { # <publish log> <registration log> <ws pid> <before snap|window file> <after snap|window file> [surface]
  local pub=$1 reg=$2 ws=$3 before=$4 after=$5 surface=${6:-any} out rc=0
  if [ "$STRICT" = 1 ] && [ ! -s "$pub" ]; then
    die "no live unified-log stream for this window ($pub): insufficient evidence (a missing log is never 'nothing happened')"
  fi
  # Registration is only evidence from THIS boot and THIS WindowServer lifetime; an unreadable start is a
  # refusal, not a wildcard.  The filter is applied to the lookback log AND (by --registration-since) to any
  # adopt carried by the publish capture itself.
  local b epws regsince=0 kb=0
  b=$(boot_epoch); epws=$(lstart_epoch "${WS_LSTART:-}")
  if [ "$STRICT" = 1 ]; then
    [ -n "$b" ] || die "cannot read this boot's time; registration evidence cannot be bounded"
    [ -n "$epws" ] || die "cannot read WindowServer's start time; registration evidence cannot be bounded"
  fi
  case "$b" in ''|*[!0-9]*) b=0 ;; esac
  case "$epws" in ''|*[!0-9]*) epws=0 ;; esac
  regsince=$(( b > epws ? b : epws ))
  local filt="$OUT/ws-registration-filtered.log"
  ensure_capture_timebase
  # Registration is accepted only from this boot and this WindowServer lifetime.  JSON records are checked by
  # boot UUID when present; offsetless compact records are interpreted ONLY in the verified capture timezone.
  # A line without a usable offset and without that proof is a refusal, not a UTC guess.
  local fargs=(--log "$reg" --out "$filt" --pid "$ws" --since "$regsince"
               --tz-proof "$OUT/capture-timezone.txt")
  [ -n "${BOOT_UUID:-}" ] && fargs+=(--boot-uuid "$BOOT_UUID")
  if ! "$TIMEBASE" filter-registration "${fargs[@]}" >"$OUT/registration-filter.txt" 2>&1; then
    cat "$OUT/registration-filter.txt" | tee -a "$OUT/assertions.txt"
    die "registration filter refused or failed: $(tail -1 "$OUT/registration-filter.txt")"
  fi
  cat "$OUT/registration-filter.txt" | tee -a "$OUT/assertions.txt"
  local kept; kept=$(sed -n 's/^REGISTRATION_FILTER kept=\([0-9]*\).*/\1/p' "$OUT/registration-filter.txt" | head -1)
  if [ "$STRICT" = 1 ] && [ "${kept:-0}" = 0 ]; then
    die "no adopt for WindowServer pid $ws survives this boot/WindowServer lifetime: insufficient evidence"
  fi
  # Slice the publish by the MEASURED before/after anchors, not by the log tail.  The matching EXPORT may sit
  # earlier in the same live segment; ARM/READY/COMPOSITE must fall inside [before, after].
  local since until
  since=$(snap_epoch "$before"); until=$(snap_epoch "$after")
  if [ "$STRICT" = 1 ]; then
    [ -n "$since" ] && [ -n "$until" ] || die "the measured before/after timestamps are missing: cannot slice the publish"
    python3 -c 'import sys;sys.exit(0 if float(sys.argv[1]) < float(sys.argv[2]) else 1)' "$since" "$until" \
      || die "measured window is empty ($since .. $until)"
    echo "WINDOW_MEASURED since=$since until=$until (snapshots, not the log tail)" | tee -a "$OUT/assertions.txt"
  fi
  # The real-time stream is compact (offsetless).  Rewrite every timestamp with the SAME verified capture
  # timezone the registration filter used, so both halves of the claim are sliced on one explicit time standard.
  local pubnorm="$OUT/${pub##*/}.normalized"
  if ! "$TIMEBASE" normalize --log "$pub" --out "$pubnorm" \
        --tz-proof "$OUT/capture-timezone.txt" >"$OUT/publish-normalize.txt" 2>&1; then
    cat "$OUT/publish-normalize.txt" | tee -a "$OUT/assertions.txt"
    die "cannot normalize the publish log to the verified capture time standard: $(tail -1 "$OUT/publish-normalize.txt")"
  fi
  cat "$OUT/publish-normalize.txt" | tee -a "$OUT/assertions.txt"
  local args=(--mode ws --pid "$ws" --surface "$surface" --min-generations 1 --log "$pubnorm"
              --since "$since" --until "$until" --allow-export-outside-window
              --registration-since "$regsince" --registration-latest)
  [ -s "$reg" ] && args+=(--registration-log "$filt")
  out=$("$VERDICT" "${args[@]}" 2>&1) || rc=$?
  printf '%s\n' "$out" | tee -a "$OUT/ws-verdict.txt"
  [ "$rc" = 0 ] || die "WindowServer publish evidence is not a complete chain: $(printf '%s' "$out" | tail -1)"
  case "$out" in *"proven=1 "*) : ;; *) die "WindowServer publish verdict did not print proven=1" ;; esac
  echo "ASSERT WindowServer publish: EXPORT + ARM(ack==seq)/READY(state=2)/COMPOSITE(state=3) inside the measured window, registration $ws from this boot/WS lifetime" \
    | tee -a "$OUT/assertions.txt"
  echo "ASSERT SURFACE_TICKET_ALIGNMENT=segment-only: the kernel does not expose a ticket->scanned-surface id, so this proves the same WindowServer live segment and window, not per-frame surface identity" \
    | tee -a "$OUT/assertions.txt"
}

# ---- stages ----------------------------------------------------------------------------------------------------
nap() { # nap <seconds>: stage waits; offline records instead of sleeping
  if [ "$OFFLINE" = 1 ]; then
    echo "OFFLINE_SKIP_SLEEP $1" >>"$OUT/notes.txt"
  else
    sleep "$1"
  fi
}
capture_preflight() { # gate-critical checks for the AUTOMATIC-CAPTURE path, before any gate write
  PHASE=stage-a-preflight
  # Bind the one time standard before a gate is opened: an unverifiable capture timezone is a stop, not a
  # reason to take evidence first and reject it later.
  ensure_capture_timebase
  local preflight=$CAPTURE_PREFLIGHT image=$IMAGE_CHECK
  local stage_root=$STAGE_ROOT
  [ -n "$preflight" ] && [ -x "$preflight" ] || die "capture preflight helper is missing: $preflight"
  [ -n "$image" ] && [ -x "$image" ] || die "the image checker is missing: $image"
  verify_capture_paths
  if [ "$STRICT" != 1 ] && [ "$OFFLINE" != 1 ]; then
    echo "PLAN: package capture paths verified; would check the console inbox/staging/archive before opening any gate" \
      | tee -a "$OUT/notes.txt"
    return 0
  fi
  local args=(--out-root "$OUT" --stage-root "$stage_root")
  if [ "$OFFLINE" = 1 ] || [ "$PHX_SANDBOX" = 1 ]; then
    args+=(--offline)
  else
    [ -z "${PHX_OFFLINE_PROBE:-}" ] || die "an offline probe is set on a live leg; the automatic-capture path never uses it"
    args+=(--expect-uid "$(stat -f %u /dev/console)")
  fi
  local out rc=0
  out=$(bash "$preflight" "${args[@]}" 2>&1) || rc=$?
  printf '%s\n' "$out" | tee -a "$OUT/capture-preflight-console.txt"
  [ "$rc" = 0 ] || die "automatic-capture preflight refused before opening any gate: $(printf '%s\n' "$out" | tail -1)"
  echo "AUTO_CAPTURE_PREFLIGHT_OK (console inbox writable, archive root private and atomic; same-context CGPreflightScreenCaptureAccess; no image, no TCC write)" \
    | tee -a "$OUT/assertions.txt"
  if [ "$OFFLINE" = 1 ]; then snap "$OUT/preflight-snapshot.txt" offline-preflight; fi
}
evidence_sampling_preflight() { # the running plugin reads NVMTL_* from nvrm610.conf, never from launchd
  local conf ms sha
  conf=${NVMTL_CONF:-/Library/GPUBundles/nvmtl/nvrm610.conf}
  ms=$(sed -n 's/^NVMTL_PHX_SS_SAMPLE_MS=\([0-9][0-9]*\)[[:space:]]*$/\1/p' "$conf" 2>/dev/null | tail -1 || true)
  case "$ms" in ''|*[!0-9]*) ms=0 ;; esac
  if [ "$STRICT" = 1 ] && { [ ! -f "$conf" ] || [ "$ms" -lt 500 ]; }; then
    die "time-sampled publish evidence is not enabled in $conf (NVMTL_PHX_SS_SAMPLE_MS=${ms:-absent}): src/nmplugin/NVMTLObjects.m clears inherited NVMTL_* and then loads NVMTL_* from this conf, so a launchctl/console value is NOT inherited by the running WindowServer; stage the userspace pair (tools/surface_trial_stage.py writes NVMTL_PHX_SURFSHARE=1 and NVMTL_PHX_SS_SAMPLE_MS=1000 in the same inode-preserving conf write, and recover restores the original bytes) BEFORE WindowServer starts (one complete ARM/READY/COMPOSITE generation per interval, bounded per rolling one-hour window by that interval's own spend, default off)"
  fi
  sha=$(sha_of "$conf")
  printf '%s\n' "${ms:-0}" >"$OUT/sampling-interval-ms.txt"
  echo "EVIDENCE_SAMPLING source=conf conf=$conf sha256=${sha:-absent} interval_ms=${ms:-0} (src/nmplugin/NVMTLObjects.m clears inherited NVMTL_* then loads NVMTL_* from this file, so this -- not a launchd value -- is what WindowServer gets; bounded complete sampled generations, legacy 32-line budget remains a fallback and its exhaustion marker is never read as a hardware failure)" \
    | tee -a "$OUT/assertions.txt"
}
verify_sampling_events() { # prove the REAL plugin sampled: complete same-seq groups, right pid, ~interval period
  [ "$STRICT" = 1 ] || return 0
  local norm="$OUT/home.log.normalized" ws=${WS_PID_MEASURED:-} ms
  ms=$(cat "$OUT/sampling-interval-ms.txt" 2>/dev/null || true)
  case "$ms" in ''|*[!0-9]*) die "the configured sampling interval is unavailable; cannot verify that the plugin sampled";; esac
  [ -s "$norm" ] || die "the continuous publish log was not normalized; cannot verify that the plugin sampled"
  cat >"$OUT/sampling-events.py" <<'PYSAMPLE'
import calendar, re, sys

norm, ws, ms = sys.argv[1], sys.argv[2], int(sys.argv[3])
if not ws:
    sys.exit("no measured WindowServer pid; cannot attribute sampled groups")
TS = re.compile(r"^(\d{4})-(\d\d)-(\d\d)[ T](\d\d):(\d\d):(\d\d)(?:\.(\d+))?"
                r"(?:([+-])(\d\d):?(\d\d))?\s{1,2}")
MSG = re.compile(r"phx surf-evidence: pid=(\d+) op=(\w+)(.*)$")
FIELD = re.compile(r"\b(surface|seq|conn|epoch)=(\d+)")


def stamp(line):
    m = TS.match(line)
    if not m:
        return None
    y, mo, d, h, mi, se = (int(x) for x in m.group(1, 2, 3, 4, 5, 6))
    frac = (m.group(7) or "0")[:6].ljust(6, "0")
    t = calendar.timegm((y, mo, d, h, mi, se, 0, 0, 0)) + int(frac) / 1e6
    if m.group(8):
        off = int(m.group(9)) * 3600 + int(m.group(10)) * 60
        t -= off if m.group(8) == "+" else -off
    return t


groups = {}
markers = 0
for line in open(norm, errors="replace"):
    m = MSG.search(line)
    if not m or m.group(1) != ws:
        continue
    op, rest = m.group(2), m.group(3)
    if op == "evidence-budget":
        if "sampled=1" in rest:
            markers += 1
        continue
    if op not in ("arm", "ready", "composite"):
        continue
    f = dict(FIELD.findall(rest))
    if not all(k in f for k in ("surface", "seq", "conn", "epoch")):
        continue
    t = stamp(line)
    if t is None:
        continue
    key = (int(f["surface"]), int(f["conn"]), int(f["epoch"]), int(f["seq"]))
    g = groups.setdefault(key, {"ops": set(), "t": []})
    g["ops"].add(op)
    g["t"].append(t)

complete = sorted((min(g["t"]), key) for key, g in groups.items()
                  if {"arm", "ready", "composite"} <= g["ops"])
if markers:
    sys.exit("the sampled evidence reached its lifetime cap (%d marker(s)); the continuous log cannot cover "
             "every window" % markers)
if len(complete) < 3:
    sys.exit("only %d complete same-seq sampled group(s) on pid %s (need >=3)" % (len(complete), ws))
times = [t for t, _ in complete]
gaps = sorted(times[i + 1] - times[i] for i in range(len(times) - 1))
med = gaps[len(gaps) // 2] * 1000.0
lo, hi = 0.5 * ms, 2.5 * ms
if not lo <= med <= hi:
    sys.exit("median complete-group gap %.0f ms is outside [%.0f, %.0f] for the configured %d ms interval"
             % (med, lo, hi, ms))
surfaces = sorted({k[0] for _, k in complete})
print("SAMPLING_EVENTS pid=%s interval_ms=%d groups=%d median_gap_ms=%.0f min_gap_ms=%.0f max_gap_ms=%.0f "
      "surfaces=%s cap_markers=0" % (ws, ms, len(complete), med, gaps[0] * 1000.0, gaps[-1] * 1000.0,
                                     ",".join(map(str, surfaces))))
PYSAMPLE
  if ! python3 -I "$OUT/sampling-events.py" "$norm" "$ws" "$ms" >"$OUT/sampling-events.txt" 2>"$OUT/sampling-events.err"; then
    cat "$OUT/sampling-events.err" | tee -a "$OUT/assertions.txt"
    die "the running plugin did not emit bounded, periodic, complete sampled publish groups: $(tail -1 "$OUT/sampling-events.err")"
  fi
  cat "$OUT/sampling-events.txt" | tee -a "$OUT/assertions.txt"
  echo "ASSERT SAMPLING_EVENTS complete same-seq groups from the plugin pid at the configured ~${ms} ms period (proves the conf was read by the running WindowServer plugin, not just that a launchd variable exists)" \
    | tee -a "$OUT/assertions.txt"
}
stage_a() {
  PHASE=stage-a
  capture_preflight
  # The preflight helper labels its own genuine failures `stage-a-preflight`.  Once it has passed, the run is in
  # stage A: later A2 refusals must be attributed to stage-a (the gate is already open), not to the preflight.
  PHASE=stage-a
  say "Stage A: surfshare=1, production publish evidence, then the head-0 copy baseline (same workload)"
  want_ws_unchanged "$OUT/preflight-snapshot.txt"
  require_gate debug.phx_surfshare 0
  require_gate debug.nvaccel_iop_flip 0
  require_gate debug.phxfb_zerocopy 0
  local ws; ws=$(ws_pid)
  WS_PID_MEASURED=$ws
  evidence_sampling_preflight

  # ONE continuous real-time log and ONE continuously animating workload for A2 -> B -> HOME.  The log starts
  # before the gate so the first publish/refusal is inside coverage; it is stopped only after the HOME window.
  start_log "$OUT/stage.log"
  enable debug.phx_surfshare
  launch_still "${WORKLOAD_SECS:-300}" "$OUT/p1-still.log"
  nap 8
  require_workload_alive "stage-a before the automatic capture"
  capture "$OUT/p1-panel.png"
  require_workload_alive "stage-a after the automatic capture"
  nap 5

  if [ "$STRICT" = 1 ]; then
    # One registration capture + one boot/WindowServer-lifetime filter for every window this run.  A2 is verified
    # HERE, while the continuous log and the same workload are still live and BEFORE stage B opens any gate: a
    # negative A2 cannot leak into a later SHARED_CLAIM_OK.
    capture_registration "$OUT/p1-registration.log" "$ws"
    prepare_registration "$OUT/p1-registration.log" "$ws"
  fi

  say "Stage A2: head-0 copy baseline (zerocopy=0, flip=0) under the SAME still-animating workload"
  snap "$OUT/p1-before.txt" a2-before
  nap "$WINDOW_SECS"
  snap "$OUT/p1-after.txt" a2-after
  window_record a2 "$OUT/p1-before.txt" "$OUT/p1-after.txt"
  if [ "$STRICT" = 1 ]; then
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" nvaccel_iop_copy_h0 gt 0 "head-0 CPU copy path counts"
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" nvaccel_iop_copy_h0_us_sum gt 0 "head-0 CPU copy time counts"
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" nvaccel_iop_flips eq 0 "no descriptor flips before flip=1"
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" phxfb_zc_presented eq 0 "no Presented latch before zerocopy=1"
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" phxfb_zc_lease_acquired eq 0 "no scan lease before zerocopy=1"
    assert_delta "$OUT/p1-before.txt" "$OUT/p1-after.txt" phxfb_zc_flips eq 0 "no zerocopy flip before zerocopy=1"
    snap "$OUT/p1-prior-home.txt" p1-prior-home
    grep '^phxfb_zc_home_request=' "$OUT/p1-prior-home.txt" >"$OUT/home-prior.txt"
  else
    echo "DRY: assert copy_h0 and nvaccel_iop_copy_h0_us_sum rise; flips/presented/lease/zc_flips stay 0"
    echo "DRY: $FRAMEFLOW --mode copy --window a2 ... (one continuous log/workload through HOME)"
  fi
  if [ "$STRICT" = 1 ]; then
    # A2's own verdict, taken from the still-growing continuous log (the window is bounded by its own wall interval,
    # so later B/HOME lines cannot enter it).  This is the earliest possible negative: stage B has not opened yet.
    ws_verdict_window a2 "$ws"
    frameflow_window a2 copy "$OUT/p1-before.txt" "$OUT/p1-after.txt" "$ws"
    echo "STAGE_A_EVIDENCE_OK (A2 carries real changed frames, a per-window copy increment, and a WS chain bound to this window and pid; stage B not opened)" \
      | tee -a "$OUT/assertions.txt"
  fi
  want_ws_unchanged "$OUT/preflight-snapshot.txt"
  echo "STAGE_A_DONE out=$OUT"
}

stage_b() {
  PHASE=stage-b
  say "Stage B: same workload; flip=1 then zerocopy=1; transition observed separately, then a fixed stable window"
  want_ws_unchanged "$OUT/preflight-snapshot.txt"
  require_gate debug.phx_surfshare 1
  require_gate debug.nvaccel_iop_flip 0
  require_gate debug.phxfb_zerocopy 0
  local ws; ws=$(ws_pid)
  WS_PID_MEASURED=$ws

  # The SAME workload and the SAME continuous log from stage A continue here; relaunching would create a second
  # start marker and would lose the A2->B continuity this round is about.
  require_workload_alive "stage-b start (the A2 workload must still be the one drawing)"
  snap "$OUT/p2-gate0.txt" p2-gate0

  enable debug.nvaccel_iop_flip
  enable debug.phxfb_zerocopy

  # Transition observation: copies here are expected (flip=1/zerocopy=1 has just opened); they are recorded and
  # never counted as the stable window.
  snap "$OUT/p2-transition.txt" p2-transition
  nap "$SETTLE_SECS"
  snap "$OUT/p2-before.txt" b-before
  nap "$WINDOW_SECS"
  snap "$OUT/p2-after.txt" b-after
  window_record b-stable "$OUT/p2-before.txt" "$OUT/p2-after.txt"
  require_workload_alive "stage-b stable window"
  capture "$OUT/p2-panel.png"
  require_workload_alive "stage-b after capture"

  if [ "$STRICT" = 1 ]; then
    # Stable window: not one CPU copy may land inside it.  Transition copies are reported separately.
    local dw dwus tcopy iflips
    dw=$(delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_copy_h0)
    dwus=$(delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_copy_h0_us_sum)
    tcopy=$(delta "$OUT/p2-gate0.txt" "$OUT/p2-before.txt" nvaccel_iop_copy_h0)
    iflips=$(delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_flips)
    [ -n "$dw" ] || die "stable-window nvaccel_iop_copy_h0 is ABSENT (an absent field is not zero)"
    [ -n "$dwus" ] || die "stable-window nvaccel_iop_copy_h0_us_sum is ABSENT"
    [ -n "$iflips" ] || die "stable-window nvaccel_iop_flips is ABSENT"
    [ "$dw" -eq 0 ] || die "head-0 CPU copies occurred INSIDE the stable window ($dw): the direct-scan window is polluted (transition copies $tcopy are separate)"
    [ "$dwus" -eq 0 ] || die "head-0 CPU copy time rose INSIDE the stable window ($dwus us): the window is not copy-free"
    echo "TRANSITION_COPIES=$tcopy STABLE_WINDOW_COPIES=0 STABLE_WINDOW_COPY_US=0" \
      | tee -a "$OUT/assertions.txt"
    if [ "$iflips" -eq 0 ] && [ "$dw" -eq 0 ]; then
      die "shared stage did nothing: nvaccel_iop_flips=0 AND stable-window copy_h0=0 — hard error (never direct-scanned)"
    fi
    [ "$iflips" -gt 0 ] || die "the stable window never direct-scanned (nvaccel_iop_flips=0)"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" phxfb_zc_presented gt 0 "kernel Presented latch rose (head 0) in the window"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" phxfb_zc_lease_acquired gt 0 "scan lease acquired in the window"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" phxfb_zc_flips gt 0 "HUBP-side zerocopy flips occurred in the window"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_ok_h0 gt 0 "head-0 flip resolved on the real surface"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_src_surf gt 0 "IOSurface-sourced frames on the direct path"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_ok_h1 eq 0 "head 1 stayed idle"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_ok_h2 eq 0 "head 2 stayed idle"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_ok_h3 eq 0 "head 3 stayed idle"
    assert_delta "$OUT/p2-before.txt" "$OUT/p2-after.txt" nvaccel_iop_ok_h4 eq 0 "head 4 stayed idle"
    # Fault evidence from before the switch (gate 0) to the end of the window.
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" phx_uma_vram_faults eq 0 "no UMA/VRAM faults across the switch"
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" phx_hang_kills eq 0 "no hang kills across the switch"
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" phx_soft_resets eq 0 "no soft resets across the switch"
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" phx_pm_errors eq 0 "no PM errors across the switch"
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" nvaccel_iop_fail eq 0 "no IOP failures across the switch"
    assert_delta "$OUT/p2-gate0.txt" "$OUT/p2-after.txt" phxfb_zc_faults eq 0 "no zc faults across the switch"
    [ -s "$OUT/p1-panel.png" ] || die "baseline capture is missing; pixel ROI cannot pass"
    [ -s "$OUT/p2-panel.png" ] || die "shared capture is missing; pixel ROI cannot pass"
    ro "$PATTERN" "$OUT/p1-panel.png" "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >"$OUT/p1-pattern.txt" \
      || die "baseline ROI has no target pattern (flat/blank/absent workload)"
    ro "$PATTERN" "$OUT/p2-panel.png" "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >"$OUT/p2-pattern.txt" \
      || die "shared ROI has no target pattern (flat/blank/absent workload)"
    ro "$IMGDIFF" "$OUT/p1-panel.png" "$OUT/p2-panel.png" "$ROI_X" "$ROI_Y" "$ROI_W" "$ROI_H" \
      >"$OUT/p2-imgdiff.txt" || true
    grep -q IDENTICAL "$OUT/p2-imgdiff.txt" || die "shared panel ROI differs from the baseline panel"
    # The changing marker is OUTSIDE the fixed ROI: the two full frames must differ only there.  This is the
    # positive control that the workload actually animated while the frozen ROI stayed bit-identical.
    ro "$IMGDIFF" "$OUT/p1-panel.png" "$OUT/p2-panel.png" 0 0 2560 1600 >"$OUT/p2-full-imgdiff.txt" || true
    grep -Eq 'diff_pixels=[1-9][0-9]*' "$OUT/p2-full-imgdiff.txt" || die "the two panels are identical everywhere: the animation did not change the out-of-ROI marker band"
    echo "ASSERT out-of-ROI marker band differs while the fixed e754 ROI stays IDENTICAL" | tee -a "$OUT/assertions.txt"
    want_ws_unchanged "$OUT/p2-after.txt"
    # Verify B before claiming it.  The continuous log is still live; the window bounds exclude every other stage.
    ws_verdict_window b-stable "$ws"
    frameflow_window b-stable stable "$OUT/p2-before.txt" "$OUT/p2-after.txt" "$ws"
    echo "SHARED_CLAIM_OK (window copy-free; presented+lease+zc flips+latch+src_surf, heads 1-4 idle, no faults, frozen ROI identical, out-of-ROI marker changed; B frame-flow and WS chain verified before this claim)" \
      | tee -a "$OUT/assertions.txt"
  else
    if [ "$OFFLINE" = 1 ]; then
      "$IMAGE_CHECK" --check "$OUT/p1-panel.png" --roi "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >"$OUT/p1-pattern.txt" \
        || die "baseline ROI has no target pattern (flat/blank/absent workload)"
      "$IMAGE_CHECK" --check "$OUT/p2-panel.png" --roi "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >"$OUT/p2-pattern.txt" \
        || die "shared ROI has no target pattern (flat/blank/absent workload)"
      "$PATTERN" "$OUT/p1-panel.png" "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >>"$OUT/p1-pattern.txt" \
        || die "baseline is not the frozen e754 panel pattern"
      "$PATTERN" "$OUT/p2-panel.png" "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" >>"$OUT/p2-pattern.txt" \
        || die "shared panel is not the frozen e754 panel pattern"
      "$IMAGE_CHECK" --compare "$OUT/p1-panel.png" "$OUT/p2-panel.png" --roi "$ROI_X,$ROI_Y,$ROI_W,$ROI_H" \
        >"$OUT/p2-imgdiff.txt" || die "shared panel ROI differs from the baseline panel"
      echo "OFFLINE_ROI_OK (both captures patterned; p1 ROI byte-identical to p2 ROI)" | tee -a "$OUT/assertions.txt"
    fi
    echo "DRY: workload alive -> transition snapshot -> settle ${SETTLE_SECS}s -> measured-before -> ${WINDOW_SECS}s window -> measured-after"
    echo "DRY: stable-window copy_h0/copy_us deltas must be 0; transition copies recorded separately"
    echo "DRY: presented>0, lease>0, zc_flips>0, iop_flips>0, ok_h0>0, src_surf>0, ok_h1..h4=0, faults flat from gate0"
    echo "DRY: if iop_flips=0 and copy delta=0 -> hard error; a window with no direct scan fails"
    echo "DRY: PATTERN and IMGDIFF on both captures; WS verdict bounded to this window and this workload"
  fi
  echo "STAGE_B_DONE out=$OUT"
}

home_disable_prove() { # explicit disable + one coherent proof + request advance; does NOT open the copy window yet
  PHASE=stage-c
  say "Stage C: explicit HOME (zerocopy 1->0, flip stays 1) and its disable proof"
  local prior req gen
  prior=$(gate debug.phxfb_zc_home_request)
  case "$prior" in ''|*[!0-9]*) die "debug.phxfb_zc_home_request is not a number ($prior)";; esac
  printf '%s\n' "$prior" >"$OUT/home-prior-request.txt"
  echo "PRIOR_HOME_REQUEST=$prior" | tee -a "$OUT/assertions.txt"
  disable debug.phxfb_zerocopy
  CHANGED_ZC=1
  if [ "$STRICT" != 1 ]; then
    echo "DRY: sysctl -b debug.phxfb_zc_home_snapshot | xxd -p (exactly 160 hex chars)"
    echo "DRY: $SNAP_TOOL --payload-hex \$hex --require-disable; request > $prior"
    printf '%s\n' "$((prior + 1))" >"$OUT/home-request.txt"
    return 0
  fi
  hex=$(sysctl -b debug.phxfb_zc_home_snapshot | xxd -p | tr -d '\n')
  [ "${#hex}" = 160 ] || die "HOME snapshot is ${#hex} hex chars, want 160 (one coherent 80-byte read)"
  echo "$hex" >"$OUT/home-payload.hex"
  ro python3 -B "$SNAP_TOOL" --payload-hex "$hex" --require-disable >"$OUT/home-decode.txt" \
    || die "explicit-disable proof failed (state/reason/outcome/observed/terminal/vmid/addr/teardown/gate)"
  req=$(ro python3 -B "$SNAP_TOOL" --payload-hex "$hex" --field request)
  gen=$(ro python3 -B "$SNAP_TOOL" --payload-hex "$hex" --field generation 2>/dev/null || true)
  [ -n "$req" ] && [ "$req" -gt "$prior" ] || die "request $req did not advance past prior $prior"
  printf '%s\n' "$req" >"$OUT/home-request.txt"
  printf 'request=%s generation=%s\n' "$req" "${gen:-?}" >"$OUT/home-request-generation.txt"
  echo "ASSERT new HOME request $req > prior $prior (generation ${gen:-?})" | tee -a "$OUT/assertions.txt"
}
home_copy_window() { # the verified SAME-REQUEST copy window; must run inside the post-disable measured window
  local req; req=$(cat "$OUT/home-request.txt" 2>/dev/null || true)
  case "$req" in ''|*[!0-9]*) die "no verified HOME request to bind the copy window to";; esac
  echo "copy_window=starting request=$req" >"$OUT/copy-window.txt"
  ro python3 -B "$SNAP_TOOL" --window 2.0 --expect-request "$req" \
    --expect-accel-uuid "$EXPECT_ACCEL" --expect-bringup-uuid "$EXPECT_BRINGUP" \
    >"$OUT/home-copy-window.txt" || { echo "copy_window=failed" >"$OUT/copy-window.txt"; die "same-request copy window failed"; }
  # The tool reports the ACTUAL counted interval (wall + monotonic) between its start and end coherent
  # request/generation proofs.  That interval -- not a wider outer guess -- is the HOME frame/WS window.
  local bounds
  bounds=$(sed -n 's/^window_bounds mono_start_ns=\([0-9][0-9]*\) mono_end_ns=\([0-9][0-9]*\) wall_start=\([0-9][0-9.]*\) wall_end=\([0-9][0-9.]*\)$/\1 \2 \3 \4/p' \
    "$OUT/home-copy-window.txt" | tail -1)
  [ -n "$bounds" ] || die "the HOME copy window did not report its actual counted bounds; cannot bind the frame/WS window to the same request interval"
  read -r _m0 _m1 _w0 _w1 <<<"$bounds"
  [ "$_m0" -lt "$_m1" ] || die "the HOME copy window's measured monotonic interval is empty ($_m0 >= $_m1)"
  printf 'begin_ns=%s end_ns=%s since=%s until=%s\n' "$_m0" "$_m1" "$_w0" "$_w1" >"$OUT/home-window-bounds.txt"
  python3 -c 'import sys;d=float(sys.argv[2])-float(sys.argv[1]);sys.exit(0 if 1.9 <= d <= 3.0 else 1)' \
    "$_w0" "$_w1" || die "the HOME counted window is neither the expected ~2 s interval nor explainable snapshot-read overhead ($_w0 .. $_w1); refusing to widen it"
  echo "HOME_WINDOW_DURATION seconds=$(python3 -c 'import sys;print("%.3f"%(float(sys.argv[2])-float(sys.argv[1])))' "$_w0" "$_w1") (2.0 s sleep plus the counter-snapshot read cost; no evidence is taken after this interval)" \
    | tee -a "$OUT/assertions.txt"
  echo "copy_window=passed request=$req bounds=mono[$_m0,$_m1] wall[$_w0,$_w1]" >"$OUT/copy-window.txt"
  echo "ASSERT same-request 2.0 s copy window passed (request $req) and its ACTUAL counted interval is the frame/WS window; the coherent request+generation proofs bracket that interval, and nothing is measured after it" \
    | tee -a "$OUT/assertions.txt"
}
home_proof() { # recovery entry: disable + proof + the same-request window in one call
  home_disable_prove
  [ "$STRICT" = 1 ] && home_copy_window
  return 0
}

stage_c() {
  PHASE=stage-c
  want_ws_unchanged "$OUT/preflight-snapshot.txt"
  require_gate debug.phx_surfshare 1
  require_gate debug.nvaccel_iop_flip 1
  require_gate debug.phxfb_zerocopy 1
  local ws; ws=$(ws_pid)
  WS_PID_MEASURED=$ws

  require_workload_alive "stage-c HOME window (the A2/B workload must still be the one drawing)"
  # Transition sample: zerocopy is still 1, so a flip here is legitimate and is NEVER part of the HOME copy
  # verdict.  It is recorded separately, like stage B's transition copies.
  snap "$OUT/home-transition.txt" home-transition
  if [ "$STRICT" = 1 ]; then
    echo "HOME_TRANSITION flips=$(delta "$OUT/p2-after.txt" "$OUT/home-transition.txt" nvaccel_iop_flips) " \
         "(legitimate direct-scan before the disable; excluded from the HOME window)" | tee -a "$OUT/assertions.txt"
  fi
  home_disable_prove
  # The measured HOME window starts only now: disable is complete, the HOME request advanced, and its coherent
  # proof is recorded.  From this point zerocopy=0, so the window must be copy-only with zero flips.
  snap "$OUT/home-before.txt" home-before
  home_copy_window
  # No post-window delay: the frame/WS window is exactly the copy tool's counted interval (written by
  # home_copy_window).  A frame that lands only after that interval cannot authorize HOME.
  snap "$OUT/home-after.txt" home-after
  local hb he hs hu
  read -r hb he hs hu < <(sed -n 's/^begin_ns=\([0-9]*\) end_ns=\([0-9]*\) since=\([0-9.]*\) until=\([0-9.]*\)$/\1 \2 \3 \4/p' \
    "$OUT/home-window-bounds.txt" | tail -1)
  case "$hb$he$hs$hu" in ''|*[!0-9.]*) die "HOME measured bounds are unavailable; cannot bind the frame/WS window to the same request interval";; esac
  # Direct guard against the old shape (2 s tool window followed by a 2 s nap): everything after the tool's
  # counted end must be only its own final reads.  No frame/WS evidence is taken there, and the next snapshot
  # has to begin right after the tool returns.
  local ha_gap
  ha_gap=$(( $(snap_mono_begin "$OUT/home-after.txt") - he ))
  [ "$ha_gap" -ge 0 ] && [ "$ha_gap" -le 1800000000 ] \
    || die "the HOME post-window snapshot begins $((ha_gap / 1000000)) ms after the counted end: an extra unbounded delay was measured outside the same-request copy window"
  echo "HOME_POST_WINDOW_GAP_MS=$((ha_gap / 1000000)) (only the tool's own final reads; no delayed measurement)" \
    | tee -a "$OUT/assertions.txt"
  window_record_bounds home "$hb" "$he" "$hs" "$hu"
  if [ "$STRICT" = 1 ]; then
    assert_delta "$OUT/home-before.txt" "$OUT/home-after.txt" nvaccel_iop_flips eq 0 "HOME window did not direct-scan"
    assert_delta "$OUT/home-before.txt" "$OUT/home-after.txt" phxfb_zc_presented eq 0 "HOME window had no Presented latch"
    assert_delta "$OUT/home-before.txt" "$OUT/home-after.txt" nvaccel_iop_copy_h0 gt 0 "HOME restored the head-0 copy path"
    echo "HOME_WINDOW starts after request $(cat "$OUT/home-request.txt") and the disable proof, not at the pre-disable sample" \
      | tee -a "$OUT/assertions.txt"
    # The HOME verdict is taken while the same workload and the one continuous log are still running; the window is
    # bounded by its own wall interval, so the later restore lines cannot enter it.
    ws_verdict_window home "$ws"
    frameflow_window home copy "$OUT/home-before.txt" "$OUT/home-after.txt" "$ws"
    echo "HOME_EVIDENCE_OK (same-request HOME window carries real changed frames, copy restored, no flips, and a bound WS chain)" \
      | tee -a "$OUT/assertions.txt"
  fi

  # The workload and the one log live through the HOME window; stop them only now.
  stop_still
  stop_log

  if [ "$STRICT" = 1 ]; then
    verify_sampling_events
    capacity_scan
    want_ws_unchanged "$OUT/home-after.txt"
    echo "STAGE2_EVIDENCE_OK (A2 verified before B opened; B verified before SHARED_CLAIM_OK; HOME verified while its workload/log were live; each carries real changed frames, per-window copy/flip increments, and a WS verdict bound to that window and pid)" \
      | tee -a "$OUT/assertions.txt"
  else
    echo "DRY: one continuous log A2->B->HOME; $FRAMEFLOW copy(windows a2/home) + stable(b-stable); $CAPDIAG over the whole log"
    echo "DRY: each WS verdict is wrapped with pid+window+since+until; an A-segment verdict cannot authorize B"
  fi
  require_gate debug.nvaccel_iop_flip 1
  say "restore after HOME (flip then surfshare; zerocopy is already 0)"
  disable debug.nvaccel_iop_flip; CHANGED_FLIP=1
  disable debug.phx_surfshare; CHANGED_SS=1
  snap "$OUT/home-restored.txt" home-restored
  echo "STAGE_C_DONE out=$OUT"
}

restore() {
  PHASE=restore
  say "restore: HOME first if zerocopy is 1, then flip=0, surfshare=0"
  # Standalone restore still needs valid identities, but not gates=0 (that is what it is here to fix).
  [ -f "$OUT/preflight-snapshot.txt" ] || preflight --allow-gates
  local zc fl ss
  zc=$(gate debug.phxfb_zerocopy); fl=$(gate debug.nvaccel_iop_flip); ss=$(gate debug.phx_surfshare)
  if [ "$zc" = 1 ]; then
    # Turning zerocopy off must always go through the existing HOME function, even if flip/surfshare
    # are already 0; a bare write would lose the disable proof.
    if home_proof; then HOME_OK=1; else HOME_OK=0; echo "HOME unproven during restore; continuing the explicit disable route" | tee -a "$OUT/recovery.txt"; fi
    PHASE=restore
  fi
  [ "$(gate debug.nvaccel_iop_flip)" = 0 ] || { disable debug.nvaccel_iop_flip; CHANGED_FLIP=1; }
  [ "$(gate debug.phx_surfshare)" = 0 ] || { disable debug.phx_surfshare; CHANGED_SS=1; }
  local g; for g in "${GATES[@]}"; do require_gate "$g" 0; done
  snap "$OUT/restored.txt" restored
  echo "RESTORE_DONE out=$OUT"
}

# ---- recovery --------------------------------------------------------------------------------------------------
mirror_modes() { # <tree> <reference tree> <tag>: preserve the backup's modes file-by-file (never chmod -R)
  local rel mode n=0
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    [ -e "$2/$rel" ] || continue
    mode=$(stat -f %Lp "$2/$rel" 2>/dev/null) || continue
    if [ "$(stat -f %Lp "$1/$rel" 2>/dev/null)" != "$mode" ]; then
      chmod "$mode" "$1/$rel" || return 1
    fi
    n=$((n + 1))
  done < <( cd "$2" && find . -print )
  echo "$3: preserved the recorded mode on $n paths" >>"$OUT/assertions.txt"
  return 0
}
verify_kext_tree() { # <candidate> <reference> <tag>
  local c=$1 r=$2 tag=$3
  [ -f "$c/Contents/MacOS/PhxAccel" ] || { echo "$tag: missing executable" >&2; return 1; }
  [ -f "$c/Contents/Info.plist" ] || { echo "$tag: missing Info.plist" >&2; return 1; }
  [ -f "$c/Contents/_CodeSignature/CodeResources" ] || { echo "$tag: missing CodeResources" >&2; return 1; }
  [ "$(sha_of "$c/Contents/MacOS/PhxAccel")" = "$(sha_of "$r/Contents/MacOS/PhxAccel")" ] \
    || { echo "$tag: executable hash differs" >&2; return 1; }
  [ "$(sha_of "$c/Contents/Info.plist")" = "$(sha_of "$r/Contents/Info.plist")" ] \
    || { echo "$tag: Info.plist hash differs" >&2; return 1; }
  [ "$(sha_of "$c/Contents/_CodeSignature/CodeResources")" = "$(sha_of "$r/Contents/_CodeSignature/CodeResources")" ] \
    || { echo "$tag: CodeResources hash differs" >&2; return 1; }
  [ "$(uuid_of "$c/Contents/MacOS/PhxAccel")" = "$(uuid_of "$r/Contents/MacOS/PhxAccel")" ] \
    || { echo "$tag: UUID differs" >&2; return 1; }
  "$CODESIGN" --verify --strict "$c" >>"$OUT/auxkc-signature.txt" 2>&1 \
    || { echo "$tag: code signature does not verify" >&2; return 1; }
  return 0
}
replace_tree() { # <staged new> <target> <tag>: move aside, move in, roll back on any failure
  local new=$1 dst=$2 tag=$3 old="$2.old.$$"
  if [ -e "$dst" ]; then
    if ! retry 3 "$MV_CMD" "$dst" "$old"; then
      rm -rf "$new"
      die "$tag: cannot move the current path aside; nothing was replaced"
    fi
  fi
  if ! retry 3 "$MV_CMD" "$new" "$dst"; then
    rm -rf "$new"
    if [ -e "$old" ]; then
      "$MV_CMD" "$old" "$dst" || die "$tag: replacement failed AND rollback failed; the original is at $old"
    fi
    die "$tag: replacement failed; the original was restored"
  fi
  [ -e "$old" ] && rm -rf "$old"
  return 0
}
install_kext() { # <backup kext> <target> <tag>
  local src=$1 dst=$2 tag=$3 new="$2.restore.$$"
  retry 3 "$DITTO" "$src" "$new" || die "$tag: cannot copy the verified backup to $new; nothing was replaced"
  if ! mirror_modes "$new" "$src" "$tag"; then rm -rf "$new"; die "$tag: cannot preserve the backup modes; nothing was replaced"; fi
  if ! verify_kext_tree "$new" "$src" "$tag staged"; then
    rm -rf "$new"; die "$tag: the staged copy did not verify; nothing was replaced"
  fi
  replace_tree "$new" "$dst" "$tag"
  if ! verify_kext_tree "$dst" "$src" "$tag final"; then
    die "$tag: the FINAL readback failed after install; the backup kext at $src is intact and recover is repeatable"
  fi
  echo "$tag: installed and read back (exe/Info.plist/CodeResources hash + UUID + signature)" >>"$OUT/assertions.txt"
}
install_kc() { # <backup kc> <target> <tag>
  local src=$1 dst=$2 tag=$3 new="$2.restore.$$"
  retry 3 cp -p "$src" "$new" || die "$tag: cannot copy the verified backup; nothing was replaced"
  [ "$(sha_of "$new")" = "$(sha_of "$src")" ] || { rm -f "$new"; die "$tag: staged copy hash mismatch; nothing was replaced"; }
  [ "$(stat -f %Lp "$new")" = "$(stat -f %Lp "$src")" ] || chmod "$(stat -f %Lp "$src")" "$new"
  replace_tree "$new" "$dst" "$tag"
  [ "$(sha_of "$dst")" = "$(sha_of "$src")" ] \
    || die "$tag: FINAL readback differs after install; the backup kc at $src is intact and recover is repeatable"
  echo "$tag: installed and read back (sha256 $(sha_of "$dst"), mode $(stat -f %Lp "$dst"))" >>"$OUT/assertions.txt"
}
recover() {
  PHASE=recover
  say "recover: verify the frozen receipts, then the SEALED stager, then the AuxKC/system-disk originals (ESP rollback is separate)"
  check_backups
  local g; for g in "${GATES[@]}"; do require_gate "$g" 0; done
  [ -x "$STAGER" ] || die "sealed stager is missing/not executable: $STAGER"
  if [ "$STRICT" = 1 ]; then
    if ! "$STAGER" recover --backup "$TRIAL_BK"; then
      die "sealed stager recover failed; its own state.json/backup must verify before anything is replaced"
    fi
    install_kext "$AUXKC_BK/PhxAccel.kext" "$AUX_EXT" "AuxKC kext"
    install_kc "$AUXKC_BK/AuxiliaryKernelExtensions.kc" "$AUX_KC" "AuxKC collection"
    sync
    # The metadata's recorded mode for the executable must be what is on disk now.
    local wantmode
    wantmode=$(sed -n 's/^auxkc mode=\([0-7]*\) uid=[0-9]* gid=[0-9]* path=.*\/PhxAccel$/\1/p' "$OUT/auxkc-modes.txt" | head -1)
    if [ -n "$wantmode" ]; then
      [ "$(stat -f %Lp "$AUX_EXT/Contents/MacOS/PhxAccel")" = "$wantmode" ] \
        || die "installed kext executable mode is not the recorded $wantmode"
    fi
    echo "FINAL_READBACK_OK kext=$(sha_of "$AUX_EXT/Contents/MacOS/PhxAccel") kc=$(sha_of "$AUX_KC")" \
      | tee -a "$OUT/assertions.txt"
  else
    echo "DRY: verify metadata -> $STAGER recover --backup $TRIAL_BK -> ditto kext (staged verify, move+rollback) -> cp -p kc"
  fi
  {
    echo "Cold readback after the next boot (read-only):"
    echo "  kextstat -l | grep -E 'PhxBringup|PhxAccel'    # restored originals"
    echo "  sysctl debug.phx_surfshare debug.nvaccel_iop_flip debug.phxfb_zerocopy   # all 0"
    echo "ESP rollback (separate mount, only with explicit authorization):"
    echo "  sudo diskutil mount -mountPoint /Volumes/EFI disk0s1"
    echo "  sudo /usr/bin/python3 $EFI_BK/surface_pair_efi.py rollback --efi /Volumes/EFI --backup $EFI_BK"
    echo "  sudo diskutil unmount /Volumes/EFI"
  } | tee "$OUT/recover-next.txt"
  echo "RECOVER_DONE out=$OUT"
}

# ---- dispatch --------------------------------------------------------------------------------------------------
case "$CMD" in
  pins)
    # Read-only: resolve the candidate package and the post-sign identity exactly as preflight does, then stop.
    # This is how an offline verifier proves the runbook is pinned to THIS candidate, not a predecessor.
    load_candidate_pins
    [ -n "$CAND_NVMTL_SHA" ] && [ -n "$CAND_MESA_SHA" ] || { echo "PINS_INCOMPLETE" >&2; exit 4; }
    echo "PINS_READ_OK out=$OUT"
    ;;
  plan)
    preflight
    check_backups
    stage_a; stage_b; stage_c
    restore
    say "plan complete: $PLAN"
    echo "PLAN_LINES=$(wc -l <"$PLAN")"
    ;;
  preflight) preflight ;;
  offline-full)
    stage_a
    stage_b
    stage_c
    restore
    echo "OFFLINE_FULL_DONE out=$OUT"
    ;;
  offline-stage-a)
    stage_a
    echo "OFFLINE_STAGE_A_DONE out=$OUT"
    ;;
  live)
    # The one staged live entry.  Partial stage entries were removed: a resumed stage cannot know which
    # gates/requests belong to this round, and recovery goes through restore/recover instead.
    preflight
    check_backups
    stage_a
    stage_b
    stage_c
    restore
    ;;
  restore) preflight --allow-gates; restore ;;
  recover) preflight; recover ;;
  *) sed -n '2,40p' "$0"; exit 64 ;;
esac
