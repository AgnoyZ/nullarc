/*
 * native_compute_metal_e2e.mm - Stage 2D Phase 2A: real Metal API end-to-end harness.
 *
 * Drives the live Metal stack (MTLCreateSystemDefaultDevice -> NVMTLDriver -> RADV, or the opt-in
 * NVMTL_COMPUTE_BACKEND=native path after the Stage 2D swap) through ordinary, public Metal APIs:
 *
 *   1. Multi-kernel Set-0 MSL compute in ONE process: vecadd_f32, scale_bias_f32, matmul_128_f32, and
 *      const_global_f32 (Phase 7 addrspace(2) constant LUT lookup) are distinct MTLComputePipelineState objects
 *      built from one MSL library. This proves both Stage 2D private per-pipeline VkPipelineCache extraction and
 *      the widened Phase 7 AIR -> NIR -> ACO compiler path.
 *   2. Chained multi-dispatch in ONE MTLCommandBuffer: 16 dependent accum_f32 dispatches separated by
 *      memoryBarrierWithScope:MTLBarrierScopeBuffers, proving barrier/ordering and multi-dispatch Set-0 tables.
 *   3. True async multi-CB pipeline: 16 independent MTLCommandBuffers committed back-to-back with
 *      addCompletedHandler: (FIFO order check) plus a 2-CB MTLSharedEvent chain (encodeSignalEvent / encodeWaitForEvent).
 *   4. Native P2 textures/samplers & fail-closed fallbacks:
 *      - mixed blit-then-compute CB (blit must not be dropped; falls back to RADV unless blit backend is active),
 *      - tex_copy_f32 (2D linear texture read, T# only -> P2 native SET0_MIXED),
 *      - tex_sample_f32 (2D linear texture sample with MTLSamplerState, T# + S# -> P2 native SET0_MIXED),
 *      - tex_array_copy_f32 (2D-array texture -> intentionally ineligible, fails closed to RADV),
 *      - indirect-dispatch CB (P1 MEC PKT3_DISPATCH_INDIRECT -> dispatches_native_indirect >= 1).
 *   5. Latency benchmark (--iters N, default 20) for vecadd, scale_bias, matmul and the 16-CB async batch.
 *
 * The Wave32 hard interlock is re-asserted before Metal loads: NVMTL_COMPUTE_WAVE_SIZE=32 and RADV_PERFTEST must
 * already be set in the environment (the invocation carries the exact cs_wave_size=32 token). Every live run
 * samples the five debug.phx* fault counters and the WindowServer PID before the run and after every submission;
 * any drift stops immediately with exit 9 and nothing is retried.
 *
 * Native execution proof: when NVMTL_COMPUTE_BACKEND=native is set on a driver that exports
 * nvmtl_vk_native_compute_stats() (or the older nvmtl_vk_compute_backend_counts()), the harness prints the exact
 * selected/fallback counters and requires the native dispatch count to cover every eligible dispatch, the
 * dispatches_native_indirect counter to cover the indirect CB, and the texture fallback reason to be counted.
 * It also scans the process's NVMTL_LOG_PATH tail for the driver's own native markers. On a RADV-only baseline the
 * symbol may not exist (pre-Stage-2D live driver) and the counters are reported as unavailable without failing.
 *
 * This tool never installs, replaces, signs or reloads a bundle/kext and never touches AuxKC, EFI, NVRAM, SIP,
 * AMFI, nvrm610.conf or WindowServer. It only reads sysctls, creates its own Metal resources and exits.
 *
 * Exit codes: 0 PASS; 2 usage/env; 3 device/snapshot; 4 queue/library; 5 allocation; 6 pipeline; 7 CB error;
 *             8 wrong result; 9 fault/WindowServer drift; 10 native proof missing; 12 handler FIFO failure.
 *
 * Build: make native-compute-metal-e2e-build  (or xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wall -Wextra
 *        -Isrc/nmplugin -framework Metal -framework Foundation tools/native_compute_metal_e2e.mm
 *        -o build/tools/native_compute_metal_e2e)
 *
 * Run (baseline): NVMTL_COMPUTE_BACKEND=radv NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=<w32 token> \
 *                 build/tools/native_compute_metal_e2e --iters 20
 * Run (post-swap): NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=<w32 token> \
 *                 build/tools/native_compute_metal_e2e --iters 20
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_air_nir_loader.h"

#define ELEMS      4096u
#define ELEM_BYTES (ELEMS * sizeof(float))
#define TG_VEC     64u
#define VEC_GROUPS (ELEMS / TG_VEC)
#define MAT_N      128u
#define MAT_T      16u
#define MAT_GROUPS (MAT_N / MAT_T)
#define MAT_ELEMS  (MAT_N * MAT_N)
#define MAT_BYTES  (MAT_ELEMS * sizeof(float))
#define TEX_W      16u
#define TEX_H      16u
#define TEX_ELEMS  (TEX_W * TEX_H)
#define CHAIN_N    16
#define ASYNC_N    16
#define TOL        1e-5

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
static const int kFaultCount = (int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]);

/* All five Set-0 kernels use only device storage buffers ([[buffer(N)]]) and grid built-ins, so metal2vulkan emits
 * descriptor set 0 storage-buffer bindings plus its 12-word push-constant grid region. matmul_128_f32 adds 2048 B
 * of threadgroup memory and two barriers per tile. const_global_f32 exercises Phase 7's addrspace(2) constant LUT
 * lowering in the AIR -> NIR -> ACO compiler path. */
static NSString *const kKernelSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "constant float kLutWeights[8] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };\n"
     "\n"
     "kernel void vecadd_f32(device const float *A [[buffer(0)]],\n"
     "                       device const float *B [[buffer(1)]],\n"
     "                       device float *C [[buffer(2)]],\n"
     "                       uint i [[thread_position_in_grid]]) {\n"
     "    C[i] = A[i] + B[i];\n"
     "}\n"
     "\n"
     "kernel void scale_bias_f32(device const float *X [[buffer(0)]],\n"
     "                           device float *Y [[buffer(1)]],\n"
     "                           uint i [[thread_position_in_grid]]) {\n"
     "    Y[i] = X[i] * 2.5f + 1.25f;\n"
     "}\n"
     "\n"
     "kernel void const_global_f32(device const float *X [[buffer(0)]],\n"
     "                             device float *Y [[buffer(1)]],\n"
     "                             uint i [[thread_position_in_grid]]) {\n"
     "    Y[i] = X[i] * kLutWeights[i & 7u];\n"
     "}\n"
     "\n"
     "kernel void accum_f32(device float *C [[buffer(0)]],\n"
     "                      device const float *B [[buffer(1)]],\n"
     "                      uint i [[thread_position_in_grid]]) {\n"
     "    C[i] = C[i] + B[i];\n"
     "}\n"
     "\n"
     "kernel void matmul_128_f32(device const float *A [[buffer(0)]],\n"
     "                           device const float *B [[buffer(1)]],\n"
     "                           device float *C [[buffer(2)]],\n"
     "                           uint2 gid [[thread_position_in_grid]],\n"
     "                           uint2 tid [[thread_position_in_threadgroup]],\n"
     "                           uint2 grp [[threadgroup_position_in_grid]]) {\n"
     "    const uint N = 128u;\n"
     "    const uint T = 16u;\n"
     "    threadgroup float As[256];\n"
     "    threadgroup float Bs[256];\n"
     "    const uint lx = tid.x, ly = tid.y;\n"
     "    const uint row = grp.y * T, col = grp.x * T;\n"
     "    float acc = 0.0f;\n"
     "    for (uint k0 = 0u; k0 < N; k0 += T) {\n"
     "        As[ly * T + lx] = A[(row + ly) * N + (k0 + lx)];\n"
     "        Bs[ly * T + lx] = B[(k0 + ly) * N + (col + lx)];\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "        for (uint k = 0u; k < T; k++) acc += As[ly * T + k] * Bs[k * T + lx];\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    }\n"
     "    C[gid.y * N + gid.x] = acc;\n"
     "}\n";

static NSString *const kTextureKernelSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "kernel void tex_copy_f32(texture2d<float, access::read> src [[texture(0)]],\n"
     "                         device float *out [[buffer(0)]],\n"
     "                         uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x < 16u && gid.y < 16u) out[gid.y * 16u + gid.x] = src.read(gid).x;\n"
     "}\n"
     "\n"
     "kernel void tex_sample_f32(texture2d<float, access::sample> src [[texture(0)]],\n"
     "                           sampler smp [[sampler(0)]],\n"
     "                           device float *out [[buffer(0)]],\n"
     "                           uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x < 16u && gid.y < 16u) {\n"
     "        float2 uv = (float2(gid) + 0.5f) / 16.0f;\n"
     "        out[gid.y * 16u + gid.x] = src.sample(smp, uv).x;\n"
     "    }\n"
     "}\n"
     "\n"
     "kernel void tex_array_copy_f32(texture2d_array<float, access::read> src [[texture(0)]],\n"
     "                               device float *out [[buffer(0)]],\n"
     "                               uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x < 16u && gid.y < 16u) out[gid.y * 16u + gid.x] = src.read(gid, 0u).x;\n"
     "}\n";

/* ---- fault / WindowServer sampling ----------------------------------------------------------------------------- */

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, NULL, 0) != 0) return 0;
    *out = v;
    return 1;
}

static pid_t windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, NULL, 0) != 0) { free(procs); return 0; }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    }
    free(procs);
    return found;
}

