#!/bin/bash
# Offline rehearsal through the REAL trial_plan.sh `live` entry.
#
# Every system command goes through harness/fake_backend.py (PATH shim, private
# state root).  The actual runbook, the actual owner-capture helper, the frozen
# phx_image_check/roi_probe and tools/phx_e754_pattern execute.  The "owner" is
# simulated by placing the synthetic stand-in into the printed inbox; no display
# is read, no TCC is queried, no gate is written to the live tree.
#
# Usage: sudo bash tests/run_entry_offline.sh [success|flat|timeout|all]
set -Eeuo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
PKG=${STAGE2_PKG:-$HERE}
ASSETS=$PKG/assets
BASE=$(mktemp -d /tmp/phx-e754-entry.XXXXXX)
[ "${KEEP:-0}" = 1 ] || trap 'rm -rf "$BASE"' EXIT
[ "${KEEP:-0}" = 1 ] && echo "KEEP_BASE=$BASE"
BIN="$BASE/bin"; SYS="$BASE/sys"; OUTROOT="$BASE/out"
mkdir -p "$BIN" "$SYS" "$OUTROOT" "$BASE/stage"
chmod 755 "$BASE" "$OUTROOT" "$BASE/stage"
for c in sysctl kextstat pgrep ps stat lsof nvram dwarfdump ioreg log launchctl sleep codesign screencapture; do
  ln -s "$PKG/harness/fake_backend.py" "$BIN/$c"
done
chmod +x "$PKG/harness/fake_backend.py"

mkdir -p "$SYS/Library/Extensions/PhxAccel.kext/Contents/MacOS" \
         "$SYS/Library/KernelCollections" \
         "$SYS/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS" \
         "$SYS/Library/GPUBundles/nvmtl" \
         "$SYS/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS" \
         "$SYS/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl" \
         "$SYS/private/var/folders/zz/WindowServer/nvmtl-mesa/mesa_shader_cache"
echo accel >"$SYS/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel"
echo kc >"$SYS/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
NVGB="$SYS/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
MEGB="$SYS/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"
NVPG="$SYS/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
MEPG="$SYS/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libvulkan_radeon.dylib"
cp "$PKG/userspace/candidate/NVMTLDriver.new" "$NVGB"
cp "$PKG/userspace/candidate/libvulkan_radeon.dylib" "$MEGB"
chmod 755 "$NVGB" "$MEGB"
ln "$NVGB" "$NVPG"; ln "$MEGB" "$MEPG"
echo companion >"$SYS/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib"
echo shader >"$SYS/private/var/folders/zz/WindowServer/nvmtl-mesa/mesa_shader_cache/index"

BK="$BASE/bk"; mkdir -p "$BK/trial/backup" "$BK/auxkc/PhxAccel.kext/Contents/MacOS" \
  "$BK/auxkc/PhxAccel.kext/Contents/_CodeSignature" \
  "$BK/efi/ESP/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS" \
  "$BK/efi/old-PhxBringup.kext/Contents/MacOS"
echo original >"$BK/trial/backup/bundle-0"
printf '{"tool":"trial-stage","targets":[{"id":"bundle-0-exe","backup":"backup/bundle-0","orig_sha256":"%s"}]}\n' \
  "$(shasum -a 256 "$BK/trial/backup/bundle-0" | awk '{print $1}')" >"$BK/trial/state.json"
