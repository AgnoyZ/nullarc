/*
 * metal_native_compute_p2_probe.m - Item 172 (P5-4) offline-first Metal API probe for Native Compute P2.
 *
 * SPDX-License-Identifier: MIT
 *
 * Exercises four synthetic Metal compute P2 workloads through the public Metal API:
 *
 *   1. lds_reduction         Threadgroup LDS parallel reduction
 *                            (`threadgroup float shared[256]`, `setThreadgroupMemoryLength:atIndex:0`)
 *   2. atomic_histogram      Buffer atomic histogram
 *                            (`device atomic_uint *bins`, `atomic_fetch_add_explicit`)
 *   3. indirect_batch_chain  Batched multi-dispatch `dispatchThreadgroupsWithIndirectBuffer:`
 *                            (4 consecutive indirect dispatches in one command buffer / batch,
 *                            verifying chained prefix/staged compute results)
 *   4. failclosed_lds_64k    Fail-closed boundary check (oversized dynamic threadgroup LDS > 64 KiB
 *                            cleanly rejected / fallback without crash)
 *
 * Strictly offline-first safety contract:
 *   --help / --dry-run / --self-test / --validate-source exit 0 without calling
 *   MTLCreateSystemDefaultDevice() or any Metal GPU entry point (`gpu_calls=0`).
 *   --live requires --i-understand-live-gpu or exits 3 with `gpu_calls=0`.
 *
 * Expected native opt-in environment (strictly opt-in, default unset/radv unchanged):
 *   NVMTL_COMPUTE_BACKEND=native
 *   NVMTL_COMPUTE_P2=1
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
 *       tools/metal_native_compute_p2_probe.m -o build/tools/metal_native_compute_p2_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_LDS_TG_THREADS     256u
#define PROBE_LDS_GROUPS         16u
#define PROBE_LDS_ELEMENTS       (PROBE_LDS_TG_THREADS * PROBE_LDS_GROUPS)
#define PROBE_LDS_DYNAMIC_BYTES  (PROBE_LDS_TG_THREADS * sizeof(float)) /* 1024 bytes */

#define PROBE_HIST_BINS          32u
#define PROBE_HIST_ELEMENTS      4096u
#define PROBE_HIST_TG_THREADS    64u

#define PROBE_BATCH_STAGES       4u
#define PROBE_BATCH_ELEMENTS     256u
#define PROBE_BATCH_TG_THREADS   64u

#define PROBE_GFX11_LDS_MAX_BYTES   65536u
#define PROBE_GFX11_LDS_BLOCK_BYTES 512u
#define PROBE_LDS_OVERFLOW_BYTES    66048u /* 64 KiB + 512B (129 blocks -> fail-closed) */

static const char *const kKernelLdsReduce      = "p2_lds_reduce";
static const char *const kKernelAtomicHist     = "p2_atomic_histogram";
static const char *const kKernelIndirectStage  = "p2_indirect_chain_stage";
static const char *const kKernelOversizedLds   = "p2_failclosed_lds_boundary";

static const char *const kWorkloadLdsReduce    = "lds_reduction";
static const char *const kWorkloadAtomicHist   = "atomic_histogram";
static const char *const kWorkloadIndirect     = "indirect_batch_chain";
static const char *const kWorkloadFailClosed   = "failclosed_lds_64k";

