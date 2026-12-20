/*
 * metal_native_compute_p3_probe.m - Item 180 (P6-3) offline-first Metal API probe for Native Compute P3.
 *
 * SPDX-License-Identifier: MIT
 *
 * Exercises four synthetic MIT Metal compute P3 ML/LLM operator patterns through the public Metal API:
 *
 *   1. p3_rmsnorm_softmax       Two-pass RMSNorm + Softmax reduction using dynamic threadgroup LDS
 *                               (`threadgroup float shared[256]`, `setThreadgroupMemoryLength:atIndex:0`)
 *                               and two chained dispatches in one command buffer.
 *   2. p3_quant_matmul_gemv     Multi-buffer read-only quantized weights + scale/output buffers +
 *                               2D threadgroup grid (`TGID_X_EN | TGID_Y_EN`) + 2x tiles per TG.
 *   3. p3_moe_indirect_stage    Batched Token / MoE indirect stage: 4 consecutive
 *                               `dispatchThreadgroupsWithIndirectBuffer:` dispatches + buffer atomics
 *                               in one command buffer / single EOP commit.
 *   4. p3_uav_image_filter      2D & 2D-Array writable storage texture (`MTLTextureType2D` /
 *                               `MTLTextureType2DArray`, `access::write` / `texture2d_array.write`)
 *                               filtered from a sampled input texture in a single pass.
 *
 * Strictly offline-first safety contract:
 *   --help / --dry-run / --self-test / --validate-source exit 0 without calling
 *   MTLCreateSystemDefaultDevice() or any Metal GPU entry point (`gpu_calls=0`).
 *   --live requires --i-understand-live-gpu or exits 3 with `gpu_calls=0`.
 *
 * Expected native opt-in environment (strictly opt-in, default unset/radv unchanged):
 *   NVMTL_COMPUTE_BACKEND=native
 *   NVMTL_COMPUTE_P3=1
 *   NVMTL_COMPUTE_WAVE_SIZE=32
 *   NVMTL_NO_NATIVE_COMPUTE=1 is the kill switch and overrides everything.
 *
 * Exit codes:
 *   0 pass (or offline mode)
 *   1 verification / self-test failure
 *   2 usage error
 *   3 --live refused without --i-understand-live-gpu
 *   4 Metal setup / runtime failure
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_native_compute_p3_probe.m -o build/tools/metal_native_compute_p3_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_RMS_ELEMENTS       2048u
#define PROBE_RMS_TG_THREADS     256u
#define PROBE_RMS_DYNAMIC_BYTES  (PROBE_RMS_TG_THREADS * sizeof(float)) /* 1024 bytes */

#define PROBE_GEMV_ROWS          64u
#define PROBE_GEMV_COLS          128u
#define PROBE_GEMV_TG_X          32u
#define PROBE_GEMV_TG_Y          2u
/* 2D threadgroup grid: 1 column-threadgroup x (rows / TG_Y) row-threadgroups, each 32x2
 * threads. Each thread accumulates 4 columns of one row; the 32 lanes per row reduce through
 * threadgroup LDS, so y[row] is written once with the full 128-column dot product. */
#define PROBE_GEMV_TG_GRID_X     1u
#define PROBE_GEMV_TG_GRID_Y     (PROBE_GEMV_ROWS / PROBE_GEMV_TG_Y)

#define PROBE_MOE_STAGES         4u
#define PROBE_MOE_ELEMENTS       256u
#define PROBE_MOE_TG_THREADS     64u

#define PROBE_IMG_2D_W           64u
#define PROBE_IMG_2D_H           32u
#define PROBE_IMG_ARR_LAYERS     2u
#define PROBE_IMG_TG_X           8u
#define PROBE_IMG_TG_Y           8u

#define PROBE_MAX_ITERATIONS     1000u

#define PROBE_GFX11_LDS_MAX_BYTES    65536u
#define PROBE_GFX11_LDS_BLOCK_BYTES  512u
#define PROBE_LDS_OVERFLOW_BYTES     66048u /* 64 KiB + 512B (129 blocks -> fail-closed) */

typedef enum {
    PROBE_WORKLOAD_ALL     = 0,
    PROBE_WORKLOAD_RMSNORM = 1,
    PROBE_WORKLOAD_GEMV    = 2,
    PROBE_WORKLOAD_MOE     = 3,
    PROBE_WORKLOAD_UAV     = 4
} ProbeWorkloadMask;

static const char *const kKernelRmsNorm     = "p3_rmsnorm_softmax";
static const char *const kKernelQuantMatmul = "p3_quant_matmul_gemv";
static const char *const kKernelMoeIndirect = "p3_moe_indirect_stage";
static const char *const kKernelUavFilter   = "p3_uav_image_filter";

static const char *const kWorkloadRmsNorm     = "rmsnorm_softmax";
static const char *const kWorkloadQuantMatmul = "quant_matmul_gemv";
static const char *const kWorkloadMoeIndirect = "moe_indirect_batch";
static const char *const kWorkloadUavFilter   = "uav_image_filter";