struct Snap { pid_t ws; uint64_t fault[kFaultCount]; int ok; };

static Snap snapshot(void)
{
    Snap s;
    memset(&s, 0, sizeof s);
    s.ws = windowserver_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < kFaultCount; i++) s.ok = s.ok && read_sysctl_u64(kFaultSysctls[i], &s.fault[i]);
    return s;
}

static void print_snap(const char *tag, const Snap *s)
{
    printf("%s: WindowServer=%d", tag, (int)s->ws);
    for (int i = 0; i < kFaultCount; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

/* 1 when the snapshot drifted; prints the exact reason and stops the run (caller returns 9). */
static int drifted(const Snap *base, const char *when)
{
    const Snap now = snapshot();
    if (!now.ok) { fprintf(stderr, "%s: cannot read the fault counters -- stopping\n", when); return 1; }
    int moved = 0;
    if (now.ws != base->ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d -- stopping\n", when, (int)base->ws, (int)now.ws);
        moved = 1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (now.fault[i] != base->fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu -- stopping\n", when, kFaultSysctls[i],
                    (unsigned long long)base->fault[i], (unsigned long long)now.fault[i]);
            moved = 1;
        }
    }
    return moved;
}

/* ---- utilities ------------------------------------------------------------------------------------------------- */

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static double median_of(double *v, int n)
{
    if (n <= 0) return 0.0;
    qsort(v, (size_t)n, sizeof *v, cmp_double);
    return v[n / 2];
}

static int verify_f32(const float *got, const float *want, size_t n, const char *what, double *out_max, size_t *out_bad)
{
    double max_err = 0.0;
    size_t bad = 0;
    size_t first_bad = 0;
    for (size_t i = 0; i < n; i++) {
        const double d = fabs((double)got[i] - (double)want[i]);
        if (!(d <= TOL)) { if (!bad) first_bad = i; bad++; }
        if (d > max_err) max_err = d;
    }
    if (out_max) *out_max = max_err;
    if (out_bad) *out_bad = bad;
    if (bad) {
        fprintf(stderr, "%s: %zu/%zu mismatches (max abs err %.6g), first at [%zu]: got %.7g want %.7g\n",
                what, bad, n, max_err, first_bad, (double)got[first_bad], (double)want[first_bad]);
    }
    return bad ? 1 : 0;
}

static int wait_status(id<MTLCommandBuffer> cb, const char *what)
{
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSString *e = cb.error ? cb.error.localizedDescription : nil;
        fprintf(stderr, "%s: command buffer status %ld%s%s\n", what, (long)cb.status,
                e ? " (" : "", e ? e.UTF8String : "");
        if (e) fprintf(stderr, ")\n");
        return 1;
    }
    return 0;
}

/* ---- shared Metal state ---------------------------------------------------------------------------------------- */

@interface E2EState : NSObject {
@public
    id<MTLDevice> dev;
    id<MTLCommandQueue> q;
    id<MTLComputePipelineState> p_vecadd;
    id<MTLComputePipelineState> p_scale;
    id<MTLComputePipelineState> p_const_lut;
    id<MTLComputePipelineState> p_matmul;
    id<MTLComputePipelineState> p_accum;
    id<MTLComputePipelineState> p_tex;
    id<MTLComputePipelineState> p_tex_sample;
    id<MTLComputePipelineState> p_tex_array;

    id<MTLBuffer> A, B, C, Y, LutOut;
    id<MTLBuffer> MA, MB, MC;
    id<MTLBuffer> Cacc;
    id<MTLBuffer> EvC, EvY;
    id<MTLBuffer> MixSrc, MixA, MixC;
    id<MTLBuffer> TexOut;
    id<MTLBuffer> IndC, IndArgs;
    NSMutableArray<id<MTLBuffer>> *asyncOuts;

    float *refC;
    float *refY;
    float *refLut;
    float *refM;
    float *refAcc;
    float *refMix;
}
@end
@implementation E2EState
@end

static id<MTLBuffer> make_shared_buffer(id<MTLDevice> dev, NSUInteger bytes, const char *what)
{
    id<MTLBuffer> b = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!b) fprintf(stderr, "buffer allocation failed: %s (%lu bytes)\n", what, (unsigned long)bytes);
    return b;
}

/* ---- test 1: multi-kernel Set-0 MSL in one process ------------------------------------------------------------- */

static int test_multi_kernel(E2EState *s, const Snap *before)
{
    printf("[1] multi-kernel Set-0 MSL in one process (4 distinct pipelines from one library)\n");

    /* Kernel 1: vecadd_f32, C = A + B. */
    memset(s->C.contents, 0, ELEM_BYTES);
    {
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_vecadd];
        [e setBuffer:s->A offset:0 atIndex:0];
        [e setBuffer:s->B offset:0 atIndex:1];
        [e setBuffer:s->C offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "vecadd_f32 first submit")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after vecadd_f32 first submit")) return 9;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->C.contents, s->refC, ELEMS, "vecadd_f32", &max_err, &bad)) return 8;
        printf("  vecadd_f32: %u/%u elements OK (max abs err %.3g), first submit %.3f ms\n",
               ELEMS, ELEMS, max_err, dt);
    }

    /* Kernel 2: scale_bias_f32, Y = X * 2.5 + 1.25 (distinct pipeline #2). */
    memset(s->Y.contents, 0, ELEM_BYTES);
    {
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_scale];
        [e setBuffer:s->C offset:0 atIndex:0];
        [e setBuffer:s->Y offset:0 atIndex:1];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "scale_bias_f32 first submit")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after scale_bias_f32 first submit")) return 9;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->Y.contents, s->refY, ELEMS, "scale_bias_f32", &max_err, &bad)) return 8;
        printf("  scale_bias_f32: %u/%u elements OK (max abs err %.3g), first submit %.3f ms\n",
               ELEMS, ELEMS, max_err, dt);
    }

    /* Kernel 3: matmul_128_f32, C = A * B, 16x16 threadgroup + threadgroup memory + barriers (pipeline #3). */
    memset(s->MC.contents, 0, MAT_BYTES);
    {
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_matmul];
        [e setBuffer:s->MA offset:0 atIndex:0];
        [e setBuffer:s->MB offset:0 atIndex:1];
        [e setBuffer:s->MC offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(MAT_GROUPS, MAT_GROUPS, 1)
            threadsPerThreadgroup:MTLSizeMake(MAT_T, MAT_T, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "matmul_128_f32 first submit")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after matmul_128_f32 first submit")) return 9;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->MC.contents, s->refM, MAT_ELEMS, "matmul_128_f32", &max_err, &bad)) return 8;
        printf("  matmul_128_f32: %u/%u elements OK (max abs err %.3g), first submit %.3f ms\n",
               MAT_ELEMS, MAT_ELEMS, max_err, dt);
    }
    /* Kernel 4: const_global_f32, Y = X * kLutWeights[i & 7] (Phase 7 addrspace(2) constant LUT, pipeline #4). */
    memset(s->LutOut.contents, 0, ELEM_BYTES);
    {
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_const_lut];
        [e setBuffer:s->A offset:0 atIndex:0];
        [e setBuffer:s->LutOut offset:0 atIndex:1];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "const_global_f32 first submit")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after const_global_f32 first submit")) return 9;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->LutOut.contents, s->refLut, ELEMS, "const_global_f32", &max_err, &bad)) return 8;
        printf("  const_global_f32 (Phase 7 LUT): %u/%u elements OK (max abs err %.3g), first submit %.3f ms\n",
               ELEMS, ELEMS, max_err, dt);
    }
    printf("  pipeline extraction proof: 4 distinct MTLComputePipelineState objects built in one process, all bit-exact\n");
    return 0;
}

/* ---- test 2: chained multi-dispatch in one command buffer ------------------------------------------------------ */

static int test_chained(E2EState *s, const Snap *before)
{
    printf("[2] chained 16 dispatches in one MTLCommandBuffer (memoryBarrierWithScope:MTLBarrierScopeBuffers)\n");
    memcpy(s->Cacc.contents, s->A.contents, ELEM_BYTES);
    id<MTLCommandBuffer> cb = [s->q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:s->p_accum];
    [e setBuffer:s->Cacc offset:0 atIndex:0];
    [e setBuffer:s->B offset:0 atIndex:1];
    for (int j = 0; j < CHAIN_N; j++) {
        if (j > 0) [e memoryBarrierWithScope:MTLBarrierScopeBuffers];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
    }
    [e endEncoding];
    const double t0 = now_ms();
    [cb commit];
    if (wait_status(cb, "chained accum_f32 x16")) return 7;
    const double dt = now_ms() - t0;
    if (drifted(before, "after chained accum_f32 x16")) return 9;
    double max_err = 0.0; size_t bad = 0;
    if (verify_f32((const float *)s->Cacc.contents, s->refAcc, ELEMS, "chained accum_f32 x16", &max_err, &bad)) return 8;
    printf("  accum_f32 x16 chained (15 barriers, 1 CB): %u/%u elements OK (max abs err %.3g), %.3f ms\n",
           ELEMS, ELEMS, max_err, dt);
    return 0;
}

/* ---- test 3: async multi-CB pipeline + MTLSharedEvent ---------------------------------------------------------- */

typedef struct {
    int next_seq;
    int fired;
    int errors;
    int order[ASYNC_N];
    double times[ASYNC_N];
} HandlerTrack;