echo aux-accel-original >"$BK/auxkc/PhxAccel.kext/Contents/MacOS/PhxAccel"
echo '<plist>aux</plist>' >"$BK/auxkc/PhxAccel.kext/Contents/Info.plist"
echo '<resources>aux</resources>' >"$BK/auxkc/PhxAccel.kext/Contents/_CodeSignature/CodeResources"
echo aux-kc-original >"$BK/auxkc/AuxiliaryKernelExtensions.kc"
chmod 755 "$BK/auxkc/PhxAccel.kext/Contents/MacOS/PhxAccel"
make_auxkc_metadata() {
  local d=$1 exe="$1/PhxAccel.kext/Contents/MacOS/PhxAccel"
  local plist="$1/PhxAccel.kext/Contents/Info.plist" res="$1/PhxAccel.kext/Contents/_CodeSignature/CodeResources"
  local kc="$1/AuxiliaryKernelExtensions.kc"
  {
    echo "taken 2026-12-06T08:35:27+0800"; echo "--- PhxAccel.kext ---"
    for f in "$exe" "$plist" "$res"; do printf '%s  %s\n' "$(shasum -a 256 "$f" | awk '{print $1}')" "$f"; done
    echo "UUID: 9E22053C-721A-314B-AC99-6D0A7EBBC404 (x86_64) $exe"
    for f in "$exe" "$plist"; do
      printf '%s mode=%s uid=%s gid=%s size=%s inode=%s\n' "$f" "$(stat -f %Sp "$f")" \
        "$(stat -f %u "$f")" "$(stat -f %g "$f")" "$(stat -f %z "$f")" "$(stat -f %i "$f")"
    done
    echo "--- AuxKC ---"
    printf '%s  %s\n' "$(shasum -a 256 "$kc" | awk '{print $1}')" "$kc"
    printf '%s mode=%s uid=%s gid=%s size=%s inode=%s\n' "$kc" "$(stat -f %Sp "$kc")" \
      "$(stat -f %u "$kc")" "$(stat -f %g "$kc")" "$(stat -f %z "$kc")" "$(stat -f %i "$kc")"
  } >"$d/metadata.txt"
}
make_auxkc_metadata "$BK/auxkc"
echo esp-original >"$BK/efi/ESP/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup"
echo esp-original >"$BK/efi/old-PhxBringup.kext/Contents/MacOS/PhxBringup"
echo '{"tree":1}' >"$BK/efi/manifest.json"
( cd "$BK/efi/ESP" && shasum -a 256 EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup >"$BK/efi/SHA256SUMS" )
cat >"$BASE/stager.sh" <<'ST'
#!/bin/sh
[ "$1" = recover ] && [ "$2" = --backup ] && [ -f "$3/state.json" ] && echo FAKE-STAGER && exit 0
exit 3
ST
chmod +x "$BASE/stager.sh"
printf '#!/bin/sh\nexit 0\n' >"$BASE/ws_still"; chmod +x "$BASE/ws_still"

export PATH="$BIN:$PATH"
export PHX_FAKE_ROOT="$BASE"
export PHX_SANDBOX=1
export NVMTL_CONF="$BASE/nvrm610.conf"   # the real stager writes /Library/GPUBundles/nvmtl/nvrm610.conf; the runbook reads this variable so the offline conf has the same shape
export CANDIDATE_PKG="$PKG"
export SYSROOT="$SYS"
export IMGDIFF="$PKG/tools/imgdiff"
export ROI_PROBE="$PKG/tools/roi_probe"
export PATTERN="$PKG/tools/phx_e754_pattern"
export SNAP_TOOL="$PKG/stage2/home_snapshot_offline.py"   # runs the sealed tool; only adds mock marks inside --window
export VERDICT="$PKG/tools/phx_publish_verdict"
export TIMEBASE="$PKG/tools/phx_log_timebase.py"
export FRAMEFLOW="$PKG/tools/phx_frameflow.py"
export CAPDIAG="$PKG/tools/phx_capacity_diag.py"
export PROBE="$PKG/tools/phx_surface_accept"
export MAP_TOOL="$PKG/tools/phx_ws_map.py"
export STAGER="$BASE/stager.sh"
export STILL="$BASE/ws_still"
export ROI_X=1024 ROI_Y=544 ROI_W=512 ROI_H=512
export OWNER_CAPTURE_WAIT_SECS="${OWNER_CAPTURE_WAIT_SECS:-8}"
export PHX_OWNER_SIMULATE_DELAY=0
export STAGE_ROOT="$BASE/stage"

reset_state() {
  printf '%s' '{"gates":{"debug.phx_surfshare":0,"debug.nvaccel_iop_flip":0,"debug.phxfb_zerocopy":0},"counters":{},"mode":"baseline","request":0}' >"$BASE/state.json"
  printf '%s' "$1" >"$BASE/scenario.json"
  : >"$BASE/writes.log"
  rm -f "$BASE/home-snapshot-reads" "$BASE/home-snapshot-changed"
}