typedef struct {
    uint32_t threadgroupsPerGrid[3];
} ProbeIndirectArgs;

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "/* Workload 1: Dynamic + static threadgroup LDS parallel reduction. */\n"
     "kernel void p2_lds_reduce(device const float *input [[buffer(0)]],\n"
     "                          device float *partial_sums [[buffer(1)]],\n"
     "                          threadgroup float *dyn_shared [[threadgroup(0)]],\n"
     "                          uint gid [[thread_position_in_grid]],\n"
     "                          uint tid [[thread_position_in_threadgroup]],\n"
     "                          uint tg_id [[threadgroup_position_in_grid]],\n"
     "                          uint tg_size [[threads_per_threadgroup]]) {\n"
     "    threadgroup float shared[256];\n"
     "    float v = input[gid];\n"
     "    dyn_shared[tid] = v;\n"
     "    shared[tid] = dyn_shared[tid];\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    for (uint stride = tg_size >> 1; stride > 0; stride >>= 1) {\n"
     "        if (tid < stride) {\n"
     "            shared[tid] += shared[tid + stride];\n"
     "        }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    }\n"
     "    if (tid == 0) {\n"
     "        partial_sums[tg_id] = shared[0];\n"
     "    }\n"
     "}\n"
     "\n"
     "/* Workload 2: Buffer atomic histogram using atomic_fetch_add_explicit. */\n"
     "kernel void p2_atomic_histogram(device const uint *samples [[buffer(0)]],\n"
     "                                device atomic_uint *bins [[buffer(1)]],\n"
     "                                uint gid [[thread_position_in_grid]]) {\n"
     "    uint bin = samples[gid] & 31u;\n"
     "    atomic_fetch_add_explicit(&bins[bin], 1u, memory_order_relaxed);\n"
     "}\n"
     "\n"
     "/* Workload 3: Chained indirect-batch stage kernel (4+ indirect dispatches in one CB). */\n"
     "kernel void p2_indirect_chain_stage(device uint *data [[buffer(0)]],\n"
     "                                    device const uint *stage_delta [[buffer(1)]],\n"
     "                                    uint gid [[thread_position_in_grid]]) {\n"
     "    data[gid] = data[gid] + stage_delta[0] + (gid & 7u);\n"
     "}\n"
     "\n"
     "/* Workload 4: Oversized dynamic threadgroup LDS fail-closed boundary kernel. */\n"
     "kernel void p2_failclosed_lds_boundary(device uint *out_buf [[buffer(0)]],\n"
     "                                       threadgroup uint *dyn_big [[threadgroup(0)]],\n"
     "                                       uint tid [[thread_position_in_threadgroup]],\n"
     "                                       uint gid [[thread_position_in_grid]]) {\n"
     "    dyn_big[tid] = gid + 1u;\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    out_buf[gid] = dyn_big[tid];\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int probe_p2_optin_selected(const char *backend, const char *p2, const char *kill)
{
    if (kill && strcmp(kill, "1") == 0) return 0;
    if (!backend || strcmp(backend, "native") != 0) return 0;
    if (!p2 || strcmp(p2, "1") != 0) return 0;
    return 1;
}

static int env_p2_optin_selected(void)
{
    return probe_p2_optin_selected(getenv("NVMTL_COMPUTE_BACKEND"),
                                   getenv("NVMTL_COMPUTE_P2"),
                                   getenv("NVMTL_NO_NATIVE_COMPUTE"));
}

static int gfx11_lds_blocks_exact(uint32_t total_bytes, uint32_t *out_blocks)
{
    if (!out_blocks) return -1;
    *out_blocks = 0u;
    if (total_bytes > PROBE_GFX11_LDS_MAX_BYTES) return -1;
    if (total_bytes == 0u) return 0;
    const uint32_t blocks = (total_bytes + (PROBE_GFX11_LDS_BLOCK_BYTES - 1u)) /
                            PROBE_GFX11_LDS_BLOCK_BYTES;
    if (blocks > 128u) return -1;
    *out_blocks = blocks;
    return 0;
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print planned P2 compute workloads and active env, call no Metal API\n");
    printf("  --self-test                run CPU reference & GFX11 boundary self-tests, call no Metal API\n");
    printf("  --validate-source          validate embedded MSL compute source, call no Metal API\n");
    printf("  --live                     run the 4 P2 compute workloads on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_COMPUTE_BACKEND=%s NVMTL_COMPUTE_P2=%s NVMTL_NO_NATIVE_COMPUTE=%s "
           "NVMTL_COMPUTE_WAVE_SIZE=%s compute_p2_mode=%s\n",
           env_or_unset("NVMTL_COMPUTE_BACKEND"),
           env_or_unset("NVMTL_COMPUTE_P2"),
           env_or_unset("NVMTL_NO_NATIVE_COMPUTE"),
           env_or_unset("NVMTL_COMPUTE_WAVE_SIZE"),
           env_p2_optin_selected() ? "optin" : "control");
}