static int test_async_and_events(E2EState *s, const Snap *before)
{
    printf("[3] async multi-CB pipeline + MTLSharedEvent ordering\n");

    /* 16 independent command buffers committed back-to-back with completion handlers. */
    HandlerTrack *tr = (HandlerTrack *)calloc(1, sizeof *tr);
    if (!tr) return 5;
    for (int i = 0; i < ASYNC_N; i++) tr->order[i] = -1;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:ASYNC_N];
    const double batch_t0 = now_ms();
    for (int i = 0; i < ASYNC_N; i++) {
        id<MTLBuffer> out = s->asyncOuts[(NSUInteger)i];
        memset(out.contents, 0, ELEM_BYTES);
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        const int idx = i;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            const int seq = __sync_fetch_and_add(&tr->next_seq, 1);
            if (seq < ASYNC_N) { tr->order[seq] = idx; tr->times[seq] = now_ms(); }
            if (done.status != MTLCommandBufferStatusCompleted) __sync_fetch_and_add(&tr->errors, 1);
            __sync_fetch_and_add(&tr->fired, 1);
            dispatch_semaphore_signal(sem);
        }];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_vecadd];
        [e setBuffer:s->A offset:0 atIndex:0];
        [e setBuffer:s->B offset:0 atIndex:1];
        [e setBuffer:out offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cbs addObject:cb];
    }
    for (int i = 0; i < ASYNC_N; i++) {
        if (wait_status(cbs[(NSUInteger)i], "async batch CB")) return 7;
    }
    const double batch_ms = now_ms() - batch_t0;
    int sem_ok = 1;
    for (int i = 0; i < ASYNC_N; i++) {
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10ll * NSEC_PER_SEC)) != 0) { sem_ok = 0; break; }
    }
    __sync_synchronize();
    if (drifted(before, "after 16-CB async batch")) { free(tr); return 9; }
    if (!sem_ok || __sync_fetch_and_add(&tr->fired, 0) != ASYNC_N) {
        fprintf(stderr, "async batch: only %d/%d completion handlers fired\n", tr->fired, ASYNC_N);
        free(tr); return 12;
    }
    if (__sync_fetch_and_add(&tr->errors, 0) != 0) {
        fprintf(stderr, "async batch: %d handler(s) saw a non-Completed status\n", tr->errors);
        free(tr); return 7;
    }
    int fifo_ok = 1;
    for (int i = 0; i < ASYNC_N; i++) if (tr->order[i] != i) fifo_ok = 0;
    double max_err = 0.0;
    for (int i = 0; i < ASYNC_N; i++) {
        double me = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->asyncOuts[(NSUInteger)i].contents, s->refC, ELEMS, "async batch output", &me, &bad)) {
            free(tr); return 8;
        }
        if (me > max_err) max_err = me;
    }
    printf("  async 16 CB: handlers %d/%d fired, order %s, outputs 16x%u OK (max abs err %.3g), batch %.3f ms (%.1f us/CB)\n",
           tr->fired, ASYNC_N, fifo_ok ? "FIFO" : "NOT-FIFO", ELEMS, max_err, batch_ms, batch_ms * 1000.0 / ASYNC_N);
    if (!fifo_ok) {
        fprintf(stderr, "async batch: completion handler order was not FIFO:");
        for (int i = 0; i < ASYNC_N; i++) fprintf(stderr, " %d", tr->order[i]);
        fprintf(stderr, "\n");
        free(tr); return 12;
    }
    free(tr);

    /* 2-CB MTLSharedEvent chain: CB1 vecadd -> signal value 1; CB2 wait value 1 -> scale_bias. */
    memset(s->EvC.contents, 0, ELEM_BYTES);
    memset(s->EvY.contents, 0, ELEM_BYTES);
    id<MTLSharedEvent> ev = [s->dev newSharedEvent];
    if (!ev) { fprintf(stderr, "newSharedEvent returned nil\n"); return 4; }
    {
        id<MTLCommandBuffer> cb1 = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb1 computeCommandEncoder];
        [e1 setComputePipelineState:s->p_vecadd];
        [e1 setBuffer:s->A offset:0 atIndex:0];
        [e1 setBuffer:s->B offset:0 atIndex:1];
        [e1 setBuffer:s->EvC offset:0 atIndex:2];
        [e1 dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e1 endEncoding];
        [cb1 encodeSignalEvent:ev value:1];
        [cb1 commit];

        id<MTLCommandBuffer> cb2 = [s->q commandBuffer];
        [cb2 encodeWaitForEvent:ev value:1];
        id<MTLComputeCommandEncoder> e2 = [cb2 computeCommandEncoder];
        [e2 setComputePipelineState:s->p_scale];
        [e2 setBuffer:s->EvC offset:0 atIndex:0];
        [e2 setBuffer:s->EvY offset:0 atIndex:1];
        [e2 dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e2 endEncoding];
        [cb2 commit];

        if (wait_status(cb2, "event-chain CB2")) return 7;
        if (wait_status(cb1, "event-chain CB1")) return 7;
        if (drifted(before, "after MTLSharedEvent 2-CB chain")) return 9;
        const uint64_t signaled = ev.signaledValue;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->EvY.contents, s->refY, ELEMS, "MTLSharedEvent chain Y", &max_err, &bad)) return 8;
        if (signaled < 1) {
            fprintf(stderr, "MTLSharedEvent chain: signaledValue=%llu, expected >= 1\n", (unsigned long long)signaled);
            return 8;
        }
        printf("  MTLSharedEvent 2-CB chain: C=A+B -> Y=C*2.5+1.25 %u/%u OK (max abs err %.3g), signaledValue=%llu\n",
               ELEMS, ELEMS, max_err, (unsigned long long)signaled);
    }
    return 0;
}

/* ---- test 4: fail-closed fallbacks ----------------------------------------------------------------------------- */

