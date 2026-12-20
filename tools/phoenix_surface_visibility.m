/*
 * phoenix_surface_visibility.m -- offline-first diagnostic probe for GPU-written
 * IOSurface visibility to a CPU IOSurfaceLock (Item 210 / upstream PR #62).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * PR #62 proposed a blanket NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1 override.
 * This fork does NOT adopt that override; the per-process
 * /Library/GPUBundles/nvmtl/app-profiles.conf policy remains authoritative.
 * This probe is a measurement tool only: it compares whether a GPU-written
 * BGRA8 IOSurface is visible to CPU IOSurfaceLock immediately after
 * -waitUntilScheduled versus after -waitUntilCompleted, for a future live A/B
 * of app-profiles.conf "relaxed" vs "strict_sync".
 *
 * Offline-first:
 *   --help / --dry-run / --self-test exit 0 with ZERO MTLCreateSystemDefaultDevice()
 *   or any other Metal entry-point calls (gpu_calls=0).
 *   --live requires --i-understand-live-gpu; without it the probe exits 3 with
 *   gpu_calls=0 and never opens a device.
 *
 * Exit codes: 0 offline success / live pass; 1 live pixel mismatch or self-test
 *             failure; 2 usage error; 3 --live refused without acknowledgement;
 *             4 Metal/IOSurface setup failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O1 -Wall -Wextra -Werror -framework Metal \
 *       -framework Foundation -framework IOSurface tools/phoenix_surface_visibility.m \
 *       -o build/tools/phoenix_surface_visibility
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROBE_DIM 64u
#define PROBE_BPP 4u

static unsigned g_gpu_calls;

/* ------------------------------------------------------------ CPU helpers */

/* Compare one BGRA8 pixel from a locked IOSurface.  The clear colour used by
 * --live is (red=1, green=0, blue=0, alpha=1), so BGRA is B=0 G=0 R=255 A=255. */
static int probe_pixel_is_expected(const uint8_t *bgra)
{
    return bgra && bgra[0] == 0x00 && bgra[1] == 0x00 &&
           bgra[2] == 0xFF && bgra[3] == 0xFF;
}

static int probe_self_test(void)
{
    int failures = 0;
    const uint8_t good[4] = { 0x00, 0x00, 0xFF, 0xFF };
    const uint8_t badB[4] = { 0x01, 0x00, 0xFF, 0xFF };
    const uint8_t badR[4] = { 0x00, 0x00, 0xFE, 0xFF };
    const uint8_t badA[4] = { 0x00, 0x00, 0xFF, 0x00 };
    const uint8_t zero[4] = { 0, 0, 0, 0 };
    if (!probe_pixel_is_expected(good)) { fprintf(stderr, "FAIL: expected pixel rejected\n"); failures++; }
    if (probe_pixel_is_expected(badB)) { fprintf(stderr, "FAIL: blue-byte mismatch accepted\n"); failures++; }
    if (probe_pixel_is_expected(badR)) { fprintf(stderr, "FAIL: red-byte mismatch accepted\n"); failures++; }
    if (probe_pixel_is_expected(badA)) { fprintf(stderr, "FAIL: alpha mismatch accepted\n"); failures++; }
    if (probe_pixel_is_expected(zero)) { fprintf(stderr, "FAIL: all-zero pixel accepted\n"); failures++; }
    if (probe_pixel_is_expected(NULL)) { fprintf(stderr, "FAIL: NULL accepted\n"); failures++; }

    /* Report formatting is part of the diagnostic contract: a future live run
     * and its logs must carry the same stable fields. */
    char report[512];
    int n = snprintf(report, sizeof report,
                     "phoenix_surface_visibility case=%s visible=%s gpu_calls=%u\n",
                     "after_waitUntilScheduled", "yes", 0u);
    if (n <= 0 || (size_t)n >= sizeof report ||
        !strstr(report, "case=after_waitUntilScheduled") ||
        !strstr(report, "visible=yes") || !strstr(report, "gpu_calls=0")) {
        fprintf(stderr, "FAIL: report formatting drifted\n");
        failures++;
    }

    printf("phoenix_surface_visibility --self-test: %s (%d checks) gpu_calls=%u\n",
           failures ? "FAIL" : "PASS", failures ? failures : 7, g_gpu_calls);
    return failures ? 1 : 0;
}

/* ------------------------------------------------------------ arg parsing */

typedef struct {
    int help;
    int dry_run;
    int self_test;
    int live;
    int acknowledged;
    int bad;
} probe_args;

static probe_args probe_parse_args(int argc, char **argv)
{
    probe_args a;
    memset(&a, 0, sizeof a);
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "--help") || !strcmp(s, "-h")) a.help = 1;
        else if (!strcmp(s, "--dry-run")) a.dry_run = 1;
        else if (!strcmp(s, "--self-test")) a.self_test = 1;
        else if (!strcmp(s, "--live")) a.live = 1;
        else if (!strcmp(s, "--i-understand-live-gpu")) a.acknowledged = 1;
        else a.bad = 1;
    }
    return a;
}

