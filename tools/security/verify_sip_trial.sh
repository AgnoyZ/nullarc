#!/bin/bash
# Read-only verification for the minimal-SIP (0x803 / 0x843) trial.
# Default mode performs zero mutations.  --test-nvram-rearm is the only opt-in
# live NVRAM write probe (writes phxfb-boot=1 + force sync, reads back, then
# restores the previous value/absence) and prints the Stage 2 verdict:
#   0x803 PASS
#   NEEDS_0x843 (NVRAM write refused)
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EXPECT=""
TEST_NVRAM_REARM=0

SYSCTL_BIN="${PHX_VERIFY_SYSCTL:-sysctl}"
IOREG_BIN="${PHX_VERIFY_IOREG:-ioreg}"
NVRAM_BIN="${PHX_VERIFY_NVRAM:-nvram}"
CSRUTIL_BIN="${PHX_VERIFY_CSRUTIL:-csrutil}"
KEXTSTAT_BIN="${PHX_VERIFY_KEXTSTAT:-kextstat}"
KMUTIL_BIN="${PHX_VERIFY_KMUTIL:-kmutil}"
PGREP_BIN="${PHX_VERIFY_PGREP:-pgrep}"
PYTHON_BIN="${PHX_VERIFY_PYTHON:-python3}"
NULLARC_CTL="${PHX_VERIFY_NULLARC_CTL:-$ROOT/tools/nullarc-ctl.sh}"

FAILS=0
VDEPS=""

usage() {
    cat <<'EOF'
Usage: tools/security/verify_sip_trial.sh --expect 0x803|0x843|0x87f [--test-nvram-rearm]

Read-only checks (default; zero mutations):
  - csrutil status relaxed (legacy disabled OR Custom Configuration with
    Kext Signing: disabled AND Filesystem Protections: disabled)
  - csrutil authenticated-root status disabled
  - nvram csr-active-config exact little-endian bytes vs --expect
  - debug.nmtrust_routed == 2 and debug.nmtrust_elsewhere == 0
  - PhxBringup phx-build == 36
  - PhxAccel loaded
  - 128 MiB VCN arena (phx-vcn-arena-pool-bytes == 134217728)
  - nullarc-ctl audit --json clean (ok == true)
  - all five Phx fault counters == 0

Opt-in:
  --test-nvram-rearm  Probe whether nvram phxfb-boot write succeeds without
                      SIP bit 0x040 UNRESTRICTED_NVRAM; restores prior NVRAM
                      value on exit.  Mutates NVRAM; never default.

Exit: 0 checks pass (and 0x803 PASS when probed); 1 check failure;
      2 nvram probe refused -> NEEDS_0x843.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --expect)
            [ $# -ge 2 ] || { echo "ERROR: --expect requires a mask" >&2; exit 2; }
            EXPECT="$2"; shift 2 ;;
        --expect=*) EXPECT="${1#--expect=}"; shift ;;
        --test-nvram-rearm) TEST_NVRAM_REARM=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [ -z "$EXPECT" ]; then
    echo "ERROR: --expect 0x803|0x843|0x87f is required" >&2
    usage >&2
    exit 2
fi

exp_low="$(printf '%s' "$EXPECT" | tr 'A-Z' 'a-z')"
exp_low="${exp_low#0x}"
case "$exp_low" in
    803) EXPECT="0x803"; EXPECT_HEX="03080000" ;;
    843) EXPECT="0x843"; EXPECT_HEX="43080000" ;;
    87f) EXPECT="0x87f"; EXPECT_HEX="7f080000" ;;
    *) echo "ERROR: unsupported --expect mask: $EXPECT (use 0x803, 0x843, or 0x87f)" >&2; exit 2 ;;
esac

ok_line() { echo "[ok]   $*"; }
fail_line() { echo "[FAIL] $*"; FAILS=$((FAILS + 1)); }
info_line() { echo "[info] $*"; }