run_case() { # run_case <name> <standin> <want-rc> <scenario-json> [p2-standin] [want-console-grep] [want-failure-phase] [conf-present|missing]
  local name=$1 standin=$2 want=$3 scen=$4 p2=${5:-$ASSETS/anim-p2.png} reason=${6:-} phase=${7:-} conf=${8:-present}
  local out="$OUTROOT/$name" ms
  reset_state "$scen"
  # The stager's in-place knobs, in the shape the real constructor reads (src/nmplugin/NVMTLObjects.m clears
  # NVMTL_* and loads NVMTL_* from this conf).  ul_sample_ms=0 models a conf staged WITHOUT the trial knob;
  # conf=missing models a host where the conf path itself is absent.
  if [ "$conf" = missing ]; then
    rm -f "$BASE/nvrm610.conf"
  else
    ms=$(printf '%s' "$scen" | python3 -I -c 'import json,sys;print(int(json.load(sys.stdin).get("ul_sample_ms",1000)))')
    { echo "NVMTL_PHX_SURFSHARE=1"
      [ "$ms" -gt 0 ] && echo "NVMTL_PHX_SS_SAMPLE_MS=$ms"; } >"$BASE/nvrm610.conf"
  fi
  mkdir -p "$out"
  echo "=== CASE $name standin=$(basename "$standin") want_rc=$want"
  set +e
  PHX_CAPTURE_STANDIN="$standin" PHX_CAPTURE_STANDIN_P2="$p2" bash "$PKG/runbook/trial_plan.sh" live --execute --authorized \
    --out "$out" --sysroot "$SYS" \
    --trial-backup "$BK/trial" --auxkc-backup "$BK/auxkc" --efi-backup "$BK/efi" \
    >"$out.console" 2>&1
  local rc=$?
  set -e
  echo "CASE $name rc=$rc want=$want"
  [ "$rc" = "$want" ] || { echo "CASE_FAIL $name exit"; tail -30 "$out.console"; return 1; }
  if [ "$want" = 0 ]; then
    grep -q SHARED_CLAIM_OK "$out/assertions.txt" || { echo "CASE_FAIL $name no SHARED_CLAIM_OK"; return 1; }
    grep -q 'proven=1 ' "$out/ws-verdict.txt" || { echo "CASE_FAIL $name no proven=1"; return 1; }
    for w in a2:copy b-stable:stable home:copy; do
      wn=${w%%:*}; wm=${w##*:}
      grep -q "FRAMEFLOW window=$wn verdict=proven " "$out/frameflow.txt" \
        || { echo "CASE_FAIL $name frameflow $wn not proven"; tail -5 "$out/frameflow.txt"; return 1; }
    done
    grep -q 'STAGE2_EVIDENCE_OK' "$out/assertions.txt" || { echo "CASE_FAIL $name no STAGE2_EVIDENCE_OK"; return 1; }
    for w in a2 b-stable home; do
      grep -q "^WS_VERDICT pid=.* window=$w " "$out/ws-$w.verdict" \
        || { echo "CASE_FAIL $name ws wrapper $w not bound"; return 1; }
    done
    grep -q 'COPYFREE\|STABLE_WINDOW_COPIES=0' "$out/assertions.txt" || { echo "CASE_FAIL $name stable window not copy-free"; return 1; }
    grep -q 'AUTO_CAPTURE_OK stage=p1' "$out/auto-capture-p1.log" || { echo "CASE_FAIL $name p1 not auto-captured"; return 1; }
    grep -q 'AUTO_CAPTURE_OK stage=p2' "$out/auto-capture-p2.log" || { echo "CASE_FAIL $name p2 not auto-captured"; return 1; }
    grep -q 'CAPTURE_TIMEBASE tz=' "$out/assertions.txt" || { echo "CASE_FAIL $name no capture timebase"; return 1; }
    grep -q 'EVIDENCE_SAMPLING source=conf .*interval_ms=1000' "$out/assertions.txt" \
      || { echo "CASE_FAIL $name sampling not configured from conf"; return 1; }
    grep -Eq 'SAMPLING_EVENTS .*groups=[0-9]+' "$out/assertions.txt" \
      || { echo "CASE_FAIL $name no periodic sampled plugin groups"; tail -5 "$out/assertions.txt"; return 1; }
    grep -q 'HOME_WINDOW_BOUNDS mono_begin_ns=' "$out/assertions.txt" \
      || { echo "CASE_FAIL $name HOME frame window not bound to the counted copy interval"; return 1; }
    # The receipt is a console-uid session input.  A sandbox/offline rehearsal must record it as NOT PROVEN for the
    # two-UID path and must never print the live proof: a same-user run is not the root/non-root verification.
    grep -q 'RECEIPT_TWO_UID not-proven reason=' "$out/receipt.txt" \
      || { echo "CASE_FAIL $name receipt two-UID status not recorded"; tail -5 "$out/receipt.txt"; return 1; }
    if grep -q 'RECEIPT_TWO_UID proven' "$out/receipt.txt"; then
      echo "CASE_FAIL $name a same-uid rehearsal claimed the two-UID proof"; return 1
    fi
    grep -q 'RECEIPT_START proven owner_uid=' "$out/receipt.txt" \
      || { echo "CASE_FAIL $name console-uid workload start marker not proven on the receipt inode"; tail -5 "$out/receipt.txt"; return 1; }
    grep -q 'RECEIPT_ARCHIVE .*sha256=[0-9a-f]\{64\} ' "$out/receipt.txt" \
      || { echo "CASE_FAIL $name session receipt was not archived with a hash"; tail -5 "$out/receipt.txt"; return 1; }
    grep -q 'NORMALIZE lines=' "$out/assertions.txt" || { echo "CASE_FAIL $name publish not normalized"; return 1; }
    if [ "$name" = oldboot-same-pid ]; then
      grep -q 'stale_boot=1' "$out/registration-filter.txt" || { echo "CASE_FAIL $name old boot not rejected by UUID"; return 1; }
    fi
    stat -f 'FINAL p1 mode=%Lp owner=%u group=%Sg nlink=%l size=%z' "$out/p1-panel.png"
    stat -f 'FINAL p2 mode=%Lp owner=%u group=%Sg nlink=%l size=%z' "$out/p2-panel.png"
    echo "CASE_PASS $name"
  else
    grep -q 'cleanup_gates_verified=1' "$out/recovery.txt" || { echo "CASE_FAIL $name cleanup"; return 1; }
    if [ -n "$reason" ]; then
      grep -q "$reason" "$out.console" || { echo "CASE_FAIL $name missing reason '$reason'"; tail -20 "$out.console"; return 1; }
    fi
    if [ -n "$phase" ]; then
      # The negative must fail at its earliest verifiable site: A2 before B opens, or B before SHARED_CLAIM_OK.
      grep -q "phase=$phase rc=4" "$out/failure.txt" \
        || { echo "CASE_FAIL $name failure phase not $phase"; cat "$out/failure.txt"; return 1; }
      if [ "$phase" = stage-a ]; then
        grep -q 'SHARED_CLAIM_OK' "$out/assertions.txt" \
          && { echo "CASE_FAIL $name claimed B after an A2 failure"; return 1; }
        grep -Eq 'debug.nvaccel_iop_flip=1|debug.phxfb_zerocopy=1' "$BASE/writes.log" \
          && { echo "CASE_FAIL $name opened a stage-B gate after an A2 failure"; return 1; }
      fi
      if [ "$phase" = stage-b ]; then
        grep -q 'SHARED_CLAIM_OK' "$out/assertions.txt" \
          && { echo "CASE_FAIL $name claimed SHARED_CLAIM_OK after a B failure"; return 1; }
        # Recovery must still take the explicit HOME route for the zerocopy gate stage B opened.
        grep -q 'home_ok=1' "$out/recovery.txt" \
          || { echo "CASE_FAIL $name skipped/at failed HOME recovery after B"; cat "$out/recovery.txt"; return 1; }
      fi
    fi
    grep -q 'CASE_REJECT' "$out.console" 2>/dev/null || true
    echo "CASE_PASS $name (failed closed at ${phase:-its phase} and gates returned to 0)"
  fi
}

mode=${1:-all}
failures=0
case "$mode" in
  success|all)
    run_case success "$ASSETS/anim-p1.png" 0 '{"ws_log":"complete","frames":"normal","transition_copies":2}' || failures=$((failures+1))
    ;;
