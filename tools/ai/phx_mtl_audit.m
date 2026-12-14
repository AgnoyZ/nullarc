// SPDX-License-Identifier: MIT
/*
 * phx_mtl_audit — bounded, Wave32-interlocked Metal/MPS sanity probe for the
 * AMD Radeon 780M (gfx1103) on the NullArc stack.
 *
 * Why: the 780M hard-locks if Apple's NN/CoreML/MPSNeuralNetwork kernels run
 * under Wave64.  This tool intentionally stays on small, explicit Metal
 * compute and MPSMatrix work, and refuses to dispatch unless BOTH
 *
 *   RADV_PERFTEST contains the exact token cswave32
 *   NVMTL_COMPUTE_WAVE_SIZE=32
 *
 * are set.  There is no override.  It also refuses to start when any of the
 * five Phx health counters is non-zero, and reports any increment afterwards.
 *
 * Modes:
 *   --api        device identity only; no pipeline, no GPU work (default)
 *   --wave       dispatch a 64-lane kernel and prove the effective wave width
 *                from SubgroupLocalInvocationId (31 = Wave32, 63 = Wave64)
 *   --mps        16x16 float MPSMatrixMultiplication, compared with the CPU
 *
 * --wave/--mps only run with the interlock satisfied; they are not part of
 * `make test` and never run unattended.
 *
 * Build: make phx-mtl-audit
 * Run:   RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
 *          build/ai/phx_mtl_audit --wave --mps
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static const char *kCounters[5] = {
    "debug.phx_hang_kills", "debug.phx_soft_resets", "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults", "debug.phx_pm_errors",
};

static int read_counters(long long v[5])
{
    int all = 1;
    for (int i = 0; i < 5; i++) {
        /* The Phx counters are int32_t in the kernel, but sysctlbyname() reports
           the actual value width through n. Read into a zeroed uint64_t so the
           bytes past n are never stale, then widen the int32_t cleanly. */
        uint64_t raw = 0;
        size_t n = sizeof raw;
        v[i] = 0;
        if (sysctlbyname(kCounters[i], &raw, &n, NULL, 0) != 0) { v[i] = -1; all = 0; continue; }
        if (n == sizeof(int32_t)) {
            int32_t v32 = 0;
            memcpy(&v32, &raw, sizeof v32);
            v[i] = (long long)v32;
        } else if (n == sizeof(int64_t)) {
            int64_t v64 = 0;
            memcpy(&v64, &raw, sizeof v64);
            v[i] = (long long)v64;
        } else {
            v[i] = -1;
            all = 0;
        }
    }
    return all;
}

static void print_counters(const char *tag, const long long v[5], int all)
{
    printf("phx (%s):", tag);
    for (int i = 0; i < 5; i++) printf(" %s=%lld", kCounters[i], v[i]);
    printf("%s\n", all ? "" : " (some unavailable)");
}

static int has_token(const char *v, const char *tok)
{
    if (!v) return 0;
    const size_t want = strlen(tok);
    for (const char *p = v; *p;) {
        const char *q = strchr(p, ',');
        const size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n == want && !memcmp(p, tok, want)) return 1;
        if (!q) break;
        p = q + 1;
    }
    return 0;
}

static id<MTLDevice> pick_device(void)
{
    for (id<MTLDevice> d in MTLCopyAllDevices())
        if ([NSStringFromClass([d class]) hasPrefix:@"NVMTL"]) return d;
    return MTLCreateSystemDefaultDevice();
}

static NSString *err_text(NSError *e)
{
    return e ? (e.localizedDescription ?: @"(empty error)") : @"(no error)";
}

/* Commit and wait with a bound: a wedged GPU must not hang the audit forever. */
static int commit_wait(id<MTLCommandBuffer> cb, int seconds, NSString **why)
{
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        dispatch_semaphore_signal(sem);
    }];
    [cb commit];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC)) != 0) {
        *why = [NSString stringWithFormat:@"command buffer did not complete within %d s", seconds];
        return 0;
    }
    if (cb.status != MTLCommandBufferStatusCompleted) {
        *why = [NSString stringWithFormat:@"command buffer status %lu: %@",
                (unsigned long)cb.status, err_text(cb.error)];
        return 0;
    }
    return 1;
}

/* The kernel asks for [[thread_index_in_simdgroup]].  The translator lowers it
 * to SPIR-V BuiltIn SubgroupLocalInvocationId, i.e. the driver's effective
 * lane id; it does not substitute a constant.  lane 31 max => Wave32. */
static NSString *const kWaveSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void wave_probe(device uint2 *out [[buffer(0)]],\n"
     "                       uint gid [[thread_position_in_grid]],\n"
     "                       uint lane [[thread_index_in_simdgroup]]) {\n"
     "    out[gid] = uint2(lane, gid);\n"
     "}\n";

static int run_wave(id<MTLDevice> dev)
{
    NSError *e = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kWaveSource options:o error:&e];
    if (!lib) {
        fprintf(stderr, "wave: newLibraryWithSource failed: %s\n", err_text(e).UTF8String);
        return 1;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"wave_probe"];
    if (!fn) { fprintf(stderr, "wave: wave_probe missing\n"); return 1; }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&e];
    if (!pso) { fprintf(stderr, "wave: pipeline failed: %s\n", err_text(e).UTF8String); return 1; }
    printf("wave: pipeline threadExecutionWidth=%lu\n", (unsigned long)pso.threadExecutionWidth);

    id<MTLBuffer> out = [dev newBufferWithLength:64 * sizeof(uint32_t) * 2
                                        options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce setBuffer:out offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    NSString *why = nil;
    if (!commit_wait(cb, 20, &why)) {
        fprintf(stderr, "wave: %s\n", why.UTF8String);
        return 1;
    }
    const uint32_t *px = (const uint32_t *)out.contents;
    uint32_t max_lane = 0;
    for (uint32_t i = 0; i < 64; i++)
        if (px[i * 2] > max_lane) max_lane = px[i * 2];
    printf("wave: max SubgroupLocalInvocationId=%u -> effective wave=%u\n", max_lane, max_lane + 1);
    if (max_lane != 31) {
        fprintf(stderr, "wave: FAIL - effective wave is %u, not 32 (STOP: do not run NN/CoreML)\n", max_lane + 1);
        return 1;
    }
    return 0;
}

