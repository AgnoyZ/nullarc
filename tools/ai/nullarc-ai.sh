#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# nullarc-ai.sh — safety-interlocked launcher for local RADV Vulkan LLM inference
# on the AMD Radeon 780M (gfx1103) macOS bring-up stack.
#
# The 780M RDNA3 bring-up only supports Wave32 compute safely.  This wrapper
# refuses to launch any inference process unless:
#   * RADV_PERFTEST contains cswave32 (injected only when the caller left it unset),
#   * NVMTL_COMPUTE_WAVE_SIZE is 32,
#   * the Vulkan ICD is the verified RADV Darwin radeon ICD (no MoltenVK /
#     SwiftShader / lavapipe fallback),
#   * a runtime compute probe proves the effective wave width is 32
#     (RADV reports subgroupSize=64 even under cswave32, so the property alone
#     is not proof),
#   * the live Phx health counters are clean before and after the run,
#   * the model/GPU-layer request fits the configured UMA/GTT budget.
#
# Usage:
#   tools/ai/nullarc-ai.sh preflight [--model FILE]
#   tools/ai/nullarc-ai.sh audit
#   tools/ai/nullarc-ai.sh run --model FILE --prompt "..." [-n 64]
#   tools/ai/nullarc-ai.sh bench --model FILE [--cpu-baseline]
#   tools/ai/nullarc-ai.sh run --model FILE --dry-run
#
# Environment defaults (all optional):
#   NULLARC_AI_BUILD_DIR        build/report directory (default: <repo>/build/ai)
#   NULLARC_AI_ICD              RADV ICD JSON (default: /Library/GPUBundles/nvmtl/radeon_icd.json)
#   NULLARC_AI_VULKAN_LOADER    libvulkan loader dylib (default: /Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib)
#   NULLARC_AI_VULKAN_HEADERS   Vulkan-Headers include dir (default: $HOME/gpu/Vulkan-Headers/include)
#   NULLARC_AI_AUDIT_BIN        prebuilt phx_vk_audit binary (otherwise auto-built)
#   NULLARC_AI_LLAMA_CLI        llama-cli binary (default: llama-cli on PATH)
#   NULLARC_AI_LLAMA_BENCH      llama-bench binary (default: llama-bench on PATH)
#   NULLARC_AI_SYSCTL           sysctl binary (default: sysctl)
#   NULLARC_AI_MAX_GPU_MB       weight+reserve cap in MiB (default: 1800)
#   NULLARC_AI_REQUIRE_PHX      1 to require live Phx counters (default: 1)
#
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)

BUILD_DIR=${NULLARC_AI_BUILD_DIR:-"$REPO_ROOT/build/ai"}
ICD_JSON=${NULLARC_AI_ICD:-/Library/GPUBundles/nvmtl/radeon_icd.json}
LOADER_LIB=${NULLARC_AI_VULKAN_LOADER:-/Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib}
VULKAN_HEADERS=${NULLARC_AI_VULKAN_HEADERS:-"$HOME/gpu/Vulkan-Headers/include"}
AUDIT_BIN=${NULLARC_AI_AUDIT_BIN:-}
LLAMA_CLI=${NULLARC_AI_LLAMA_CLI:-llama-cli}
LLAMA_BENCH=${NULLARC_AI_LLAMA_BENCH:-llama-bench}
SYSCTL_BIN=${NULLARC_AI_SYSCTL:-sysctl}
MAX_GPU_MB=${NULLARC_AI_MAX_GPU_MB:-1800}
REQUIRE_PHX=${NULLARC_AI_REQUIRE_PHX:-1}

COUNTER_KEYS="debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_pm_errors"

MODE=""
MODEL=""
NGL=99
CTX=2048
THREADS=4
SEED=42
TEMP=0
NPREDICT=64
PROMPT="What is the capital of France? Answer in one short sentence."
REPS=3
PP=128
TG=64
CPU_BASELINE=1
INTERACTIVE=0
DRY_RUN=0
QUIET=0
JSON_OUT=0
REPORT_DIR=""
EXTRA=()
CMD=()

die() {
    printf 'nullarc-ai: ERROR: %s\n' "$*" >&2
    exit 2
}