esac
case "$mode" in
  flat|all)
    run_case flat "$ASSETS/flat-roi.png" 4 '{"ws_log":"complete","transition_copies":2}' || failures=$((failures+1))
    ;;
esac
case "$mode" in
  marker|all)
    run_case marker "$ASSETS/marker-wrong.png" 4 '{"ws_log":"complete","transition_copies":2}' || failures=$((failures+1))
    ;;
esac
case "$mode" in
  p2-different|all)
    run_case p2-different "$ASSETS/e754-panel.png" 4 '{"ws_log":"complete","transition_copies":2}' "$ASSETS/p2-roi-different.png" || failures=$((failures+1))
    ;;
esac
case "$mode" in
  p2-flat|all)
    run_case p2-flat "$ASSETS/e754-panel.png" 4 '{"ws_log":"complete","transition_copies":2}' "$ASSETS/flat-roi.png" || failures=$((failures+1))
    ;;
esac
case "$mode" in
  both-marker-wrong|all)
    run_case both-marker-wrong "$ASSETS/marker-wrong.png" 4 '{"ws_log":"complete","transition_copies":2}' "$ASSETS/marker-wrong.png" || failures=$((failures+1))
    ;;
esac
case "$mode" in
  stale-registration|all)
    # Only a prior-boot adopt exists in the lookback: the boot/WS-lifetime filter must refuse, not borrow it.
    run_case stale-registration "$ASSETS/e754-panel.png" 4 '{"ws_log":"complete","stale_only":true,"transition_copies":2}' "" \
      "insufficient evidence" || failures=$((failures+1))
    ;;