# ---- 1. SIP status -------------------------------------------------------
sip_out="$("$CSRUTIL_BIN" status 2>&1)"
sip_low="$(printf '%s' "$sip_out" | tr 'A-Z' 'a-z')"
sip_relaxed=0
case "$sip_low" in
    *"custom configuration"*)
        if printf '%s\n' "$sip_low" | grep -q "kext signing: disabled" && \
           printf '%s\n' "$sip_low" | grep -q "filesystem protections: disabled"; then
            sip_relaxed=1
            ok_line "csrutil status: Custom Configuration with Kext Signing and Filesystem Protections disabled"
        else
            fail_line "csrutil status: Custom Configuration is not relaxed enough: $sip_out"
        fi
        ;;
    *"status: disabled"*)
        sip_relaxed=1
        ok_line "csrutil status: disabled (legacy)"
        ;;
    *)
        fail_line "csrutil status: not relaxed: $sip_out"
        ;;
esac

# ---- 2. authenticated-root ----------------------------------------------
ar_out="$("$CSRUTIL_BIN" authenticated-root status 2>&1)"
ar_low="$(printf '%s' "$ar_out" | tr 'A-Z' 'a-z')"
case "$ar_low" in
    *disabled*) ok_line "csrutil authenticated-root status: disabled" ;;
    *) fail_line "csrutil authenticated-root status not disabled: $ar_out" ;;
esac

# ---- 3. nvram csr-active-config exact bytes ------------------------------
nvram_raw="$("$NVRAM_BIN" csr-active-config 2>/dev/null)"
nvram_raw="${nvram_raw#*csr-active-config}"
nvram_clean="$(printf '%s' "$nvram_raw" | tr -d '[:space:]=:()' | tr -d "\"'")"
nvram_hex=""
case "$nvram_clean" in
    *%*)
        nvram_hex="$(printf '%s' "$nvram_clean" | grep -o '%[0-9a-fA-F][0-9a-fA-F]' | tr -d '%\n' | tr 'A-F' 'a-f')"
        ;;
    *)
        nvram_hex="$(printf '%s' "$nvram_clean" | tr -cd '0-9a-fA-F' | tr 'A-F' 'a-f')"
        ;;
esac
if [ "$nvram_hex" = "$EXPECT_HEX" ]; then
    ok_line "nvram csr-active-config = $nvram_hex ($EXPECT, matches expected LE bytes)"
else
    fail_line "nvram csr-active-config = '${nvram_hex:-unreadable}' expected $EXPECT_HEX for $EXPECT"
fi

# ---- 4. NMTrust counters -------------------------------------------------
nm_routed="$("$SYSCTL_BIN" -n debug.nmtrust_routed 2>/dev/null || true)"
nm_elsewhere="$("$SYSCTL_BIN" -n debug.nmtrust_elsewhere 2>/dev/null || true)"
if [ "$nm_routed" = "2" ]; then
    ok_line "debug.nmtrust_routed = 2"
else
    fail_line "debug.nmtrust_routed = '${nm_routed:-missing}' (expected 2)"
fi
if [ "$nm_elsewhere" = "0" ]; then
    ok_line "debug.nmtrust_elsewhere = 0"
else
    fail_line "debug.nmtrust_elsewhere = '${nm_elsewhere:-missing}' (expected 0)"
fi

# ---- 5. PhxBringup build 36 / VCN arena ----------------------------------
bringup_ioreg="$("$IOREG_BIN" -r -w0 -c PhxBringup 2>/dev/null)"
if printf '%s\n' "$bringup_ioreg" | grep -Eq '"phx-build" = 36([^0-9]|$)'; then
    ok_line "PhxBringup phx-build = 36"
else
    fail_line "PhxBringup phx-build = 36 not found in ioreg"
fi
pool_bytes="$(printf '%s\n' "$bringup_ioreg" | awk -F'= ' '/"phx-vcn-arena-pool-bytes"/ {print $2; exit}' | tr -d '[:space:]')"
if [ "$pool_bytes" = "134217728" ]; then
    ok_line "VCN arena pool bytes = 134217728 (128 MiB)"
else
    fail_line "VCN arena pool bytes = '${pool_bytes:-missing}' (expected 134217728)"
fi

# ---- 6. PhxAccel loaded --------------------------------------------------
loaded=""
if command -v "$KEXTSTAT_BIN" >/dev/null 2>&1 || [ -x "$KEXTSTAT_BIN" ]; then
    loaded="$("$KEXTSTAT_BIN" 2>/dev/null | grep -i 'PhxAccel' || true)"
