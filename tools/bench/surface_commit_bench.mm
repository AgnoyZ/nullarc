// SPDX-License-Identifier: MIT
//
// surface_commit_bench — IOSurface-backed Metal command-buffer commit latency helper.
//
// Part of tools/bench/nullarc_bench.sh.  It draws no pixels; it copies a 1920x1080
// BGRA texture into a CVPixelBuffer's IOSurface through a Metal blit, so each
// command buffer is a real surface write and exercises the NVMTL per-process
// runtime sync profile (surface_commit_wait / schedule_after_surface_writes).
//
// Measured per sample (monotonic host clock, all relative to the timestamp taken
// immediately before -[MTLCommandBuffer commit]):
//   commit_us     time spent inside -[MTLCommandBuffer commit]
//   scheduled_us  pre-commit timestamp -> addScheduledHandler invocation
//   completed_us  pre-commit timestamp -> addCompletedHandler invocation
//
// A strict-sync profile may run the scheduled/completed handlers inside -commit,
// which is exactly why both are measured from before commit instead of from the
// commit return: the split itself is the observable difference between profiles.
//
// The Wave32 interlock is mandatory: RADV_PERFTEST must contain token
// "cswave32" and NVMTL_COMPUTE_WAVE_SIZE must be 32.  The helper
// also refuses to start when one of the five Phx health counters is non-zero.
//
// Usage:
//   RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
//     surface_commit_bench [--samples N] [--label relaxed|strict_sync] [--json]
//   surface_commit_bench --self-test      (CPU-only; no Metal device, no GPU)
//
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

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
    for (int i = 0; i < 5; i++) {
        uint64_t raw = 0;
        size_t n = sizeof raw;
        v[i] = -1;
        if (sysctlbyname(kCounters[i], &raw, &n, NULL, 0) != 0) return 0;
        if (n == sizeof(int32_t)) {
            int32_t v32 = 0;
            memcpy(&v32, &raw, sizeof v32);
            v[i] = (long long)v32;
        } else if (n == sizeof(int64_t)) {
            memcpy(&v[i], &raw, sizeof(int64_t));
        } else {
            return 0;
        }
    }
    return 1;
}

static int has_token(const char *value, const char *token)
{
    if (!value) return 0;
    const size_t n = strlen(token);
    for (const char *p = value; (p = strstr(p, token)) != NULL; p += n) {
        const char before = p == value ? ' ' : p[-1];
        const char after = p[n];
        const int left = p == value || before == ' ' || before == ',' || before == ':';
        const int right = after == '\0' || after == ' ' || after == ',' || after == ':';
        if (left && right) return 1;
    }
    return 0;
}