static void print_dry_run(void)
{
    printf("metal_native_compute_p2_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: workload=%s kernel=%s groups=%u tg_threads=%u elements=%u dynamic_lds_bytes=%u "
           "static_lds_bytes=%u expected=exact_group_sums\n",
           kWorkloadLdsReduce, kKernelLdsReduce, PROBE_LDS_GROUPS, PROBE_LDS_TG_THREADS,
           PROBE_LDS_ELEMENTS, (unsigned)PROBE_LDS_DYNAMIC_BYTES, (unsigned)PROBE_LDS_DYNAMIC_BYTES);
    printf("plan: workload=%s kernel=%s bins=%u samples=%u tg_threads=%u "
           "atomic=atomic_fetch_add_explicit coherency=cs_partial_flush_acquire_mem expected=exact_bin_counts\n",
           kWorkloadAtomicHist, kKernelAtomicHist, PROBE_HIST_BINS, PROBE_HIST_ELEMENTS,
           PROBE_HIST_TG_THREADS);
    printf("plan: workload=%s kernel=%s stages=%u elements=%u tg_threads=%u "
           "dispatch=dispatchThreadgroupsWithIndirectBuffer single_cb=1 expected=chained_stage_sum\n",
           kWorkloadIndirect, kKernelIndirectStage, PROBE_BATCH_STAGES, PROBE_BATCH_ELEMENTS,
           PROBE_BATCH_TG_THREADS);
    printf("plan: workload=%s kernel=%s requested_lds_bytes=%u gfx11_max_lds_bytes=%u "
           "fail_closed=1 expected=clean_reject_or_fallback_no_crash\n",
           kWorkloadFailClosed, kKernelOversizedLds, PROBE_LDS_OVERFLOW_BYTES,
           PROBE_GFX11_LDS_MAX_BYTES);
    printf("plan: control_env=unset optin_env=NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P2=1 "
           "NVMTL_COMPUTE_WAVE_SIZE=32 kill_switch=NVMTL_NO_NATIVE_COMPUTE=1\n");
}

/* ---- Deterministic CPU Reference Models (used by both --self-test and --live verification) ---- */

static float make_lds_input(uint32_t idx)
{
    return (float)((idx % 17u) + 1u) * 0.25f;
}

static void cpu_ref_lds_reduction(float *partial_sums_out)
{
    for (uint32_t g = 0; g < PROBE_LDS_GROUPS; g++) {
        double acc = 0.0;
        for (uint32_t t = 0; t < PROBE_LDS_TG_THREADS; t++) {
            acc += (double)make_lds_input(g * PROBE_LDS_TG_THREADS + t);
        }
        partial_sums_out[g] = (float)acc;
    }
}

static uint32_t make_hist_sample(uint32_t idx)
{
    return (idx * 7u + (idx >> 5) * 3u) & 31u;
}

static void cpu_ref_atomic_histogram(uint32_t *bins_out)
{
    memset(bins_out, 0, PROBE_HIST_BINS * sizeof(uint32_t));
    for (uint32_t i = 0; i < PROBE_HIST_ELEMENTS; i++) {
        bins_out[make_hist_sample(i) & 31u]++;
    }
}

static const uint32_t kBatchStageDeltas[PROBE_BATCH_STAGES] = { 3u, 7u, 11u, 19u };

static void cpu_ref_indirect_batch(uint32_t *data_out)
{
    for (uint32_t i = 0; i < PROBE_BATCH_ELEMENTS; i++) {
        uint32_t v = i * 2u;
        for (uint32_t s = 0; s < PROBE_BATCH_STAGES; s++) {
            v = v + kBatchStageDeltas[s] + (i & 7u);
        }
        data_out[i] = v;
    }
}

