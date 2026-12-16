/*
 * native_compute_mps_bench.mm - Stage 2D: standalone live Metal + MPS baseline.
 *
 * Runs two real MPS kernels through MTLCreateSystemDefaultDevice() on the live stack (NVMTLDriver -> RADV) with the
 * Wave32 interlock in place:
 *
 *   MPSMatrixMultiplication   128x128 fp32 C = A * B
 *   MPSCNNConvolution         3x3 NCHW conv, C_in=16 C_out=16 H=32 W=32, pad=1, stride=1, bias + ReLU
 *
 * Both are verified against a deterministic CPU reference, then timed over --iters submissions. It changes nothing on
 * the system: no kext, bundle, AuxKC, EFI or NVRAM. The same abort discipline as the native probes is applied - the
 * five debug.phx* counters and the WindowServer PID are sampled before the run and after EVERY submission; drift
 * stops immediately with exit 9 and nothing is retried.
 *
 * The Wave32 hard interlock for NN/MPS libraries requires all three of:
 *   NVMTL_COMPUTE_WAVE_SIZE=32
 *   RADV_PERFTEST containing cs_wave_size=32 (set in the environment before the driver loads)
 *   NVMTL_ALLOW_NN=<this exact process name> (or a comma-separated list containing it; never the wildcard forms)
 * The tool re-asserts them with setenv() before touching Metal and refuses to run if they are wrong.
 *
 * Build:
 *   SDK=$(xcrun --show-sdk-path)
 *   xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
 *       -F "$SDK/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks" \
 *       -framework Metal -framework MetalPerformanceShaders -framework Foundation \
 *       tools/native_compute_mps_bench.mm -o build/tools/native_compute_mps_bench
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <time.h>
#include <mach/mach_time.h>
#include <sys/types.h>
#include <sys/sysctl.h>

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors", "debug.phx_hang_kills", "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults", "debug.phxfb_zc_faults",
};
static const int kFaultCount = (int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]);

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0; size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, nullptr, 0) != 0) return 0;
    *out = v; return 1;
}

static pid_t windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, nullptr, &len, nullptr, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, nullptr, 0) != 0) { free(procs); return 0; }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0; i < count; i++)
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    free(procs);
    return found;
}

static double now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

struct Snap { pid_t ws; uint64_t fault[kFaultCount]; int ok; };

static Snap snapshot(void)
{
    Snap s; memset(&s, 0, sizeof s);
    s.ws = windowserver_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < kFaultCount; i++) s.ok = s.ok && read_sysctl_u64(kFaultSysctls[i], &s.fault[i]);
    return s;
}

static void print_snap(const char *tag, const Snap *s)
{
    printf("%s: WindowServer=%d", tag, (int)s->ws);
    for (int i = 0; i < kFaultCount; i++) printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

static int drifted(const Snap *base, const char *when)
{
    const Snap now = snapshot();
    if (!now.ok) { fprintf(stderr, "%s: cannot read the fault counters -- stopping\n", when); return 1; }
    int moved = 0;
    if (now.ws != base->ws) { fprintf(stderr, "%s: WindowServer PID changed %d -> %d -- stopping\n", when, (int)base->ws, (int)now.ws); moved = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (now.fault[i] != base->fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu -- stopping\n", when, kFaultSysctls[i],
                    (unsigned long long)base->fault[i], (unsigned long long)now.fault[i]);
            moved = 1;
        }
    }
    return moved;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* ---- MPSCNNConvolution data source ----------------------------------------------------------------------------- */

@interface BenchConvDS : NSObject <MPSCNNConvolutionDataSource>
{
@public
    MPSCNNConvolutionDescriptor *desc;
    float *weights;
    float *biases;
}
@end

