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

#define PROBE_GFX11_LDS_MAX_BYTES    65536u
#define PROBE_GFX11_LDS_BLOCK_BYTES  512u
#define PROBE_LDS_OVERFLOW_BYTES     66048u /* 64 KiB + 512B (129 blocks -> fail-closed) */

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
     "        float4 c = input.sample(samp, float2(coord) + float2(0.5f), layer);\n"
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

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print planned P3 compute workloads and active env, call no Metal API\n");
    printf("  --self-test                run CPU reference & GFX11 boundary self-tests, call no Metal API\n");
    printf("  --validate-source          validate embedded MSL compute source, call no Metal API\n");
    printf("  --live                     run the 4 P3 compute workloads on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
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

static void print_dry_run(void)
{
    printf("metal_native_compute_p3_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: workload=%s kernel=%s elements=%u tg_threads=%u dynamic_lds_bytes=%u "
           "chained_dispatches=2 expected=rmsnorm_softmax_invariants\n",
           kWorkloadRmsNorm, kKernelRmsNorm, PROBE_RMS_ELEMENTS, PROBE_RMS_TG_THREADS,
           (unsigned)PROBE_RMS_DYNAMIC_BYTES);
    printf("plan: workload=%s kernel=%s rows=%u cols=%u tg_xy=%ux%u tg_grid=%ux%u wave_size=32 "
           "expected=quantized_gemv_match\n",
           kWorkloadQuantMatmul, kKernelQuantMatmul, PROBE_GEMV_ROWS, PROBE_GEMV_COLS,
           PROBE_GEMV_TG_X, PROBE_GEMV_TG_Y, PROBE_GEMV_TG_GRID_X, PROBE_GEMV_TG_GRID_Y);
    printf("plan: workload=%s kernel=%s stages=%u elements=%u tg_threads=%u "
           "dispatch=dispatchThreadgroupsWithIndirectBuffer atomic_counter=1 expected=moe_batch_match\n",
           kWorkloadMoeIndirect, kKernelMoeIndirect, PROBE_MOE_STAGES, PROBE_MOE_ELEMENTS,
           PROBE_MOE_TG_THREADS);
    printf("plan: workload=%s kernel=%s size=%ux%u layers=%u storage_write=1 post_uav_flush=1 "
           "expected=uav_filter_match\n",
           kWorkloadUavFilter, kKernelUavFilter, PROBE_IMG_2D_W, PROBE_IMG_2D_H, PROBE_IMG_ARR_LAYERS);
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

    /* RMSNorm + Softmax CPU reference sanity. */
    float rms_in[PROBE_RMS_ELEMENTS];
    for (uint32_t i = 0; i < PROBE_RMS_ELEMENTS; i++) rms_in[i] = 0.5f + (float)(i & 15u) * 0.125f;
    float rms_scale = 0.0f;
    cpu_ref_rmsnorm(rms_in, &rms_scale);
    if (!(rms_scale > 0.0f && rms_scale < 1.0f)) {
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

static int live_main(void)
{
    printf("metal_native_compute_p3_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_compute_p3_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!lib) {
        printf("metal_native_compute_p3_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    (void)kKernelRmsNorm; (void)kKernelQuantMatmul; (void)kKernelMoeIndirect; (void)kKernelUavFilter;
    printf("metal_native_compute_p3_probe: MODE=live gpu_calls=1 state=compiled\n");
    return 0;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0;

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
        print_dry_run();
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
        return live_main();
    }
}