esac
case "$mode" in
  oldboot-same-pid|all)
    # A prior boot reused the same PID and its forged-forward adopt is in the JSON.  The boot UUID must reject
    # it while the current boot's adopt still proves registration.
    run_case oldboot-same-pid "$ASSETS/e754-panel.png" 0 '{"ws_log":"complete","oldboot_same_pid":true,"transition_copies":2}' || failures=$((failures+1))
    ;;
esac
case "$mode" in
  timeout|all)
    # No stand-in reaches the inbox; the helper's own wait must time out and the
    # runbook's EXIT cleanup must close the gate it opened.
    reset_state '{"ws_log":"complete","transition_copies":2}'
    out="$OUTROOT/timeout"; mkdir -p "$out"
    echo "=== CASE timeout (no owner file)"
    set +e
    PHX_OWNER_WAIT_ONLY=1 PHX_CAPTURE_STANDIN="$ASSETS/e754-panel.png" OWNER_CAPTURE_WAIT_SECS=2 \
      bash "$PKG/runbook/trial_plan.sh" live --execute --authorized \
        --out "$out" --sysroot "$SYS" --trial-backup "$BK/trial" \
        --auxkc-backup "$BK/auxkc" --efi-backup "$BK/efi" >"$out.console" 2>&1
    rc=$?; set -e
    echo "CASE timeout rc=$rc want=4"
    if [ "$rc" = 4 ] && grep -q 'auto-capture-timeout' "$out.console" \
       && grep -q 'cleanup_gates_verified=1' "$out/recovery.txt"; then
      echo "CASE_PASS timeout"
    else
      echo "CASE_FAIL timeout"; tail -40 "$out.console"; failures=$((failures+1))
    fi
    ;;
esac
case "$mode" in
  timezone-unbound|all)
    # A fixed zone that does not agree with the host must refuse before any offsetless record is read; this is
    # the branch that keeps "guess UTC" from shifting wall-clock adopts forward.  The opened gate still closes.
    reset_state '{"ws_log":"complete","transition_copies":2}'
    out="$OUTROOT/timezone-unbound"; mkdir -p "$out"
    echo "=== CASE timezone-unbound (PHX_CAPTURE_TZ=UTC)"
    set +e
    PHX_CAPTURE_TZ=UTC PHX_CAPTURE_STANDIN="$ASSETS/e754-panel.png" \
      bash "$PKG/runbook/trial_plan.sh" live --execute --authorized \
        --out "$out" --sysroot "$SYS" --trial-backup "$BK/trial" \
        --auxkc-backup "$BK/auxkc" --efi-backup "$BK/efi" >"$out.console" 2>&1
    rc=$?; set -e
    echo "CASE timezone-unbound rc=$rc want=4"
    if [ "$rc" = 4 ] && grep -q 'cannot bind a verified capture timezone' "$out.console" \
       && grep -q 'cleanup_gates_verified=1' "$out/recovery.txt"; then
      echo "CASE_PASS timezone-unbound"
    else
      echo "CASE_FAIL timezone-unbound"; tail -40 "$out.console"; failures=$((failures+1))
    fi
    ;;