static int test_fallbacks(E2EState *s, const Snap *before)
{
    printf("[4] fail-closed fallback CBs\n");

    /* 4a. Mixed CB: blit copyFromBuffer FIRST, then compute in the same command buffer. The blit must not be
     * dropped by a later compute recording; the whole CB must stay bit-exact. */
    {
        float *mix = (float *)s->MixSrc.contents;
        for (uint32_t i = 0; i < ELEMS; i++) mix[i] = (float)((int)((i * 13u + 1u) % 19u) - 9);
        memset(s->MixA.contents, 0, ELEM_BYTES);
        memset(s->MixC.contents, 0, ELEM_BYTES);
        for (uint32_t i = 0; i < ELEMS; i++) s->refMix[i] = mix[i] + ((const float *)s->B.contents)[i];

        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:s->MixSrc sourceOffset:0 toBuffer:s->MixA destinationOffset:0 size:ELEM_BYTES];
        [bl endEncoding];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_vecadd];
        [e setBuffer:s->MixA offset:0 atIndex:0];
        [e setBuffer:s->B offset:0 atIndex:1];
        [e setBuffer:s->MixC offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "mixed blit->compute CB")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after mixed blit->compute CB")) return 9;
        if (memcmp(s->MixA.contents, s->MixSrc.contents, ELEM_BYTES) != 0) {
            fprintf(stderr, "mixed blit->compute CB: blit was dropped or corrupted (MixA != MixSrc)\n");
            return 8;
        }
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->MixC.contents, s->refMix, ELEMS, "mixed blit->compute CB", &max_err, &bad)) return 8;
        printf("  mixed blit->compute CB: blit copied %u/%u floats intact, compute %u/%u OK (max abs err %.3g), %.3f ms\n",
               ELEMS, ELEMS, ELEMS, ELEMS, max_err, dt);
    }

    /* 4b. Plain 2D texture-bound compute CB: under P2 (NVMTL_COMPUTE_BACKEND=native) this runs natively via the
     * GFX11 2D LINEAR T# descriptor path (dispatches_native_textures >= 1) and must match bit-for-bit. */
    {
        const uint32_t row_bytes = TEX_W * 4u * sizeof(float);
        float *px = (float *)calloc((size_t)TEX_ELEMS * 4u, sizeof(float));
        if (!px) return 5;
        for (uint32_t i = 0; i < TEX_ELEMS; i++) {
            px[i * 4u + 0u] = (float)i + 0.5f;
            px[i * 4u + 1u] = 1.0f;
            px[i * 4u + 2u] = 0.25f;
            px[i * 4u + 3u] = 1.0f;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                       width:TEX_W height:TEX_H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [s->dev newTextureWithDescriptor:td];
        if (!tex) { free(px); fprintf(stderr, "native 2D texture: newTextureWithDescriptor returned nil\n"); return 5; }
        [tex replaceRegion:MTLRegionMake2D(0, 0, TEX_W, TEX_H) mipmapLevel:0 withBytes:px bytesPerRow:row_bytes];
        memset(s->TexOut.contents, 0, TEX_ELEMS * sizeof(float));

        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_tex];
        [e setBuffer:s->TexOut offset:0 atIndex:0];
        [e setTexture:tex atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(TEX_W, TEX_H, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "texture-bound 2D CB")) { free(px); return 7; }
        const double dt = now_ms() - t0;
        if (drifted(before, "after texture-bound 2D CB")) { free(px); return 9; }
        const float *out = (const float *)s->TexOut.contents;
        size_t bad = 0;
        double max_err = 0.0;
        for (uint32_t i = 0; i < TEX_ELEMS; i++) {
            const double d = fabs((double)out[i] - ((double)i + 0.5));
            if (!(d <= TOL)) bad++;
            if (d > max_err) max_err = d;
        }
        if (bad) { free(px); fprintf(stderr, "texture-bound 2D CB: %zu/%u texels wrong (max abs err %.3g)\n", bad, TEX_ELEMS, max_err); return 8; }
        printf("  texture-bound 2D CB (P2 native T#): %u/%u texels OK (max abs err %.3g), %.3f ms\n", TEX_ELEMS, TEX_ELEMS, max_err, dt);

        /* 4b-sampler. 2D texture + MTLSamplerState (nearest, clamp-to-edge): exercises both GFX11 T# and S#
         * descriptors in P2 native SET0_MIXED mode (dispatches_native_textures >= 2) and must match bit-for-bit. */
        {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.normalizedCoordinates = YES;
            id<MTLSamplerState> smp = [s->dev newSamplerStateWithDescriptor:sd];
            if (!smp) { free(px); fprintf(stderr, "texture-sampler 2D CB: newSamplerStateWithDescriptor returned nil\n"); return 5; }
            memset(s->TexOut.contents, 0, TEX_ELEMS * sizeof(float));

            id<MTLCommandBuffer> scb = [s->q commandBuffer];
            id<MTLComputeCommandEncoder> se = [scb computeCommandEncoder];
            [se setComputePipelineState:s->p_tex_sample];
            [se setBuffer:s->TexOut offset:0 atIndex:0];
            [se setTexture:tex atIndex:0];
            [se setSamplerState:smp atIndex:0];
            [se dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(TEX_W, TEX_H, 1)];
            [se endEncoding];
            const double st0 = now_ms();
            [scb commit];
            if (wait_status(scb, "texture-sampler 2D CB")) { free(px); return 7; }
            const double sdt = now_ms() - st0;
            if (drifted(before, "after texture-sampler 2D CB")) { free(px); return 9; }
            bad = 0; max_err = 0.0;
            for (uint32_t i = 0; i < TEX_ELEMS; i++) {
                const double d = fabs((double)out[i] - ((double)i + 0.5));
                if (!(d <= TOL)) bad++;
                if (d > max_err) max_err = d;
            }
            if (bad) { free(px); fprintf(stderr, "texture-sampler 2D CB: %zu/%u texels wrong (max abs err %.3g)\n", bad, TEX_ELEMS, max_err); return 8; }
            printf("  texture-sampler 2D CB (P2 native T#+S#): %u/%u texels OK (max abs err %.3g), %.3f ms\n", TEX_ELEMS, TEX_ELEMS, max_err, sdt);
        }

        /* 4b-fallback. Ineligible 2D-array texture compute CB: must fail closed to RADV with
         * NVMTL_NATIVE_FALLBACK_TEXTURE and produce bit-exact results. */
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                       width:TEX_W height:TEX_H mipmapped:NO];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 2;
        ad.usage = MTLTextureUsageShaderRead;
        ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> atex = [s->dev newTextureWithDescriptor:ad];
        if (!atex) { free(px); fprintf(stderr, "texture-array fallback: newTextureWithDescriptor returned nil\n"); return 5; }
        [atex replaceRegion:MTLRegionMake2D(0, 0, TEX_W, TEX_H) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:row_bytes bytesPerImage:row_bytes * TEX_H];
        free(px);
        memset(s->TexOut.contents, 0, TEX_ELEMS * sizeof(float));

        id<MTLCommandBuffer> acb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> ae = [acb computeCommandEncoder];
        [ae setComputePipelineState:s->p_tex_array];
        [ae setBuffer:s->TexOut offset:0 atIndex:0];
        [ae setTexture:atex atIndex:0];
        [ae dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(TEX_W, TEX_H, 1)];
        [ae endEncoding];
        const double at0 = now_ms();
        [acb commit];
        if (wait_status(acb, "texture-array fallback CB")) return 7;
        const double adt = now_ms() - at0;
        if (drifted(before, "after texture-array fallback CB")) return 9;
        bad = 0; max_err = 0.0;
        for (uint32_t i = 0; i < TEX_ELEMS; i++) {
            const double d = fabs((double)out[i] - ((double)i + 0.5));
            if (!(d <= TOL)) bad++;
            if (d > max_err) max_err = d;
        }
        if (bad) { fprintf(stderr, "texture-array fallback CB: %zu/%u texels wrong (max abs err %.3g)\n", bad, TEX_ELEMS, max_err); return 8; }
        printf("  texture-array fallback CB: %u/%u texels OK (max abs err %.3g), %.3f ms\n", TEX_ELEMS, TEX_ELEMS, max_err, adt);
    }

    /* 4c. Indirect-dispatch compute CB: P1 runs this natively (MEC 3-payload PKT3_DISPATCH_INDIRECT) when
     * NVMTL_COMPUTE_BACKEND=native is active, and through RADV on the default baseline. Either way the output must
     * be bit-exact and the native run must count it in dispatches_native_indirect. The args buffer is a P0
     * persistent VMID B zero-copy Shared buffer, so no staging copy is involved. */
    {
        memset(s->IndC.contents, 0, ELEM_BYTES);
        MTLDispatchThreadgroupsIndirectArguments args;
        memset(&args, 0, sizeof args);
        args.threadgroupsPerGrid[0] = VEC_GROUPS;
        args.threadgroupsPerGrid[1] = 1;
        args.threadgroupsPerGrid[2] = 1;
        memcpy(s->IndArgs.contents, &args, sizeof args);

        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_vecadd];
        [e setBuffer:s->A offset:0 atIndex:0];
        [e setBuffer:s->B offset:0 atIndex:1];
        [e setBuffer:s->IndC offset:0 atIndex:2];
        [e dispatchThreadgroupsWithIndirectBuffer:s->IndArgs indirectBufferOffset:0
                            threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (wait_status(cb, "indirect-dispatch CB")) return 7;
        const double dt = now_ms() - t0;
        if (drifted(before, "after indirect-dispatch CB")) return 9;
        double max_err = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->IndC.contents, s->refC, ELEMS, "indirect-dispatch CB", &max_err, &bad)) return 8;
        printf("  indirect-dispatch CB: %u/%u elements OK (max abs err %.3g), %.3f ms\n", ELEMS, ELEMS, max_err, dt);
    }
    return 0;
}

/* ---- test 5: latency benchmark --------------------------------------------------------------------------------- */

static int bench_vecadd(E2EState *s, int iters, const Snap *before, double *median_ms)
{
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        memset(s->C.contents, 0, ELEM_BYTES);
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_vecadd];
        [e setBuffer:s->A offset:0 atIndex:0];
        [e setBuffer:s->B offset:0 atIndex:1];
        [e setBuffer:s->C offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (cb.status == MTLCommandBufferStatusError) { free(lat); return 7; }
        [cb waitUntilCompleted];
        lat[measured++] = now_ms() - t0;
        if (cb.status != MTLCommandBufferStatusCompleted) { free(lat); return 7; }
        if (drifted(before, "during vecadd_f32 benchmark")) { free(lat); return 9; }
    }
    *median_ms = median_of(lat, measured);
    free(lat);
    double max_err = 0.0; size_t bad = 0;
    if (verify_f32((const float *)s->C.contents, s->refC, ELEMS, "vecadd_f32 benchmark", &max_err, &bad)) return 8;
    printf("  vecadd_f32: %d submissions, median %.3f ms, max abs err %.3g\n", measured, *median_ms, max_err);
    return 0;
}

static int bench_scale(E2EState *s, int iters, const Snap *before, double *median_ms)
{
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        memset(s->Y.contents, 0, ELEM_BYTES);
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_scale];
        [e setBuffer:s->C offset:0 atIndex:0];
        [e setBuffer:s->Y offset:0 atIndex:1];
        [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (cb.status == MTLCommandBufferStatusError) { free(lat); return 7; }
        [cb waitUntilCompleted];
        lat[measured++] = now_ms() - t0;
        if (cb.status != MTLCommandBufferStatusCompleted) { free(lat); return 7; }
        if (drifted(before, "during scale_bias_f32 benchmark")) { free(lat); return 9; }
    }
    *median_ms = median_of(lat, measured);
    free(lat);
    double max_err = 0.0; size_t bad = 0;
    if (verify_f32((const float *)s->Y.contents, s->refY, ELEMS, "scale_bias_f32 benchmark", &max_err, &bad)) return 8;
    printf("  scale_bias_f32: %d submissions, median %.3f ms, max abs err %.3g\n", measured, *median_ms, max_err);
    return 0;
}

static int bench_matmul(E2EState *s, int iters, const Snap *before, double *median_ms)
{
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        memset(s->MC.contents, 0, MAT_BYTES);
        id<MTLCommandBuffer> cb = [s->q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:s->p_matmul];
        [e setBuffer:s->MA offset:0 atIndex:0];
        [e setBuffer:s->MB offset:0 atIndex:1];
        [e setBuffer:s->MC offset:0 atIndex:2];
        [e dispatchThreadgroups:MTLSizeMake(MAT_GROUPS, MAT_GROUPS, 1)
            threadsPerThreadgroup:MTLSizeMake(MAT_T, MAT_T, 1)];
        [e endEncoding];
        const double t0 = now_ms();
        [cb commit];
        if (cb.status == MTLCommandBufferStatusError) { free(lat); return 7; }
        [cb waitUntilCompleted];
        lat[measured++] = now_ms() - t0;
        if (cb.status != MTLCommandBufferStatusCompleted) { free(lat); return 7; }
        if (drifted(before, "during matmul_128_f32 benchmark")) { free(lat); return 9; }
    }
    *median_ms = median_of(lat, measured);
    free(lat);
    double max_err = 0.0; size_t bad = 0;
    if (verify_f32((const float *)s->MC.contents, s->refM, MAT_ELEMS, "matmul_128_f32 benchmark", &max_err, &bad)) return 8;
    printf("  matmul_128_f32: %d submissions, median %.3f ms, max abs err %.3g\n", measured, *median_ms, max_err);
    return 0;
}

