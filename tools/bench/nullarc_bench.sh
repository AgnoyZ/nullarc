#!/bin/bash
# SPDX-License-Identifier: MIT
#
# nullarc_bench.sh — repeatable, Wave32-interlocked NullArc performance and app-compatibility
# benchmark for the Radeon 780M (gfx1103) macOS bring-up stack.
#
# Modes:
#   --dry-run   Strictly offline.  Builds every helper with -Werror, runs the CPU-only
#               surface-commit self-test, verifies the VCN probe's offline self-test, prints the
#               plan and exits 0.  Creates no Metal device, submits no GPU work.
#   --live      Wave32-interlocked hardware run.  Requires
#                 RADV_PERFTEST to contain token cswave32 and
#                 NVMTL_COMPUTE_WAVE_SIZE=32.
#               Aborts before/after every stage if any of the five Phx fault counters
#               (hang_kills, soft_resets, uma_vram_faults, phxfb_zc_faults, pm_errors) changes or
#               if the WindowServer PID changes.  Also requires debug.phx_vcn_errors == 0.
#
# Coverage:
#   1. Metal device + Wave32 compute + MPS matmul           (phx_mtl_audit)
#   2. Metal ray tracing                                    (mtl_rt_probe --api only; dispatch is
#                                                           disabled while the Item #70 descriptor
#                                                           bug is open — see docs/ITEM70-RT-VA-AI-MATRIX.md)
#   3. Vulkan compute Wave32                                (phx_vk_audit --json)
#   4. VideoToolbox VCN 4.0.2 H.264/HEVC/HEVC-Main10 + AV1  (vcn_media_probe --live)
#   5. IOSurface commit / scheduled-handler latency         (surface_commit_bench, relaxed vs
#                                                           FaceTime strict_sync profiles)
#   6. 120 Hz display / zero-copy pacing                    (debug.phxfb_* deltas over 3 s)
#   7. APU telemetry                                        (debug.phx_pm_*, vram, nmtrust)
#   8. Installed-app compatibility matrix                   (read-only bundle inspection)
#
# Outputs build/bench/nullarc_bench_<UTC timestamp>.json and .md, plus latest.json/latest.md.
#
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="${NULLARC_BENCH_OUT:-$ROOT/build/bench}"
PROBE="$ROOT/build/vcn_media_probe"
VCN_E2E="$ROOT/tools/vcn/vcn_media_e2e.sh"
AV1_FIXTURE="$ROOT/tests/fixtures/av1/av1_pattern_8_1080p.ivf"
VP9_FIXTURE="$ROOT/tests/fixtures/av1/vp9_pattern_8_1080p.ivf"
VULKAN_HEADERS="${NULLARC_BENCH_VULKAN_HEADERS:-$HOME/gpu/Vulkan-Headers/include}"
VULKAN_LOADER="${NULLARC_BENCH_VULKAN_LOADER:-/Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib}"
ICD_JSON="${NULLARC_BENCH_ICD:-/Library/GPUBundles/nvmtl/radeon_icd.json}"

MODE="dry-run"
SAMPLES=60
DISPLAY_SECONDS=3
STATUS="pass"

COUNTERS=(
    debug.phx_hang_kills
    debug.phx_soft_resets
    debug.phx_uma_vram_faults
    debug.phxfb_zc_faults
    debug.phx_pm_errors
)

declare -a BEFORE=()
declare -a AFTER=()
STATE="$(mktemp -d "${TMPDIR:-/tmp}/nullarc_bench.XXXXXX")"
trap 'rm -rf "$STATE"' EXIT

setr() { printf '%s' "$2" >"$STATE/$1"; }
getr() { cat "$STATE/$1" 2>/dev/null || true; }

say() { printf 'nullarc_bench: %s\n' "$*" >&2; }
die() { say "ERROR: $*"; exit 2; }

usage() {
    sed -n '2,45p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) MODE="dry-run" ;;
        --live) MODE="live" ;;
        --samples) SAMPLES="${2:?--samples needs a value}"; shift ;;
        --out) OUT="${2:?--out needs a value}"; shift ;;
        --help|-h) usage; exit 0 ;;
        *) die "unknown argument: $1 (try --help)" ;;
    esac
    shift
done
case "$SAMPLES" in
    ''|*[!0-9]*) die "--samples must be a positive integer" ;;
esac

