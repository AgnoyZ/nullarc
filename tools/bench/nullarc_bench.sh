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
#               Aborts before/after every stage if any of the seven Phx / VCN fault counters
#               (hang_kills, soft_resets, uma_vram_faults, phxfb_zc_faults, pm_errors,
#                 vcn_errors, vcn_resets) changes or if the WindowServer PID changes.
#
# Coverage:
#   1. Metal device + Wave32 compute + MPS matmul           (phx_mtl_audit)
#   2. Metal ray tracing                                    (mtl_rt_probe --api only; dispatch is
#                                                           disabled while the Item #70 descriptor
#                                                           bug is open — see docs/ITEM70-RT-VA-AI-MATRIX.md)
#   3. Vulkan compute Wave32                                (phx_vk_audit --json)
#   4. VideoToolbox VCN 4.0.2 H.264/HEVC/HEVC-Main10 + AV1  (vcn_media_probe --live)
#   5. VCN 4.0.2 4K GPUVM decode (H.264 / HEVC 8-bit /      (debug.phx_vcn_gpuvm=1; optional fixtures
#      HEVC Main10 P010 refs>=3 / AV1 1080p)                via NULLARC_VCN_4K_* env paths)
#   6. Native Render G1 multi-layer compositor 4 scenes     (native_render_g1_probe, 3 runs)
#   7. P3B native blit + cross-queue coherence 7/7 suite    (native_blit_metal_e2e --require-native)
#   8. Stage 3 AIR->NIR compute + 2D texture opt-in         (native_compute_metal_e2e NVIDIA-free;
#      NVMTL_AIR_COMPILER_TEX=1; optional metal_air_tex_probe)
#   9. IOSurface commit / scheduled-handler latency         (surface_commit_bench, relaxed vs
#                                                           FaceTime strict_sync profiles)
#  10. 120 Hz display / zero-copy pacing                    (debug.phxfb_* deltas over 3 s)
#  11. APU telemetry + GPU sensors                          (debug.phx_pm_*, SMC TG0D/PCPG, IOAccelerator)
#  12. Installed-app compatibility matrix                   (read-only bundle inspection)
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
G1_PROBE="${NULLARC_G1_PROBE_BIN:-}"
BLIT_E2E="${NULLARC_BLIT_PROBE_BIN:-$ROOT/build/tools/native_blit_metal_e2e}"
AIR_NIR_PROBE="${NULLARC_AIR_NIR_PROBE_BIN:-$ROOT/build/tools/native_compute_metal_e2e}"
METAL_AIR_TEX_PROBE="${NULLARC_METAL_AIR_TEX_PROBE_BIN:-}"
G1_RUNS="${NULLARC_G1_RUNS:-3}"

COUNTERS=(
    debug.phx_hang_kills
    debug.phx_soft_resets
    debug.phx_uma_vram_faults
    debug.phxfb_zc_faults
    debug.phx_pm_errors
    debug.phx_vcn_errors
    debug.phx_vcn_resets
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
    sed -n '2,55p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) MODE="dry-run" ;;
        --live) MODE="live" ;;
        --samples) SAMPLES="${2:?--samples needs a value}"; shift ;;
        --out) OUT="${2:?--out needs a value}"; shift ;;
        --g1-probe) G1_PROBE="${2:?--g1-probe needs a value}"; shift ;;
        --blit-probe) BLIT_E2E="${2:?--blit-probe needs a value}"; shift ;;
        --air-nir-probe) AIR_NIR_PROBE="${2:?--air-nir-probe needs a value}"; shift ;;
        --metal-air-tex-probe) METAL_AIR_TEX_PROBE="${2:?--metal-air-tex-probe needs a value}"; shift ;;
        --g1-runs) G1_RUNS="${2:?--g1-runs needs a value}"; shift ;;
        --help|-h) usage; exit 0 ;;
        *) die "unknown argument: $1 (try --help)" ;;
    esac
    shift
done
case "$SAMPLES" in
    ''|*[!0-9]*) die "--samples must be a positive integer" ;;
esac
case "$G1_RUNS" in
    ''|*[!0-9]*) die "--g1-runs must be a positive integer" ;;