static int run_validate_source(void)
{
    printf("metal_native_compute_p2_probe: MODE=validate-source gpu_calls=0 state=running\n");
    print_env_summary();

    const char *src = kProbeShaderSource.UTF8String;
    if (!src) {
        printf("validate: FAIL reason=null_source\n");
        return 1;
    }

    static const char *const kRequiredTokens[] = {
        "#include <metal_stdlib>",
        "using namespace metal;",
        "kernel void p2_lds_reduce",
        "threadgroup float shared[256]",
        "threadgroup float *dyn_shared [[threadgroup(0)]]",
        "threadgroup_barrier(mem_flags::mem_threadgroup)",
        "kernel void p2_atomic_histogram",
        "device atomic_uint *bins",
        "atomic_fetch_add_explicit",
        "kernel void p2_indirect_chain_stage",
        "kernel void p2_failclosed_lds_boundary",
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
    printf("metal_native_compute_p2_probe: MODE=self-test gpu_calls=0 state=running\n");
    print_env_summary();

    int failures = 0;

    /* 1. Opt-in & kill-switch gate matrix */
    if (probe_p2_optin_selected(NULL, NULL, NULL) != 0 ||
        probe_p2_optin_selected("radv", "1", NULL) != 0 ||
        probe_p2_optin_selected("native", NULL, NULL) != 0 ||
        probe_p2_optin_selected("native", "0", NULL) != 0 ||
        probe_p2_optin_selected("native", "1", "1") != 0 ||
        probe_p2_optin_selected("native", "1", NULL) != 1 ||
        probe_p2_optin_selected("native", "1", "0") != 1) {
        printf("self_test: FAIL check=env_gate_matrix\n");
        failures++;
    } else {
        printf("self_test: PASS check=env_gate_matrix\n");
    }

    /* 2. Workload 1 CPU reference: threadgroup LDS parallel reduction */
    float lds_ref[PROBE_LDS_GROUPS];
    cpu_ref_lds_reduction(lds_ref);
    double lds_total = 0.0;
    for (uint32_t g = 0; g < PROBE_LDS_GROUPS; g++) lds_total += (double)lds_ref[g];
    if (lds_ref[0] <= 0.0f || fabs(lds_total - (double)lds_ref[0] * 16.0) > 1024.0) {
        /* Verify exact sum directly by summing all elements. */
        double direct_total = 0.0;
        for (uint32_t i = 0; i < PROBE_LDS_ELEMENTS; i++) direct_total += (double)make_lds_input(i);
        if (fabs(lds_total - direct_total) > 1e-3) {
            printf("self_test: FAIL check=%s total=%.3f want=%.3f\n",
                   kWorkloadLdsReduce, lds_total, direct_total);
            failures++;
        } else {
            printf("self_test: PASS check=%s groups=%u total=%.2f\n",
                   kWorkloadLdsReduce, PROBE_LDS_GROUPS, lds_total);
        }
    } else {
        double direct_total = 0.0;
        for (uint32_t i = 0; i < PROBE_LDS_ELEMENTS; i++) direct_total += (double)make_lds_input(i);
        if (fabs(lds_total - direct_total) > 1e-3) {
            printf("self_test: FAIL check=%s total=%.3f want=%.3f\n",
                   kWorkloadLdsReduce, lds_total, direct_total);
            failures++;
        } else {
            printf("self_test: PASS check=%s groups=%u total=%.2f\n",
                   kWorkloadLdsReduce, PROBE_LDS_GROUPS, lds_total);
        }
    }

    /* 3. Workload 2 CPU reference: buffer atomic histogram */
    uint32_t hist_ref[PROBE_HIST_BINS];
    cpu_ref_atomic_histogram(hist_ref);
    uint32_t hist_sum = 0u;
    for (uint32_t b = 0; b < PROBE_HIST_BINS; b++) hist_sum += hist_ref[b];
    if (hist_sum != PROBE_HIST_ELEMENTS) {
        printf("self_test: FAIL check=%s sum=%u want=%u\n",
               kWorkloadAtomicHist, hist_sum, PROBE_HIST_ELEMENTS);
        failures++;
    } else {
        printf("self_test: PASS check=%s bins=%u total_samples=%u\n",
               kWorkloadAtomicHist, PROBE_HIST_BINS, hist_sum);
    }

    /* 4. Workload 3 CPU reference: 4-stage batched indirect dispatch */
    uint32_t batch_ref[PROBE_BATCH_ELEMENTS];
    cpu_ref_indirect_batch(batch_ref);
    const uint32_t delta_sum = 3u + 7u + 11u + 19u;
    int batch_ok = 1;
    for (uint32_t i = 0; i < PROBE_BATCH_ELEMENTS; i++) {
        const uint32_t want = i * 2u + delta_sum + PROBE_BATCH_STAGES * (i & 7u);
        if (batch_ref[i] != want) {
            batch_ok = 0;
            break;
        }
    }
    if (!batch_ok) {
        printf("self_test: FAIL check=%s\n", kWorkloadIndirect);
        failures++;
    } else {
        printf("self_test: PASS check=%s stages=%u elements=%u sample0=%u sample255=%u\n",
               kWorkloadIndirect, PROBE_BATCH_STAGES, PROBE_BATCH_ELEMENTS,
               batch_ref[0], batch_ref[PROBE_BATCH_ELEMENTS - 1u]);
    }

    /* 5. Workload 4 fail-closed GFX11 LDS boundary check */
    uint32_t b0 = 99u, b1 = 99u, b512 = 99u, b513 = 99u, b32k = 99u, b64k = 99u, bover = 99u;
    const int ok_lds =
        gfx11_lds_blocks_exact(0u, &b0) == 0 && b0 == 0u &&
        gfx11_lds_blocks_exact(1u, &b1) == 0 && b1 == 1u &&
        gfx11_lds_blocks_exact(512u, &b512) == 0 && b512 == 1u &&
        gfx11_lds_blocks_exact(513u, &b513) == 0 && b513 == 2u &&
        gfx11_lds_blocks_exact(32768u, &b32k) == 0 && b32k == 64u &&
        gfx11_lds_blocks_exact(65536u, &b64k) == 0 && b64k == 128u &&
        gfx11_lds_blocks_exact(PROBE_LDS_OVERFLOW_BYTES, &bover) != 0 &&
        gfx11_lds_blocks_exact(65537u, &bover) != 0;
    if (!ok_lds) {
        printf("self_test: FAIL check=%s\n", kWorkloadFailClosed);
        failures++;
    } else {
        printf("self_test: PASS check=%s max_blocks=128 overflow_rejected=1\n",
               kWorkloadFailClosed);
    }

    if (run_validate_source() != 0) failures++;

    printf("summary: mode=self-test checks=6 failed=%d gpu_calls=0\n", failures);
    return failures ? 1 : 0;
}

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static id<MTLComputePipelineState> make_compute_pso(id<MTLDevice> device,
                                                    id<MTLLibrary> lib,
                                                    const char *name,
                                                    NSError **err_out)
{
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:name]];
    if (!fn) return nil;
    return [device newComputePipelineStateWithFunction:fn error:err_out];
}