warn() {
    printf 'nullarc-ai: WARN: %s\n' "$*" >&2
}

info() {
    [ "$QUIET" = 1 ] || printf 'nullarc-ai: %s\n' "$*" >&2
}

usage() {
    sed -n '2,60p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

stat_size_bytes() {
    if stat -f%z "$1" >/dev/null 2>&1; then
        stat -f%z "$1"
    else
        wc -c <"$1" | tr -d ' '
    fi
}

lower() {
    printf '%s' "$1" | tr 'A-Z' 'a-z'
}

need_numeric() {
    name=$1
    value=$2
    case "$value" in
        ''|*[!0-9]*) die "$name must be a non-negative integer (got '$value')" ;;
    esac
}

require_tool() {
    name=$1
    command -v "$name" >/dev/null 2>&1 || die "required tool not found: $name"
}

require_binary() {
    path=$1
    case "$path" in
        */*) [ -x "$path" ] || die "not executable: $path" ;;
        *) require_tool "$path" ;;
    esac
}

# ---------------------------------------------------------------------------
# Static safety interlocks
# ---------------------------------------------------------------------------

check_wave_env() {
    if [ -z "${RADV_PERFTEST+x}" ]; then
        export RADV_PERFTEST=cswave32
        info "RADV_PERFTEST was unset; injected cswave32"
    else
        low=$(lower "$RADV_PERFTEST")
        case ",$low," in
            *,cswave32,*) : ;;
            *) die "RADV_PERFTEST='$RADV_PERFTEST' does not enable cswave32; refusing to launch unpinned compute" ;;
        esac
        case ",$low," in
            *,cswave64,*|*,wave64,*)
                die "RADV_PERFTEST='$RADV_PERFTEST' requests Wave64; the 780M interlock forbids it" ;;
        esac
    fi

    if [ -z "${NVMTL_COMPUTE_WAVE_SIZE+x}" ]; then
        export NVMTL_COMPUTE_WAVE_SIZE=32
        info "NVMTL_COMPUTE_WAVE_SIZE was unset; injected 32"
    else
        [ "$NVMTL_COMPUTE_WAVE_SIZE" = "32" ] || \
            die "NVMTL_COMPUTE_WAVE_SIZE='$NVMTL_COMPUTE_WAVE_SIZE' must be 32"
    fi

    if [ -n "${NVMTL_ALLOW_NN+x}" ] && [ -n "$NVMTL_ALLOW_NN" ]; then
        low=$(lower "$NVMTL_ALLOW_NN")
        case "$low" in
            1|all|'*'|yes|true|on)
                die "NVMTL_ALLOW_NN='$NVMTL_ALLOW_NN' enables unguarded Metal/CoreML NN; not permitted on the 780M" ;;
        esac
        if printf '%s' "$low" | grep -q 'llama\|ggml\|ollama'; then
            die "NVMTL_ALLOW_NN='$NVMTL_ALLOW_NN' allow-lists the inference process; use Vulkan only"
        fi
        warn "NVMTL_ALLOW_NN is set; this RADV Vulkan path does not use NVMTL NN"
    fi
}

icd_library_path() {
    sed -n 's/.*"library_path"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$1" | head -n 1
}

validate_icd_file() {
    file=$1
    [ -r "$file" ] || die "Vulkan ICD JSON is not readable: $file"
    lib=$(icd_library_path "$file")
    [ -n "$lib" ] || die "cannot parse library_path from ICD: $file"
    low=$(lower "$lib")
    case "$low" in
        *molten*|*swift*|*lavapipe*|*lvp*)
            die "ICD '$file' points at a non-RADV driver ($lib); refusing silent fallback" ;;
    esac
    base=$(basename "$lib")
    case "$base" in
        *vulkan_radeon*) : ;;
        *) die "ICD '$file' is not the verified RADV radeon ICD (library_path=$lib)" ;;
    esac
    [ -r "$lib" ] || die "RADV driver library is not readable: $lib"
    ICD_LIB=$lib
}

resolve_icd() {
    v1=${VK_ICD_FILENAMES-}
    v2=${VK_DRIVER_FILES-}
    if [ -n "$v1" ] && [ -n "$v2" ] && [ "$v1" != "$v2" ]; then
        die "VK_ICD_FILENAMES and VK_DRIVER_FILES disagree ('$v1' vs '$v2')"
    fi
    if [ -n "$v1" ]; then
        ICD_JSON=$v1
    elif [ -n "$v2" ]; then
        ICD_JSON=$v2
    fi
    validate_icd_file "$ICD_JSON"

    if [ ! -r "$LOADER_LIB" ]; then
        dir=$(dirname "$ICD_LIB")
        found=""
        for cand in "$dir"/libvulkan.1*.dylib; do
            [ -r "$cand" ] && found=$cand
        done
        [ -n "$found" ] || die "no readable Vulkan loader dylib next to $ICD_LIB"
        LOADER_LIB=$found
    fi
    [ -r "$LOADER_LIB" ] || die "Vulkan loader is not readable: $LOADER_LIB"
}

prepare_vulkan_env() {
    mkdir -p "$BUILD_DIR/vulkan-lib"
    ln -sf "$LOADER_LIB" "$BUILD_DIR/vulkan-lib/libvulkan.1.dylib"
    ln -sf "$LOADER_LIB" "$BUILD_DIR/vulkan-lib/libvulkan.dylib"
    export VK_ICD_FILENAMES=$ICD_JSON
    export VK_DRIVER_FILES=$ICD_JSON
    export DYLD_LIBRARY_PATH="$BUILD_DIR/vulkan-lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
}

check_ngl_and_budget() {
    need_numeric "--ngl" "$NGL"
    [ "$NGL" -le 99 ] || die "--ngl must be between 0 and 99 (got $NGL)"
    need_numeric "--max-gpu-mb" "$MAX_GPU_MB"
    [ "$MAX_GPU_MB" -ge 512 ] || die "--max-gpu-mb must be at least 512 (got $MAX_GPU_MB)"
    need_numeric "--ctx-size" "$CTX"
    [ "$CTX" -ge 128 ] || die "--ctx-size must be at least 128 (got $CTX)"

    [ -n "$MODEL" ] || return 0
    [ -r "$MODEL" ] || die "model file is not readable: $MODEL"
    bytes=$(stat_size_bytes "$MODEL")
    size_mb=$(( (bytes + 1048575) / 1048576 ))
    est_mb=$(( size_mb * NGL / 99 ))
    if [ "$NGL" -gt 0 ] && [ $((est_mb + 256)) -gt "$MAX_GPU_MB" ]; then
        die "GPU offload estimate ${est_mb} MiB + 256 MiB reserve exceeds cap ${MAX_GPU_MB} MiB; lower --ngl or raise --max-gpu-mb"
    fi
}

# ---------------------------------------------------------------------------
# Live health counters
# ---------------------------------------------------------------------------

COUNTER_DIR=""

init_counter_dir() {
    if [ -z "$COUNTER_DIR" ]; then
        COUNTER_DIR=$(mktemp -d "${TMPDIR:-/tmp}/nullarc-ai-counters.XXXXXX")
        trap 'rm -rf "$COUNTER_DIR"' EXIT
    fi
}

read_counter() {
    key=$1
    value=$("$SYSCTL_BIN" -n "$key" 2>/dev/null | tr -d '[:space:]') || value=""
    case "$value" in
        ''|*[!0-9]*) return 1 ;;
    esac
    printf '%s\n' "$value"
}

snapshot_counters() {
    phase=$1
    init_counter_dir
    for key in $COUNTER_KEYS; do
        if value=$(read_counter "$key"); then
            printf '%s\n' "$value" >"$COUNTER_DIR/$phase.$key"
        else
            if [ "$REQUIRE_PHX" = 1 ]; then
                die "missing or non-numeric sysctl $key (not a live Phx host?)"
            fi
            printf 'NA\n' >"$COUNTER_DIR/$phase.$key"
        fi
    done
}

check_counters_zero() {
    phase=$1
    bad=""
    for key in $COUNTER_KEYS; do
        value=$(cat "$COUNTER_DIR/$phase.$key")
        [ "$value" = NA ] && continue
        [ "$value" -eq 0 ] || bad="$bad $key=$value"
    done
    [ -z "$bad" ] || die "live GPU health counters are not clean:$bad"
}

postcheck_counters() {
    init_counter_dir
    bad=""
    for key in $COUNTER_KEYS; do
        pre=$(cat "$COUNTER_DIR/pre.$key")
        [ "$pre" = NA ] && continue
        if value=$(read_counter "$key"); then
            printf '%s\n' "$value" >"$COUNTER_DIR/post.$key"
            if [ "$value" -gt "$pre" ]; then
                bad="$bad $key:$pre->$value"
            fi
        else
            bad="$bad $key:unreadable"
        fi
    done
    if [ -n "$bad" ]; then
        printf 'nullarc-ai: ERROR: GPU health counters changed during the run:%s\n' "$bad" >&2
        return 4
    fi
    return 0
}

# ---------------------------------------------------------------------------
# Runtime Wave32 audit
# ---------------------------------------------------------------------------

build_audit() {
    [ -r "$VULKAN_HEADERS/vulkan/vulkan.h" ] || return 1
    glslang=${NULLARC_AI_GLSLANG:-glslangValidator}
    command -v "$glslang" >/dev/null 2>&1 || return 1
    cc=${CC:-clang}
    command -v "$cc" >/dev/null 2>&1 || return 1
    mkdir -p "$BUILD_DIR"
    "$glslang" -V --vn phx_vk_audit_spv "$SCRIPT_DIR/phx_vk_audit.comp" \
        -o "$BUILD_DIR/phx_vk_audit_spv.h" >/dev/null
    "$cc" -std=c11 -O2 -Wall -Wextra \
        -I"$VULKAN_HEADERS" -I"$BUILD_DIR" \
        "$SCRIPT_DIR/phx_vk_audit.c" "$LOADER_LIB" \
        -Wl,-rpath,"$(dirname "$LOADER_LIB")" \
        -o "$BUILD_DIR/phx_vk_audit"
}

ensure_audit() {
    if [ -n "$AUDIT_BIN" ]; then
        [ -x "$AUDIT_BIN" ] || die "NULLARC_AI_AUDIT_BIN is not executable: $AUDIT_BIN"
        return 0
    fi
    AUDIT_BIN="$BUILD_DIR/phx_vk_audit"
    [ -x "$AUDIT_BIN" ] && return 0
    info "building runtime wave audit probe"
    build_audit || die "cannot build phx_vk_audit (need Vulkan-Headers and glslangValidator); set NULLARC_AI_AUDIT_BIN"
}

run_audit() {
    mkdir -p "$BUILD_DIR"
    audit_json="$BUILD_DIR/audit.json"
    audit_err="$BUILD_DIR/audit.err"
    set +e
    "$AUDIT_BIN" --json >"$audit_json" 2>"$audit_err"
    rc=$?
    set -e
    wave=$(sed -n 's/.*"effective_wave_size":[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$audit_json" | head -n 1)
    ok=$(grep -Eo '"wave32_ok":[[:space:]]*(true|false)' "$audit_json" | sed 's/.*:[[:space:]]*//' | head -n 1)
    driver=$(sed -n 's/.*"driver":[[:space:]]*"\([^"]*\)".*/\1/p' "$audit_json" | head -n 1)
    if [ $rc -ne 0 ]; then
        [ -s "$audit_err" ] && cat "$audit_err" >&2
        die "runtime wave audit failed (exit $rc, effective_wave_size=${wave:-unknown}, wave32_ok=${ok:-unknown}); Wave32 interlock not proven"
    fi
    [ -n "$wave" ] || die "cannot parse effective_wave_size from $audit_json"
    if [ "$wave" != 32 ] || [ "$ok" != true ]; then
        die "effective wave size is $wave (wave32_ok=$ok); Wave32 interlock failed"
    fi
    case "$(lower "$driver")" in
        *radv*) : ;;
        *) die "audit driver is '$driver', not RADV" ;;
    esac
    info "runtime audit: driver=$driver effective_wave_size=$wave"
}