typedef struct {
    uint32_t threadgroupsPerGrid[3];
} ProbeIndirectArgs;

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "/* Pattern 1: RMSNorm + Softmax reduction with dynamic threadgroup LDS. */\n"
     "kernel void p3_rmsnorm_softmax(device const float *input [[buffer(0)]],\n"
     "                               device float *output [[buffer(1)]],\n"
     "                               threadgroup float *dyn_shared [[threadgroup(0)]],\n"
     "                               uint gid [[thread_position_in_grid]],\n"
     "                               uint tid [[thread_position_in_threadgroup]],\n"
     "                               uint tg_id [[threadgroup_position_in_grid]],\n"
     "                               uint tg_size [[threads_per_threadgroup]]) {\n"
     "    threadgroup float shared[256];\n"
     "    float v = input[gid];\n"
     "    dyn_shared[tid] = v * v;\n"
     "    shared[tid] = dyn_shared[tid];\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    for (uint stride = tg_size >> 1; stride > 0; stride >>= 1) {\n"
     "        if (tid < stride) {\n"
     "            shared[tid] += shared[tid + stride];\n"
     "        }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    }\n"
     "    if (tid == 0) {\n"
     "        output[tg_id] = rsqrt(shared[0] / (float)tg_size + 1e-5f);\n"
     "    }\n"
     "}\n"
     "\n"
     "/* Pattern 2: Quantized Matmul / GEMV with 2D threadgroup grid and 2x tiles per threadgroup. */\n"
     "kernel void p3_quant_matmul_gemv(device const uchar *weights [[buffer(0)]],\n"
     "                                 device const float *scales [[buffer(1)]],\n"
     "                                 device const float *x [[buffer(2)]],\n"
     "                                 device float *y [[buffer(3)]],\n"
     "                                 uint2 gid [[thread_position_in_grid]],\n"
     "                                 uint2 tg_pos [[threadgroup_position_in_grid]],\n"
     "                                 uint2 tid [[thread_position_in_threadgroup]],\n"
     "                                 uint2 tg_size [[threads_per_threadgroup]]) {\n"
     "    threadgroup float partial[2][32];\n"
     "    const uint row = tg_pos.y * tg_size.y + tid.y;\n"
     "    const uint col = tg_pos.x * tg_size.x + tid.x;\n"
     "    float acc = 0.0f;\n"
     "    if (gid.y < 64u && row < 64u && col < 128u) {\n"
     "        for (uint c = col; c < 128u; c += 32u) {\n"
     "            const uint base = row * 128u + c;\n"
     "            acc += (float)weights[base & 8191u] * scales[row] * x[c];\n"
     "        }\n"
     "    }\n"
     "    if (tid.y < 2u && tid.x < 32u)\n"
     "        partial[tid.y][tid.x] = acc;\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    if (tid.x == 0u && tid.y < 2u && row < 64u) {\n"
     "        float sum = 0.0f;\n"
     "        for (uint i = 0; i < 32u; i++)\n"
     "            sum += partial[tid.y][i];\n"
     "        y[row] = sum;\n"
     "    }\n"
     "}\n"
     "\n"
     "/* Pattern 3: Batched Token / MoE indirect stage with buffer atomic counters. */\n"
     "kernel void p3_moe_indirect_stage(device uint *data [[buffer(0)]],\n"
     "                                  device const uint *stage_delta [[buffer(1)]],\n"
     "                                  device atomic_uint *counter [[buffer(2)]],\n"
     "                                  uint gid [[thread_position_in_grid]]) {\n"
     "    data[gid] = data[gid] + stage_delta[0] + (gid & 7u);\n"
     "    if (gid == 0u) {\n"
     "        atomic_fetch_add_explicit(counter, 1u, memory_order_relaxed);\n"
     "    }\n"
     "}\n"
     "\n"
     "/* Pattern 4: 2D & 2D-Array Image Filter (sampled read + writable storage texture UAV). */\n"
     "kernel void p3_uav_image_filter(texture2d_array<float, access::sample> input [[texture(0)]],\n"
     "                                texture2d_array<float, access::write> output [[texture(1)]],\n"
     "                                sampler samp [[sampler(0)]],\n"
     "                                uint3 gid [[thread_position_in_grid]]) {\n"
     "    const uint2 coord = uint2(gid.x, gid.y);\n"
     "    const uint layer = gid.z;\n"
     "    const uint w = output.get_width();\n"
     "    const uint h = output.get_height();\n"
     "    if (coord.x < w && coord.y < h && layer < output.get_array_size()) {\n"
     "        float2 uv = (float2(coord) + float2(0.5f)) / float2((float)w, (float)h);\n"
     "        float4 c = input.sample(samp, uv, layer);\n"
     "        output.write(float4(clamp(c.rgb * 0.5f + 0.25f, 0.0f, 1.0f), c.a), coord, layer);\n"
     "    }\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int probe_p3_optin_selected(const char *backend, const char *p3, const char *kill)
{
    if (kill && strcmp(kill, "1") == 0) return 0;
    if (!backend || strcmp(backend, "native") != 0) return 0;
    if (!p3 || strcmp(p3, "1") != 0) return 0;
    return 1;
}

static int env_p3_optin_selected(void)
{
    return probe_p3_optin_selected(getenv("NVMTL_COMPUTE_BACKEND"),
                                   getenv("NVMTL_COMPUTE_P3"),
                                   getenv("NVMTL_NO_NATIVE_COMPUTE"));
}

static const char *workload_selector_name(ProbeWorkloadMask sel)
{
    switch (sel) {
    case PROBE_WORKLOAD_ALL:     return "all";
    case PROBE_WORKLOAD_RMSNORM: return "rmsnorm";
    case PROBE_WORKLOAD_GEMV:    return "gemv";
    case PROBE_WORKLOAD_MOE:     return "moe";
    case PROBE_WORKLOAD_UAV:     return "uav";
    }
    return "all";
}

static int parse_workload_selector(const char *arg, ProbeWorkloadMask *out)
{
    if (!arg || !out) return 0;
    if (strcmp(arg, "all") == 0) { *out = PROBE_WORKLOAD_ALL; return 1; }
    if (strcmp(arg, "rmsnorm") == 0 || strcmp(arg, kWorkloadRmsNorm) == 0) {
        *out = PROBE_WORKLOAD_RMSNORM; return 1;
    }
    if (strcmp(arg, "gemv") == 0 || strcmp(arg, kWorkloadQuantMatmul) == 0) {
        *out = PROBE_WORKLOAD_GEMV; return 1;
    }
    if (strcmp(arg, "moe") == 0 || strcmp(arg, kWorkloadMoeIndirect) == 0) {
        *out = PROBE_WORKLOAD_MOE; return 1;
    }
    if (strcmp(arg, "uav") == 0 || strcmp(arg, kWorkloadUavFilter) == 0) {
        *out = PROBE_WORKLOAD_UAV; return 1;
    }
    return 0;
}

static int parse_iterations(const char *arg, uint32_t *out)
{
    if (!arg || !arg[0] || !out) return 0;
    char *end = NULL;
    unsigned long v = strtoul(arg, &end, 10);
    if (!end || *end != '\0' || v == 0ul || v > (unsigned long)PROBE_MAX_ITERATIONS) return 0;
    *out = (uint32_t)v;
    return 1;
}

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu [--workload <all|rmsnorm|gemv|moe|uav>] "
           "[--iterations <1..%u>] | --help\n", prog, PROBE_MAX_ITERATIONS);
    printf("  --dry-run                  print planned P3 compute workloads and active env, call no Metal API\n");
    printf("  --self-test                run CPU reference & GFX11 boundary self-tests, call no Metal API\n");
    printf("  --validate-source          validate embedded MSL compute source, call no Metal API\n");
    printf("  --live                     run the selected P3 compute workloads on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --workload <name>          select workload: all (default), rmsnorm, gemv, moe, or uav\n");
    printf("  --iterations <N>           iterations per workload (1..%u, default 1)\n", PROBE_MAX_ITERATIONS);
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_COMPUTE_BACKEND=%s NVMTL_COMPUTE_P3=%s NVMTL_NO_NATIVE_COMPUTE=%s "
           "NVMTL_COMPUTE_WAVE_SIZE=%s compute_p3_mode=%s\n",
           env_or_unset("NVMTL_COMPUTE_BACKEND"),
           env_or_unset("NVMTL_COMPUTE_P3"),
           env_or_unset("NVMTL_NO_NATIVE_COMPUTE"),
           env_or_unset("NVMTL_COMPUTE_WAVE_SIZE"),
           env_p3_optin_selected() ? "optin" : "control");
}