fi
if [ -z "$loaded" ] && (command -v "$KMUTIL_BIN" >/dev/null 2>&1 || [ -x "$KMUTIL_BIN" ]); then
    loaded="$("$KMUTIL_BIN" showloaded --list-only 2>/dev/null | grep -i 'PhxAccel' || true)"
fi
if [ -n "$loaded" ]; then
    ok_line "PhxAccel loaded"
else
    fail_line "PhxAccel not found in loaded kexts"
fi

# ---- 7. nullarc-ctl audit --json clean -----------------------------------
audit_out="$("$NULLARC_CTL" audit --json 2>/dev/null)"; audit_rc=$?
if [ "$audit_rc" -ne 0 ]; then
    fail_line "nullarc-ctl audit --json exited $audit_rc"
else
    audit_ok="$(printf '%s' "$audit_out" | "$PYTHON_BIN" -c 'import json,sys
try:
    d=json.load(sys.stdin)
except Exception:
    print("parse-error"); raise SystemExit(0)
print("ok" if d.get("ok") is True else "issues=" + ",".join(str(x) for x in d.get("issues", [])))' 2>/dev/null || echo "parse-error")"
    if [ "$audit_ok" = "ok" ]; then
        ok_line "nullarc-ctl audit --json clean"
    else
        fail_line "nullarc-ctl audit --json not clean: $audit_ok"
    fi
fi

# ---- 8. Five Phx fault counters == 0 -------------------------------------
for c in debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_pm_errors; do
    v="$("$SYSCTL_BIN" -n "$c" 2>/dev/null || true)"
    if [ "$v" = "0" ]; then
        ok_line "$c = 0"
    else
        fail_line "$c = '${v:-missing}' (expected 0)"
    fi
done

# ---- 9. Optional NVRAM write probe ---------------------------------------
if [ "$TEST_NVRAM_REARM" = "1" ]; then
    orig_boot="$("$NVRAM_BIN" phxfb-boot 2>/dev/null || true)"
    orig_force="$("$NVRAM_BIN" IONVRAM-FORCESYNCNOW-PROPERTY 2>/dev/null || true)"
    have_boot=0; [ -n "$orig_boot" ] && have_boot=1
    have_force=0; [ -n "$orig_force" ] && have_force=1
    orig_boot_val="${orig_boot#*$'\t'}"
    orig_force_val="${orig_force#*$'\t'}"
    probe_ok=0
    if "$NVRAM_BIN" phxfb-boot=1 >/dev/null 2>&1 && \
       "$NVRAM_BIN" IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1; then
        rb="$("$NVRAM_BIN" phxfb-boot 2>/dev/null || true)"
        if printf '%s' "$rb" | grep -Eq '([[:space:]]|=)1([[:space:]]|$)'; then
            probe_ok=1
        fi
    fi
    # Restore prior NVRAM state best-effort.
    if [ "$have_boot" = "1" ]; then
        "$NVRAM_BIN" "phxfb-boot=$orig_boot_val" >/dev/null 2>&1 || true
    else
        "$NVRAM_BIN" -d phxfb-boot >/dev/null 2>&1 || true
    fi
    if [ "$have_force" = "1" ]; then
        "$NVRAM_BIN" "IONVRAM-FORCESYNCNOW-PROPERTY=$orig_force_val" >/dev/null 2>&1 || true
    else
        "$NVRAM_BIN" -d IONVRAM-FORCESYNCNOW-PROPERTY >/dev/null 2>&1 || true
    fi
    if [ "$probe_ok" = "1" ]; then
        echo "VERDICT: 0x803 PASS"
    else
        echo "VERDICT: NEEDS_0x843 (NVRAM write refused)"
        if [ "$FAILS" -eq 0 ]; then
            exit 2
        fi
    fi
fi

if [ "$FAILS" -ne 0 ]; then
    echo "RESULT: FAIL ($FAILS check(s) failed)"
    exit 1
fi
echo "RESULT: PASS ($EXPECT)"
exit 0