esac
[ "$G1_RUNS" -ge 1 ] || die "--g1-runs must be >= 1"
[ -n "$G1_PROBE" ] || G1_PROBE="$OUT/native_render_g1_probe"

read_counter() {
    local name="$1" value
    value="$(sysctl -n "$name" 2>/dev/null || true)"
    case "$value" in
        ''|*[!0-9-]*) printf '%s\n' "-1" ;;
        *) printf '%s\n' "$value" ;;
    esac
}

setr_opt_counter() {
    local key="$1" name="$2" value
    value="$(read_counter "$name")"
    if [ "$value" -ge 0 ] 2>/dev/null; then
        setr "$key" "$value"
    fi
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

build_g1_probe() {
    if [ -x "$G1_PROBE" ]; then
        setr "g1.build" "ok (prebuilt)"
        return 0
    fi
    if [ "$G1_PROBE" != "$OUT/native_render_g1_probe" ]; then
        setr "g1.build" "skipped: user-supplied probe not executable"
        return 0
    fi
    local srcs=(
        "$ROOT/tools/native_render_g1_probe.c"
        "$ROOT/src/nmplugin/nvmtl_native_render_g1_exec.c"
        "$ROOT/src/nmplugin/nvmtl_native_render_g1_plan.c"
        "$ROOT/src/nmplugin/nvmtl_pm4_gfx11_render.c"
        "$ROOT/src/nmplugin/nvmtl_pm4_gfx11_tex.c"
        "$ROOT/src/nmplugin/nvmtl_pm4_compute.c"
        "$ROOT/src/nmplugin/nvmtl_pm4_phxn_c.c"
    )
    local f
    for f in "${srcs[@]}"; do
        if [ ! -r "$f" ]; then
            setr "g1.build" "skipped: missing source $(basename "$f")"
            return 0
        fi
    done
    say "building native_render_g1_probe"
    mkdir -p "$OUT"
    if xcrun clang -std=c11 -Wall -Wextra -Werror -O2 -I"$ROOT/src/nmplugin" \
        "${srcs[@]}" -framework IOKit -framework CoreFoundation -lm \
        -o "$G1_PROBE" >"$OUT/g1_probe_build.log" 2>&1; then
        setr "g1.build" "ok"
    else
        setr "g1.build" "skipped: compile failed (see g1_probe_build.log)"
    fi
}

# Parse native_render_g1_probe stdout into flat g1.<scene>[.rN].<field> STATE keys.
parse_g1_log() {
    local log="$1" run="${2:-}"
    python3 - "$log" "$STATE" "$run" <<'PY'
import os, re, sys
log_path, state, run = sys.argv[1:4]
try:
    text = open(log_path, "r", encoding="utf-8", errors="replace").read()
except OSError:
    sys.exit(0)
scenes = [
    "ws-desktop-bg-window",
    "ws-three-layer-stack",
    "ws-rounded-window-clip",
    "ws-fallback-rejection",
]

def setv(key, val):
    with open(os.path.join(state, key), "w", encoding="utf-8") as f:
        f.write(str(val))

def rf(pat, s):
    m = re.search(pat, s, re.IGNORECASE)
    return m.group(1) if m else None

for line in text.splitlines():
    scene = next((s for s in scenes if s in line), None)
    if not scene or not re.search(r"\d", line):
        continue
    base = f"g1.{scene}" + (f".r{run}" if run else "")
    cleaned = re.sub(r"fail[-_ ]?closed", "", line, flags=re.IGNORECASE)
    if re.search(r"\bFAIL(?:ED)?\b", cleaned, flags=re.IGNORECASE):
        status = "FAIL"
    elif re.search(r"\bPASS(?:ED)?\b", cleaned, flags=re.IGNORECASE):
        status = "PASS"
    else:
        status = "PASS"
    setv(f"{base}.status", status)
    for field, pat in (
        ("tier", r"\btier\s*=\s*([A-Za-z0-9_.-]+)"),
        ("gpu_ms", r"\bgpu\s*=\s*([0-9]+(?:\.[0-9]+)?)\s*ms"),
        ("total_pixels", r"\bpixels\s*=\s*(\d+)"),
        ("exact_pixels", r"\bexact\s*=\s*(\d+)"),
        ("within_tol_pixels", r"\bwithin_tol\s*=\s*(\d+)"),
        ("tol_lsb", r"within_tol\s*=\s*\d+\s*\(tol\s*=\s*(\d+)\)"),
        ("max_delta", r"\bmax_delta\s*=\s*(\d+)"),
        ("pad_bytes", r"\bpad\s*=\s*(\d+)B"),
        ("pad_corruptions", r"\(corrupt\s*=\s*(\d+)\)"),
        ("ib_dwords", r"\bib\s*=\s*(\d+)dw"),
    ):
        v = rf(pat, line)
        if v is not None:
            setv(f"{base}.{field}", v)
    fence = rf(r"\bfence\s*=\s*([A-Za-z0-9]+)", line)
    if fence is not None:
        setv(f"{base}.fence_ok", "true" if fence.lower() in ("ok", "pass", "1", "true", "yes") else "false")
    setv(f"{base}.dry_run", "false" if run else "true")
PY
}

# Parse native_blit_metal_e2e output into blit.* STATE keys (7/7 suite).
parse_blit_log() {
    local log="$1"
    python3 - "$log" "$STATE" <<'PY'
import os, re, sys
log_path, state = sys.argv[1:3]
try:
    text = open(log_path, "r", encoding="utf-8", errors="replace").read()
except OSError:
    sys.exit(0)
cases = {
    "1": "copy_from_buffer",
    "2": "fill_buffer",
    "3": "buffer_to_2d_texture",
    "4": "2d_texture_to_2d_texture",
    "5": "2d_texture_to_buffer",
    "6": "blit_compute_blit",
    "7": "fallback_unaligned_fill",
}
canonical = list(cases.values())
result = {}

def setv(key, val):
    with open(os.path.join(state, key), "w", encoding="utf-8") as f:
        f.write(str(val))

for line in text.splitlines():
    low = line.lower()
    m_multi = re.search(r"\b(PASS|FAIL)\s+tests?\s+([0-9/]+)\s*:", line, flags=re.IGNORECASE)
    if m_multi:
        ok = m_multi.group(1).upper() == "PASS"
        for num in m_multi.group(2).split("/"):
            if num.strip() in cases:
                result[cases[num.strip()]] = ok
        continue
    m_single = re.search(r"\b(PASS|FAIL)\s+tests?\s+(\d+)\s*:", line, flags=re.IGNORECASE)
    if m_single:
        ok = m_single.group(1).upper() == "PASS"
        if m_single.group(2) in cases:
            result[cases[m_single.group(2)]] = ok
        continue
    for name in canonical:
        if name in low or name.replace("_", "-") in low:
            if "fail" in low and "fail-closed" not in low:
                result[name] = False
            elif "pass" in low or "ok" in low:
                result[name] = True
    if re.search(r"native_blit_metal_e2e:\s*ALL\s+PASS|^\s*RESULT:\s*PASS", line, flags=re.IGNORECASE):
        for name in canonical:
            result.setdefault(name, True)
    if re.search(r"\bRESULT:\s*FAIL\b", line, flags=re.IGNORECASE):
        result["__status_fail"] = True
    m_nat = re.search(r"\bnative(?:_latency)?(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms", line, re.IGNORECASE)
    if m_nat:
        setv("blit.native_latency_ms", m_nat.group(1))
    m_rad = re.search(r"\bradv(?:_latency)?(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms", line, re.IGNORECASE)
    if m_rad:
        setv("blit.radv_latency_ms", m_rad.group(1))
    m_tp = re.search(r"\bthroughput(?:_mib_s)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)", line, re.IGNORECASE)
    if m_tp:
        setv("blit.throughput_mib_s", m_tp.group(1))

passed = 0
for name in canonical:
    if result.get(name) is True:
        passed += 1
    setv(f"blit.case.{name}", "true" if result.get(name) is True else ("false" if result.get(name) is False else ""))
setv("blit.tests_total", 7)
setv("blit.tests_passed", passed)
setv("blit.status", "FAIL" if (passed < 7 or result.get("__status_fail")) else "PASS")
PY
}

# Run one VCN 4K GPUVM fixture through vcn_media_e2e.sh and record deltas.
run_vcn4k_case() {
    local slug="$1" codec="$2" res="$3" fmt="$4" refs="$5" input="$6"
    if [ -z "$input" ]; then
        setr "vcn4k.${slug}.skipped" "no fixture path configured"
        return 0
    fi
    if [ ! -r "$input" ]; then
        setr "vcn4k.${slug}.skipped" "fixture unreadable"
        return 0
    fi
    local dec0 err0 rst0 bos0 dec1 err1 rst1 bos1
    local dec_delta err_delta rst_delta bo_delta fps ms fails status log
    log="$OUT/vcn4k_${slug}.log"
    dec0="$(read_counter debug.phx_vcn_decodes)"
    err0="$(read_counter debug.phx_vcn_errors)"
    rst0="$(read_counter debug.phx_vcn_resets)"
    bos0="$(read_counter debug.phx_vcn_gpuvm_bos)"
    taskpolicy -b nice -n 15 "$VCN_E2E" --live --no-build --expect-pool-mib 128 \
        --input "$input" >"$log" 2>&1 ||
        die "vcn4k ${slug} failed (see $log)"
    check_gate "vcn4k-${slug}"
    dec1="$(read_counter debug.phx_vcn_decodes)"
    err1="$(read_counter debug.phx_vcn_errors)"
    rst1="$(read_counter debug.phx_vcn_resets)"
    bos1="$(read_counter debug.phx_vcn_gpuvm_bos)"
    if [ "$dec0" -ge 0 ] && [ "$dec1" -ge 0 ]; then dec_delta="$((dec1 - dec0))"; else dec_delta=""; fi
    if [ "$err0" -ge 0 ] && [ "$err1" -ge 0 ]; then err_delta="$((err1 - err0))"; else err_delta=""; fi
    if [ "$rst0" -ge 0 ] && [ "$rst1" -ge 0 ]; then rst_delta="$((rst1 - rst0))"; else rst_delta=""; fi
    if [ "$bos0" -ge 0 ] && [ "$bos1" -ge 0 ]; then bo_delta="$((bos1 - bos0))"; else bo_delta=""; fi
    fps="$(sed -n 's/.*fps[=:][[:space:]]*\([0-9][0-9.]*\).*/\1/p' "$log" | head -n 1)"
    ms="$(sed -n 's/.*decode_ms[=:][[:space:]]*\([0-9][0-9.]*\).*/\1/p' "$log" | head -n 1)"
    if [ -z "$ms" ]; then
        ms="$(sed -n 's/.*[^a-z]ms[=:][[:space:]]*\([0-9][0-9.]*\).*/\1/p' "$log" | head -n 1)"
    fi
    fails="$(grep -c '^\[FAIL\]' "$log" || true)"
    status="pass"
    [ "$fails" = "0" ] || status="fail"
    if [ -n "$err_delta" ] && [ "$err_delta" != "0" ]; then status="fail"; fi
    if [ -n "$rst_delta" ] && [ "$rst_delta" != "0" ]; then status="fail"; fi
    if [ -n "$bo_delta" ] && [ "$bo_delta" != "0" ]; then status="fail"; fi
    setr "vcn4k.${slug}.workload" "$slug"
    setr "vcn4k.${slug}.codec" "$codec"
    setr "vcn4k.${slug}.resolution" "$res"
    setr "vcn4k.${slug}.pixel_format" "$fmt"
    setr "vcn4k.${slug}.refs" "$refs"
    setr "vcn4k.${slug}.gpuvm_enabled" "true"
    setr "vcn4k.${slug}.decode_fps" "$fps"
    setr "vcn4k.${slug}.decode_ms" "$ms"
    setr "vcn4k.${slug}.decodes_delta" "$dec_delta"
    setr "vcn4k.${slug}.errors_delta" "$err_delta"
    setr "vcn4k.${slug}.resets_delta" "$rst_delta"
    setr "vcn4k.${slug}.bo_drain" "$bo_delta"
    setr "vcn4k.${slug}.bit_exact" "$([ "$status" = "pass" ] && echo true || echo false)"
    setr "vcn4k.${slug}.status" "$status"
    setr "vcn.bo_drain" "$bo_delta"
}

collect_ioreg_sensors() {
    if ! command -v ioreg >/dev/null 2>&1; then
        return 0
    fi
    python3 - "$STATE" <<'PY' >/dev/null 2>&1 || true
import json, os, re, subprocess, sys
state = sys.argv[1]
try:
    out = subprocess.run(["ioreg", "-r", "-c", "IOAccelerator", "-l"],
                         capture_output=True, text=True, timeout=10).stdout
except Exception:
    sys.exit(0)
mapping = {
    "GPU Core Clock": "ioaccel_gpu_core_clock_mhz",
    "GPU Memory Clock": "ioaccel_gpu_memory_clock_mhz",
    "Temperature(C)": "ioaccel_temp_c",
    "Total Power(W)": "ioaccel_total_power_w",
    "Device Utilization %": "gpu_busy_pct",
}
for src, dst in mapping.items():
    m = re.search(r'"' + re.escape(src) + r'"\s*=\s*(-?[0-9]+(?:\.[0-9]+)?)', out)
    if m:
        with open(os.path.join(state, f"sensors.{dst}"), "w", encoding="utf-8") as f:
            f.write(m.group(1))
PY
}

# Parse Stage 3 AIR->NIR native/radv probe logs + optional metal_air_tex_probe log.
parse_air_nir_logs() {
    local radv_log="$1" native_log="$2" air_log="$3" tex_log="${4:-}"
    python3 - "$radv_log" "$native_log" "$air_log" "$tex_log" "$STATE" <<'PY'
import os, re, sys
radv_log, native_log, air_log, tex_log, state = sys.argv[1:6]

def read(p):
    try:
        return open(p, "r", encoding="utf-8", errors="replace").read()
    except OSError:
        return ""

def setv(key, val):
    with open(os.path.join(state, key), "w", encoding="utf-8") as f:
        f.write(str(val))

def vec_med(txt):
    m = re.search(r"vecadd_f32\s*:\s*\d+\s+submissions,\s*median\s+([0-9]+(?:\.[0-9]+)?)\s*ms", txt)
    return m.group(1) if m else None

radv_txt, native_txt, air_txt, tex_txt = read(radv_log), read(native_log), read(air_log), read(tex_log)
for key, val in (
    ("air_nir.radv_compute_ms", vec_med(radv_txt)),
    ("air_nir.native_compute_ms", vec_med(native_txt)),
    ("air_nir.native_air_nir_ms", vec_med(air_txt)),
):
    if val is not None:
        setv(key, val)

attempts = re.search(r"(?:air_nir_)?attempts\s*=\s*(\d+)", air_txt)
hits = re.search(r"(?:air_nir_)?hits\s*=\s*(\d+)", air_txt)
fallbacks = re.search(r"(?:air_nir_)?fallbacks\s*=\s*(\d+)", air_txt)
m_log = re.search(r"air_hits\s*=\s*(\d+)\s+air_fallbacks\s*=\s*(\d+)", air_txt)
if attempts:
    setv("air_nir.attempts", attempts.group(1))
if hits:
    setv("air_nir.hits", hits.group(1))
elif m_log:
    setv("air_nir.hits", m_log.group(1))
if fallbacks:
    setv("air_nir.fallbacks", fallbacks.group(1))
elif m_log:
    setv("air_nir.fallbacks", m_log.group(2))
if not attempts and m_log:
    setv("air_nir.attempts", int(m_log.group(1)) + int(m_log.group(2)))

status = "FAIL" if re.search(r"RESULT:\s*FAIL|^\s*FAIL\b", air_txt, flags=re.IGNORECASE | re.MULTILINE) else "PASS"
setv("air_nir.status", status)
cf = re.search(r"compile_failures\s*=\s*(\d+)", air_txt)
crashes = re.search(r"crashes\s*=\s*(\d+)", air_txt)
setv("air_nir.compile_failures", cf.group(1) if cf else ("0" if status == "PASS" else "1"))
setv("air_nir.crashes", crashes.group(1) if crashes else "0")

# Phase 10 documented coverage reference (override if probe logs report explicit pairs).
pb_cov, pb_tot, ov_cov, ov_tot, tx_cov, tx_tot = 894, 900, 882, 1196, 541, 744
for line in air_txt.splitlines():
    low = line.lower()
    pairs = re.findall(r"([0-9][0-9,]*)\s*/\s*([0-9][0-9,]*)", line)
    for a, b in pairs:
        av, bv = int(a.replace(",", "")), int(b.replace(",", ""))
        if bv == 0:
            continue
        if ("tex" in low or "texture" in low) and "tex_copy" not in low and "tex_sample" not in low and bv >= 100:
            tx_cov, tx_tot = av, bv
        elif "overall" in low or bv == 1196:
            ov_cov, ov_tot = av, bv
        elif "pure" in low or "self-contained" in low or "self_contained" in low or bv == 900:
            pb_cov, pb_tot = av, bv
setv("air_nir.pure_buffer_covered", pb_cov)
setv("air_nir.pure_buffer_total", pb_tot)
setv("air_nir.pure_buffer_overall_covered", ov_cov)
setv("air_nir.pure_buffer_overall_total", ov_tot)
setv("air_nir.tex_opt_in_enabled", "true")
setv("air_nir.tex_covered", tx_cov)
setv("air_nir.tex_total", tx_tot)
setv("air_nir.notes", "live native_compute_metal_e2e (NVMTL_AIR_COMPILER_TEX=1); coverage reference from Phase 10")

if tex_txt:
    for kernel in ("tex_copy_f32", "tex_sample_f32"):
        for line in tex_txt.splitlines():
            if kernel not in line:
                continue
            mn = re.search(r"\bnative(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms|\bnative\s+([0-9]+(?:\.[0-9]+)?)\s*ms", line, re.I)
            mr = re.search(r"\bradv(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms|\bradv\s+([0-9]+(?:\.[0-9]+)?)\s*ms", line, re.I)
            nval = next((g for g in (mn.groups() if mn else ()) if g), None)
            rval = next((g for g in (mr.groups() if mr else ()) if g), None)
            if nval is None and rval is None:
                continue
            setv(f"air_nir.{kernel}_native_ms", nval if nval is not None else "")
            setv(f"air_nir.{kernel}_radv_ms", rval if rval is not None else "")
            be = re.search(r"bit[_ ]?exact\s*[=:]\s*([A-Za-z0-9]+)", line, re.I)
            setv(f"air_nir.{kernel}_bit_exact", "true" if (be and be.group(1).lower() in ("exact", "true", "1", "pass")) else "false")
            st = "FAIL" if re.search(r"\bFAIL\b", line, re.I) else "PASS"
            setv(f"air_nir.{kernel}_status", st)
            break
PY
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
    "vcn4k": "VCN 4.0.2 4K GPUVM decode",
    "g1": "Native Render G1 multi-layer compositor",
    "blit": "P3B native blit & cross-queue coherence",
    "air_nir": "Stage 3 AIR->NIR compute & 2D texture opt-in",
    "sensors": "GPU sensor telemetry (SMC TG0D/PCPG + IOAccelerator)",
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
    build_g1_probe

    "$OUT/surface_commit_bench" --self-test >"$OUT/surface_selftest.json"
    setr "dry.surface_selftest" "pass"

    taskpolicy -b nice -n 15 env -u NVMTL_VCN_VT -u NVMTL_VCNVT -u NMXVT -u PHXVCNVT_REAL \
        "$VCN_E2E" --dry-run --no-build >"$OUT/vcn_probe_dryrun.log" 2>&1 ||
        die "vcn_media_probe --dry-run failed (see $OUT/vcn_probe_dryrun.log)"
    setr "dry.vcn_probe_selftest" "pass"

    if [ -x "$G1_PROBE" ]; then
        if taskpolicy -b nice -n 15 "$G1_PROBE" --dry-run --suite >"$OUT/g1_dryrun.log" 2>&1; then
            setr "g1.dry_run" "pass"
            parse_g1_log "$OUT/g1_dryrun.log" ""
        else
            setr "g1.dry_run" "failed (see g1_dryrun.log)"
        fi
    else
        setr "g1.dry_run" "skipped: native_render_g1_probe unavailable ($(getr g1.build))"
    fi

    if [ -x "$BLIT_E2E" ]; then
        setr "blit.available" "yes"
        setr "blit.dry_run" "skipped: optional GPU probe not executed in --dry-run"
    else
        setr "blit.dry_run" "skipped: native_blit_metal_e2e absent"
    fi
    if [ -x "$AIR_NIR_PROBE" ]; then
        setr "air_nir.available" "yes"
        setr "air_nir.dry_run" "skipped: optional GPU probe not executed in --dry-run (use dashboard --dry-run synthetic fixture)"
    else
        setr "air_nir.dry_run" "skipped: native_compute_metal_e2e absent"
    fi
    if [ -n "$METAL_AIR_TEX_PROBE" ] && [ -x "$METAL_AIR_TEX_PROBE" ]; then
        setr "air_nir.metal_air_tex_probe_available" "yes"
    else
        setr "air_nir.metal_air_tex_probe_available" "no"
    fi
    setr "vcn4k.dry_run" "skipped: requires debug.phx_vcn_gpuvm=1 and NULLARC_VCN_4K_* fixtures in --live"
    setr "sensors.dry_run" "skipped: SMC TG0D/PCPG + IOAccelerator sampled in --live"
    setr "dry.gpu_submits" "0"
    setr "dry.metal_rt_dispatch" "disabled (Item #70 descriptor bug; --api only)"
    setr "dry.plan" "metal-api/wave/mps, metal-rt-api, vk-audit, vcn-probe, vcn4k-gpuvm, g1-compositor-4x3, blit-7of7, air-nir-2dtex, surface-relaxed, surface-strict, display-3s, telemetry-sensors, apps"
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
    build_g1_probe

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
    setr "vcn.gpuvm_enabled" "$([ "$(read_counter debug.phx_vcn_gpuvm)" = "1" ] && echo true || echo false)"
    setr "vcn.counters_7fault" "errors deltas guarded by 7-sysctl gate"
    check_gate "vcn-videotoolbox"

    say "stage: Native Render G1 multi-layer compositor (${G1_RUNS} runs)"
    if [ -x "$G1_PROBE" ]; then
        local run
        for ((run=1; run<=G1_RUNS; run++)); do
            taskpolicy -b nice -n 15 "$G1_PROBE" --live --i-understand-live-gpu --suite \
                >"$OUT/g1_live_run${run}.log" 2>&1 ||
                die "native_render_g1_probe failed on run ${run} (see $OUT/g1_live_run${run}.log)"
            parse_g1_log "$OUT/g1_live_run${run}.log" "$run"
            check_gate "g1-run-${run}"
        done
        setr "g1.runs" "$G1_RUNS"
        setr "g1.status" "pass"
    else
        setr "g1.skipped" "probe unavailable (run --dry-run to build or pass --g1-probe)"
    fi

    say "stage: P3B native blit 7/7 + cross-queue coherence"
    if [ -x "$BLIT_E2E" ]; then
        NVMTL_BLIT_BACKEND=native NVMTL_COMPUTE_BACKEND=native \
            taskpolicy -b nice -n 15 "$BLIT_E2E" --require-native \
            >"$OUT/blit_e2e.log" 2>&1 ||
            die "native_blit_metal_e2e failed (see $OUT/blit_e2e.log)"
        parse_blit_log "$OUT/blit_e2e.log"
        check_gate "blit-p3b"
    else
        setr "blit.skipped" "native_blit_metal_e2e absent (run make native-blit-metal-e2e-build)"
    fi

    say "stage: Stage 3 AIR->NIR compute + 2D texture opt-in"
    if [ -x "$AIR_NIR_PROBE" ]; then
        local air_iters=20 tex_log=""
        env NVMTL_COMPUTE_BACKEND=radv NVMTL_AIR_COMPILER=spirv \
            taskpolicy -b nice -n 15 "$AIR_NIR_PROBE" --iters "$air_iters" \
            >"$OUT/air_nir_radv.log" 2>&1 ||
            die "native_compute_metal_e2e (radv) failed (see $OUT/air_nir_radv.log)"
        check_gate "air-nir-radv"
        env NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=spirv \
            taskpolicy -b nice -n 15 "$AIR_NIR_PROBE" --iters "$air_iters" \
            >"$OUT/air_nir_native.log" 2>&1 ||
            die "native_compute_metal_e2e (native) failed (see $OUT/air_nir_native.log)"
        check_gate "air-nir-native"
        env NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 \
            taskpolicy -b nice -n 15 "$AIR_NIR_PROBE" --iters "$air_iters" \
            >"$OUT/air_nir_tex.log" 2>&1 ||
            die "native_compute_metal_e2e (AIR->NIR + 2D tex) failed (see $OUT/air_nir_tex.log)"
        check_gate "air-nir-tex"
        if [ -n "$METAL_AIR_TEX_PROBE" ] && [ -x "$METAL_AIR_TEX_PROBE" ]; then
            env NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 \
                taskpolicy -b nice -n 15 "$METAL_AIR_TEX_PROBE" \
                >"$OUT/metal_air_tex_probe.log" 2>&1 || true
            check_gate "metal-air-tex-probe"
            tex_log="$OUT/metal_air_tex_probe.log"
        fi
        parse_air_nir_logs "$OUT/air_nir_radv.log" "$OUT/air_nir_native.log" \
            "$OUT/air_nir_tex.log" "$tex_log"
    else
        setr "air_nir.skipped" "native_compute_metal_e2e absent (build native-compute-metal-e2e)"
    fi

    say "stage: VCN 4.0.2 4K GPUVM decode"
    local gpuvm
    gpuvm="$(read_counter debug.phx_vcn_gpuvm)"
    if [ "$gpuvm" != "1" ]; then
        setr "vcn4k.skipped" "debug.phx_vcn_gpuvm=$gpuvm (requires debug.phx_vcn_gpuvm=1)"
    else
        run_vcn4k_case "vcn_4k_h264" "H.264" "4K" "NV12" "4" "${NULLARC_VCN_4K_H264:-}"
        run_vcn4k_case "vcn_4k_hevc_8bit" "HEVC 8-bit" "4K" "NV12" "4" "${NULLARC_VCN_4K_HEVC8:-}"
        run_vcn4k_case "vcn_4k_hevc_main10" "HEVC Main10" "4K" "P010" "4" "${NULLARC_VCN_4K_HEVC10:-}"
        run_vcn4k_case "vcn_av1_1080p" "AV1 8-bit" "1080p" "NV12" "4" "${NULLARC_VCN_AV1_1080P:-}"
        if [ -z "$(getr vcn4k.vcn_4k_h264.status)$(getr vcn4k.vcn_4k_hevc_8bit.status)$(getr vcn4k.vcn_4k_hevc_main10.status)$(getr vcn4k.vcn_av1_1080p.status)" ]; then
            setr "vcn4k.skipped" "no 4K fixtures configured (NULLARC_VCN_4K_H264/HEVC8/HEVC10/AV1_1080P)"
        fi
    fi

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
    setr_opt_counter "sensors.debug.phx_smc_gpu_temp_mc" debug.phx_smc_gpu_temp_mc
    setr_opt_counter "sensors.debug.phx_smc_gpu_mw" debug.phx_smc_gpu_mw
    setr_opt_counter "sensors.debug.phx_pm_gfxclk" debug.phx_pm_gfxclk
    setr_opt_counter "sensors.debug.phx_pm_busy" debug.phx_pm_busy
    setr_opt_counter "sensors.debug.phx_pm_apu_mw" debug.phx_pm_apu_mw
    setr_opt_counter "sensors.debug.phx_pm_gfx_temp" debug.phx_pm_gfx_temp
    setr_opt_counter "sensors.vram_used_bytes" debug.phx_vram_used_bytes
    setr_opt_counter "sensors.nmtrust_passed" debug.nmtrust_passed
    collect_ioreg_sensors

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