static double now_us(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000.0;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(double *sorted, int n, double p)
{
    if (n <= 0) return 0.0;
    int idx = (int)(p * (double)(n - 1) + 0.5);
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

static void print_summary(const char *label, const double *commit, const double *sched,
                          const double *done, int n)
{
    double *a = (double *)malloc(sizeof(double) * (size_t)n);
    double *b = (double *)malloc(sizeof(double) * (size_t)n);
    double *c = (double *)malloc(sizeof(double) * (size_t)n);
    memcpy(a, commit, sizeof(double) * (size_t)n);
    memcpy(b, sched, sizeof(double) * (size_t)n);
    memcpy(c, done, sizeof(double) * (size_t)n);
    qsort(a, (size_t)n, sizeof(double), cmp_double);
    qsort(b, (size_t)n, sizeof(double), cmp_double);
    qsort(c, (size_t)n, sizeof(double), cmp_double);
    printf("{\"helper\":\"surface_commit_bench\",\"label\":\"%s\",\"samples\":%d,"
           "\"commit_p50_us\":%.1f,\"commit_p95_us\":%.1f,"
           "\"scheduled_p50_us\":%.1f,\"scheduled_p95_us\":%.1f,"
           "\"completed_p50_us\":%.1f,\"completed_p95_us\":%.1f}\n",
           label, n, percentile(a, n, 0.50), percentile(a, n, 0.95), percentile(b, n, 0.50),
           percentile(b, n, 0.95), percentile(c, n, 0.50), percentile(c, n, 0.95));
    free(a);
    free(b);
    free(c);
}

static int self_test(void)
{
    double v[5] = {5.0, 1.0, 4.0, 2.0, 3.0};
    qsort(v, 5, sizeof(double), cmp_double);
    const double p50 = percentile(v, 5, 0.50);
    const double p95 = percentile(v, 5, 0.95);
    printf("{\"helper\":\"surface_commit_bench\",\"mode\":\"self-test\","
           "\"compile_ok\":true,\"gpu_submits\":0,\"p50_check\":%.1f,\"p95_check\":%.1f}\n",
           p50, p95);
    if (p50 != 3.0 || p95 != 5.0) {
        fprintf(stderr, "surface_commit_bench: percentile self-test failed\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int samples = 60;
    int json = 1;
    const char *label = "default";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) return self_test();
        if (strcmp(argv[i], "--json") == 0) { json = 1; continue; }
        if (strcmp(argv[i], "--samples") == 0 && i + 1 < argc) { samples = atoi(argv[++i]); continue; }
        if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) { label = argv[++i]; continue; }
        if (strcmp(argv[i], "--help") == 0) {
            printf("usage: surface_commit_bench [--samples N] [--label NAME] [--json]\n"
                   "       surface_commit_bench --self-test\n");
            return 0;
        }
        fprintf(stderr, "surface_commit_bench: unknown argument %s\n", argv[i]);
        return 2;
    }
    if (samples < 5 || samples > 10000) {
        fprintf(stderr, "surface_commit_bench: --samples must be in [5,10000]\n");
        return 2;
    }

    long long before[5], after[5];
    if (!read_counters(before)) {
        fprintf(stderr, "surface_commit_bench: REFUSED - Phx counters unavailable\n");
        return 2;
    }
    for (int i = 0; i < 5; i++) {
        if (before[i] != 0) {
            fprintf(stderr, "surface_commit_bench: REFUSED - %s is %lld; GPU is not clean\n",
                    kCounters[i], before[i]);
            return 2;
        }
    }
    const char *pt = getenv("RADV_PERFTEST");
    const char *ws = getenv("NVMTL_COMPUTE_WAVE_SIZE");
    if (!has_token(pt, "cswave32") || !ws || strcmp(ws, "32") != 0) {
        fprintf(stderr, "surface_commit_bench: REFUSED - Wave32 interlock not satisfied "
                        "(RADV_PERFTEST token + NVMTL_COMPUTE_WAVE_SIZE=32 required)\n");
        return 2;
    }

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "surface_commit_bench: no Metal device\n");
            return 2;
        }
        const int W = 1920, H = 1080;
        NSDictionary *pbAttrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
            (__bridge NSString *)kCVPixelBufferWidthKey : @(W),
            (__bridge NSString *)kCVPixelBufferHeightKey : @(H),
            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        };
        CVPixelBufferRef pixelBuffer = NULL;
        if (CVPixelBufferCreate(kCFAllocatorDefault, W, H, kCVPixelFormatType_32BGRA,
                                (__bridge CFDictionaryRef)pbAttrs, &pixelBuffer) != kCVReturnSuccess ||
            !pixelBuffer) {
            fprintf(stderr, "surface_commit_bench: CVPixelBufferCreate failed\n");
            return 2;
        }
        CVMetalTextureCacheRef cache = NULL;
        if (CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, dev, NULL, &cache) != kCVReturnSuccess) {
            fprintf(stderr, "surface_commit_bench: texture cache create failed\n");
            CVPixelBufferRelease(pixelBuffer);
            return 2;
        }
        CVMetalTextureRef cvTex = NULL;
        if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, pixelBuffer, NULL,
                                                      MTLPixelFormatBGRA8Unorm, W, H, 0, &cvTex) !=
            kCVReturnSuccess || !cvTex) {
            fprintf(stderr, "surface_commit_bench: IOSurface-backed texture create failed\n");
            CFRelease(cache);
            CVPixelBufferRelease(pixelBuffer);
            return 2;
        }
        id<MTLTexture> dst = CVMetalTextureGetTexture(cvTex);

        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        if (!src) {
            fprintf(stderr, "surface_commit_bench: source texture allocation failed\n");
            CFRelease(cvTex); CFRelease(cache); CVPixelBufferRelease(pixelBuffer);
            return 2;
        }
        {
            const size_t row = (size_t)W * 4;
            uint8_t *fill = (uint8_t *)calloc(row * (size_t)H, 1);
            for (size_t i = 0; fill && i < row * (size_t)H; i += 4) {
                fill[i + 0] = (uint8_t)(i & 0xff);
                fill[i + 1] = (uint8_t)((i >> 8) & 0xff);
                fill[i + 2] = 0x40;
                fill[i + 3] = 0xff;
            }
            if (!fill) {
                fprintf(stderr, "surface_commit_bench: fill buffer allocation failed\n");
                return 2;
            }
            [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
                    withBytes:fill bytesPerRow:row];
            free(fill);
        }

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) {
            fprintf(stderr, "surface_commit_bench: command queue creation failed\n");
            return 2;
        }
        double *commitUs = (double *)malloc(sizeof(double) * (size_t)samples);
        double *schedUs = (double *)malloc(sizeof(double) * (size_t)samples);
        double *doneUs = (double *)malloc(sizeof(double) * (size_t)samples);
        const int warmup = 5;
        for (int i = -warmup; i < samples; i++) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:src sourceSlice:0 sourceLevel:0
                      sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                        toTexture:dst destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block double tSched = 0.0, tDone = 0.0;
            [cb addScheduledHandler:^(id<MTLCommandBuffer> _Nonnull b) {
                (void)b;
                tSched = now_us();
            }];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull b) {
                (void)b;
                tDone = now_us();
                dispatch_semaphore_signal(sem);
            }];
            const double t0 = now_us();
            [cb commit];
            const double t1 = now_us();
            const long waitRc = dispatch_semaphore_wait(
                sem, dispatch_time(DISPATCH_TIME_NOW, 5ll * NSEC_PER_SEC));
            if (waitRc != 0) {
                fprintf(stderr, "surface_commit_bench: command buffer %d timed out\n", i);
                return 2;
            }
            if (i >= 0) {
                commitUs[i] = t1 - t0;
                schedUs[i] = tSched > 0 ? tSched - t0 : 0.0;
                doneUs[i] = tDone > 0 ? tDone - t0 : 0.0;
            }
        }
        print_summary(label, commitUs, schedUs, doneUs, samples);
        (void)json;
        free(commitUs);
        free(schedUs);
        free(doneUs);
        CFRelease(cvTex);
        CFRelease(cache);
        CVPixelBufferRelease(pixelBuffer);
    }

    if (!read_counters(after)) {
        fprintf(stderr, "surface_commit_bench: Phx counters unavailable after run\n");
        return 2;
    }
    for (int i = 0; i < 5; i++) {
        if (after[i] != before[i]) {
            fprintf(stderr, "surface_commit_bench: %s changed %lld -> %lld\n", kCounters[i],
                    before[i], after[i]);
            return 3;
        }
    }
    return 0;
}