read_counter() {
    local name="$1" value
    value="$(sysctl -n "$name" 2>/dev/null || true)"
    case "$value" in
        ''|*[!0-9-]*) printf '%s\n' "-1" ;;
        *) printf '%s\n' "$value" ;;
    esac
}

snapshot_counters() {
    local i
    BEFORE=()
    for i in "${!COUNTERS[@]}"; do
        BEFORE[i]="$(read_counter "${COUNTERS[$i]}")"
    done
}

check_gate() {
    local stage="$1" i ws_now
    AFTER=()
    for i in "${!COUNTERS[@]}"; do
        AFTER[i]="$(read_counter "${COUNTERS[$i]}")"
        if [ "${AFTER[$i]}" != "${BEFORE[$i]}" ]; then
            say "ABORT: ${COUNTERS[$i]} changed ${BEFORE[$i]} -> ${AFTER[$i]} during ${stage}"
            setr "gate.failed_stage" "$stage"
            setr "gate.${COUNTERS[$i]}" "changed ${BEFORE[$i]}->${AFTER[$i]}"
            STATUS="failed"
            emit_reports
            exit 3
        fi
    done
    ws_now="$(pgrep -x WindowServer 2>/dev/null | head -n 1 || true)"
    if [ "$(getr env.windowserver_pid)" != "$ws_now" ]; then
        say "ABORT: WindowServer PID changed $(getr env.windowserver_pid) -> ${ws_now:-?} during ${stage}"
        setr "gate.failed_stage" "$stage"
        STATUS="failed"
        emit_reports
        exit 3
    fi
    local vcn
    vcn="$(read_counter debug.phx_vcn_errors)"
    if [ "$vcn" != "0" ]; then
        say "ABORT: debug.phx_vcn_errors=$vcn during ${stage}"
        setr "gate.failed_stage" "$stage"
        STATUS="failed"
        emit_reports
        exit 3
    fi
    setr "gate.last_clean_stage" "$stage"
}

require_interlock() {
    local pt ws
    pt="${RADV_PERFTEST:-}"
    ws="${NVMTL_COMPUTE_WAVE_SIZE:-}"
    case ",${pt}," in
        *",cswave32,"*) ;;
        *) die "RADV_PERFTEST must contain cswave32 (Wave32 interlock)" ;;
    esac
    [ "$ws" = "32" ] || die "NVMTL_COMPUTE_WAVE_SIZE must be 32 (Wave32 interlock)"
}

build_surface() {
    say "building surface_commit_bench"
    mkdir -p "$OUT"
    xcrun clang++ -std=c++17 -ObjC++ -fobjc-arc -O2 -Wall -Wextra -Werror \
        "$ROOT/tools/bench/surface_commit_bench.mm" -o "$OUT/surface_commit_bench" \
        -framework Foundation -framework Metal -framework CoreVideo -framework CoreFoundation
}

build_metal_probes() {
    say "building Metal probes"
    ( cd "$ROOT" && taskpolicy -b nice -n 15 make -j2 \
        build/ai/phx_mtl_audit build/tests/mtl_rt_probe >/dev/null )
}

build_vk_audit() {
    mkdir -p "$OUT"
    if [ ! -r "$VULKAN_HEADERS/vulkan/vulkan.h" ]; then
        setr "vk.build" "skipped: Vulkan headers missing at $VULKAN_HEADERS"
        return 0
    fi
    if ! command -v glslangValidator >/dev/null 2>&1; then
        setr "vk.build" "skipped: glslangValidator not found"
        return 0
    fi
    if [ ! -r "$VULKAN_LOADER" ]; then
        setr "vk.build" "skipped: Vulkan loader missing at $VULKAN_LOADER"
        return 0
    fi
    say "building Vulkan audit"
    glslangValidator -V --vn phx_vk_audit_spv "$ROOT/tools/ai/phx_vk_audit.comp" \
        -o "$OUT/phx_vk_audit_spv.h" >/dev/null
    xcrun clang -std=c11 -O2 -Wall -Wextra -Werror \
        -I"$VULKAN_HEADERS" -I"$OUT" "$ROOT/tools/ai/phx_vk_audit.c" "$VULKAN_LOADER" \
        -Wl,-rpath,"$(dirname "$VULKAN_LOADER")" -o "$OUT/phx_vk_audit"
    setr "vk.build" "ok"
}

build_vcn_probe() {
    if [ ! -x "$PROBE" ]; then
        say "building vcn_media_probe"
        taskpolicy -b nice -n 15 "$VCN_E2E" --dry-run >"$OUT/vcn_probe_build.log" 2>&1 ||
            die "vcn_media_probe build failed (see $OUT/vcn_probe_build.log)"
    fi
}