@implementation BenchConvDS
- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSDataType)kernelWeightsDataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return desc; }
- (void *)weights { return weights; }
- (float *)biasTerms { return biases; }
- (BOOL)load { return YES; }
- (void)purge {}
- (NSString *)label { return @"native_compute_mps_bench"; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

/* ---- MPSMatrixMultiplication: 128x128 fp32 C = A * B ----------------------------------------------------------- */

static int run_mps_matmul(id<MTLDevice> dev, id<MTLCommandQueue> q, int iters, const Snap &before)
{
    const NSUInteger N = 128;
    const size_t bytes = (size_t)N * N * sizeof(float);
    id<MTLBuffer> ba = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bb = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bc = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!ba || !bb || !bc) { fprintf(stderr, "MPS matmul: buffer allocation failed\n"); return 5; }
    float *A = (float *)ba.contents, *B = (float *)bb.contents, *C = (float *)bc.contents;
    float *ref = (float *)calloc((size_t)N * N, sizeof(float));
    if (!ref) return 5;
    for (NSUInteger i = 0; i < N * N; i++) {
        A[i] = (float)((int)((i * 7u) % 11u) - 5);
        B[i] = (float)((int)((i * 5u) % 13u) - 6);
        C[i] = 0.0f;
    }
    for (NSUInteger r = 0; r < N; r++)
        for (NSUInteger c = 0; c < N; c++) {
            float acc = 0.0f;
            for (NSUInteger k = 0; k < N; k++) acc += A[r * N + k] * B[k * N + c];
            ref[r * N + c] = acc;
        }
    MPSMatrixDescriptor *dA = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrixDescriptor *dB = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrixDescriptor *dC = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrix *mA = [[MPSMatrix alloc] initWithBuffer:ba offset:0 descriptor:dA];
    MPSMatrix *mB = [[MPSMatrix alloc] initWithBuffer:bb offset:0 descriptor:dB];
    MPSMatrix *mC = [[MPSMatrix alloc] initWithBuffer:bc offset:0 descriptor:dC];
    MPSMatrixMultiplication *mm = [[MPSMatrixMultiplication alloc] initWithDevice:dev resultRows:N resultColumns:N interiorColumns:N];

    MTLCommandBufferDescriptor *cbDesc = [MTLCommandBufferDescriptor new];
    cbDesc.retainedReferences = YES;
    id<MTLCommandBuffer> cb = [q commandBufferWithDescriptor:cbDesc];
    if (!cb) { fprintf(stderr, "MPS matmul: no command buffer\n"); free(ref); return 4; }
    [mm encodeToCommandBuffer:cb leftMatrix:mA rightMatrix:mB resultMatrix:mC];
    const double t0 = now_ms();
    [cb commit];
    [cb waitUntilCompleted];
    const double t1 = now_ms();
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "MPS matmul: first command buffer status %ld (%s)\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "");
        free(ref); return 7;
    }
    if (drifted(&before, "after the first MPS matmul")) { free(ref); return 9; }
    uint32_t bad = 0; double max_err = 0.0;
    for (NSUInteger i = 0; i < N * N; i++) {
        double d = (double)C[i] - (double)ref[i];
        if (d < 0) d = -d;
        if (d > max_err) max_err = d;
        if (!(d <= 1e-5)) bad++;
    }
    printf("mps-matmul: MPSMatrixMultiplication 128x128 first submit %.3f ms, readback %s (max abs err %.3g, %u mismatches)\n",
           t1 - t0, bad == 0 ? "OK <=1e-5" : "MISMATCH", max_err, bad);
    if (bad) { free(ref); return 8; }

    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) { free(ref); return 5; }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        memset(C, 0, bytes);
        id<MTLCommandBuffer> c = [q commandBufferWithDescriptor:cbDesc];
        if (!c) break;
        [mm encodeToCommandBuffer:c leftMatrix:mA rightMatrix:mB resultMatrix:mC];
        const double a = now_ms();
        [c commit];
        [c waitUntilCompleted];
        lat[measured++] = now_ms() - a;
        if (c.status != MTLCommandBufferStatusCompleted) break;
        if (drifted(&before, "during the MPS matmul loop")) { free(lat); free(ref); return 9; }
    }
    if (!measured) { free(lat); free(ref); return 7; }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    free(lat);
    bad = 0; max_err = 0.0;
    for (NSUInteger i = 0; i < N * N; i++) {
        double d = (double)C[i] - (double)ref[i];
        if (d < 0) d = -d;
        if (d > max_err) max_err = d;
        if (!(d <= 1e-5)) bad++;
    }
    free(ref);
    if (bad) { fprintf(stderr, "mps-matmul: %u mismatches after timing\n", bad); return 8; }
    printf("mps-matmul: %d/%d submissions, median %.3f ms, max abs err %.3g\n", measured, iters, median, max_err);
    printf("RESULT: PASS - MPSMatrixMultiplication 128x128, %d submissions, median %.3f ms, max abs err %.3g\n",
           measured, median, max_err);
    return 0;
}

/* ---- MPSCNNConvolution: 3x3, 16->16 channels, 32x32, pad 1, stride 1, bias + ReLU ------------------------------ */