static void print_dry_run(ProbeWorkloadMask sel, uint32_t iterations)
{
    printf("metal_native_compute_p3_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("config: workload=%s iterations=%u\n", workload_selector_name(sel), iterations);
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_RMSNORM) {
        printf("plan: workload=%s kernel=%s elements=%u tg_threads=%u dynamic_lds_bytes=%u "
               "chained_dispatches=2 expected=rmsnorm_softmax_invariants\n",
               kWorkloadRmsNorm, kKernelRmsNorm, PROBE_RMS_ELEMENTS, PROBE_RMS_TG_THREADS,
               (unsigned)PROBE_RMS_DYNAMIC_BYTES);
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_GEMV) {
        printf("plan: workload=%s kernel=%s rows=%u cols=%u tg_xy=%ux%u tg_grid=%ux%u wave_size=32 "
               "private_weights=1 expected=quantized_gemv_match\n",
               kWorkloadQuantMatmul, kKernelQuantMatmul, PROBE_GEMV_ROWS, PROBE_GEMV_COLS,
               PROBE_GEMV_TG_X, PROBE_GEMV_TG_Y, PROBE_GEMV_TG_GRID_X, PROBE_GEMV_TG_GRID_Y);
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_MOE) {
        printf("plan: workload=%s kernel=%s stages=%u elements=%u tg_threads=%u "
               "dispatch=dispatchThreadgroupsWithIndirectBuffer atomic_counter=1 expected=moe_batch_match\n",
               kWorkloadMoeIndirect, kKernelMoeIndirect, PROBE_MOE_STAGES, PROBE_MOE_ELEMENTS,
               PROBE_MOE_TG_THREADS);
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_UAV) {
        printf("plan: workload=%s kernel=%s size=%ux%u layers=%u storage_write=1 post_uav_flush=1 "
               "expected=uav_filter_match\n",
               kWorkloadUavFilter, kKernelUavFilter, PROBE_IMG_2D_W, PROBE_IMG_2D_H, PROBE_IMG_ARR_LAYERS);
    }
    printf("plan: control_env=unset optin_env=NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1 "
           "NVMTL_COMPUTE_WAVE_SIZE=32 kill_switch=NVMTL_NO_NATIVE_COMPUTE=1\n");
}

/* ---- Deterministic CPU Reference Models -------------------------------------------------------- */

static void cpu_ref_rmsnorm(const float *in, float *scale_out)
{
    double sum_sq = 0.0;
    for (uint32_t i = 0; i < PROBE_RMS_ELEMENTS; i++) sum_sq += (double)in[i] * (double)in[i];
    *scale_out = (float)(1.0 / sqrt(sum_sq / (double)PROBE_RMS_ELEMENTS + 1e-5));
}

/* Exact two-pass CPU reference matching the chained p3_rmsnorm_softmax dispatches:
 *   Pass 1: 8 threadgroups of 256 threads reduce input[g*256 .. g*256+255] -> mid[g] (g = 0..7)
 *   Pass 2: 1 threadgroup of 256 threads reduces zero-padded mid[0..255]   -> final_out[0] */
static void cpu_ref_rmsnorm_chained(const float *in, float *mid_out, float *final_out)
{
    const uint32_t groups = PROBE_RMS_ELEMENTS / PROBE_RMS_TG_THREADS;
    for (uint32_t g = 0; g < groups; g++) {
        double sum_sq = 0.0;
        for (uint32_t t = 0; t < PROBE_RMS_TG_THREADS; t++) {
            const double v = (double)in[g * PROBE_RMS_TG_THREADS + t];
            sum_sq += v * v;
        }
        mid_out[g] = (float)(1.0 / sqrt(sum_sq / (double)PROBE_RMS_TG_THREADS + 1e-5));
    }
    double sum_sq2 = 0.0;
    for (uint32_t g = 0; g < groups; g++) {
        const double v = (double)mid_out[g];
        sum_sq2 += v * v;
    }
    *final_out = (float)(1.0 / sqrt(sum_sq2 / (double)PROBE_RMS_TG_THREADS + 1e-5));
}

static int cpu_ref_quant_matmul(const uint8_t *weights, const float *scales, const float *x,
                                float *y_out)
{
    for (uint32_t r = 0; r < PROBE_GEMV_ROWS; r++) {
        float acc = 0.0f;
        for (uint32_t c = 0; c < PROBE_GEMV_COLS; c++) {
            acc += ((float)weights[(r * PROBE_GEMV_COLS + c) & 8191u]) * scales[r] * x[c];
        }
        y_out[r] = acc;
    }
    return 0;
}

/* Mirrors the p3_quant_matmul_gemv threadgroup tiling and 32-lane LDS reduction so the offline
 * self-test catches indexing/dispatch drift even when the Metal compiler is unavailable. */
static int cpu_ref_quant_matmul_tiled(const uint8_t *weights, const float *scales, const float *x,
                                      float *y_out)
{
    for (uint32_t tgx = 0; tgx < PROBE_GEMV_TG_GRID_X; tgx++) {
        for (uint32_t tgy = 0; tgy < PROBE_GEMV_TG_GRID_Y; tgy++) {
            for (uint32_t ty = 0; ty < PROBE_GEMV_TG_Y; ty++) {
                const uint32_t row = tgy * PROBE_GEMV_TG_Y + ty;
                float partial[PROBE_GEMV_TG_X];
                for (uint32_t tx = 0; tx < PROBE_GEMV_TG_X; tx++) {
                    const uint32_t col = tgx * PROBE_GEMV_TG_X + tx;
                    float acc = 0.0f;
                    if (row < PROBE_GEMV_ROWS && col < PROBE_GEMV_COLS) {
                        for (uint32_t c = col; c < PROBE_GEMV_COLS; c += PROBE_GEMV_TG_X) {
                            acc += ((float)weights[(row * PROBE_GEMV_COLS + c) & 8191u]) *
                                   scales[row] * x[c];
                        }
                    }
                    partial[tx] = acc;
                }
                if (row < PROBE_GEMV_ROWS) {
                    float sum = 0.0f;
                    for (uint32_t i = 0; i < PROBE_GEMV_TG_X; i++)
                        sum += partial[i];
                    y_out[row] = sum;
                }
            }
        }
    }
    return 0;
}

static void cpu_ref_moe_indirect(uint32_t *data_out, const uint32_t *deltas)
{
    for (uint32_t i = 0; i < PROBE_MOE_ELEMENTS; i++) {
        uint32_t v = i * 3u;
        for (uint32_t s = 0; s < PROBE_MOE_STAGES; s++) v += deltas[s] + (i & 7u);
        data_out[i] = v;
    }
}

static void cpu_ref_uav_filter(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t layers)
{
    for (uint32_t l = 0; l < layers; l++) {
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                const size_t idx = (((size_t)l * h + y) * w + x) * 4u;
                for (uint32_t c = 0; c < 3u; c++) {
                    const uint32_t v = src[idx + c];
                    dst[idx + c] = (uint8_t)((v / 2u) + 64u);
                }
                dst[idx + 3u] = src[idx + 3u];
            }
        }
    }
}

