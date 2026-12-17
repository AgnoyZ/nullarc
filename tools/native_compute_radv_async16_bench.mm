/*
 * native_compute_radv_async16_bench.mm - RADV reference baseline for the P0 zero-copy A/B comparison.
 *
 * Drives the live Metal stack (NVMTLDriver -> RADV) with ordinary public Metal APIs: 16 independent
 * MTLCommandBuffers committed back-to-back, shared A/B and 16 distinct outputs, one vecadd_f32 dispatch per CB.
 * It measures the same two payload sizes as tools/native_compute_zerocopy_bench.cpp (4096 x 32-bit = 16 KiB and
 * 65536 x 32-bit = 256 KiB; the kernel is the float add, so the elements are f32 values whose sums are exact).
 *
 * Non-invasive: it creates its own Metal resources on the live driver and never installs, signs, swaps or
 * reloads a bundle/kext. The five debug.phx* fault counters and the WindowServer PID are sampled before the run
 * and after every batch; any drift aborts with exit 9.
 *
 * Run (RADV baseline): NVMTL_COMPUTE_BACKEND=radv NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=<w32 token> \
 *                       build/tools/native_compute_radv_async16_bench --rounds 20
 *
 * Exit codes: 0 PASS; 2 usage/env; 3 device; 4 queue/library; 5 buffer; 6 pipeline; 7 CB error; 8 result;
 *             9 fault/WindowServer drift.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
static const int kFaultCount = (int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]);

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
    for (size_t i = 0; i < count; i++)
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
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

static int drifted(const Snap *base, const char *when)
{
    const Snap now = snapshot();
    if (!now.ok) { fprintf(stderr, "%s: cannot read fault counters\n", when); return 1; }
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

static NSString *const kVecAddMSL =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void vecadd_f32(device const float *A [[buffer(0)]],\n"
     "                       device const float *B [[buffer(1)]],\n"
     "                       device float *C [[buffer(2)]],\n"
     "                       uint i [[thread_position_in_grid]]) {\n"
     "    C[i] = A[i] + B[i];\n"
     "}\n";

int main(int argc, char **argv)
{
    int rounds = 20;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--rounds N]\n", argv[0]); return 2; }
    }
    if (rounds < 1 || rounds > 200) { fprintf(stderr, "rounds out of range (1..200)\n"); return 2; }
    setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1);
    if (!getenv("RADV_PERFTEST") || !getenv("RADV_PERFTEST")[0]) {
        fprintf(stderr, "refusing: RADV_PERFTEST must carry the Wave32 token before the driver loads\n");
        return 2;
    }

    const Snap before = snapshot();
    if (!before.ok) { fprintf(stderr, "cannot read pre-run snapshot\n"); return 9; }
    printf("native_compute_radv_async16_bench: Metal RADV 16-CB async reference (euid=%u, rounds=%d)\n",
           (unsigned)geteuid(), rounds);
    printf("before: WindowServer=%d", (int)before.ws);
    for (int i = 0; i < kFaultCount; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)before.fault[i]);
    printf("\n");

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "MTLCreateSystemDefaultDevice returned nil\n"); return 3; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "newCommandQueue returned nil\n"); return 4; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kVecAddMSL options:nil error:&err];
        if (!lib) { fprintf(stderr, "MSL library failed: %s\n", err.localizedDescription.UTF8String); return 4; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"vecadd_f32"];
        id<MTLComputePipelineState> ps = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (!ps) { fprintf(stderr, "pipeline failed\n"); return 6; }

        static const uint32_t kSizes[2] = { 4096u, 65536u };
        for (int si = 0; si < 2; si++) {
            const uint32_t n = kSizes[si];
            const NSUInteger bytes = (NSUInteger)n * sizeof(float);
            printf("\n=== size %u elements (%lu bytes = %lu KiB), 16 CB/batch, %d rounds ===\n",
                   n, (unsigned long)bytes, (unsigned long)(bytes >> 10), rounds);
            id<MTLBuffer> A = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> B = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> outs[16];
            NSMutableArray<id<MTLBuffer>> *arr = [NSMutableArray arrayWithCapacity:16];
            for (int i = 0; i < 16; i++) {
                outs[i] = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
                if (!outs[i]) { fprintf(stderr, "buffer allocation failed\n"); return 5; }
                [arr addObject:outs[i]];
            }
            if (!A || !B) { fprintf(stderr, "buffer allocation failed\n"); return 5; }
            float *a = (float *)A.contents, *b = (float *)B.contents;
            if (!a || !b) { fprintf(stderr, "buffer not CPU-mapped\n"); return 5; }
            for (uint32_t i = 0; i < n; i++) {
                a[i] = (float)((int)(i % 17u) - 8);
                b[i] = (float)((int)((i * 3u) % 13u) - 6);
            }
            double *lat = (double *)calloc((size_t)rounds, sizeof(double));
            if (!lat) return 5;
            const uint32_t groups = (n + 63u) / 64u;
            for (int r = 0; r < rounds; r++) {
                for (int i = 0; i < 16; i++) memset(outs[i].contents, 0xA5, bytes);
                NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:16];
                const double t0 = now_ms();
                for (int i = 0; i < 16; i++) {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                    [e setComputePipelineState:ps];
                    [e setBuffer:A offset:0 atIndex:0];
                    [e setBuffer:B offset:0 atIndex:1];
                    [e setBuffer:outs[i] offset:0 atIndex:2];
                    [e dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    [e endEncoding];
                    [cb commit];
                    [cbs addObject:cb];
                }
                for (int i = 0; i < 16; i++) {
                    id<MTLCommandBuffer> cb = cbs[(NSUInteger)i];
                    [cb waitUntilCompleted];
                    if (cb.status != MTLCommandBufferStatusCompleted) {
                        fprintf(stderr, "CB %d status %ld\n", i, (long)cb.status);
                        free(lat);
                        return 7;
                    }
                }
                lat[r] = now_ms() - t0;
                if (drifted(&before, "during RADV 16-CB batch")) { free(lat); return 9; }
                __sync_synchronize();
                for (int i = 0; i < 16; i++) {
                    const float *out = (const float *)outs[i].contents;
                    uint32_t bad = 0;
                    for (uint32_t j = 0; j < n; j++) if (out[j] != a[j] + b[j]) { bad++; break; }
                    if (bad) { fprintf(stderr, "output %d mismatch\n", i); free(lat); return 8; }
                }
            }
            const double med = median_of(lat, rounds);
            printf("  RADV async 16-CB: median %.3f ms/batch (%.1f us/CB), min %.3f, max %.3f, 16x%u bit-exact\n",
                   med, med * 1000.0 / 16.0, lat[0], lat[rounds - 1], n);
            free(lat);
        }
    }

    const Snap after = snapshot();
    if (!after.ok) { fprintf(stderr, "cannot read post-run snapshot\n"); return 9; }
    printf("\nafter : WindowServer=%d", (int)after.ws);
    for (int i = 0; i < kFaultCount; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)after.fault[i]);
    printf("\n");
    int moved = 0;
    if (after.ws != before.ws) { fprintf(stderr, "WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws); moved = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;
    printf("RESULT: PASS - RADV 16-CB async reference, bit-exact, 0 faults, WindowServer unchanged\n");
    return 0;
}