static int run_mps(id<MTLDevice> dev)
{
    enum { N = 16 };
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> a = [dev newBufferWithLength:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [dev newBufferWithLength:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> c = [dev newBufferWithLength:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    if (!a || !b || !c) { fprintf(stderr, "mps: buffer allocation failed\n"); return 1; }
    float *pa = (float *)a.contents, *pb = (float *)b.contents;
    for (int i = 0; i < N * N; i++) {
        pa[i] = (float)((i * 7) % 13) * 0.25f;
        pb[i] = (float)((i * 5) % 11) * 0.5f - 1.0f;
    }
    MPSMatrixDescriptor *da = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N
                                                                 rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrix *ma = [[MPSMatrix alloc] initWithBuffer:a descriptor:da];
    MPSMatrix *mb = [[MPSMatrix alloc] initWithBuffer:b descriptor:da];
    MPSMatrix *mc = [[MPSMatrix alloc] initWithBuffer:c descriptor:da];
    MPSMatrixMultiplication *mul = [[MPSMatrixMultiplication alloc]
        initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:N resultColumns:N
        interiorColumns:N alpha:1.0 beta:0.0];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    [mul encodeToCommandBuffer:cb leftMatrix:ma rightMatrix:mb resultMatrix:mc];
    NSString *why = nil;
    if (!commit_wait(cb, 20, &why)) {
        fprintf(stderr, "mps: %s\n", why.UTF8String);
        return 1;
    }
    const float *pc = (const float *)c.contents;
    double max_err = 0.0;
    for (int r = 0; r < N; r++)
        for (int col = 0; col < N; col++) {
            float want = 0.0f;
            for (int k = 0; k < N; k++) want += pa[r * N + k] * pb[k * N + col];
            const double d = fabs((double)pc[r * N + col] - (double)want);
            if (d > max_err) max_err = d;
        }
    printf("mps: %dx%d float matmul max abs error %.3e\n", N, N, max_err);
    if (max_err > 1e-3) {
        fprintf(stderr, "mps: FAIL - result does not match the CPU reference\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        int do_wave = 0, do_mps = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--api")) { /* default */ }
            else if (!strcmp(argv[i], "--wave")) do_wave = 1;
            else if (!strcmp(argv[i], "--mps")) do_mps = 1;
            else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
                printf("usage: phx_mtl_audit [--api] [--wave] [--mps]\n");
                printf("  --api   device identity only (default); no GPU work\n");
                printf("  --wave  prove the effective wave width (needs Wave32 interlock)\n");
                printf("  --mps   16x16 MPSMatrixMultiplication readback (needs interlock)\n");
                return 0;
            } else { fprintf(stderr, "phx_mtl_audit: unknown argument %s\n", argv[i]); return 2; }
        }

        id<MTLDevice> dev = pick_device();
        if (!dev) { fprintf(stderr, "phx_mtl_audit: no Metal device\n"); return 2; }
        printf("device: %s (class %s)\n", dev.name.UTF8String, NSStringFromClass([dev class]).UTF8String);
        printf("supportsRaytracing=%d supportsRaytracingFromRender=%d supportsVertexAmplificationCount2=%d\n",
               (int)dev.supportsRaytracing, (int)dev.supportsRaytracingFromRender,
               (int)[dev supportsVertexAmplificationCount:2]);
        printf("maxThreadsPerThreadgroup=%lu\n", (unsigned long)dev.maxThreadsPerThreadgroup.width);
        if (!do_wave && !do_mps) {
            printf("RESULT: API-ONLY (no pipeline created, no GPU work)\n");
            return 0;
        }

        const char *pt = getenv("RADV_PERFTEST"), *ws = getenv("NVMTL_COMPUTE_WAVE_SIZE");
        if (!has_token(pt, "cswave32") || !ws || strcmp(ws, "32") != 0) {
            fprintf(stderr, "phx_mtl_audit: REFUSED - Wave32 interlock not satisfied "
                            "(RADV_PERFTEST '%s', NVMTL_COMPUTE_WAVE_SIZE '%s')\n",
                    pt ? pt : "(unset)", ws ? ws : "(unset)");
            return 2;
        }

        long long before[5]; const int have = read_counters(before);
        print_counters("before", before, have);
        if (have) for (int i = 0; i < 5; i++)
            if (before[i] != 0) {
                fprintf(stderr, "phx_mtl_audit: REFUSED - %s is %lld; the GPU is not clean\n",
                        kCounters[i], before[i]);
                return 2;
            }

        int failed = 0;
        if (do_wave && run_wave(dev)) failed = 1;
        if (!failed && do_mps && run_mps(dev)) failed = 1;

        long long after[5]; const int have2 = read_counters(after);
        print_counters("after", after, have2);
        if (have && have2)
            for (int i = 0; i < 5; i++)
                if (after[i] > before[i]) {
                    fprintf(stderr, "phx_mtl_audit: %s increased %lld -> %lld\n", kCounters[i], before[i], after[i]);
                    failed = 1;
                }
        printf("RESULT: %s\n", failed ? "FAIL" : "PASS (Wave32, 0 phx faults)");
        return failed ? 1 : 0;
    }
}