esac
case "$mode" in
  frameflow-negative|all)
    # The e856 still workload: pages are drawn but no frame lands inside the measured window.  A2 is now judged
    # BEFORE stage B opens any gate, so this must die in stage-a and never print SHARED_CLAIM_OK.
    run_case e856-static "$ASSETS/anim-p1.png" 4 '{"ws_log":"complete","frames":"none","transition_copies":2}' \
      "" "no-load" stage-a || failures=$((failures+1))
    # Frames exist but every one has the same marker position: a timer/still, not flow.
    run_case static-frames "$ASSETS/anim-p1.png" 4 '{"ws_log":"complete","frames":"static","transition_copies":2}' \
      "" "static-frames" stage-a || failures=$((failures+1))
    # A foreign pid's frame is mixed into this window.
    run_case mixed-pid "$ASSETS/anim-p1.png" 4 '{"ws_log":"complete","frames":"mixed","transition_copies":2}' \
      "" "mixed-pid" stage-a || failures=$((failures+1))
    # The receipt's start is later than the window: a stale/relaunched lifetime.
    run_case stale-start "$ASSETS/anim-p1.png" 4 '{"ws_log":"complete","frames":"stale_start","transition_copies":2}' \
      "" "stale-receipt" stage-a || failures=$((failures+1))
    # Frames are drawn but the driver counters never move: no completion.  A2's baseline copy still moves, so the
    # first verifiable site is B's stable window.
    run_case no-progress "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","flat_shared":true,"transition_copies":2}' \
      "" "never direct-scanned" stage-b || failures=$((failures+1))
    # Frames and counters are fine, but the continuous log carries no publish in A2: this must reject before B opens.
    run_case log-gap "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","ws_window":"none","transition_copies":2}' \
      "" "not a complete chain" stage-a || failures=$((failures+1))
    # Fixed 2-3 surface reuse short replay: the per-(surface, connection, epoch) unified-log budget (modeled at 3
    # lines here) is spent inside A2.  The window then carries a bounded `op=evidence-budget` marker and no chain.
    # This is a logging-budget limit, NOT a hardware failure, and it must fail closed in stage-a (B never opens).
    run_case budget-a2 "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"ul_budget":3,"ul_legacy":true}' \
      "" "stopped at the bounded logging budget" stage-a || failures=$((failures+1))
    # The same budget limit reached earlier in the lifetime (6 lines): A2 passes, B is silent.  The earlier marker is
    # attributable to the same (pid, conn, epoch), so B is UNKNOWN-by-budget, not a driver failure, and the explicit
    # HOME recovery still runs for the zerocopy gate stage B opened.
    run_case budget-b "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"ul_budget":6,"ul_legacy":true}' \
      "" "bounded logging budget" stage-b || failures=$((failures+1))
    # One heavily reused surface exhausts its budget at stream start; the measured window has no chain and no marker
    # of its own, but the earlier marker is attributable to the same (pid, conn, epoch).  Classified UNKNOWN-by-budget
    # (never "not a complete chain" = hardware failure) and rejected before B opens.
    run_case budget-before "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"ul_budget":4,"ul_legacy":true,"ul_surfaces":[72]}' \
      "" "already exhausted earlier in the same WindowServer lifetime" stage-a || failures=$((failures+1))
    # The HOME frame/WS window is the copy tool's ACTUAL counted interval, bracketed by its start/end coherent
    # request+generation snapshots.  A newer request landing between them must fail the window; with the old
    # 2 s-then-nap-2 s shape that change happened after the last request check and leaked into the frame window.
    run_case home-request-change "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"home_request_change_at":3}' \
      "" "same-request copy window failed" stage-c || failures=$((failures+1))
    # Frames exist only while the tool is reading its baseline counters (before the evidence interval starts):
    # the true stable segment carries no publish chain.  The narrowed window must reject; the old wider window
    # (baseline reads included) would have accepted this.
    run_case home-frames-baseline-only "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"home_mark_phase":"baseline"}' \
      "" "not a complete chain" stage-c || failures=$((failures+1))
    # Default-off opt-in: without the sampled interval the runbook refuses BEFORE opening surfshare, because a
    # sustained producer cannot leave a chain in any measured window under the 32-line budget.
    run_case sampling-off "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2,"ul_sample_ms":0}' \
      "" "time-sampled publish evidence is not enabled" stage-a || failures=$((failures+1))
    # The conf itself is absent: equally refused before any gate, with the same fail-closed reason.
    run_case sampling-conf-missing "$ASSETS/anim-p1.png" 4 \
      '{"ws_log":"complete","frames":"normal","transition_copies":2}' \
      "" "time-sampled publish evidence is not enabled" stage-a missing || failures=$((failures+1))
    ;;
esac
echo "ENTRY_SUITE_DONE failures=$failures base=$BASE"
[ "$failures" = 0 ]