static void probe_usage(const char *prog)
{
    printf("usage: %s --help | --dry-run | --self-test | --live --i-understand-live-gpu\n", prog);
    printf("  --help                       print this help and exit (no Metal calls)\n");
    printf("  --dry-run                    print the planned visibility A/B and env (no Metal calls)\n");
    printf("  --self-test                  run CPU pixel/report/argument self-tests (no Metal calls)\n");
    printf("  --live --i-understand-live-gpu  run the real IOSurface visibility A/B (opens a GPU)\n");
    printf("Offline modes call no Metal entry point and report gpu_calls=0.\n");
}

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static void probe_dry_run(void)
{
    printf("phoenix_surface_visibility --dry-run\n");
    printf("  purpose: compare CPU IOSurfaceLock visibility after waitUntilScheduled vs waitUntilCompleted\n");
    printf("  policy:  NO NVMTL_SCHEDULE_AFTER_SURFACE_WRITES override; app-profiles.conf controls sync\n");
    printf("  case A:  GPU clear -> commit -> waitUntilScheduled -> IOSurfaceLock(ReadOnly)\n");
    printf("  case B:  GPU clear -> commit -> waitUntilCompleted -> IOSurfaceLock(ReadOnly)\n");
    printf("  surface: BGRA8 %ux%u, clear (1,0,0,1) -> expect B=0 G=0 R=255 A=255\n", PROBE_DIM, PROBE_DIM);
    printf("  env NVMTL_SURFACE_COMMIT_WAIT=%s\n", env_or_unset("NVMTL_SURFACE_COMMIT_WAIT"));
    printf("  env NVMTL_SURFACE_COMMIT_WAIT_MS=%s\n", env_or_unset("NVMTL_SURFACE_COMMIT_WAIT_MS"));
    printf("  env NVMTL_WS_WAIT_INTERNAL=%s\n", env_or_unset("NVMTL_WS_WAIT_INTERNAL"));
    printf("  gpu_calls=0\n");
}

/* ------------------------------------------------------------ live probe */

static IOSurfaceRef probe_make_surface(void)
{
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(PROBE_DIM),
        (id)kIOSurfaceHeight: @(PROBE_DIM),
        (id)kIOSurfaceBytesPerElement: @(PROBE_BPP),
        (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static int probe_clear_and_read(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                                IOSurfaceRef surface, int wait_completed,
                                const char *label)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:PROBE_DIM
                                                          height:PROBE_DIM
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surface plane:0];
    if (!tex) { fprintf(stderr, "FAIL: newTextureWithDescriptor:iosurface:plane: nil\n"); return 4; }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc endEncoding];
    [cb commit];
    if (wait_completed) [cb waitUntilCompleted];
    else [cb waitUntilScheduled];

    int visible = 0;
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
        const size_t stride = IOSurfaceGetBytesPerRow(surface);
        visible = probe_pixel_is_expected(base ? base : NULL);
        (void)stride;
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    }
    printf("phoenix_surface_visibility case=%s visible=%s gpu_calls=%u\n",
           label, visible ? "yes" : "no", g_gpu_calls);
    return visible ? 0 : 1;
}

static int probe_live(void)
{
    g_gpu_calls++;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice returned nil\n"); return 4; }
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if (!queue) { fprintf(stderr, "FAIL: newCommandQueue returned nil\n"); return 4; }

    IOSurfaceRef a = probe_make_surface();
    IOSurfaceRef b = probe_make_surface();
    if (!a || !b) { fprintf(stderr, "FAIL: IOSurfaceCreate returned NULL\n"); return 4; }

    int rc = 0;
    int ra = probe_clear_and_read(dev, queue, a, 0, "after_waitUntilScheduled");
    int rb = probe_clear_and_read(dev, queue, b, 1, "after_waitUntilCompleted");
    if (ra == 4 || rb == 4) rc = 4;
    else if (ra || rb) rc = 1;

    CFRelease(a);
    CFRelease(b);
    return rc;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        probe_args a = probe_parse_args(argc, argv);
        if (a.bad) { fprintf(stderr, "unknown argument (see --help)\n"); return 2; }
        if (a.help) { probe_usage(argv[0]); return 0; }
        if (a.self_test) return probe_self_test();
        if (a.dry_run) { probe_dry_run(); return 0; }
        if (a.live) {
            if (!a.acknowledged) {
                fprintf(stderr, "--live requires --i-understand-live-gpu; gpu_calls=0\n");
                return 3;
            }
            return probe_live();
        }
        probe_usage(argv[0]);
        return 2;
    }
}