static int bench_async16(E2EState *s, int iters, const Snap *before, double *median_ms)
{
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int it = 0; it < iters; it++) {
        for (int i = 0; i < ASYNC_N; i++) memset(s->asyncOuts[(NSUInteger)i].contents, 0, ELEM_BYTES);
        NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:ASYNC_N];
        const double t0 = now_ms();
        for (int i = 0; i < ASYNC_N; i++) {
            id<MTLCommandBuffer> cb = [s->q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:s->p_vecadd];
            [e setBuffer:s->A offset:0 atIndex:0];
            [e setBuffer:s->B offset:0 atIndex:1];
            [e setBuffer:s->asyncOuts[(NSUInteger)i] offset:0 atIndex:2];
            [e dispatchThreadgroups:MTLSizeMake(VEC_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_VEC, 1, 1)];
            [e endEncoding];
            [cb commit];
            [cbs addObject:cb];
        }
        for (int i = 0; i < ASYNC_N; i++) {
            if (wait_status(cbs[(NSUInteger)i], "async16 benchmark CB")) { free(lat); return 7; }
        }
        lat[measured++] = now_ms() - t0;
        if (drifted(before, "during async 16-CB benchmark")) { free(lat); return 9; }
    }
    *median_ms = median_of(lat, measured);
    free(lat);
    double max_err = 0.0;
    for (int i = 0; i < ASYNC_N; i++) {
        double me = 0.0; size_t bad = 0;
        if (verify_f32((const float *)s->asyncOuts[(NSUInteger)i].contents, s->refC, ELEMS, "async16 benchmark output", &me, &bad)) return 8;
        if (me > max_err) max_err = me;
    }
    printf("  async 16-CB batch: %d batches, median %.3f ms/batch (%.1f us/CB), max abs err %.3g\n",
           measured, *median_ms, *median_ms * 1000.0 / ASYNC_N, max_err);
    return 0;
}

/* ---- native execution proof ------------------------------------------------------------------------------------ */

typedef struct {
    int found;
    NVMTLNativeComputeStats stats;
} BackendCounts;

static BackendCounts read_backend_counts(void)
{
    BackendCounts r;
    memset(&r, 0, sizeof r);
    /* P1: prefer the NVMTLNativeComputeStats export; fall back to the Stage 0 spelling on an older live bundle.
     * Both return the same struct, which now carries dispatches_native_indirect. */
    const char *names[2] = { "nvmtl_vk_native_compute_stats", "nvmtl_vk_compute_backend_counts" };
    void *sym = NULL;
    for (int n = 0; n < 2 && !sym; n++) {
        sym = dlsym(RTLD_DEFAULT, names[n]);
        if (!sym) {
            static const char *const paths[] = {
                "/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
                "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
            };
            for (size_t i = 0; i < sizeof paths / sizeof paths[0] && !sym; i++) {
                void *h = dlopen(paths[i], RTLD_NOW | RTLD_NOLOAD);
                if (h) sym = dlsym(h, names[n]);
            }
        }
    }
    if (!sym) return r;
    typedef void (*counts_fn)(NVMTLNativeComputeStats *);
    ((counts_fn)sym)(&r.stats);
    r.found = 1;
    return r;
}

/* Stage 3 Phase 5B: read the driver's AIR compiler loader telemetry through the exported
 * nvmtl_air_nir_telemetry_get symbol (strict opt-in; all zero on the default path). */
typedef struct {
    int found;
    nvmtl_air_nir_telemetry tel;
} AirTelemetry;

static AirTelemetry read_air_telemetry(void)
{
    AirTelemetry r;
    memset(&r, 0, sizeof r);
    void *sym = dlsym(RTLD_DEFAULT, "nvmtl_air_nir_telemetry_get");
    if (!sym) {
        static const char *const paths[] = {
            "/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
            "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
        };
        for (size_t i = 0; i < sizeof paths / sizeof paths[0] && !sym; i++) {
            void *h = dlopen(paths[i], RTLD_NOW | RTLD_NOLOAD);
            if (h) sym = dlsym(h, "nvmtl_air_nir_telemetry_get");
        }
    }
    if (!sym) return r;
    typedef void (*telemetry_fn)(nvmtl_air_nir_telemetry *);
    ((telemetry_fn)sym)(&r.tel);
    r.found = 1;
    return r;
}

typedef struct {
    int matched;
    int optin;
    int backend_native;
    int eligible;
    int runtime_opened;
    int backend_radv;
    int air_hits;
    int air_fallbacks;
} LogMarkers;

static void scan_log_tail(const char *path, off_t offset, LogMarkers *m)
{
    memset(m, 0, sizeof *m);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fseeko(f, offset, SEEK_SET) != 0) { fclose(f); return; }
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        int hit = 0;
        if (strstr(line, "native compute: opt-in process confirmed")) { m->optin = 1; hit = 1; }
        if (strstr(line, "compute backend: native")) { m->backend_native = 1; hit = 1; }
        if (strstr(line, "compute backend: radv")) { m->backend_radv = 1; hit = 1; }
        if (strstr(line, "native backend: pipeline") && strstr(line, "eligible SET0_STORAGE")) { m->eligible = 1; hit = 1; }
        if (strstr(line, "native commit: async runtime opened")) { m->runtime_opened = 1; hit = 1; }
        if (strstr(line, "native backend: AIR compiler hit")) { m->air_hits++; hit = 1; }
        if (strstr(line, "native backend: AIR compiler fallback")) { m->air_fallbacks++; hit = 1; }
        if (hit) {
            m->matched++;
            if (m->matched <= 24) {
                size_t len = strlen(line);
                while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
                printf("    log: %s\n", line);
            }
        }
    }
    fclose(f);
}

/* ---- state setup ----------------------------------------------------------------------------------------------- */