static int run_mps_conv(id<MTLDevice> dev, id<MTLCommandQueue> q, int iters, const Snap &before)
{
    const int CIN = 16, COUT = 16, H = 32, W = 32;
    const size_t in_elems = (size_t)CIN * H * W;
    const size_t wt_elems = (size_t)COUT * 3 * 3 * CIN;
    float *x = (float *)calloc(in_elems, sizeof(float));
    float *wt_ohwi = (float *)calloc(wt_elems, sizeof(float));
    float *bias = (float *)calloc((size_t)COUT, sizeof(float));
    float *ref = (float *)calloc(in_elems, sizeof(float));
    float *out = (float *)calloc(in_elems, sizeof(float));
    if (!x || !wt_ohwi || !bias || !ref || !out) { fprintf(stderr, "MPS conv: host allocation failed\n"); return 5; }

    for (size_t i = 0; i < in_elems; i++) x[i] = (float)((int)((i * 3u) % 7u) - 3);
    /* OHWI: [outChannel][ky][kx][inChannel] */
    for (size_t i = 0; i < wt_elems; i++) wt_ohwi[i] = (float)((int)((i * 5u) % 5u) - 2);
    for (int oc = 0; oc < COUT; oc++) bias[oc] = (float)(oc - 8);
    for (int oc = 0; oc < COUT; oc++)
        for (int oy = 0; oy < H; oy++)
            for (int ox = 0; ox < W; ox++) {
                float acc = bias[oc];
                for (int ic = 0; ic < CIN; ic++)
                    for (int ky = 0; ky < 3; ky++) {
                        int iy = oy + ky - 1;
                        if (iy < 0 || iy >= H) continue;
                        for (int kx = 0; kx < 3; kx++) {
                            int ix = ox + kx - 1;
                            if (ix < 0 || ix >= W) continue;
                            acc += x[(ic * H + iy) * W + ix] * wt_ohwi[((oc * 3 + ky) * 3 + kx) * CIN + ic];
                        }
                    }
                if (acc < 0.0f) acc = 0.0f;
                ref[(oc * H + oy) * W + ox] = acc;
            }

    MPSCNNConvolutionDescriptor *cd = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:CIN outputFeatureChannels:COUT];
    if (!cd) { fprintf(stderr, "MPS conv: descriptor nil\n"); return 6; }
    cd.strideInPixelsX = 1; cd.strideInPixelsY = 1;
    cd.dilationRateX = 1; cd.dilationRateY = 1;
    cd.fusedNeuronDescriptor = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeReLU a:0.0f];

    BenchConvDS *ds = [BenchConvDS new];
    ds->desc = cd;
    ds->weights = wt_ohwi;
    ds->biases = bias;
    MPSCNNConvolution *conv = [[MPSCNNConvolution alloc] initWithDevice:dev weights:ds];
    if (!conv) { fprintf(stderr, "MPS conv: kernel init failed\n"); return 6; }
    conv.offset = (MPSOffset){ .x = 0, .y = 0, .z = 0 };

    MPSImageDescriptor *idsc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat32
        width:W height:H featureChannels:CIN];
    MPSImage *src = [[MPSImage alloc] initWithDevice:dev imageDescriptor:idsc];
    MPSImage *dst = [[MPSImage alloc] initWithDevice:dev imageDescriptor:idsc];
    if (!src || !dst) { fprintf(stderr, "MPS conv: image init failed\n"); return 5; }
    MPSImageReadWriteParams rw = { .featureChannelOffset = 0, .numberOfFeatureChannelsToReadWrite = CIN };
    MTLRegion region = { .origin = { 0, 0, 0 }, .size = { W, H, 1 } };
    [src writeBytes:x dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth bytesPerRow:W * sizeof(float)
              region:region featureChannelInfo:rw imageIndex:0];

    MTLCommandBufferDescriptor *cbDesc = [MTLCommandBufferDescriptor new];
    cbDesc.retainedReferences = YES;
    id<MTLCommandBuffer> cb = [q commandBufferWithDescriptor:cbDesc];
    if (!cb) { fprintf(stderr, "MPS conv: no command buffer\n"); return 4; }
    [conv encodeToCommandBuffer:cb sourceImage:src destinationImage:dst];
    const double t0 = now_ms();
    [cb commit];
    [cb waitUntilCompleted];
    const double t1 = now_ms();
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "MPS conv: first command buffer status %ld (%s)\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "");
        return 7;
    }
    if (drifted(&before, "after the first MPS conv")) return 9;
    [dst readBytes:out dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth bytesPerRow:W * sizeof(float)
            region:region featureChannelInfo:rw imageIndex:0];
    uint32_t bad = 0; double max_err = 0.0; size_t first_bad = 0;
    for (size_t i = 0; i < in_elems; i++) {
        double d = (double)out[i] - (double)ref[i];
        if (d < 0) d = -d;
        if (d > max_err) max_err = d;
        if (!(d <= 1e-5)) { if (!bad) first_bad = i; bad++; }
    }
    printf("mps-conv2d: MPSCNNConvolution 16->16 32x32 3x3 pad=1 bias+ReLU first submit %.3f ms, readback %s "
           "(max abs err %.3g, %u mismatches)\n", t1 - t0, bad == 0 ? "OK <=1e-5" : "MISMATCH", max_err, bad);
    if (bad) {
        fprintf(stderr, "mps-conv2d: first bad index %zu got %.6g want %.6g\n", first_bad, out[first_bad], ref[first_bad]);
        for (size_t k = 0; k < 8; k++) fprintf(stderr, "  [%zu] got %.6g want %.6g\n", k, out[k], ref[k]);
        return 8;
    }

    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        id<MTLCommandBuffer> c = [q commandBufferWithDescriptor:cbDesc];
        if (!c) break;
        [conv encodeToCommandBuffer:c sourceImage:src destinationImage:dst];
        const double a = now_ms();
        [c commit];
        [c waitUntilCompleted];
        lat[measured++] = now_ms() - a;
        if (c.status != MTLCommandBufferStatusCompleted) break;
        if (drifted(&before, "during the MPS conv loop")) { free(lat); return 9; }
    }
    if (!measured) { free(lat); return 7; }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    free(lat);
    [dst readBytes:out dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth bytesPerRow:W * sizeof(float)
            region:region featureChannelInfo:rw imageIndex:0];
    bad = 0; max_err = 0.0;
    for (size_t i = 0; i < in_elems; i++) {
        double d = (double)out[i] - (double)ref[i];
        if (d < 0) d = -d;
        if (d > max_err) max_err = d;
        if (!(d <= 1e-5)) bad++;
    }
    if (bad) { fprintf(stderr, "mps-conv2d: %u mismatches after timing\n", bad); return 8; }
    printf("mps-conv2d: %d/%d submissions, median %.3f ms, max abs err %.3g\n", measured, iters, median, max_err);
    printf("RESULT: PASS - MPSCNNConvolution 16->16 32x32 3x3 pad=1 bias+ReLU, %d submissions, median %.3f ms, max abs err %.3g\n",
           measured, median, max_err);
    return 0;
}