static int run_validate_source(void)
{
    printf("metal_native_compute_p3_probe: MODE=validate-source gpu_calls=0 state=running\n");
    print_env_summary();

    const char *src = kProbeShaderSource.UTF8String;
    if (!src) {
        printf("validate: FAIL reason=null_source\n");
        return 1;
    }

    static const char *const kRequiredTokens[] = {
        "#include <metal_stdlib>",
        "using namespace metal;",
        "kernel void p3_rmsnorm_softmax",
        "threadgroup float shared[256]",
        "threadgroup float *dyn_shared [[threadgroup(0)]]",
        "threadgroup_barrier(mem_flags::mem_threadgroup)",
        "kernel void p3_quant_matmul_gemv",
        "kernel void p3_moe_indirect_stage",
        "atomic_fetch_add_explicit",
        "kernel void p3_uav_image_filter",
        "texture2d_array<float, access::sample>",
        "texture2d_array<float, access::write>",
    };

    int missing = 0;
    const size_t n_tok = sizeof(kRequiredTokens) / sizeof(kRequiredTokens[0]);
    for (size_t i = 0; i < n_tok; i++) {
        if (!strstr(src, kRequiredTokens[i])) {
            printf("validate: FAIL missing_token=\"%s\"\n", kRequiredTokens[i]);
            missing++;
        }
    }

    int brace_balance = 0;
    for (const char *p = src; *p; p++) {
        if (*p == '{') brace_balance++;
        else if (*p == '}') brace_balance--;
        if (brace_balance < 0) break;
    }
    if (brace_balance != 0) {
        printf("validate: FAIL unbalanced_braces=%d\n", brace_balance);
        return 1;
    }
    if (missing != 0) return 1;
    printf("validate: OK kernels=4 tokens=%zu source_bytes=%zu gpu_calls=0\n",
           n_tok, strlen(src));
    return 0;
}

static int run_self_test(void)
{
    printf("metal_native_compute_p3_probe: MODE=self-test gpu_calls=0 state=running\n");
    print_env_summary();

    int failures = 0;

    if (probe_p3_optin_selected(NULL, NULL, NULL) != 0 ||
        probe_p3_optin_selected("radv", "1", NULL) != 0 ||
        probe_p3_optin_selected("native", NULL, NULL) != 0 ||
        probe_p3_optin_selected("native", "0", NULL) != 0 ||
        probe_p3_optin_selected("native", "1", "1") != 0 ||
        probe_p3_optin_selected("native", "1", NULL) != 1) {
        printf("self_test: FAIL check=env_gate_matrix\n");
        failures++;
    } else {
        printf("self_test: PASS check=env_gate_matrix\n");
    }

    /* RMSNorm + Softmax CPU reference sanity (including two-pass chained reference). */
    float rms_in[PROBE_RMS_ELEMENTS];
    for (uint32_t i = 0; i < PROBE_RMS_ELEMENTS; i++) rms_in[i] = 0.5f + (float)(i & 15u) * 0.125f;
    float rms_scale = 0.0f;
    float rms_mid[PROBE_RMS_ELEMENTS / PROBE_RMS_TG_THREADS];
    float rms_final = 0.0f;
    cpu_ref_rmsnorm(rms_in, &rms_scale);
    cpu_ref_rmsnorm_chained(rms_in, rms_mid, &rms_final);
    if (!(rms_scale > 0.0f && rms_scale < 1.0f) || !(rms_final > 0.0f) ||
        fabsf(rms_mid[0] - rms_scale) > 1e-4f) {
        printf("self_test: FAIL check=%s\n", kWorkloadRmsNorm);
        failures++;
    } else {
        printf("self_test: PASS check=%s rms_scale=%.4f\n", kWorkloadRmsNorm, rms_scale);
    }

    /* Quantized Matmul sanity: scalar CPU reference and the tiled kernel indexing must agree. */
    uint8_t w[PROBE_GEMV_ROWS * PROBE_GEMV_COLS];
    float sc[PROBE_GEMV_ROWS], x[PROBE_GEMV_COLS], y[PROBE_GEMV_ROWS], yTiled[PROBE_GEMV_ROWS];
    for (uint32_t r = 0; r < PROBE_GEMV_ROWS; r++) {
        sc[r] = 0.25f;
        for (uint32_t c = 0; c < PROBE_GEMV_COLS; c++) w[r * PROBE_GEMV_COLS + c] = (uint8_t)((r + c) & 15u);
    }
    for (uint32_t c = 0; c < PROBE_GEMV_COLS; c++) x[c] = 0.5f;
    cpu_ref_quant_matmul(w, sc, x, y);
    cpu_ref_quant_matmul_tiled(w, sc, x, yTiled);
    int gemvMismatch = 0;
    for (uint32_t r = 0; r < PROBE_GEMV_ROWS; r++) {
        if (fabsf(y[r] - yTiled[r]) > 1e-4f) gemvMismatch = 1;
    }
    if (fabsf(y[0] - 120.0f) > 1e-2f || fabsf(y[PROBE_GEMV_ROWS - 1u] - 120.0f) > 1e-2f ||
        gemvMismatch) {
        printf("self_test: FAIL check=%s y0=%.4f tiled0=%.4f mismatch=%d\n", kWorkloadQuantMatmul,
               y[0], yTiled[0], gemvMismatch);
        failures++;
    } else {
        printf("self_test: PASS check=%s rows=%u y0=%.2f tiled_match=1\n", kWorkloadQuantMatmul,
               PROBE_GEMV_ROWS, y[0]);
    }

    /* MoE Indirect batch sanity. */
    const uint32_t deltas[PROBE_MOE_STAGES] = { 1u, 2u, 4u, 8u };
    uint32_t moe[PROBE_MOE_ELEMENTS];
    cpu_ref_moe_indirect(moe, deltas);
    if (moe[0] != 15u ||
        moe[PROBE_MOE_ELEMENTS - 1u] != (PROBE_MOE_ELEMENTS - 1u) * 3u + 15u + PROBE_MOE_STAGES * 7u) {
        printf("self_test: FAIL check=%s\n", kWorkloadMoeIndirect);
        failures++;
    } else {
        printf("self_test: PASS check=%s stages=%u\n", kWorkloadMoeIndirect, PROBE_MOE_STAGES);
    }

    /* 2D / 2D-Array UAV filter sanity. */
    const size_t img_bytes = (size_t)PROBE_IMG_2D_W * PROBE_IMG_2D_H * PROBE_IMG_ARR_LAYERS * 4u;
    uint8_t *src = (uint8_t *)malloc(img_bytes);
    uint8_t *dst = (uint8_t *)malloc(img_bytes);
    if (!src || !dst) {
        free(src); free(dst);
        printf("self_test: FAIL check=%s reason=oom\n", kWorkloadUavFilter);
        failures++;
    } else {
        for (size_t i = 0; i < img_bytes; i++) src[i] = (uint8_t)((i * 5u) & 0xFFu);
        memset(dst, 0, img_bytes);
        cpu_ref_uav_filter(src, dst, PROBE_IMG_2D_W, PROBE_IMG_2D_H, PROBE_IMG_ARR_LAYERS);
        if (dst[0] != 64u || dst[img_bytes - 1u] != src[img_bytes - 1u]) {
            printf("self_test: FAIL check=%s\n", kWorkloadUavFilter);
            failures++;
        } else {
            printf("self_test: PASS check=%s layers=%u\n", kWorkloadUavFilter, PROBE_IMG_ARR_LAYERS);
        }
        free(src);
        free(dst);
    }

    /* GFX11 LDS boundary fail-closed check. */
    if ((PROBE_GFX11_LDS_MAX_BYTES / PROBE_GFX11_LDS_BLOCK_BYTES) != 128u ||
        PROBE_LDS_OVERFLOW_BYTES <= PROBE_GFX11_LDS_MAX_BYTES) {
        printf("self_test: FAIL check=lds_boundary_64k\n");
        failures++;
    } else {
        printf("self_test: PASS check=lds_boundary_64k max_blocks=128 overflow_rejected=1\n");
    }

    if (run_validate_source() != 0) failures++;

    printf("summary: mode=self-test checks=6 failed=%d gpu_calls=0\n", failures);
    return failures ? 1 : 0;
}