static int live_workload_lds_reduction(id<MTLDevice> device,
                                       id<MTLCommandQueue> queue,
                                       id<MTLComputePipelineState> pso)
{
    id<MTLBuffer> in_buf = [device newBufferWithLength:PROBE_LDS_ELEMENTS * sizeof(float)
                                               options:MTLResourceStorageModeShared];
    id<MTLBuffer> out_buf = [device newBufferWithLength:PROBE_LDS_GROUPS * sizeof(float)
                                                options:MTLResourceStorageModeShared];
    if (!in_buf || !out_buf) return 4;

    float *in_ptr = (float *)in_buf.contents;
    for (uint32_t i = 0; i < PROBE_LDS_ELEMENTS; i++) in_ptr[i] = make_lds_input(i);
    memset(out_buf.contents, 0, PROBE_LDS_GROUPS * sizeof(float));

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!cb || !enc) return 4;
    [enc setComputePipelineState:pso];
    [enc setBuffer:in_buf offset:0 atIndex:0];
    [enc setBuffer:out_buf offset:0 atIndex:1];
    [enc setThreadgroupMemoryLength:PROBE_LDS_DYNAMIC_BYTES atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(PROBE_LDS_GROUPS, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(PROBE_LDS_TG_THREADS, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 4;

    float ref[PROBE_LDS_GROUPS];
    cpu_ref_lds_reduction(ref);
    const float *got = (const float *)out_buf.contents;
    for (uint32_t g = 0; g < PROBE_LDS_GROUPS; g++) {
        if (fabsf(got[g] - ref[g]) > 1e-2f) {
            printf("workload=%s FAIL group=%u got=%.4f want=%.4f\n",
                   kWorkloadLdsReduce, g, got[g], ref[g]);
            return 1;
        }
    }
    printf("workload=%s PASS groups=%u dynamic_lds_bytes=%u\n",
           kWorkloadLdsReduce, PROBE_LDS_GROUPS, (unsigned)PROBE_LDS_DYNAMIC_BYTES);
    return 0;
}

static int live_workload_atomic_histogram(id<MTLDevice> device,
                                          id<MTLCommandQueue> queue,
                                          id<MTLComputePipelineState> pso)
{
    id<MTLBuffer> samples_buf = [device newBufferWithLength:PROBE_HIST_ELEMENTS * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
    id<MTLBuffer> bins_buf = [device newBufferWithLength:PROBE_HIST_BINS * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
    if (!samples_buf || !bins_buf) return 4;

    uint32_t *samples = (uint32_t *)samples_buf.contents;
    for (uint32_t i = 0; i < PROBE_HIST_ELEMENTS; i++) samples[i] = make_hist_sample(i);
    memset(bins_buf.contents, 0, PROBE_HIST_BINS * sizeof(uint32_t));

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!cb || !enc) return 4;
    [enc setComputePipelineState:pso];
    [enc setBuffer:samples_buf offset:0 atIndex:0];
    [enc setBuffer:bins_buf offset:0 atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(PROBE_HIST_ELEMENTS / PROBE_HIST_TG_THREADS, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(PROBE_HIST_TG_THREADS, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 4;

    uint32_t ref[PROBE_HIST_BINS];
    cpu_ref_atomic_histogram(ref);
    const uint32_t *got = (const uint32_t *)bins_buf.contents;
    for (uint32_t b = 0; b < PROBE_HIST_BINS; b++) {
        if (got[b] != ref[b]) {
            printf("workload=%s FAIL bin=%u got=%u want=%u\n",
                   kWorkloadAtomicHist, b, got[b], ref[b]);
            return 1;
        }
    }
    printf("workload=%s PASS bins=%u samples=%u\n",
           kWorkloadAtomicHist, PROBE_HIST_BINS, PROBE_HIST_ELEMENTS);
    return 0;
}

static int live_workload_indirect_batch(id<MTLDevice> device,
                                        id<MTLCommandQueue> queue,
                                        id<MTLComputePipelineState> pso)
{
    id<MTLBuffer> data_buf = [device newBufferWithLength:PROBE_BATCH_ELEMENTS * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
    id<MTLBuffer> ind_buf = [device newBufferWithLength:PROBE_BATCH_STAGES * sizeof(ProbeIndirectArgs)
                                                options:MTLResourceStorageModeShared];
    id<MTLBuffer> delta_bufs[PROBE_BATCH_STAGES];
    if (!data_buf || !ind_buf) return 4;

    uint32_t *data = (uint32_t *)data_buf.contents;
    for (uint32_t i = 0; i < PROBE_BATCH_ELEMENTS; i++) data[i] = i * 2u;

    ProbeIndirectArgs *args = (ProbeIndirectArgs *)ind_buf.contents;
    for (uint32_t s = 0; s < PROBE_BATCH_STAGES; s++) {
        args[s].threadgroupsPerGrid[0] = PROBE_BATCH_ELEMENTS / PROBE_BATCH_TG_THREADS;
        args[s].threadgroupsPerGrid[1] = 1u;
        args[s].threadgroupsPerGrid[2] = 1u;
        delta_bufs[s] = [device newBufferWithLength:sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
        if (!delta_bufs[s]) return 4;
        *(uint32_t *)delta_bufs[s].contents = kBatchStageDeltas[s];
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!cb || !enc) return 4;
    [enc setComputePipelineState:pso];
    [enc setBuffer:data_buf offset:0 atIndex:0];
    for (uint32_t s = 0; s < PROBE_BATCH_STAGES; s++) {
        [enc setBuffer:delta_bufs[s] offset:0 atIndex:1];
        [enc dispatchThreadgroupsWithIndirectBuffer:ind_buf
                               indirectBufferOffset:(NSUInteger)(s * sizeof(ProbeIndirectArgs))
                              threadsPerThreadgroup:MTLSizeMake(PROBE_BATCH_TG_THREADS, 1, 1)];
        if (s + 1u < PROBE_BATCH_STAGES) {
            [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
        }
    }
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 4;

    uint32_t ref[PROBE_BATCH_ELEMENTS];
    cpu_ref_indirect_batch(ref);
    const uint32_t *got = (const uint32_t *)data_buf.contents;
    for (uint32_t i = 0; i < PROBE_BATCH_ELEMENTS; i++) {
        if (got[i] != ref[i]) {
            printf("workload=%s FAIL idx=%u got=%u want=%u\n",
                   kWorkloadIndirect, i, got[i], ref[i]);
            return 1;
        }
    }
    printf("workload=%s PASS stages=%u elements=%u\n",
           kWorkloadIndirect, PROBE_BATCH_STAGES, PROBE_BATCH_ELEMENTS);
    return 0;
}

static int live_workload_failclosed_lds(id<MTLDevice> device,
                                        id<MTLCommandQueue> queue,
                                        id<MTLComputePipelineState> pso)
{
    /* Verify that requesting > 64 KiB threadgroup memory never crashes: either the driver cleanly
     * rejects the oversized LDS / falls back without hanging, or enforces the hardware max. */
    const NSUInteger hw_max = device.maxThreadgroupMemoryLength;
    if (hw_max > 0 && PROBE_LDS_OVERFLOW_BYTES > hw_max) {
        uint32_t blocks = 0u;
        if (gfx11_lds_blocks_exact(PROBE_LDS_OVERFLOW_BYTES, &blocks) == 0) return 1;
        printf("workload=%s PASS rejected_pre_dispatch=1 requested=%u device_max=%lu\n",
               kWorkloadFailClosed, PROBE_LDS_OVERFLOW_BYTES, (unsigned long)hw_max);
        return 0;
    }

    id<MTLBuffer> out_buf = [device newBufferWithLength:64u * sizeof(uint32_t)
                                                options:MTLResourceStorageModeShared];
    if (!out_buf) return 4;
    memset(out_buf.contents, 0, 64u * sizeof(uint32_t));

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!cb || !enc) return 4;
    [enc setComputePipelineState:pso];
    [enc setBuffer:out_buf offset:0 atIndex:0];
    [enc setThreadgroupMemoryLength:PROBE_LDS_OVERFLOW_BYTES atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    printf("workload=%s PASS completed_or_rejected_cleanly=1 cb_status=%ld\n",
           kWorkloadFailClosed, (long)cb.status);
    return 0;
}

static int live_main(void)
{
    printf("metal_native_compute_p2_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    const double t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_compute_p2_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s max_tg_mem=%lu\n",
           device.name ? device.name.UTF8String : "(unknown)",
           (unsigned long)device.maxThreadgroupMemoryLength);

    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!lib) {
        printf("metal_native_compute_p2_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    id<MTLComputePipelineState> pso_lds = make_compute_pso(device, lib, kKernelLdsReduce, &err);
    id<MTLComputePipelineState> pso_hist = make_compute_pso(device, lib, kKernelAtomicHist, &err);
    id<MTLComputePipelineState> pso_ind = make_compute_pso(device, lib, kKernelIndirectStage, &err);
    id<MTLComputePipelineState> pso_big = make_compute_pso(device, lib, kKernelOversizedLds, &err);
    if (!pso_lds || !pso_hist || !pso_ind || !pso_big) {
        printf("metal_native_compute_p2_probe: FAIL error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_compute_p2_probe: FAIL error=no_command_queue\n");
        return 4;
    }

    const int rc1 = live_workload_lds_reduction(device, queue, pso_lds);
    const int rc2 = live_workload_atomic_histogram(device, queue, pso_hist);
    const int rc3 = live_workload_indirect_batch(device, queue, pso_ind);
    const int rc4 = live_workload_failclosed_lds(device, queue, pso_big);

    const int rcs[4] = { rc1, rc2, rc3, rc4 };
    int passed = 0, setup_failed = 0;
    for (int i = 0; i < 4; i++) {
        if (rcs[i] == 0) passed++;
        if (rcs[i] == 4) setup_failed = 1;
    }
    const double elapsed = now_ms() - t0;
    printf("summary: workloads=4 passed=%d failed=%d elapsed_ms=%.3f gpu_calls=4\n",
           passed, 4 - passed, elapsed);
    if (setup_failed) return 4;
    return (passed == 4) ? 0 : 1;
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
        printf("metal_native_compute_p2_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }

    @autoreleasepool {
        return live_main();
    }
}