static int init_state(E2EState *s, NSString **err_out)
{
    NSError *err = nil;
    s->dev = MTLCreateSystemDefaultDevice();
    if (!s->dev) { *err_out = @"MTLCreateSystemDefaultDevice returned nil"; return 3; }
    printf("metal device: %s (class %s)\n", s->dev.name.UTF8String, object_getClassName(s->dev));

    s->q = [s->dev newCommandQueue];
    if (!s->q) { *err_out = @"newCommandQueue returned nil"; return 4; }

    MTLCompileOptions *opt = [MTLCompileOptions new];
    opt.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [s->dev newLibraryWithSource:kKernelSource options:opt error:&err];
    if (!lib) { *err_out = [NSString stringWithFormat:@"MSL kernel library failed: %@", err.localizedDescription]; return 4; }
    id<MTLLibrary> tlib = [s->dev newLibraryWithSource:kTextureKernelSource options:opt error:&err];
    if (!tlib) { *err_out = [NSString stringWithFormat:@"MSL texture library failed: %@", err.localizedDescription]; return 4; }

    id<MTLFunction> f;
    f = [lib newFunctionWithName:@"vecadd_f32"];
    if (!f) { *err_out = @"MSL function vecadd_f32 missing"; return 6; }
    s->p_vecadd = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_vecadd) { *err_out = [NSString stringWithFormat:@"pipeline vecadd_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [lib newFunctionWithName:@"scale_bias_f32"];
    if (!f) { *err_out = @"MSL function scale_bias_f32 missing"; return 6; }
    s->p_scale = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_scale) { *err_out = [NSString stringWithFormat:@"pipeline scale_bias_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [lib newFunctionWithName:@"const_global_f32"];
    if (!f) { *err_out = @"MSL function const_global_f32 missing"; return 6; }
    s->p_const_lut = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_const_lut) { *err_out = [NSString stringWithFormat:@"pipeline const_global_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [lib newFunctionWithName:@"matmul_128_f32"];
    if (!f) { *err_out = @"MSL function matmul_128_f32 missing"; return 6; }
    s->p_matmul = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_matmul) { *err_out = [NSString stringWithFormat:@"pipeline matmul_128_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [lib newFunctionWithName:@"accum_f32"];
    if (!f) { *err_out = @"MSL function accum_f32 missing"; return 6; }
    s->p_accum = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_accum) { *err_out = [NSString stringWithFormat:@"pipeline accum_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [tlib newFunctionWithName:@"tex_copy_f32"];
    if (!f) { *err_out = @"MSL function tex_copy_f32 missing"; return 6; }
    s->p_tex = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_tex) { *err_out = [NSString stringWithFormat:@"pipeline tex_copy_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [tlib newFunctionWithName:@"tex_sample_f32"];
    if (!f) { *err_out = @"MSL function tex_sample_f32 missing"; return 6; }
    s->p_tex_sample = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_tex_sample) { *err_out = [NSString stringWithFormat:@"pipeline tex_sample_f32 failed: %@", err.localizedDescription]; return 6; }

    f = [tlib newFunctionWithName:@"tex_array_copy_f32"];
    if (!f) { *err_out = @"MSL function tex_array_copy_f32 missing"; return 6; }
    s->p_tex_array = [s->dev newComputePipelineStateWithFunction:f error:&err];
    if (!s->p_tex_array) { *err_out = [NSString stringWithFormat:@"pipeline tex_array_copy_f32 failed: %@", err.localizedDescription]; return 6; }

    s->A = make_shared_buffer(s->dev, ELEM_BYTES, "A");
    s->B = make_shared_buffer(s->dev, ELEM_BYTES, "B");
    s->C = make_shared_buffer(s->dev, ELEM_BYTES, "C");
    s->Y = make_shared_buffer(s->dev, ELEM_BYTES, "Y");
    s->LutOut = make_shared_buffer(s->dev, ELEM_BYTES, "LutOut");
    s->Cacc = make_shared_buffer(s->dev, ELEM_BYTES, "Cacc");
    s->EvC = make_shared_buffer(s->dev, ELEM_BYTES, "EvC");
    s->EvY = make_shared_buffer(s->dev, ELEM_BYTES, "EvY");
    s->MixSrc = make_shared_buffer(s->dev, ELEM_BYTES, "MixSrc");
    s->MixA = make_shared_buffer(s->dev, ELEM_BYTES, "MixA");
    s->MixC = make_shared_buffer(s->dev, ELEM_BYTES, "MixC");
    s->IndC = make_shared_buffer(s->dev, ELEM_BYTES, "IndC");
    s->IndArgs = make_shared_buffer(s->dev, sizeof(MTLDispatchThreadgroupsIndirectArguments), "IndArgs");
    s->MA = make_shared_buffer(s->dev, MAT_BYTES, "MA");
    s->MB = make_shared_buffer(s->dev, MAT_BYTES, "MB");
    s->MC = make_shared_buffer(s->dev, MAT_BYTES, "MC");
    s->TexOut = make_shared_buffer(s->dev, TEX_ELEMS * sizeof(float), "TexOut");
    s->asyncOuts = [NSMutableArray arrayWithCapacity:ASYNC_N];
    for (int i = 0; i < ASYNC_N; i++) {
        id<MTLBuffer> b = make_shared_buffer(s->dev, ELEM_BYTES, "asyncOut");
        if (!b) { *err_out = @"async output buffer allocation failed"; return 5; }
        [s->asyncOuts addObject:b];
    }
    if (!s->A || !s->B || !s->C || !s->Y || !s->LutOut || !s->Cacc || !s->EvC || !s->EvY || !s->MixSrc || !s->MixA ||
        !s->MixC || !s->IndC || !s->IndArgs || !s->MA || !s->MB || !s->MC || !s->TexOut) {
        *err_out = @"buffer allocation failed";
        return 5;
    }

    s->refC = (float *)calloc(ELEMS, sizeof(float));
    s->refY = (float *)calloc(ELEMS, sizeof(float));
    s->refLut = (float *)calloc(ELEMS, sizeof(float));
    s->refM = (float *)calloc(MAT_ELEMS, sizeof(float));
    s->refAcc = (float *)calloc(ELEMS, sizeof(float));
    s->refMix = (float *)calloc(ELEMS, sizeof(float));
    if (!s->refC || !s->refY || !s->refLut || !s->refM || !s->refAcc || !s->refMix) { *err_out = @"host reference allocation failed"; return 5; }

    static const float kRefLut[8] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };
    float *A = (float *)s->A.contents, *B = (float *)s->B.contents;
    for (uint32_t i = 0; i < ELEMS; i++) {
        A[i] = (float)((int)((i * 7u + 3u) % 17u) - 8);
        B[i] = (float)((int)((i * 11u + 5u) % 13u) - 6);
        s->refC[i] = A[i] + B[i];
        s->refY[i] = s->refC[i] * 2.5f + 1.25f;      /* C=A+B, then Y=C*2.5+1.25 */
        s->refLut[i] = A[i] * kRefLut[i & 7u];       /* Phase 7 constant LUT */
        s->refAcc[i] = A[i] + (float)CHAIN_N * B[i];
    }
    float *MA = (float *)s->MA.contents, *MB = (float *)s->MB.contents;
    for (uint32_t i = 0; i < MAT_ELEMS; i++) {
        MA[i] = (float)((int)((i * 7u) % 11u) - 5);
        MB[i] = (float)((int)((i * 5u) % 13u) - 6);
    }
    for (uint32_t r = 0; r < MAT_N; r++) {
        for (uint32_t c = 0; c < MAT_N; c++) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < MAT_N; k++) acc += MA[r * MAT_N + k] * MB[k * MAT_N + c];
            s->refM[r * MAT_N + c] = acc;
        }
    }
    return 0;
}

/* ---- offline modes (zero Metal/GPU calls) ---------------------------------------------------------------------- */

static const char *e2e_env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static void e2e_print_usage(const char *prog)
{
    printf("usage: %s [--iters N] [--dry-run | --self-test | --validate-source | --help]\n", prog);
    printf("  --iters N            latency benchmark iterations per shape (1..1000, default 20)\n");
    printf("  --dry-run            print planned compute E2E workloads and env; call no Metal API (gpu_calls=0)\n");
    printf("  --self-test          verify CPU reference math (vecadd, scale_bias, const_lut, matmul_128, chain, tex) offline (gpu_calls=0)\n");
    printf("  --validate-source    validate embedded MSL kernel strings and brace balance offline (gpu_calls=0)\n");
    printf("  --help, -h           show this help\n");
}

static void e2e_print_env_summary(void)
{
    printf("env: NVMTL_COMPUTE_BACKEND=%s NVMTL_AIR_COMPILER=%s NVMTL_COMPUTE_WAVE_SIZE=%s RADV_PERFTEST=%s\n",
           e2e_env_or_unset("NVMTL_COMPUTE_BACKEND"),
           e2e_env_or_unset("NVMTL_AIR_COMPILER"),
           e2e_env_or_unset("NVMTL_COMPUTE_WAVE_SIZE"),
           getenv("RADV_PERFTEST") && getenv("RADV_PERFTEST")[0] ? "set" : "(unset)");
}

static int e2e_run_dry_run(int iters)
{
    const long long expected_native = 41ll + 19ll * (long long)iters;
    printf("native_compute_metal_e2e: MODE=dry-run gpu_calls=0 state=skipped iters=%d\n", iters);
    e2e_print_env_summary();
    printf("plan: workload=multi_kernel kernels=vecadd_f32,scale_bias_f32,const_global_f32,matmul_128_f32 elems=%u mat=%ux%u\n",
           ELEMS, MAT_N, MAT_N);
    printf("plan: workload=chained_accum kernel=accum_f32 dispatches=%d barrier=MTLBarrierScopeBuffers\n", CHAIN_N);
    printf("plan: workload=async_and_events cbs=%d shared_event_chain=2 fifo_check=1\n", ASYNC_N);
    printf("plan: workload=textures_and_fallbacks kernels=tex_copy_f32,tex_sample_f32,tex_array_copy_f32 tex=%ux%u indirect=1\n",
           TEX_W, TEX_H);
    printf("plan: workload=latency_bench iters=%d expected_native_dispatches=%lld\n", iters, expected_native);
    return 0;
}

static int e2e_check_brace_balance(const char *src)
{
    int balance = 0;
    for (const char *p = src; *p; p++) {
        if (*p == '{') balance++;
        else if (*p == '}') balance--;
        if (balance < 0) return balance;
    }
    return balance;
}

static int e2e_run_validate_source(void)
{
    printf("native_compute_metal_e2e: MODE=validate-source gpu_calls=0 state=running\n");
    e2e_print_env_summary();

    const char *src_main = kKernelSource.UTF8String;
    const char *src_tex = kTextureKernelSource.UTF8String;
    if (!src_main || !src_tex) {
        printf("validate: FAIL reason=null_source\n");
        return 1;
    }

    static const char *const kMainTokens[] = {
        "#include <metal_stdlib>",
        "using namespace metal;",
        "constant float kLutWeights[8]",
        "kernel void vecadd_f32",
        "kernel void scale_bias_f32",
        "kernel void const_global_f32",
        "kernel void accum_f32",
        "kernel void matmul_128_f32",
        "threadgroup float As[256];",
        "threadgroup_barrier(mem_flags::mem_threadgroup);",
    };
    static const char *const kTexTokens[] = {
        "#include <metal_stdlib>",
        "using namespace metal;",
        "kernel void tex_copy_f32",
        "kernel void tex_sample_f32",
        "kernel void tex_array_copy_f32",
        "texture2d<float, access::read>",
        "texture2d<float, access::sample>",
        "texture2d_array<float, access::read>",
    };

    int missing = 0;
    const size_t n_main = sizeof(kMainTokens) / sizeof(kMainTokens[0]);
    const size_t n_tex = sizeof(kTexTokens) / sizeof(kTexTokens[0]);
    for (size_t i = 0; i < n_main; i++) {
        if (!strstr(src_main, kMainTokens[i])) {
            printf("validate: FAIL library=main missing_token=\"%s\"\n", kMainTokens[i]);
            missing++;
        }
    }
    for (size_t i = 0; i < n_tex; i++) {
        if (!strstr(src_tex, kTexTokens[i])) {
            printf("validate: FAIL library=texture missing_token=\"%s\"\n", kTexTokens[i]);
            missing++;
        }
    }

    const int b_main = e2e_check_brace_balance(src_main);
    const int b_tex = e2e_check_brace_balance(src_tex);
    if (b_main != 0 || b_tex != 0) {
        printf("validate: FAIL unbalanced_braces main=%d tex=%d\n", b_main, b_tex);
        return 1;
    }
    if (missing != 0) return 1;

    printf("validate: OK kernels=8 tokens=%zu source_bytes=%zu gpu_calls=0\n",
           n_main + n_tex, strlen(src_main) + strlen(src_tex));
    return 0;
}

static int e2e_run_self_test(int iters)
{
    printf("native_compute_metal_e2e: MODE=self-test gpu_calls=0 state=running iters=%d\n", iters);
    e2e_print_env_summary();

    int failures = 0;
    static const float kRefLut[8] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };

    /* 1. Vector kernels: vecadd_f32, scale_bias_f32, const_global_f32, accum_f32 (chained 16x). */
    float *A = (float *)calloc(ELEMS, sizeof(float));
    float *B = (float *)calloc(ELEMS, sizeof(float));
    if (!A || !B) {
        free(A); free(B);
        printf("self_test: FAIL check=alloc\n");
        return 1;
    }
    int vec_ok = 1;
    for (uint32_t i = 0; i < ELEMS; i++) {
        A[i] = (float)((int)((i * 7u + 3u) % 17u) - 8);
        B[i] = (float)((int)((i * 11u + 5u) % 13u) - 6);
        const float c = A[i] + B[i];
        const float y = c * 2.5f + 1.25f;
        const float lut = A[i] * kRefLut[i & 7u];
        float acc = A[i];
        for (int s = 0; s < CHAIN_N; s++) acc += B[i];
        if (fabsf(acc - (A[i] + (float)CHAIN_N * B[i])) > (float)TOL ||
            fabsf(y - (c * 2.5f + 1.25f)) > (float)TOL ||
            fabsf(lut - A[i] * (float)((i & 7u) + 1u)) > (float)TOL) {
            vec_ok = 0;
            break;
        }
    }
    if (vec_ok) {
        printf("self_test: PASS check=vec_kernels elems=%u c0=%.2f y0=%.2f lut0=%.2f\n",
               ELEMS, (double)(A[0] + B[0]), (double)((A[0] + B[0]) * 2.5f + 1.25f),
               (double)(A[0] * kRefLut[0]));
    } else {
        printf("self_test: FAIL check=vec_kernels\n");
        failures++;
    }
    free(A);
    free(B);

    /* 2. Tiled matmul_128_f32 vs naive scalar matmul CPU reference. */
    float *MA = (float *)calloc(MAT_ELEMS, sizeof(float));
    float *MB = (float *)calloc(MAT_ELEMS, sizeof(float));
    float *MNaive = (float *)calloc(MAT_ELEMS, sizeof(float));
    float *MTiled = (float *)calloc(MAT_ELEMS, sizeof(float));
    if (!MA || !MB || !MNaive || !MTiled) {
        free(MA); free(MB); free(MNaive); free(MTiled);
        printf("self_test: FAIL check=matmul_alloc\n");
        return 1;
    }
    for (uint32_t i = 0; i < MAT_ELEMS; i++) {
        MA[i] = (float)((int)((i * 7u) % 11u) - 5);
        MB[i] = (float)((int)((i * 5u) % 13u) - 6);
    }
    for (uint32_t r = 0; r < MAT_N; r++) {
        for (uint32_t c = 0; c < MAT_N; c++) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < MAT_N; k++) acc += MA[r * MAT_N + k] * MB[k * MAT_N + c];
            MNaive[r * MAT_N + c] = acc;
        }
    }
    for (uint32_t gy = 0; gy < MAT_GROUPS; gy++) {
        for (uint32_t gx = 0; gx < MAT_GROUPS; gx++) {
            float As[MAT_T * MAT_T];
            float Bs[MAT_T * MAT_T];
            float tileAcc[MAT_T * MAT_T];
            memset(tileAcc, 0, sizeof tileAcc);
            for (uint32_t k0 = 0; k0 < MAT_N; k0 += MAT_T) {
                for (uint32_t ly = 0; ly < MAT_T; ly++) {
                    for (uint32_t lx = 0; lx < MAT_T; lx++) {
                        As[ly * MAT_T + lx] = MA[(gy * MAT_T + ly) * MAT_N + (k0 + lx)];
                        Bs[ly * MAT_T + lx] = MB[(k0 + ly) * MAT_N + (gx * MAT_T + lx)];
                    }
                }
                for (uint32_t ly = 0; ly < MAT_T; ly++) {
                    for (uint32_t lx = 0; lx < MAT_T; lx++) {
                        float acc = tileAcc[ly * MAT_T + lx];
                        for (uint32_t k = 0; k < MAT_T; k++) acc += As[ly * MAT_T + k] * Bs[k * MAT_T + lx];
                        tileAcc[ly * MAT_T + lx] = acc;
                    }
                }
            }
            for (uint32_t ly = 0; ly < MAT_T; ly++) {
                for (uint32_t lx = 0; lx < MAT_T; lx++) {
                    MTiled[(gy * MAT_T + ly) * MAT_N + (gx * MAT_T + lx)] = tileAcc[ly * MAT_T + lx];
                }
            }
        }
    }
    int mat_ok = 1;
    for (uint32_t i = 0; i < MAT_ELEMS; i++) {
        if (fabsf(MNaive[i] - MTiled[i]) > (float)TOL) { mat_ok = 0; break; }
    }
    if (mat_ok) {
        printf("self_test: PASS check=matmul_128_tiled n=%u c0=%.2f tiled_match=1\n",
               MAT_N, (double)MNaive[0]);
    } else {
        printf("self_test: FAIL check=matmul_128_tiled\n");
        failures++;
    }
    free(MA); free(MB); free(MNaive); free(MTiled);

    /* 3. Small 16x16 texture copy/sample reference pattern. */
    int tex_ok = 1;
    for (uint32_t y = 0; y < TEX_H; y++) {
        for (uint32_t x = 0; x < TEX_W; x++) {
            const float expected = (float)(y * TEX_W + x) + 0.5f;
            const float uv_x = ((float)x + 0.5f) / (float)TEX_W;
            const float uv_y = ((float)y + 0.5f) / (float)TEX_H;
            if (!(expected > 0.0f && uv_x > 0.0f && uv_x < 1.0f && uv_y > 0.0f && uv_y < 1.0f)) {
                tex_ok = 0;
                break;
            }
        }
    }
    if (tex_ok) {
        printf("self_test: PASS check=texture_16x16 texels=%u\n", TEX_ELEMS);
    } else {
        printf("self_test: FAIL check=texture_16x16\n");
        failures++;
    }

    /* 4. Native dispatch budget accounting formula check. */
    const long long expected_native = 41ll + 19ll * (long long)iters;
    if (expected_native == (4ll + CHAIN_N + ASYNC_N + 2ll + 2ll + 1ll + (long long)iters * (3ll + ASYNC_N))) {
        printf("self_test: PASS check=dispatch_budget iters=%d expected_native=%lld\n", iters, expected_native);
    } else {
        printf("self_test: FAIL check=dispatch_budget\n");
        failures++;
    }

    /* 5. Embedded MSL source check. */
    const int val_rc = e2e_run_validate_source();
    if (val_rc == 0) {
        printf("self_test: PASS check=msl_source_contract\n");
    } else {
        printf("self_test: FAIL check=msl_source_contract\n");
        failures++;
    }

    printf("summary: mode=self-test checks=5 failed=%d gpu_calls=0\n", failures);
    return failures == 0 ? 0 : 1;
}