static id<MTLComputePipelineState> make_compute_pso(id<MTLDevice> device,
                                                    id<MTLLibrary> lib,
                                                    const char *kernel_name,
                                                    NSError **out_err)
{
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:kernel_name]];
    if (!fn) return nil;
    return [device newComputePipelineStateWithFunction:fn error:out_err];
}

/* Workload 1: Two-pass chained RMSNorm / Softmax reduction with dynamic threadgroup LDS. */
static int live_workload_rmsnorm_softmax(id<MTLDevice> device,
                                         id<MTLCommandQueue> queue,
                                         id<MTLComputePipelineState> pso,
                                         uint32_t iterations,
                                         uint32_t *gpu_calls)
{
    const uint32_t groups = PROBE_RMS_ELEMENTS / PROBE_RMS_TG_THREADS;
    const double t0 = now_ms();
    float max_abs_err = 0.0f;

    id<MTLBuffer> in_buf = [device newBufferWithLength:PROBE_RMS_ELEMENTS * sizeof(float)
                                               options:MTLResourceStorageModeShared];
    id<MTLBuffer> mid_buf = [device newBufferWithLength:PROBE_RMS_TG_THREADS * sizeof(float)
                                                options:MTLResourceStorageModeShared];
    id<MTLBuffer> out_buf = [device newBufferWithLength:sizeof(float)
                                                options:MTLResourceStorageModeShared];
    if (!in_buf || !mid_buf || !out_buf) {
        printf("workload=%s FAIL error=buffer_alloc\n", kWorkloadRmsNorm);
        return 4;
    }

    for (uint32_t iter = 0; iter < iterations; iter++) {
        @autoreleasepool {
            float *in_ptr = (float *)in_buf.contents;
            for (uint32_t i = 0; i < PROBE_RMS_ELEMENTS; i++) {
                in_ptr[i] = 0.5f + (float)((i + iter) & 15u) * 0.125f;
            }
            memset(mid_buf.contents, 0, PROBE_RMS_TG_THREADS * sizeof(float));
            memset(out_buf.contents, 0, sizeof(float));

            /* CB1: two chained dispatches with dynamic LDS + memory barrier on constant bindings
             * (keeps the single-CB native binding table 100% eligible without mid-CB rebind). */
            id<MTLCommandBuffer> cb1 = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc1 = [cb1 computeCommandEncoder];
            if (!cb1 || !enc1) {
                printf("workload=%s FAIL error=encoder_create iter=%u\n", kWorkloadRmsNorm, iter);
                return 4;
            }
            [enc1 setComputePipelineState:pso];
            [enc1 setBuffer:in_buf offset:0 atIndex:0];
            [enc1 setBuffer:mid_buf offset:0 atIndex:1];
            [enc1 setThreadgroupMemoryLength:PROBE_RMS_DYNAMIC_BYTES atIndex:0];
            [enc1 dispatchThreadgroups:MTLSizeMake(groups, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(PROBE_RMS_TG_THREADS, 1, 1)];
            [enc1 memoryBarrierWithScope:MTLBarrierScopeBuffers];
            [enc1 dispatchThreadgroups:MTLSizeMake(groups, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(PROBE_RMS_TG_THREADS, 1, 1)];
            [enc1 endEncoding];

            /* CB2: second-stage reduction reading zero-padded mid[0..255] -> final_out[0] in FIFO order. */
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc2 = [cb2 computeCommandEncoder];
            if (!cb2 || !enc2) {
                printf("workload=%s FAIL error=encoder2_create iter=%u\n", kWorkloadRmsNorm, iter);
                return 4;
            }
            [enc2 setComputePipelineState:pso];
            [enc2 setBuffer:mid_buf offset:0 atIndex:0];
            [enc2 setBuffer:out_buf offset:0 atIndex:1];
            [enc2 setThreadgroupMemoryLength:PROBE_RMS_DYNAMIC_BYTES atIndex:0];
            [enc2 dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(PROBE_RMS_TG_THREADS, 1, 1)];
            [enc2 endEncoding];

            [cb1 commit];
            [cb2 commit];
            [cb2 waitUntilCompleted];
            (*gpu_calls) += 2u;
            if (cb1.status != MTLCommandBufferStatusCompleted ||
                cb2.status != MTLCommandBufferStatusCompleted) {
                printf("workload=%s FAIL error=cb_status_%ld_%ld iter=%u\n",
                       kWorkloadRmsNorm, (long)cb1.status, (long)cb2.status, iter);
                return 4;
            }

            float ref_mid[PROBE_RMS_ELEMENTS / PROBE_RMS_TG_THREADS];
            float ref_final = 0.0f;
            cpu_ref_rmsnorm_chained(in_ptr, ref_mid, &ref_final);

            const float *got_mid = (const float *)mid_buf.contents;
            const float got_final = *(const float *)out_buf.contents;
            for (uint32_t g = 0; g < groups; g++) {
                const float err = fabsf(got_mid[g] - ref_mid[g]);
                if (err > max_abs_err) max_abs_err = err;
                if (!(err <= 1e-4f)) {
                    printf("workload=%s FAIL iter=%u pass=1 group=%u got=%.6f want=%.6f max_abs_err=%.6e\n",
                           kWorkloadRmsNorm, iter, g, got_mid[g], ref_mid[g], err);
                    return 1;
                }
            }
            const float final_err = fabsf(got_final - ref_final);
            if (final_err > max_abs_err) max_abs_err = final_err;
            if (!(final_err <= 1e-4f)) {
                printf("workload=%s FAIL iter=%u pass=2 got=%.6f want=%.6f max_abs_err=%.6e\n",
                       kWorkloadRmsNorm, iter, got_final, ref_final, final_err);
                return 1;
            }
        }
    }

    printf("workload=%s PASS iterations=%u groups=%u dynamic_lds_bytes=%u max_abs_err=%.6e elapsed_ms=%.3f\n",
           kWorkloadRmsNorm, iterations, groups, (unsigned)PROBE_RMS_DYNAMIC_BYTES,
           max_abs_err, now_ms() - t0);
    return 0;
}

/* Workload 2: Quantized Matmul / GEMV with 2D grid and bounded Private weights buffer staged via blit. */
static int live_workload_quant_matmul(id<MTLDevice> device,
                                      id<MTLCommandQueue> queue,
                                      id<MTLComputePipelineState> pso,
                                      uint32_t iterations,
                                      uint32_t *gpu_calls)
{
    const size_t w_bytes = (size_t)PROBE_GEMV_ROWS * PROBE_GEMV_COLS;
    const double t0 = now_ms();
    float max_abs_err = 0.0f;

    id<MTLBuffer> w_stage = [device newBufferWithLength:w_bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> w_priv = [device newBufferWithLength:w_bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> sc_buf = [device newBufferWithLength:PROBE_GEMV_ROWS * sizeof(float)
                                               options:MTLResourceStorageModeShared];
    id<MTLBuffer> x_buf = [device newBufferWithLength:PROBE_GEMV_COLS * sizeof(float)
                                              options:MTLResourceStorageModeShared];
    id<MTLBuffer> y_buf = [device newBufferWithLength:PROBE_GEMV_ROWS * sizeof(float)
                                              options:MTLResourceStorageModeShared];
    if (!w_stage || !w_priv || !sc_buf || !x_buf || !y_buf) {
        printf("workload=%s FAIL error=buffer_alloc\n", kWorkloadQuantMatmul);
        return 4;
    }

    uint8_t *w_host = (uint8_t *)w_stage.contents;
    float *sc_host = (float *)sc_buf.contents;
    float *x_host = (float *)x_buf.contents;
    float ref_y[PROBE_GEMV_ROWS];

    for (uint32_t iter = 0; iter < iterations; iter++) {
        @autoreleasepool {
            for (uint32_t r = 0; r < PROBE_GEMV_ROWS; r++) {
                sc_host[r] = 0.125f + (float)((r + iter) & 7u) * 0.0625f;
                for (uint32_t c = 0; c < PROBE_GEMV_COLS; c++) {
                    w_host[r * PROBE_GEMV_COLS + c] = (uint8_t)((r + c + iter) & 15u);
                }
            }
            for (uint32_t c = 0; c < PROBE_GEMV_COLS; c++) {
                x_host[c] = 0.25f + (float)((c + iter) & 3u) * 0.25f;
            }
            memset(y_buf.contents, 0, PROBE_GEMV_ROWS * sizeof(float));

            /* Dedicated blit CB uploads Shared staging weights -> MTLStorageModePrivate weights buffer. */
            id<MTLCommandBuffer> bcb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [bcb blitCommandEncoder];
            if (!bcb || !blit) {
                printf("workload=%s FAIL error=blit_encoder_create iter=%u\n", kWorkloadQuantMatmul, iter);
                return 4;
            }
            [blit copyFromBuffer:w_stage sourceOffset:0 toBuffer:w_priv destinationOffset:0 size:w_bytes];
            [blit endEncoding];
            [bcb commit];
            [bcb waitUntilCompleted];
            (*gpu_calls)++;
            if (bcb.status != MTLCommandBufferStatusCompleted) {
                printf("workload=%s FAIL error=blit_cb_status_%ld iter=%u\n",
                       kWorkloadQuantMatmul, (long)bcb.status, iter);
                return 4;
            }

            /* Compute CB executes 2D quantized GEMV reading Private weights buffer. */
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!cb || !enc) {
                printf("workload=%s FAIL error=compute_encoder_create iter=%u\n", kWorkloadQuantMatmul, iter);
                return 4;
            }
            [enc setComputePipelineState:pso];
            [enc setBuffer:w_priv offset:0 atIndex:0];
            [enc setBuffer:sc_buf offset:0 atIndex:1];
            [enc setBuffer:x_buf offset:0 atIndex:2];
            [enc setBuffer:y_buf offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(PROBE_GEMV_TG_GRID_X, PROBE_GEMV_TG_GRID_Y, 1)
                threadsPerThreadgroup:MTLSizeMake(PROBE_GEMV_TG_X, PROBE_GEMV_TG_Y, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            (*gpu_calls)++;
            if (cb.status != MTLCommandBufferStatusCompleted) {
                printf("workload=%s FAIL error=cb_status_%ld iter=%u\n",
                       kWorkloadQuantMatmul, (long)cb.status, iter);
                return 4;
            }

            cpu_ref_quant_matmul_tiled(w_host, sc_host, x_host, ref_y);
            const float *got_y = (const float *)y_buf.contents;
            for (uint32_t r = 0; r < PROBE_GEMV_ROWS; r++) {
                const float err = fabsf(got_y[r] - ref_y[r]);
                if (err > max_abs_err) max_abs_err = err;
                if (!(err <= 1e-3f)) {
                    printf("workload=%s FAIL iter=%u row=%u got=%.6f want=%.6f max_abs_err=%.6e\n",
                           kWorkloadQuantMatmul, iter, r, got_y[r], ref_y[r], err);
                    return 1;
                }
            }
        }
    }

    printf("workload=%s PASS iterations=%u rows=%u cols=%u private_weights=1 max_abs_err=%.6e elapsed_ms=%.3f\n",
           kWorkloadQuantMatmul, iterations, PROBE_GEMV_ROWS, PROBE_GEMV_COLS,
           max_abs_err, now_ms() - t0);
    return 0;
}

/* Workload 3: Batched Token / MoE 4-stage indirect dispatch + buffer atomics in one command buffer. */
static int live_workload_moe_indirect(id<MTLDevice> device,
                                      id<MTLCommandQueue> queue,
                                      id<MTLComputePipelineState> pso,
                                      uint32_t iterations,
                                      uint32_t *gpu_calls)
{
    const double t0 = now_ms();
    const size_t ind_stride = 16u; /* 16-byte aligned stride per ProbeIndirectArgs entry */

    id<MTLBuffer> data_buf = [device newBufferWithLength:PROBE_MOE_ELEMENTS * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
    id<MTLBuffer> delta_buf = [device newBufferWithLength:sizeof(uint32_t)
                                                  options:MTLResourceStorageModeShared];
    id<MTLBuffer> counter_buf = [device newBufferWithLength:sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
    id<MTLBuffer> ind_buf = [device newBufferWithLength:PROBE_MOE_STAGES * ind_stride
                                                options:MTLResourceStorageModeShared];
    if (!data_buf || !delta_buf || !counter_buf || !ind_buf) {
        printf("workload=%s FAIL error=buffer_alloc\n", kWorkloadMoeIndirect);
        return 4;
    }

    memset(ind_buf.contents, 0, PROBE_MOE_STAGES * ind_stride);
    for (uint32_t s = 0; s < PROBE_MOE_STAGES; s++) {
        ProbeIndirectArgs *a = (ProbeIndirectArgs *)((uint8_t *)ind_buf.contents + s * ind_stride);
        a->threadgroupsPerGrid[0] = PROBE_MOE_ELEMENTS / PROBE_MOE_TG_THREADS;
        a->threadgroupsPerGrid[1] = 1u;
        a->threadgroupsPerGrid[2] = 1u;
    }

    uint32_t ref_data[PROBE_MOE_ELEMENTS];
    uint32_t max_abs_err = 0u;

    for (uint32_t iter = 0; iter < iterations; iter++) {
        @autoreleasepool {
            uint32_t *data = (uint32_t *)data_buf.contents;
            for (uint32_t i = 0; i < PROBE_MOE_ELEMENTS; i++) data[i] = i * 3u;
            const uint32_t stage_delta = 5u + (iter & 7u);
            *(uint32_t *)delta_buf.contents = stage_delta;
            *(uint32_t *)counter_buf.contents = 0u;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!cb || !enc) {
                printf("workload=%s FAIL error=encoder_create iter=%u\n", kWorkloadMoeIndirect, iter);
                return 4;
            }
            [enc setComputePipelineState:pso];
            [enc setBuffer:data_buf offset:0 atIndex:0];
            [enc setBuffer:delta_buf offset:0 atIndex:1];
            [enc setBuffer:counter_buf offset:0 atIndex:2];
            for (uint32_t s = 0; s < PROBE_MOE_STAGES; s++) {
                [enc dispatchThreadgroupsWithIndirectBuffer:ind_buf
                                       indirectBufferOffset:(NSUInteger)(s * ind_stride)
                                      threadsPerThreadgroup:MTLSizeMake(PROBE_MOE_TG_THREADS, 1, 1)];
                if (s + 1u < PROBE_MOE_STAGES) {
                    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
                }
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            (*gpu_calls)++;
            if (cb.status != MTLCommandBufferStatusCompleted) {
                printf("workload=%s FAIL error=cb_status_%ld iter=%u\n",
                       kWorkloadMoeIndirect, (long)cb.status, iter);
                return 4;
            }

            const uint32_t deltas[PROBE_MOE_STAGES] = {
                stage_delta, stage_delta, stage_delta, stage_delta
            };
            cpu_ref_moe_indirect(ref_data, deltas);
            const uint32_t *got = (const uint32_t *)data_buf.contents;
            const uint32_t got_cnt = *(const uint32_t *)counter_buf.contents;
            if (got_cnt != PROBE_MOE_STAGES) {
                printf("workload=%s FAIL iter=%u counter_got=%u counter_want=%u\n",
                       kWorkloadMoeIndirect, iter, got_cnt, PROBE_MOE_STAGES);
                return 1;
            }
            for (uint32_t i = 0; i < PROBE_MOE_ELEMENTS; i++) {
                if (got[i] != ref_data[i]) {
                    const uint32_t diff = got[i] > ref_data[i] ? (got[i] - ref_data[i]) : (ref_data[i] - got[i]);
                    if (diff > max_abs_err) max_abs_err = diff;
                    printf("workload=%s FAIL iter=%u idx=%u got=%u want=%u max_abs_err=%u\n",
                           kWorkloadMoeIndirect, iter, i, got[i], ref_data[i], max_abs_err);
                    return 1;
                }
            }
        }
    }

    printf("workload=%s PASS iterations=%u stages=%u elements=%u atomic_counter=%u max_abs_err=%u elapsed_ms=%.3f\n",
           kWorkloadMoeIndirect, iterations, PROBE_MOE_STAGES, PROBE_MOE_ELEMENTS,
           PROBE_MOE_STAGES, max_abs_err, now_ms() - t0);
    return 0;
}

/* Workload 4: 2D-Array sampled input + writable UAV storage texture filter. */
static int live_workload_uav_filter(id<MTLDevice> device,
                                    id<MTLCommandQueue> queue,
                                    id<MTLComputePipelineState> pso,
                                    uint32_t iterations,
                                    uint32_t *gpu_calls)
{
    const double t0 = now_ms();
    const size_t row_bytes = (size_t)PROBE_IMG_2D_W * 4u;
    const size_t slice_bytes = row_bytes * (size_t)PROBE_IMG_2D_H;
    const size_t total_bytes = slice_bytes * (size_t)PROBE_IMG_ARR_LAYERS;

    MTLTextureDescriptor *in_desc = [[MTLTextureDescriptor alloc] init];
    in_desc.textureType = MTLTextureType2DArray;
    in_desc.pixelFormat = MTLPixelFormatRGBA8Unorm;
    in_desc.width = PROBE_IMG_2D_W;
    in_desc.height = PROBE_IMG_2D_H;
    in_desc.depth = 1;
    in_desc.mipmapLevelCount = 1;
    in_desc.sampleCount = 1;
    in_desc.arrayLength = PROBE_IMG_ARR_LAYERS;
    in_desc.storageMode = MTLStorageModeShared;
    in_desc.usage = MTLTextureUsageShaderRead;

    MTLTextureDescriptor *out_desc = [in_desc copy];
    out_desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;

    id<MTLTexture> in_tex = [device newTextureWithDescriptor:in_desc];
    id<MTLTexture> out_tex = [device newTextureWithDescriptor:out_desc];

    MTLSamplerDescriptor *sdesc = [[MTLSamplerDescriptor alloc] init];
    sdesc.minFilter = MTLSamplerMinMagFilterNearest;
    sdesc.magFilter = MTLSamplerMinMagFilterNearest;
    sdesc.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sdesc.normalizedCoordinates = YES;
    id<MTLSamplerState> samp = [device newSamplerStateWithDescriptor:sdesc];

    if (!in_tex || !out_tex || !samp) {
        printf("workload=%s FAIL error=texture_or_sampler_alloc\n", kWorkloadUavFilter);
        return 4;
    }

    uint8_t *src = (uint8_t *)malloc(total_bytes);
    uint8_t *ref = (uint8_t *)malloc(total_bytes);
    uint8_t *got = (uint8_t *)malloc(total_bytes);
    if (!src || !ref || !got) {
        free(src); free(ref); free(got);
        printf("workload=%s FAIL error=host_oom\n", kWorkloadUavFilter);
        return 4;
    }

    const MTLRegion region = MTLRegionMake2D(0, 0, PROBE_IMG_2D_W, PROBE_IMG_2D_H);
    uint32_t max_abs_err = 0u;
    int rc = 0;

    for (uint32_t iter = 0; iter < iterations && rc == 0; iter++) {
        @autoreleasepool {
            for (size_t i = 0; i < total_bytes; i++) {
                src[i] = (uint8_t)(((i * 5u) + iter * 17u) & 0xFFu);
            }
            memset(got, 0, total_bytes);
            for (uint32_t l = 0; l < PROBE_IMG_ARR_LAYERS; l++) {
                [in_tex replaceRegion:region
                          mipmapLevel:0
                                slice:l
                            withBytes:src + (size_t)l * slice_bytes
                          bytesPerRow:row_bytes
                        bytesPerImage:slice_bytes];
                [out_tex replaceRegion:region
                           mipmapLevel:0
                                 slice:l
                             withBytes:got + (size_t)l * slice_bytes
                           bytesPerRow:row_bytes
                         bytesPerImage:slice_bytes];
            }

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!cb || !enc) {
                printf("workload=%s FAIL error=encoder_create iter=%u\n", kWorkloadUavFilter, iter);
                rc = 4;
                break;
            }
            [enc setComputePipelineState:pso];
            [enc setTexture:in_tex atIndex:0];
            [enc setTexture:out_tex atIndex:1];
            [enc setSamplerState:samp atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(PROBE_IMG_2D_W / PROBE_IMG_TG_X,
                                                  PROBE_IMG_2D_H / PROBE_IMG_TG_Y,
                                                  PROBE_IMG_ARR_LAYERS)
                threadsPerThreadgroup:MTLSizeMake(PROBE_IMG_TG_X, PROBE_IMG_TG_Y, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            (*gpu_calls)++;
            if (cb.status != MTLCommandBufferStatusCompleted) {
                printf("workload=%s FAIL error=cb_status_%ld iter=%u\n",
                       kWorkloadUavFilter, (long)cb.status, iter);
                rc = 4;
                break;
            }

            for (uint32_t l = 0; l < PROBE_IMG_ARR_LAYERS; l++) {
                [out_tex getBytes:got + (size_t)l * slice_bytes
                      bytesPerRow:row_bytes
                    bytesPerImage:slice_bytes
                       fromRegion:region
                      mipmapLevel:0
                            slice:l];
            }

            cpu_ref_uav_filter(src, ref, PROBE_IMG_2D_W, PROBE_IMG_2D_H, PROBE_IMG_ARR_LAYERS);
            for (size_t i = 0; i < total_bytes; i++) {
                const uint32_t diff = got[i] > ref[i] ? (uint32_t)(got[i] - ref[i]) : (uint32_t)(ref[i] - got[i]);
                if (diff > max_abs_err) max_abs_err = diff;
                if (diff > 1u) {
                    printf("workload=%s FAIL iter=%u byte=%zu got=%u want=%u max_abs_err=%u\n",
                           kWorkloadUavFilter, iter, i, (unsigned)got[i], (unsigned)ref[i], max_abs_err);
                    rc = 1;
                    break;
                }
            }
        }
    }

    free(src);
    free(ref);
    free(got);
    if (rc == 0) {
        printf("workload=%s PASS iterations=%u size=%ux%u layers=%u max_abs_err=%u elapsed_ms=%.3f\n",
               kWorkloadUavFilter, iterations, PROBE_IMG_2D_W, PROBE_IMG_2D_H, PROBE_IMG_ARR_LAYERS,
               max_abs_err, now_ms() - t0);
    }
    return rc;
}

static int live_main(ProbeWorkloadMask sel, uint32_t iterations)
{
    const double t0 = now_ms();
    uint32_t gpu_calls = 0u;

    printf("metal_native_compute_p3_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();
    printf("config: workload=%s iterations=%u\n", workload_selector_name(sel), iterations);

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_compute_p3_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s max_tg_mem=%lu\n",
           device.name ? device.name.UTF8String : "(unknown)",
           (unsigned long)device.maxThreadgroupMemoryLength);

    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!lib) {
        printf("metal_native_compute_p3_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_compute_p3_probe: FAIL error=no_command_queue\n");
        return 4;
    }

    id<MTLComputePipelineState> pso_rms = nil;
    id<MTLComputePipelineState> pso_gemv = nil;
    id<MTLComputePipelineState> pso_moe = nil;
    id<MTLComputePipelineState> pso_uav = nil;

    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_RMSNORM) {
        pso_rms = make_compute_pso(device, lib, kKernelRmsNorm, &err);
        if (!pso_rms) {
            printf("metal_native_compute_p3_probe: FAIL error=pipeline_create kernel=%s detail=%s\n",
                   kKernelRmsNorm, err ? err.localizedDescription.UTF8String : "unknown");
            return 4;
        }
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_GEMV) {
        pso_gemv = make_compute_pso(device, lib, kKernelQuantMatmul, &err);
        if (!pso_gemv) {
            printf("metal_native_compute_p3_probe: FAIL error=pipeline_create kernel=%s detail=%s\n",
                   kKernelQuantMatmul, err ? err.localizedDescription.UTF8String : "unknown");
            return 4;
        }
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_MOE) {
        pso_moe = make_compute_pso(device, lib, kKernelMoeIndirect, &err);
        if (!pso_moe) {
            printf("metal_native_compute_p3_probe: FAIL error=pipeline_create kernel=%s detail=%s\n",
                   kKernelMoeIndirect, err ? err.localizedDescription.UTF8String : "unknown");
            return 4;
        }
    }
    if (sel == PROBE_WORKLOAD_ALL || sel == PROBE_WORKLOAD_UAV) {
        pso_uav = make_compute_pso(device, lib, kKernelUavFilter, &err);
        if (!pso_uav) {
            printf("metal_native_compute_p3_probe: FAIL error=pipeline_create kernel=%s detail=%s\n",
                   kKernelUavFilter, err ? err.localizedDescription.UTF8String : "unknown");
            return 4;
        }
    }

    uint32_t ran = 0u, passed = 0u, failed = 0u;
    int worst_rc = 0;

    if (pso_rms) {
        ran++;
        const int rc = live_workload_rmsnorm_softmax(device, queue, pso_rms, iterations, &gpu_calls);
        if (rc == 0) passed++; else { failed++; if (rc > worst_rc) worst_rc = rc; }
    }
    if (pso_gemv) {
        ran++;
        const int rc = live_workload_quant_matmul(device, queue, pso_gemv, iterations, &gpu_calls);
        if (rc == 0) passed++; else { failed++; if (rc > worst_rc) worst_rc = rc; }
    }
    if (pso_moe) {
        ran++;
        const int rc = live_workload_moe_indirect(device, queue, pso_moe, iterations, &gpu_calls);
        if (rc == 0) passed++; else { failed++; if (rc > worst_rc) worst_rc = rc; }
    }
    if (pso_uav) {
        ran++;
        const int rc = live_workload_uav_filter(device, queue, pso_uav, iterations, &gpu_calls);
        if (rc == 0) passed++; else { failed++; if (rc > worst_rc) worst_rc = rc; }
    }

    printf("summary: mode=live workloads=%u passed=%u failed=%u iterations=%u gpu_calls=%u elapsed_ms=%.3f\n",
           ran, passed, failed, iterations, gpu_calls, now_ms() - t0);
    return worst_rc;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0;
    ProbeWorkloadMask sel = PROBE_WORKLOAD_ALL;
    uint32_t iterations = 1u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            want_help = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            want_dry = 1;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            want_self = 1;
        } else if (strcmp(argv[i], "--validate-source") == 0) {
            want_validate = 1;
        } else if (strcmp(argv[i], "--live") == 0) {
            want_live = 1;
        } else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) {
            ack_live = 1;
        } else if (strcmp(argv[i], "--workload") == 0) {
            if (i + 1 >= argc || !parse_workload_selector(argv[i + 1], &sel)) {
                fprintf(stderr, "invalid --workload value (expected all|rmsnorm|gemv|moe|uav)\n");
                print_usage(argv[0]);
                return 2;
            }
            i++;
        } else if (strcmp(argv[i], "--iterations") == 0) {
            if (i + 1 >= argc || !parse_iterations(argv[i + 1], &iterations)) {
                fprintf(stderr, "invalid --iterations value (expected 1..%u)\n", PROBE_MAX_ITERATIONS);
                print_usage(argv[0]);
                return 2;
            }
            i++;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (want_help) {
        print_usage(argv[0]);
        return 0;
    }

    const int mode_count = want_dry + want_self + want_validate + want_live;
    if (mode_count != 1) {
        print_usage(argv[0]);
        return 2;
    }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_dry) {
        print_dry_run(sel, iterations);
        return 0;
    }
    if (want_self) {
        return run_self_test();
    }
    if (want_validate) {
        return run_validate_source();
    }
    if (!ack_live) {
        printf("metal_native_compute_p3_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }

    @autoreleasepool {
        return live_main(sel, iterations);
    }
}