# ---------------------------------------------------------------------------
# Preflight and command construction
# ---------------------------------------------------------------------------

preflight_static() {
    check_wave_env
    resolve_icd
    prepare_vulkan_env
    check_ngl_and_budget
}

preflight() {
    preflight_static
    snapshot_counters pre
    check_counters_zero pre
    if [ -n "$AUDIT_BIN" ] || [ -x "$BUILD_DIR/phx_vk_audit" ]; then
        ensure_audit
        run_audit
    elif [ "$DRY_RUN" = 1 ]; then
        warn "dry-run: runtime wave audit skipped (no audit binary built yet)"
    else
        ensure_audit
        run_audit
    fi
}

build_run_cmd() {
    CMD=("$LLAMA_CLI" -m "$MODEL" -ngl "$NGL" -c "$CTX" -t "$THREADS"
         -s "$SEED" --temp "$TEMP" -n "$NPREDICT" -p "$PROMPT")
    [ "$INTERACTIVE" = 1 ] || CMD+=(-st)
    if [ ${#EXTRA[@]} -gt 0 ]; then
        CMD+=("${EXTRA[@]}")
    fi
}

print_plan() {
    printf 'NULLARC-AI-PLAN\n'
    printf 'RADV_PERFTEST=%s\n' "$RADV_PERFTEST"
    printf 'NVMTL_COMPUTE_WAVE_SIZE=%s\n' "$NVMTL_COMPUTE_WAVE_SIZE"
    printf 'VK_ICD_FILENAMES=%s\n' "$VK_ICD_FILENAMES"
    printf 'VK_DRIVER_FILES=%s\n' "$VK_DRIVER_FILES"
    printf 'DYLD_LIBRARY_PATH=%s\n' "$DYLD_LIBRARY_PATH"
    printf 'model=%s\n' "$MODEL"
    printf 'ngl=%s\n' "$NGL"
    printf 'ctx=%s\n' "$CTX"
    printf 'command='
    printf '%q ' "${CMD[@]}"
    printf '\n'
}

require_model() {
    [ -n "$MODEL" ] || die "--model is required for this mode"
}

report_dir() {
    if [ -n "$REPORT_DIR" ]; then
        mkdir -p "$REPORT_DIR"
        printf '%s\n' "$REPORT_DIR"
    else
        stamp=$(date -u +%Y%m%dT%H%M%SZ)
        dir="$BUILD_DIR/runs/$stamp"
        mkdir -p "$dir"
        printf '%s\n' "$dir"
    fi
}

run_mode() {
    require_model
    require_binary "$LLAMA_CLI"
    preflight
    build_run_cmd
    if [ "$DRY_RUN" = 1 ]; then
        print_plan
        return 0
    fi
    dir=$(report_dir)
    log="$dir/run.log"
    info "launching: ${CMD[*]}"
    set +e
    "${CMD[@]}" 2>&1 | tee "$log"
    rc=${PIPESTATUS[0]}
    set -e
    prc=0
    postcheck_counters || prc=$?
    [ $prc -eq 0 ] || exit $prc
    if [ $rc -ne 0 ]; then
        die "inference exited with status $rc (log: $log)"
    fi
    info "run complete; log: $log"
}

bench_mode() {
    require_model
    require_binary "$LLAMA_BENCH"
    require_tool python3
    preflight
    need_numeric "--reps" "$REPS"
    need_numeric "--n-prompt" "$PP"
    need_numeric "--n-gen" "$TG"
    if [ "$DRY_RUN" = 1 ]; then
        CMD=("$LLAMA_BENCH" -m "$MODEL" -ngl "$NGL" -p "$PP" -n "$TG" -r "$REPS" -t "$THREADS" -o json)
        print_plan
        if [ "$CPU_BASELINE" = 1 ]; then
            printf 'cpu_baseline='
            printf '%q ' "$LLAMA_BENCH" -m "$MODEL" -ngl 0 -p "$PP" -n "$TG" -r "$REPS" -t "$THREADS" -o json
            printf '\n'
        fi
        return 0
    fi
    dir=$(report_dir)
    gpu_json="$dir/bench-gpu.json"
    gpu_err="$dir/bench-gpu.err"
    info "benchmarking Vulkan GPU (-ngl $NGL)"
    set +e
    "$LLAMA_BENCH" -m "$MODEL" -ngl "$NGL" -p "$PP" -n "$TG" \
        -r "$REPS" -t "$THREADS" -o json >"$gpu_json" 2>"$gpu_err"
    rc=$?
    set -e
    [ $rc -eq 0 ] || die "GPU benchmark failed (exit $rc); see $gpu_err"

    cpu_json=""
    if [ "$CPU_BASELINE" = 1 ]; then
        cpu_json="$dir/bench-cpu.json"
        info "benchmarking CPU baseline (-ngl 0)"
        set +e
        "$LLAMA_BENCH" -m "$MODEL" -ngl 0 -p "$PP" -n "$TG" \
            -r "$REPS" -t "$THREADS" -o json >"$cpu_json" 2>"$dir/bench-cpu.err"
        rc=$?
        set -e
        [ $rc -eq 0 ] || die "CPU benchmark failed (exit $rc); see $dir/bench-cpu.err"
    fi

    args=(--gpu "$gpu_json" --model "$MODEL" --out "$dir/summary.json" --markdown "$dir/report.md")
    [ -n "$cpu_json" ] && args+=(--cpu "$cpu_json")
    python3 "$SCRIPT_DIR/bench_report.py" "${args[@]}" >/dev/null
    prc=0
    postcheck_counters || prc=$?
    [ $prc -eq 0 ] || exit $prc
    cat "$dir/report.md"
    info "benchmark report: $dir/report.md"
}

audit_mode() {
    preflight_static
    snapshot_counters pre
    check_counters_zero pre
    ensure_audit
    run_audit
    cat "$BUILD_DIR/audit.json"
    prc=0
    postcheck_counters || prc=$?
    [ $prc -eq 0 ] || exit $prc
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

while [ $# -gt 0 ]; do
    case "$1" in
        preflight|check|audit|run|bench)
            [ -z "$MODE" ] || die "multiple modes given ('$MODE' and '$1')"
            MODE=$1
            shift
            ;;
        --model) [ $# -ge 2 ] || die "--model needs a value"; MODEL=$2; shift 2 ;;
        --prompt) [ $# -ge 2 ] || die "--prompt needs a value"; PROMPT=$2; shift 2 ;;
        --ngl|--gpu-layers) [ $# -ge 2 ] || die "$1 needs a value"; NGL=$2; shift 2 ;;
        --ctx-size|-c) [ $# -ge 2 ] || die "$1 needs a value"; CTX=$2; shift 2 ;;
        --threads|-t) [ $# -ge 2 ] || die "$1 needs a value"; THREADS=$2; shift 2 ;;
        --seed|-s) [ $# -ge 2 ] || die "$1 needs a value"; SEED=$2; shift 2 ;;
        --temp) [ $# -ge 2 ] || die "--temp needs a value"; TEMP=$2; shift 2 ;;
        -n|--n-predict) [ $# -ge 2 ] || die "$1 needs a value"; NPREDICT=$2; shift 2 ;;
        --max-gpu-mb) [ $# -ge 2 ] || die "$1 needs a value"; MAX_GPU_MB=$2; shift 2 ;;
        --reps) [ $# -ge 2 ] || die "$1 needs a value"; REPS=$2; shift 2 ;;
        --n-prompt) [ $# -ge 2 ] || die "$1 needs a value"; PP=$2; shift 2 ;;
        --n-gen) [ $# -ge 2 ] || die "$1 needs a value"; TG=$2; shift 2 ;;
        --report-dir) [ $# -ge 2 ] || die "$1 needs a value"; REPORT_DIR=$2; shift 2 ;;
        --no-cpu-baseline) CPU_BASELINE=0; shift ;;
        --interactive) INTERACTIVE=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --json) JSON_OUT=1; shift ;;
        --quiet|-q) QUIET=1; shift ;;
        --) shift; while [ $# -gt 0 ]; do EXTRA+=("$1"); shift; done ;;
        -h|--help|help) MODE=help; shift ;;
        *) die "unknown argument: $1" ;;
    esac
done

MODE=${MODE:-help}
case "$MODE" in
    help) usage ;;
    preflight|check) preflight ;;
    audit) audit_mode ;;
    run) run_mode ;;
    bench) bench_mode ;;
    *) die "unknown mode: $MODE" ;;
esac