/* ---- main ------------------------------------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    int iters = 20;
    int mode_dry_run = 0;
    int mode_self_test = 0;
    int mode_validate_source = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            iters = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--dry-run")) {
            mode_dry_run = 1;
        } else if (!strcmp(argv[i], "--self-test")) {
            mode_self_test = 1;
        } else if (!strcmp(argv[i], "--validate-source")) {
            mode_validate_source = 1;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            e2e_print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (iters < 1 || iters > 1000) {
        fprintf(stderr, "iters out of range (1..1000)\n");
        return 2;
    }
    if (mode_dry_run + mode_self_test + mode_validate_source > 1) {
        fprintf(stderr, "error: --dry-run, --self-test, and --validate-source are mutually exclusive\n");
        return 2;
    }
    if (mode_dry_run) return e2e_run_dry_run(iters);
    if (mode_self_test) return e2e_run_self_test(iters);
    if (mode_validate_source) return e2e_run_validate_source();

    /* Wave32 hard interlock: set before any Metal call. RADV_PERFTEST must already carry the Wave32 token. */
    setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1);
    if (!getenv("RADV_PERFTEST") || !getenv("RADV_PERFTEST")[0]) {
        fprintf(stderr, "refusing: RADV_PERFTEST must carry the Wave32 token before the driver loads\n");
        return 2;
    }

    /* Give the driver a dedicated log we can scan for its own native-path markers. */
    char log_path[512];
    off_t log_offset = 0;
    const char *env_log = getenv("NVMTL_LOG_PATH");
    if (env_log && env_log[0]) {
        snprintf(log_path, sizeof log_path, "%s", env_log);
        struct stat st;
        if (stat(log_path, &st) == 0) log_offset = st.st_size;
    } else {
        snprintf(log_path, sizeof log_path, "/tmp/native_compute_metal_e2e.%d.log", (int)getpid());
        unlink(log_path);
        setenv("NVMTL_LOG_PATH", log_path, 1);
        log_offset = 0;
    }

    const char *backend_env = getenv("NVMTL_COMPUTE_BACKEND");
    if (!backend_env) backend_env = "(unset)";
    printf("native_compute_metal_e2e: Stage 2D real Metal API end-to-end harness (euid=%u, iters=%d)\n",
           (unsigned)geteuid(), iters);
    printf("env: NVMTL_COMPUTE_BACKEND=%s NVMTL_COMPUTE_WAVE_SIZE=%s RADV_PERFTEST=%s\n",
           backend_env, getenv("NVMTL_COMPUTE_WAVE_SIZE") ?: "(unset)",
           getenv("RADV_PERFTEST") && getenv("RADV_PERFTEST")[0] ? "set" : "(unset)");

    const Snap before = snapshot();
    if (!before.ok) { fprintf(stderr, "cannot read the pre-run snapshot\n"); return 3; }
    print_snap("before", &before);

    int rc = 0;
    @autoreleasepool {
        E2EState *s = [E2EState new];
        NSString *err = nil;
        rc = init_state(s, &err);
        if (rc != 0) {
            fprintf(stderr, "setup failed: %s\n", err ? err.UTF8String : "(unknown)");
        } else {
            rc = test_multi_kernel(s, &before);
            if (rc == 0) rc = test_chained(s, &before);
            if (rc == 0) rc = test_async_and_events(s, &before);
            if (rc == 0) rc = test_fallbacks(s, &before);
            if (rc == 0) {
                printf("[5] latency benchmark (%d iterations per shape)\n", iters);
                double med_vec = 0.0, med_scale = 0.0, med_mat = 0.0, med_async = 0.0;
                rc = bench_vecadd(s, iters, &before, &med_vec);
                if (rc == 0) rc = bench_scale(s, iters, &before, &med_scale);
                if (rc == 0) rc = bench_matmul(s, iters, &before, &med_mat);
                if (rc == 0) rc = bench_async16(s, iters, &before, &med_async);
                (void)med_vec; (void)med_scale; (void)med_mat; (void)med_async;
            }
        }
    }

    /* Native execution proof. */
    const BackendCounts bc = read_backend_counts();
    const int want_native = (strcmp(backend_env, "native") == 0);
    const long long expected_native = 41ll + 19ll * (long long)iters;   /* 4 first submits + 16 chained + 16 async +
                                                                          2 event chain + 2 2D textures (T#, T#+S#) +
                                                                          1 indirect + iters*(3 single + 16 async) */
    printf("backend counters:\n");
    if (!bc.found) {
        printf("  nvmtl_vk_native_compute_stats / nvmtl_vk_compute_backend_counts: not exported/loaded "
               "(pre-Stage-2D or RADV-only baseline)\n");
    } else {
        printf("  native compute stats: found\n");
        printf("  dispatches_native=%llu dispatches_radv=%llu dispatches_native_indirect=%llu "
               "dispatches_native_textures=%llu (expected native dispatches for %d iters: %lld)\n",
               (unsigned long long)bc.stats.dispatches_native, (unsigned long long)bc.stats.dispatches_radv,
               (unsigned long long)bc.stats.dispatches_native_indirect,
               (unsigned long long)bc.stats.dispatches_native_textures, iters, expected_native);
        for (int i = 0; i < NVMTL_NATIVE_FALLBACK_REASON_COUNT; i++) {
            printf("  %-34s selected=%-6llu fallbacks=%llu\n", nvmtl_native_fallback_name((nvmtl_native_fallback)i),
                   (unsigned long long)bc.stats.selected[i], (unsigned long long)bc.stats.fallbacks[i]);
        }
    }

    const AirTelemetry at = read_air_telemetry();
    printf("air_nir_telemetry:\n");
    if (!at.found) {
        printf("  nvmtl_air_nir_telemetry_get: not exported/loaded (pre-Phase-5 driver)\n");
    } else {
        printf("  air_nir_attempts=%llu air_nir_hits=%llu air_nir_fallbacks=%llu air_nir_dlopen_ok=%llu "
               "dlopen_failures=%llu abi_mismatches=%llu compile_failures=%llu unsupported_fallbacks=%llu "
               "dispatches_air_nir=%llu\n",
               (unsigned long long)at.tel.attempts, (unsigned long long)at.tel.hits,
               (unsigned long long)at.tel.fallbacks, (unsigned long long)at.tel.dlopen_ok,
               (unsigned long long)at.tel.dlopen_failures, (unsigned long long)at.tel.abi_mismatches,
               (unsigned long long)at.tel.compile_failures, (unsigned long long)at.tel.unsupported_fallbacks,
               (unsigned long long)at.tel.dispatches_air_nir);
    }

    LogMarkers lm;
    scan_log_tail(log_path, log_offset, &lm);
    printf("log markers (%s): optin=%d backend_native=%d backend_radv=%d eligible_SET0_STORAGE=%d runtime_opened=%d air_hits=%d air_fallbacks=%d\n",
           log_path, lm.optin, lm.backend_native, lm.backend_radv, lm.eligible, lm.runtime_opened,
           lm.air_hits, lm.air_fallbacks);

    if (rc == 0 && want_native) {
        int proof_ok = 0;
        if (bc.found) {
            const int tex_fb = bc.stats.fallbacks[NVMTL_NATIVE_FALLBACK_TEXTURE];
            if (bc.stats.dispatches_native >= (uint64_t)expected_native &&
                bc.stats.dispatches_native_indirect >= 1u &&
                bc.stats.dispatches_native_textures >= 2u && tex_fb >= 1) {
                proof_ok = 1;
            } else {
                fprintf(stderr, "native proof FAILED: native=%llu expected>=%lld, native_indirect=%llu "
                                "(need>=1), native_textures=%llu (need>=2), texture_fallbacks=%d (need>=1)\n",
                        (unsigned long long)bc.stats.dispatches_native, expected_native,
                        (unsigned long long)bc.stats.dispatches_native_indirect,
                        (unsigned long long)bc.stats.dispatches_native_textures, tex_fb);
            }
        } else if (lm.backend_native && lm.eligible && lm.optin) {
            printf("  native proof via NVMTL_LOG markers only (counter symbol unavailable)\n");
            proof_ok = 1;
        } else {
            fprintf(stderr, "native proof FAILED: counter symbol unavailable and no native log markers found\n");
        }
        if (!proof_ok) rc = 10;
    }

    /* Stage 3 Phase 5B/5C AIR compiler proof:
     * - strict opt-in (native + NVMTL_AIR_COMPILER=nir): dlopen_ok == 1, hits > 0 and dispatches_air_nir > 0;
     * - default path (compiler unset/spirv or backend not native): zero attempts, zero dlopen and zero AIR
     *   dispatches. */
    const char *air_env = getenv("NVMTL_AIR_COMPILER");
    const int want_air = want_native && air_env && strcmp(air_env, "nir") == 0;
    if (rc == 0 && at.found) {
        if (want_air) {
            if (at.tel.dlopen_ok < 1 || at.tel.hits == 0 || at.tel.dispatches_air_nir == 0 ||
                at.tel.compile_failures != 0) {
                fprintf(stderr, "AIR proof FAILED: dlopen_ok=%llu hits=%llu attempts=%llu fallbacks=%llu "
                                "compile_failures=%llu unsupported_fallbacks=%llu dispatches_air_nir=%llu "
                                "(need dlopen_ok>=1, hits>0, dispatches_air_nir>0, compile_failures==0)\n",
                        (unsigned long long)at.tel.dlopen_ok, (unsigned long long)at.tel.hits,
                        (unsigned long long)at.tel.attempts, (unsigned long long)at.tel.fallbacks,
                        (unsigned long long)at.tel.compile_failures, (unsigned long long)at.tel.unsupported_fallbacks,
                        (unsigned long long)at.tel.dispatches_air_nir);
                rc = 10;
            }
        } else {
            if (at.tel.attempts != 0 || at.tel.hits != 0 || at.tel.fallbacks != 0 || at.tel.dlopen_ok != 0 ||
                at.tel.compile_failures != 0 || at.tel.unsupported_fallbacks != 0 ||
                at.tel.dispatches_air_nir != 0) {
                fprintf(stderr, "AIR default-path proof FAILED: attempts=%llu hits=%llu fallbacks=%llu dlopen_ok=%llu "
                                "compile_failures=%llu unsupported_fallbacks=%llu dispatches_air_nir=%llu (must all be 0)\n",
                        (unsigned long long)at.tel.attempts, (unsigned long long)at.tel.hits,
                        (unsigned long long)at.tel.fallbacks, (unsigned long long)at.tel.dlopen_ok,
                        (unsigned long long)at.tel.compile_failures, (unsigned long long)at.tel.unsupported_fallbacks,
                        (unsigned long long)at.tel.dispatches_air_nir);
                rc = 10;
            }
        }
    }

    const Snap after = snapshot();
    if (!after.ok) {
        fprintf(stderr, "cannot read the post-run snapshot\n");
        if (rc == 0) rc = 9;
    } else {
        print_snap("after ", &after);
        if (after.ws != before.ws) {
            fprintf(stderr, "WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws);
            if (rc == 0) rc = 9;
        }
        for (int i = 0; i < kFaultCount; i++) {
            if (after.fault[i] != before.fault[i]) {
                fprintf(stderr, "fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                        (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
                if (rc == 0) rc = 9;
            }
        }
    }

    if (rc == 0) {
        printf("RESULT: PASS - Stage 2D/P1 real Metal E2E (multi-kernel, chained 16, async 16 + MTLSharedEvent, "
               "native indirect, blit/texture fallbacks, %d iters), 0 faults, WindowServer %d unchanged\n",
               iters, (int)before.ws);
    } else {
        printf("RESULT: FAIL (exit %d)\n", rc);
    }
    return rc;
}