json_field() {
    # json_field <file> <key> — first numeric/string value for a flat JSON key.
    python3 - "$1" "$2" <<'PY'
import json, sys
try:
    with open(sys.argv[1], "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    # Probes may print driver lines around the JSON; prefer a pure object, then trim.
    try:
        obj = json.loads(text)
    except Exception:
        start = text.find("{")
        end = text.rfind("}")
        obj = json.loads(text[start:end + 1])
    value = obj.get(sys.argv[2], "")
    print(value)
except Exception:
    print("")
PY
}

app_version() {
    local name="$1" path=""
    for base in /Applications /System/Applications; do
        if [ -d "$base/$name.app" ]; then path="$base/$name.app"; break; fi
    done
    if [ -z "$path" ]; then
        printf 'not-installed'
        return
    fi
    local version
    version="$(defaults read "$path/Contents/Info" CFBundleShortVersionString 2>/dev/null || echo "?")"
    printf 'installed:%s' "$version"
}

emit_reports() {
    local stamp json md tsv
    stamp="$(date -u +%Y%m%dT%H%M%SZ)"
    json="$OUT/nullarc_bench_${stamp}.json"
    md="$OUT/nullarc_bench_${stamp}.md"
    tsv="$OUT/.results.tsv"
    : >"$tsv"
    local path key
    for path in "$STATE"/*; do
        [ -f "$path" ] || continue
        key="$(basename "$path")"
        printf '%s\t%s\n' "$key" "$(cat "$path")" >>"$tsv"
    done
    python3 - "$tsv" "$json" "$md" "$MODE" "$STATUS" <<'PY'
import json, re, sys
from datetime import datetime, timezone

tsv, json_path, md_path, mode, status = sys.argv[1:6]
data = {}
with open(tsv, "r", encoding="utf-8") as f:
    for line in f:
        line = line.rstrip("\n")
        if not line or "\t" not in line:
            continue
        key, value = line.split("\t", 1)
        if re.fullmatch(r"-?[0-9]+", value):
            data[key] = int(value)
        elif re.fullmatch(r"-?[0-9]*\.[0-9]+(?:[eE][+-]?[0-9]+)?", value):
            data[key] = float(value)
        elif value in ("true", "false"):
            data[key] = value == "true"
        else:
            data[key] = value

report = {
    "tool": "nullarc_bench",
    "mode": mode,
    "status": status,
    "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "results": data,
}
with open(json_path, "w", encoding="utf-8") as f:
    json.dump(report, f, indent=2, sort_keys=True)
    f.write("\n")

sections = {
    "env": "Environment",
    "metal": "Metal compute / MPS",
    "rt": "Metal ray tracing",
    "vk": "Vulkan compute",
    "vcn": "VideoToolbox VCN 4.0.2",
    "surface": "IOSurface commit latency",
    "display": "120 Hz display pacing",
    "telemetry": "APU telemetry",
    "apps": "Application compatibility matrix",
    "gate": "Safety gate",
    "dry": "Dry-run",
}
lines = [f"# NullArc benchmark ({mode})", "", f"- Status: **{status}**",
         f"- Generated: {report['generated_utc']}", ""]
if any(k.startswith("env.") for k in data):
    lines += ["## Environment", "", "| Key | Value |", "| --- | --- |"]
    for k in sorted(k for k in data if k.startswith("env.")):
        lines.append(f"| {k[4:]} | {data[k]} |")
    lines.append("")
for prefix, title in sections.items():
    keys = sorted(k for k in data if k.startswith(prefix + "."))
    if not keys:
        continue
    lines += [f"## {title}", "", "| Metric | Value |", "| --- | --- |"]
    for k in keys:
        lines.append(f"| {k[len(prefix) + 1:]} | {data[k]} |")
    lines.append("")
lines += ["## Full JSON", "", "```json", json.dumps(report, indent=2, sort_keys=True), "```", ""]
with open(md_path, "w", encoding="utf-8") as f:
    f.write("\n".join(lines))

for link in ("latest.json", "latest.md"):
    src = json_path if link.endswith(".json") else md_path
    target = f"{json_path.rsplit('/', 1)[0]}/{link}"
    try:
        import os
        if os.path.lexists(target):
            os.unlink(target)
        os.symlink(src.rsplit('/', 1)[-1], target)
    except OSError:
        pass

print(json_path)
print(md_path)
PY
    say "report: $json"
}

dry_run() {
    mkdir -p "$OUT"
    say "dry-run: building helpers and validating offline checks (no GPU submits)"
    build_surface
    build_metal_probes
    build_vk_audit
    build_vcn_probe

    "$OUT/surface_commit_bench" --self-test >"$OUT/surface_selftest.json"
    setr "dry.surface_selftest" "pass"

    taskpolicy -b nice -n 15 env -u NVMTL_VCN_VT -u NVMTL_VCNVT -u NMXVT -u PHXVCNVT_REAL \
        "$VCN_E2E" --dry-run --no-build >"$OUT/vcn_probe_dryrun.log" 2>&1 ||
        die "vcn_media_probe --dry-run failed (see $OUT/vcn_probe_dryrun.log)"
    setr "dry.vcn_probe_selftest" "pass"
    setr "dry.gpu_submits" "0"
    setr "dry.metal_rt_dispatch" "disabled (Item #70 descriptor bug; --api only)"
    setr "dry.plan" "metal-api/wave/mps, metal-rt-api, vk-audit, vcn-probe, surface-relaxed, surface-strict, display-3s, telemetry, apps"
    STATUS="pass"
    emit_reports
    say "dry-run OK"
}

live_run() {
    require_interlock
    [ "$(read_counter debug.phx_vcn_errors)" = "0" ] || die "debug.phx_vcn_errors is not 0"
    snapshot_counters
    local i
    for i in "${!COUNTERS[@]}"; do
        [ "${BEFORE[$i]}" = "0" ] || die "${COUNTERS[$i]} is ${BEFORE[$i]}, not 0; GPU is not clean"
    done
    setr "env.windowserver_pid" "$(pgrep -x WindowServer 2>/dev/null | head -n 1 || true)"
    setr "env.cpu" "$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown)"
    setr "env.model" "$(sysctl -n hw.model 2>/dev/null || echo unknown)"
    setr "env.macos" "$(sw_vers -productVersion 2>/dev/null || echo unknown)"
    setr "env.vcn_vt" "$(sysctl -n debug.phx_vcn_vt 2>/dev/null || echo unknown)"
    setr "env.kext_build" "$(ioreg -rn PhxBringup 2>/dev/null | sed -n 's/.*"phx-build" = \([0-9][0-9]*\).*/\1/p' | head -n 1)"
    setr "env.radv_perftest" "${RADV_PERFTEST:-}"
    setr "env.nvmtl_wave" "${NVMTL_COMPUTE_WAVE_SIZE:-}"

    build_surface
    build_metal_probes
    build_vk_audit
    build_vcn_probe

    say "stage: Metal API / Wave32 / MPS"
    "$ROOT/build/ai/phx_mtl_audit" --api --wave --mps >"$OUT/mtl_audit.log" 2>&1 ||
        die "phx_mtl_audit failed (see $OUT/mtl_audit.log)"
    setr "metal.device" "$(sed -n 's/^device: //p' "$OUT/mtl_audit.log" | head -n 1)"
    setr "metal.supports_raytracing" "$(sed -n 's/.*supportsRaytracing=\([01]\).*/\1/p' "$OUT/mtl_audit.log" | head -n 1)"
    setr "metal.effective_wave" "$(sed -n 's/.*effective wave=\([0-9][0-9]*\).*/\1/p' "$OUT/mtl_audit.log" | head -n 1)"
    setr "metal.mps_max_abs_error" "$(sed -n 's/.*matmul max abs error \(.*\)/\1/p' "$OUT/mtl_audit.log" | head -n 1)"
    setr "metal.result" "$(sed -n 's/^RESULT: //p' "$OUT/mtl_audit.log" | head -n 1)"
    check_gate "metal-wave-mps"

    say "stage: Metal ray tracing (API only)"
    "$ROOT/build/tests/mtl_rt_probe" --api >"$OUT/mtl_rt_api.log" 2>&1 ||
        die "mtl_rt_probe --api failed (see $OUT/mtl_rt_api.log)"
    setr "rt.mode" "api-only"
    setr "rt.dispatch" "skipped: Item #70 descriptor bug makes ray-query dispatch unsafe"
    setr "rt.api" "$(grep -m1 -E 'RESULT|device' "$OUT/mtl_rt_api.log" || echo ok)"
    check_gate "metal-rt-api"

    say "stage: Vulkan Wave32 audit"
    if [ "$(getr vk.build)" = "ok" ]; then
        env VK_ICD_FILENAMES="$ICD_JSON" VK_DRIVER_FILES="$ICD_JSON" \
            "$OUT/phx_vk_audit" --json >"$OUT/vk_audit.json" 2>"$OUT/vk_audit.err" ||
            die "phx_vk_audit failed (see $OUT/vk_audit.err)"
        setr "vk.device" "$(json_field "$OUT/vk_audit.json" device)"
        setr "vk.driver" "$(json_field "$OUT/vk_audit.json" driver)"
        setr "vk.mesa" "$(json_field "$OUT/vk_audit.json" driver_info)"
        setr "vk.effective_wave" "$(json_field "$OUT/vk_audit.json" effective_wave_size)"
        setr "vk.wave32_ok" "$(json_field "$OUT/vk_audit.json" wave32_ok)"
        setr "vk.heaps" "$(python3 - "$OUT/vk_audit.json" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    data = json.load(f)
print(";".join(f"{h['size_mib']}MiB{' local' if h['device_local'] else ''}" for h in data.get("heaps", [])))
PY
)"
        check_gate "vulkan-wave32"
    else
        setr "vk.skipped" "$(getr vk.build)"
    fi

    say "stage: VideoToolbox VCN 4.0.2"
    local vcn_args=(--live --no-build --expect-pool-mib 128)
    if [ -r "$AV1_FIXTURE" ]; then
        vcn_args+=(--input "$AV1_FIXTURE" --input-bit-depth 8 --input-expect-frames 3
                   --input-expect-mean 119.25)
    fi
    taskpolicy -b nice -n 15 "$VCN_E2E" "${vcn_args[@]}" >"$OUT/vcn_probe.log" 2>&1 ||
        die "vcn_media_probe --live failed (see $OUT/vcn_probe.log)"
    setr "vcn.pass_lines" "$(grep -c '^\[PASS\]' "$OUT/vcn_probe.log" || true)"
    setr "vcn.fail_lines" "$(grep -c '^\[FAIL\]' "$OUT/vcn_probe.log" || true)"
    setr "vcn.arena_pool_mib" "128"
    setr "vcn.counters" "$(sed -n 's/^\[INFO\] live counters: //p' "$OUT/vcn_probe.log" | head -n 1)"
    setr "vcn.av1_mean" "$(sed -n 's/.*luma mean=\([0-9.]*\).*/\1/p' "$OUT/vcn_probe.log" | head -n 1)"
    setr "vcn.h264_hevc_av1" "$(grep -c '^\[PASS\] \(encode\|decode\|preflight\)' "$OUT/vcn_probe.log" || true) passing checks"
    check_gate "vcn-videotoolbox"

    say "stage: IOSurface commit latency (relaxed vs strict_sync)"
    local linkdir="$OUT/links"
    mkdir -p "$linkdir"
    ln -sf "$OUT/surface_commit_bench" "$linkdir/FaceTime"
    rm -f "$OUT/surface_relaxed.log" "$OUT/surface_strict.log"
    NVMTL_LOG_PATH="$OUT/surface_relaxed.log" \
        taskpolicy -b nice -n 15 "$OUT/surface_commit_bench" --samples "$SAMPLES" \
        --label relaxed >"$OUT/surface_relaxed.json" 2>&1 ||
        die "surface_commit_bench relaxed failed (see $OUT/surface_relaxed.json)"
    NVMTL_LOG_PATH="$OUT/surface_strict.log" \
        taskpolicy -b nice -n 15 "$linkdir/FaceTime" --samples "$SAMPLES" \
        --label strict_sync >"$OUT/surface_strict.json" 2>&1 ||
        die "surface_commit_bench strict_sync failed (see $OUT/surface_strict.json)"
    setr "surface.relaxed_commit_p50_us" "$(json_field "$OUT/surface_relaxed.json" commit_p50_us)"
    setr "surface.relaxed_commit_p95_us" "$(json_field "$OUT/surface_relaxed.json" commit_p95_us)"
    setr "surface.relaxed_scheduled_p50_us" "$(json_field "$OUT/surface_relaxed.json" scheduled_p50_us)"
    setr "surface.relaxed_scheduled_p95_us" "$(json_field "$OUT/surface_relaxed.json" scheduled_p95_us)"
    setr "surface.strict_commit_p50_us" "$(json_field "$OUT/surface_strict.json" commit_p50_us)"
    setr "surface.strict_commit_p95_us" "$(json_field "$OUT/surface_strict.json" commit_p95_us)"
    setr "surface.strict_scheduled_p50_us" "$(json_field "$OUT/surface_strict.json" scheduled_p50_us)"
    setr "surface.strict_scheduled_p95_us" "$(json_field "$OUT/surface_strict.json" scheduled_p95_us)"
    setr "surface.relaxed_profile" "$(sed -n 's/.*app profile: \([^ ]*\) -> \([^ ]*\).*/\2/p' "$OUT/surface_relaxed.log" | head -n 1)"
    setr "surface.strict_profile" "$(sed -n 's/.*app profile: \([^ ]*\) -> \([^ ]*\).*/\2/p' "$OUT/surface_strict.log" | head -n 1)"
    check_gate "surface-commit"

    say "stage: display pacing (${DISPLAY_SECONDS}s)"
    local flips0 presented0 fallbacks0 vbl0 late0 flips1 presented1 fallbacks1 vbl1 late1
    flips0="$(read_counter debug.phxfb_zc_flips)"
    presented0="$(read_counter debug.phxfb_zc_presented)"
    fallbacks0="$(read_counter debug.phxfb_zc_fallbacks)"
    vbl0="$(read_counter debug.phxfb_vbl_n)"
    late0="$(read_counter debug.phxfb_vbl_late_us_sum)"
    sleep "$DISPLAY_SECONDS"
    flips1="$(read_counter debug.phxfb_zc_flips)"
    presented1="$(read_counter debug.phxfb_zc_presented)"
    fallbacks1="$(read_counter debug.phxfb_zc_fallbacks)"
    vbl1="$(read_counter debug.phxfb_vbl_n)"
    late1="$(read_counter debug.phxfb_vbl_late_us_sum)"
    setr "display.window_s" "$DISPLAY_SECONDS"
    setr "display.zc_flips" "$((flips1 - flips0))"
    setr "display.zc_presented" "$((presented1 - presented0))"
    setr "display.zc_fallbacks" "$((fallbacks1 - fallbacks0))"
    setr "display.vbl_n" "$((vbl1 - vbl0))"
    setr "display.vbl_late_us_sum" "$((late1 - late0))"
    if [ "$((vbl1 - vbl0))" -gt 0 ]; then
        setr "display.vbl_late_us_avg" "$(( (late1 - late0) / (vbl1 - vbl0) ))"
        setr "display.vbl_per_s" "$(( (vbl1 - vbl0) / DISPLAY_SECONDS ))"
    fi
    setr "display.vbl_late_us_max" "$(read_counter debug.phxfb_vbl_late_us_max)"
    check_gate "display-pacing"

    say "stage: telemetry"
    setr "telemetry.gfxclk_mhz" "$(read_counter debug.phx_pm_gfxclk)"
    setr "telemetry.busy_pct" "$(read_counter debug.phx_pm_busy)"
    setr "telemetry.socket_mw" "$(read_counter debug.phx_pm_socket_mw)"
    setr "telemetry.apu_mw" "$(read_counter debug.phx_pm_apu_mw)"
    setr "telemetry.gfx_temp_mc" "$(read_counter debug.phx_pm_gfx_temp)"
    setr "telemetry.vram_used_bytes" "$(read_counter debug.phx_vram_used_bytes)"
    setr "telemetry.nmtrust_hashes" "$(read_counter debug.nmtrust_hashes)"
    setr "telemetry.nmtrust_allowed" "$(read_counter debug.nmtrust_allowed)"
    setr "telemetry.nmtrust_passed" "$(read_counter debug.nmtrust_passed)"
    setr "telemetry.nmtrust_elsewhere" "$(read_counter debug.nmtrust_elsewhere)"

    say "stage: installed-app matrix (read-only)"
    local app
    for app in Safari "QuickTime Player" "Geekbench 7" FaceTime "Photo Booth" Zoom "Google Chrome"; do
        setr "apps.${app// /_}" "$(app_version "$app")"
    done

    setr "gate.all_counters_unchanged" "true"
    setr "gate.windowserver_pid_after" "$(pgrep -x WindowServer 2>/dev/null | head -n 1 || true)"
    STATUS="pass"
    emit_reports
    say "live benchmark OK"
}

if [ "$MODE" = "dry-run" ]; then
    dry_run
else
    live_run
fi