int main(int argc, char **argv)
{
    int iters = 50;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--iters N]\n", argv[0]); return 2; }
    }
    if (iters < 1 || iters > 1000) { fprintf(stderr, "iters out of range\n"); return 2; }

    /* Wave32 hard interlock: set before any Metal call (defense in depth; the invocation sets these too). */
    setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1);
    if (!getenv("RADV_PERFTEST") || !getenv("RADV_PERFTEST")[0]) {
        fprintf(stderr, "refusing: RADV_PERFTEST must carry the Wave32 radv token before the driver loads\n");
        return 2;
    }
    setenv("NVMTL_ALLOW_NN", "native_compute_mps_bench", 1);

    printf("native_compute_mps_bench: live MPS baseline (euid=%u), iters=%d\n", (unsigned)geteuid(), iters);
    const Snap before = snapshot();
    if (!before.ok) { fprintf(stderr, "cannot read the pre-run snapshot\n"); return 3; }
    print_snap("before", &before);

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "MTLCreateSystemDefaultDevice returned nil\n"); return 3; }
        printf("metal device: %s (lowPower=%d, headless=%d)\n", dev.name.UTF8String, dev.lowPower, dev.headless);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "newCommandQueue failed\n"); return 4; }

        int rc = run_mps_matmul(dev, q, iters, before);
        if (rc == 0) rc = run_mps_conv(dev, q, iters, before);
        const Snap after = snapshot();
        if (!after.ok) return 9;
        print_snap("after ", &after);
        if (after.ws != before.ws) { fprintf(stderr, "WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws); return 9; }
        for (int i = 0; i < kFaultCount; i++) {
            if (after.fault[i] != before.fault[i]) {
                fprintf(stderr, "fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                        (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
                return 9;
            }
        }
        if (rc == 0) printf("RESULT: PASS - MPS baseline (MPSMatrixMultiplication + MPSCNNConvolution), 0 faults, WindowServer unchanged\n");
        return rc;
    }
}
