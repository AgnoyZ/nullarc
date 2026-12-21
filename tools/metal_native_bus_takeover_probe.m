/*
 * metal_native_bus_takeover_probe.m - Wave 10 / W10-NM2 (Item 232) Unified
 * Native Bus TAKEOVER Blit/Sync Closure Probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Offline-first probe for the unified-native-bus TAKEOVER contract:
 *   - --dry-run / --self-test / --validate-source are pure CPU (gpu_calls=0): env parsing,
 *     default-RADV vs shadow-only vs TAKEOVER expectations, Blit+Sync scenario contracts.
 *   - --live --i-understand-live-gpu exercises real Metal MTLBlitCommandEncoder operations
 *     (fillBuffer, copyFromBuffer:toBuffer:, copyFromBuffer:toTexture:,
 *      copyFromTexture:toBuffer:, copyFromTexture:toTexture:, synchronizeResource:),
 *     MTLEvent/MTLFence, and CPU readback bit-exact checks. It is never run by offline CI.
 *
 * Exit codes: 0 pass/offline; 1 self-test/readback mismatch; 2 usage; 3 --live refused
 * without --i-understand-live-gpu; 4 Metal setup/runtime failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_native_bus_takeover_probe.m -o build/tools/metal_native_bus_takeover_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROBE_BUF_BYTES   8192u
#define PROBE_TEX_DIM     16u
#define PROBE_TEX_ROW     256u
#define PROBE_TEX_SLICE   (PROBE_TEX_ROW * PROBE_TEX_DIM)
#define PROBE_TEX_PIX_ROW (PROBE_TEX_DIM * 4u)
#define PROBE_PATTERN_BASE 0x11u

typedef enum {
    PROBE_MODE_DEFAULT_RADV = 0,
    PROBE_MODE_NATIVE_SHADOW_ONLY = 1,
    PROBE_MODE_NATIVE_TAKEOVER = 2
} probe_takeover_mode;

typedef enum {
    PROBE_EXPECT_RADV = 0,
    PROBE_EXPECT_RADV_SHADOW_DISCARDED,
    PROBE_EXPECT_RADV_NO_VMIDB,
    PROBE_EXPECT_RADV_MIXED_UNSUPPORTED,
    PROBE_EXPECT_FAIL_CLOSED_REJECT,
    PROBE_EXPECT_NATIVE_BUS_TAKEOVER
} probe_expectation;

/* Required live-path selectors; --validate-source checks this contract string offline. */
static NSString *const kProbeApiContract =
    @"fillBuffer:range:value: copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size: "
     "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:"
     "destinationSlice:destinationLevel:destinationOrigin: "
     "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:"
     "destinationBytesPerRow:destinationBytesPerImage: "
     "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:"
     "destinationLevel:destinationOrigin: copyFromTexture:toTexture: synchronizeResource: "
     "updateFence: waitForFence: encodeSignalEvent:value: encodeWaitForEvent:value: "
     "MTLEvent MTLFence newFence newEvent newTextureWithDescriptor:offset:bytesPerRow: "
     "MTLCreateSystemDefaultDevice";

@protocol NVProbeBufferTexture <NSObject>
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow;
@end

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int env_exact_one(const char *v)
{
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

static probe_takeover_mode probe_parse_mode(const char *backend, const char *takeover)
{
    if (!backend || !backend[0]) return PROBE_MODE_DEFAULT_RADV;
    const int native = (strcasecmp(backend, "native") == 0) || (strcmp(backend, "1") == 0);
    if (!native) return PROBE_MODE_DEFAULT_RADV;
    if (env_exact_one(takeover)) return PROBE_MODE_NATIVE_TAKEOVER;
    return PROBE_MODE_NATIVE_SHADOW_ONLY;
}

static const char *probe_mode_name(probe_takeover_mode m)
{
    switch (m) {
    case PROBE_MODE_NATIVE_TAKEOVER:    return "native_takeover";
    case PROBE_MODE_NATIVE_SHADOW_ONLY: return "native_shadow_only";
    case PROBE_MODE_DEFAULT_RADV:
    default:                            return "default_radv";
    }
}

static probe_expectation probe_takeover_expectation(probe_takeover_mode mode, int native_vmidb,
                                                    int mixed_unsupported, int strict)
{
    if (mode == PROBE_MODE_DEFAULT_RADV) return PROBE_EXPECT_RADV;
    if (mode == PROBE_MODE_NATIVE_SHADOW_ONLY) return PROBE_EXPECT_RADV_SHADOW_DISCARDED;
    if (!native_vmidb) return PROBE_EXPECT_RADV_NO_VMIDB;
    if (mixed_unsupported) return strict ? PROBE_EXPECT_FAIL_CLOSED_REJECT : PROBE_EXPECT_RADV_MIXED_UNSUPPORTED;
    return PROBE_EXPECT_NATIVE_BUS_TAKEOVER;
}

static const char *probe_expectation_name(probe_expectation e)
{
    switch (e) {
    case PROBE_EXPECT_RADV_SHADOW_DISCARDED:    return "radv_shadow_discarded";
    case PROBE_EXPECT_RADV_NO_VMIDB:            return "radv_no_vmidb";
    case PROBE_EXPECT_RADV_MIXED_UNSUPPORTED:   return "radv_mixed_unsupported";
    case PROBE_EXPECT_FAIL_CLOSED_REJECT:       return "fail_closed_reject";
    case PROBE_EXPECT_NATIVE_BUS_TAKEOVER:      return "native_bus_takeover";
    case PROBE_EXPECT_RADV:
    default:                                    return "radv";
    }
}

static int probe_native_vmidb_hint_values(const char *backend, const char *takeover,
                                          const char *compute, const char *blit, const char *render)
{
    if (probe_parse_mode(backend, takeover) == PROBE_MODE_NATIVE_TAKEOVER) return 1;
    if (compute && strcasecmp(compute, "native") == 0) return 1;
    if (blit && strcasecmp(blit, "native") == 0) return 1;
    if (render && strcasecmp(render, "native") == 0) return 1;
    return 0;
}

static int probe_native_vmidb_hint(void)
{
    return probe_native_vmidb_hint_values(getenv("NVMTL_BACKEND"),
                                          getenv("NVMTL_NATIVE_BUS_TAKEOVER"),
                                          getenv("NVMTL_COMPUTE_BACKEND"),
                                          getenv("NVMTL_BLIT_BACKEND"),
                                          getenv("NVMTL_RENDER_BACKEND"));
}

static void probe_pattern_fill(uint8_t *p, size_t n, uint8_t base)
{
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(base + (uint8_t)((i * 7u) & 0x7Fu));
}

static int probe_pattern_verify(const uint8_t *p, size_t n, uint8_t base)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (uint8_t)(base + (uint8_t)((i * 7u) & 0x7Fu))) return 0;
    return 1;
}

static void probe_expected_texture(const uint8_t *src, uint8_t *tex)
{
    for (uint32_t y = 0; y < PROBE_TEX_DIM; y++)
        memcpy(tex + (size_t)y * PROBE_TEX_PIX_ROW, src + (size_t)y * PROBE_TEX_ROW, PROBE_TEX_PIX_ROW);
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run          print the planned Blit+Sync TAKEOVER probe and env, call no Metal API\n");
    printf("  --self-test        run CPU reference/environment self-tests, call no Metal API\n");
    printf("  --validate-source  validate the embedded live-path API contract, call no Metal API\n");
    printf("  --live             run the real MTLBlitCommandEncoder/MTLEvent/MTLFence probe\n");
    printf("  --i-understand-live-gpu  explicit acknowledgement required by --live\n");
    printf("  --help             show this help\n");
}

static void print_env_summary(void)
{
    const probe_takeover_mode mode = probe_parse_mode(getenv("NVMTL_BACKEND"), getenv("NVMTL_NATIVE_BUS_TAKEOVER"));
    printf("env: NVMTL_BACKEND=%s NVMTL_NATIVE_BUS_TAKEOVER=%s NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED=%s "
           "NVMTL_NATIVE_BUS_PRESENT=%s NVMTL_COMPUTE_BACKEND=%s takeover_mode=%s\n",
           env_or_unset("NVMTL_BACKEND"), env_or_unset("NVMTL_NATIVE_BUS_TAKEOVER"),
           env_or_unset("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED"), env_or_unset("NVMTL_NATIVE_BUS_PRESENT"),
           env_or_unset("NVMTL_COMPUTE_BACKEND"), probe_mode_name(mode));
}

static void print_dry_run(void)
{
    const probe_takeover_mode mode = probe_parse_mode(getenv("NVMTL_BACKEND"), getenv("NVMTL_NATIVE_BUS_TAKEOVER"));
    const int strict = env_exact_one(getenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED"));
    const int vmidb = probe_native_vmidb_hint();
    printf("metal_native_bus_takeover_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: scene=blit_sync_takeover buffer_bytes=%u texture=%ux%u tex_row_pitch=%u "
           "formats=RGBA8Unorm,BGRA8Unorm exact_required=1\n",
           PROBE_BUF_BYTES, PROBE_TEX_DIM, PROBE_TEX_DIM, PROBE_TEX_ROW);
    printf("plan: blit_ops=fillBuffer,copyFromBuffer:toBuffer:,copyFromBuffer:toTexture:,"
           "copyFromTexture:toBuffer:,copyFromTexture:toTexture:,synchronizeResource:\n");
    printf("plan: sync_ops=MTLEvent_signal_wait,MTLFence_update_wait\n");
    printf("plan: takeover_contract default_radv=%s native_shadow_only=%s native_takeover=%s "
           "no_vmidb=%s mixed_unsupported=%s strict_mixed=%s\n",
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_DEFAULT_RADV, vmidb, 0, strict)),
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_NATIVE_SHADOW_ONLY, vmidb, 0, strict)),
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_NATIVE_TAKEOVER, vmidb, 0, strict)),
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_NATIVE_TAKEOVER, 0, 0, strict)),
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_NATIVE_TAKEOVER, 1, 1, strict)),
           probe_expectation_name(probe_takeover_expectation(PROBE_MODE_NATIVE_TAKEOVER, 1, 1, 1)));
    printf("plan: control_env=unset optin_env=NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1 "
           "vmidb_env=automatic_under_takeover (or NVMTL_COMPUTE_BACKEND=native)\n");
    printf("plan: native_vmidb_hint=%d current_expectation=%s\n", vmidb,
           probe_expectation_name(probe_takeover_expectation(mode, vmidb, 0, strict)));
}

static int run_self_test(void)
{
    int checks = 0, passed = 0;
    uint8_t *a = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *b = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *tex = (uint8_t *)calloc(1u, PROBE_TEX_SLICE);
    if (!a || !b || !tex) {
        free(a); free(b); free(tex);
        printf("metal_native_bus_takeover_probe: MODE=self-test gpu_calls=0 state=fail error=nomem\n");
        return 1;
    }
    probe_pattern_fill(a, PROBE_BUF_BYTES, PROBE_PATTERN_BASE);
    memcpy(b, a, PROBE_BUF_BYTES);
    checks++; if (probe_pattern_verify(b, PROBE_BUF_BYTES, PROBE_PATTERN_BASE)) passed++;
    b[31] ^= 0xFFu;
    checks++; if (!probe_pattern_verify(b, PROBE_BUF_BYTES, PROBE_PATTERN_BASE)) passed++;
    probe_expected_texture(a, tex);
    checks++;
    if (memcmp(tex, a, PROBE_TEX_PIX_ROW) == 0 &&
        memcmp(tex + PROBE_TEX_PIX_ROW, a + PROBE_TEX_ROW, PROBE_TEX_PIX_ROW) == 0) passed++;

    const struct { const char *backend, *takeover; probe_takeover_mode want; } mode_cases[] = {
        { NULL, NULL, PROBE_MODE_DEFAULT_RADV },
        { "", "1", PROBE_MODE_DEFAULT_RADV },
        { "radv", "1", PROBE_MODE_DEFAULT_RADV },
        { "native", NULL, PROBE_MODE_NATIVE_SHADOW_ONLY },
        { "native", "0", PROBE_MODE_NATIVE_SHADOW_ONLY },
        { "native", "yes", PROBE_MODE_NATIVE_SHADOW_ONLY },
        { "Native", "1", PROBE_MODE_NATIVE_TAKEOVER },
        { "1", "1", PROBE_MODE_NATIVE_TAKEOVER },
    };
    for (size_t i = 0; i < sizeof(mode_cases) / sizeof(mode_cases[0]); i++) {
        checks++;
        if (probe_parse_mode(mode_cases[i].backend, mode_cases[i].takeover) == mode_cases[i].want) passed++;
    }

    const struct { probe_takeover_mode mode; int vmidb, mixed, strict; probe_expectation want; } exp_cases[] = {
        { PROBE_MODE_DEFAULT_RADV, 0, 0, 0, PROBE_EXPECT_RADV },
        { PROBE_MODE_DEFAULT_RADV, 1, 0, 0, PROBE_EXPECT_RADV },
        { PROBE_MODE_NATIVE_SHADOW_ONLY, 1, 0, 0, PROBE_EXPECT_RADV_SHADOW_DISCARDED },
        { PROBE_MODE_NATIVE_TAKEOVER, 0, 0, 0, PROBE_EXPECT_RADV_NO_VMIDB },
        { PROBE_MODE_NATIVE_TAKEOVER, 1, 0, 0, PROBE_EXPECT_NATIVE_BUS_TAKEOVER },
        { PROBE_MODE_NATIVE_TAKEOVER, 1, 1, 0, PROBE_EXPECT_RADV_MIXED_UNSUPPORTED },
        { PROBE_MODE_NATIVE_TAKEOVER, 1, 1, 1, PROBE_EXPECT_FAIL_CLOSED_REJECT },
    };
    for (size_t i = 0; i < sizeof(exp_cases) / sizeof(exp_cases[0]); i++) {
        checks++;
        if (probe_takeover_expectation(exp_cases[i].mode, exp_cases[i].vmidb, exp_cases[i].mixed,
                                       exp_cases[i].strict) == exp_cases[i].want) passed++;
    }
    checks++;
    if (env_exact_one("1") && !env_exact_one("0") && !env_exact_one("yes") && !env_exact_one("") &&
        !env_exact_one(NULL)) passed++;
    checks++;
    if (probe_native_vmidb_hint_values("native", "1", NULL, NULL, NULL) == 1 &&
        probe_native_vmidb_hint_values("native", NULL, NULL, NULL, NULL) == 0 &&
        probe_native_vmidb_hint_values("radv", "1", NULL, NULL, NULL) == 0 &&
        probe_native_vmidb_hint_values(NULL, NULL, "native", NULL, NULL) == 1) passed++;

    free(a); free(b); free(tex);
    printf("metal_native_bus_takeover_probe: MODE=self-test gpu_calls=0 state=%s checks=%d passed=%d\n",
           passed == checks ? "ok" : "fail", checks, passed);
    return passed == checks ? 0 : 1;
}

static int run_validate_source(void)
{
    const char *required[] = {
        "fillBuffer:range:value:", "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:",
        "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:",
        "copyFromTexture:toTexture:", "synchronizeResource:", "updateFence:", "waitForFence:",
        "encodeSignalEvent:value:", "encodeWaitForEvent:value:", "MTLEvent", "MTLFence",
        "newTextureWithDescriptor:offset:bytesPerRow:", "MTLCreateSystemDefaultDevice"
    };
    int missing = 0;
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if ([kProbeApiContract rangeOfString:[NSString stringWithUTF8String:required[i]]].location == NSNotFound) {
            printf("metal_native_bus_takeover_probe: MODE=validate-source gpu_calls=0 state=fail missing=%s\n",
                   required[i]);
            missing++;
        }
    }
    if (missing) return 1;
    printf("metal_native_bus_takeover_probe: MODE=validate-source gpu_calls=0 state=ok tokens=%zu\n",
           sizeof(required) / sizeof(required[0]));
    return 0;
}

static id<MTLTexture> probe_buffer_texture(id<MTLBuffer> buf, MTLPixelFormat fmt)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:PROBE_TEX_DIM
                                                                                 height:PROBE_TEX_DIM
                                                                              mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    d.storageMode = MTLStorageModeShared;
    if (![buf respondsToSelector:@selector(newTextureWithDescriptor:offset:bytesPerRow:)]) return nil;
    return [(id<NVProbeBufferTexture>)buf newTextureWithDescriptor:d offset:0 bytesPerRow:PROBE_TEX_ROW];
}

static int live_main(void)
{
    printf("metal_native_bus_takeover_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();
    const probe_takeover_mode mode = probe_parse_mode(getenv("NVMTL_BACKEND"), getenv("NVMTL_NATIVE_BUS_TAKEOVER"));
    const int expect_native = (mode == PROBE_MODE_NATIVE_TAKEOVER && probe_native_vmidb_hint());

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_bus_takeover_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_bus_takeover_probe: FAIL error=no_command_queue\n");
        return 4;
    }
    id<MTLBuffer> src = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> tex_src = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> tex_dst = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> tex_two = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> readback = [device newBufferWithLength:PROBE_BUF_BYTES options:MTLResourceStorageModeShared];
    if (!src || !dst || !tex_src || !tex_dst || !tex_two || !readback) {
        printf("metal_native_bus_takeover_probe: FAIL error=buffer_alloc\n");
        return 4;
    }
    probe_pattern_fill((uint8_t *)src.contents, PROBE_BUF_BYTES, PROBE_PATTERN_BASE);
    memcpy(tex_src.contents, src.contents, PROBE_BUF_BYTES);
    memset(dst.contents, 0, PROBE_BUF_BYTES);
    memset(tex_dst.contents, 0, PROBE_BUF_BYTES);
    memset(tex_two.contents, 0, PROBE_BUF_BYTES);
    memset(readback.contents, 0, PROBE_BUF_BYTES);

    id<MTLTexture> t0 = probe_buffer_texture(tex_src, MTLPixelFormatRGBA8Unorm);
    id<MTLTexture> t1 = probe_buffer_texture(tex_dst, MTLPixelFormatRGBA8Unorm);
    id<MTLTexture> t2 = probe_buffer_texture(tex_two, MTLPixelFormatRGBA8Unorm);
    if (!t0 || !t1 || !t2) {
        printf("metal_native_bus_takeover_probe: FAIL error=buffer_texture_unavailable "
               "(NVMTL buffer-backed newTextureWithDescriptor:offset:bytesPerRow:)\n");
        return 4;
    }
    id<MTLFence> fence = [device newFence];
    id<MTLEvent> event = [device newEvent];
    if (!fence || !event) {
        printf("metal_native_bus_takeover_probe: FAIL error=fence_event_alloc\n");
        return 4;
    }

    __block int encode_error = 0;
    MTLCommandBufferHandler fail_handler = ^(id<MTLCommandBuffer> cb) {
        if (cb.status != MTLCommandBufferStatusCompleted) encode_error = 1;
    };

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("metal_native_bus_takeover_probe: FAIL error=no_command_buffer\n"); return 4; }
    [cb addCompletedHandler:fail_handler];
    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
    if (!enc) { printf("metal_native_bus_takeover_probe: FAIL error=no_blit_encoder\n"); return 4; }
    [enc fillBuffer:dst range:NSMakeRange(0, PROBE_BUF_BYTES) value:0xA5];
    [enc copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:PROBE_BUF_BYTES];
    [enc copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:PROBE_TEX_ROW
     sourceBytesPerImage:PROBE_TEX_SLICE
                                       sourceSize:MTLSizeMake(PROBE_TEX_DIM, PROBE_TEX_DIM, 1)
                                        toTexture:t1 destinationSlice:0 destinationLevel:0
                               destinationOrigin:MTLOriginMake(0, 0, 0)];
    [enc copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(PROBE_TEX_DIM, PROBE_TEX_DIM, 1) toBuffer:readback
       destinationOffset:0 destinationBytesPerRow:PROBE_TEX_ROW destinationBytesPerImage:PROBE_TEX_SLICE];
    [enc copyFromTexture:t1 toTexture:t2];
    [enc synchronizeResource:dst];
    [enc synchronizeResource:t1];
    [enc updateFence:fence];
    [enc waitForFence:fence];
    [enc endEncoding];
    [cb encodeSignalEvent:event value:1];
    [cb commit];
    [cb waitUntilCompleted];

    id<MTLCommandBuffer> cb2 = [queue commandBuffer];
    if (!cb2) { printf("metal_native_bus_takeover_probe: FAIL error=no_command_buffer_2\n"); return 4; }
    [cb2 addCompletedHandler:fail_handler];
    [cb2 encodeWaitForEvent:event value:1];
    id<MTLBlitCommandEncoder> enc2 = [cb2 blitCommandEncoder];
    if (!enc2) { printf("metal_native_bus_takeover_probe: FAIL error=no_blit_encoder_2\n"); return 4; }
    [enc2 synchronizeResource:t2];
    [enc2 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];

    if (cb.status != MTLCommandBufferStatusCompleted || cb2.status != MTLCommandBufferStatusCompleted || encode_error) {
        printf("metal_native_bus_takeover_probe: FAIL error=command_buffer_status cb1=%ld cb2=%ld detail=%s\n",
               (long)cb.status, (long)cb2.status,
               cb.error ? cb.error.localizedDescription.UTF8String :
               cb2.error ? cb2.error.localizedDescription.UTF8String : "none");
        return 4;
    }

    uint8_t *expected_tex = (uint8_t *)calloc(1u, PROBE_TEX_SLICE);
    uint8_t *read_tex = (uint8_t *)calloc(1u, PROBE_TEX_SLICE);
    uint8_t *read_two = (uint8_t *)calloc(1u, PROBE_TEX_SLICE);
    if (!expected_tex || !read_tex || !read_two) {
        free(expected_tex); free(read_tex); free(read_two);
        printf("metal_native_bus_takeover_probe: FAIL error=nomem\n");
        return 4;
    }
    probe_expected_texture((const uint8_t *)src.contents, expected_tex);
    [t1 getBytes:read_tex bytesPerRow:PROBE_TEX_PIX_ROW
      fromRegion:MTLRegionMake2D(0, 0, PROBE_TEX_DIM, PROBE_TEX_DIM) mipmapLevel:0];
    [t2 getBytes:read_two bytesPerRow:PROBE_TEX_PIX_ROW
      fromRegion:MTLRegionMake2D(0, 0, PROBE_TEX_DIM, PROBE_TEX_DIM) mipmapLevel:0];

    const int dst_ok = probe_pattern_verify((const uint8_t *)dst.contents, PROBE_BUF_BYTES, PROBE_PATTERN_BASE);
    int tex_ok = 1, two_ok = 1, rb_ok = 1;
    for (uint32_t y = 0; y < PROBE_TEX_DIM; y++) {
        if (memcmp(read_tex + (size_t)y * PROBE_TEX_PIX_ROW,
                   expected_tex + (size_t)y * PROBE_TEX_PIX_ROW, PROBE_TEX_PIX_ROW) != 0) tex_ok = 0;
        if (memcmp(read_two + (size_t)y * PROBE_TEX_PIX_ROW,
                   expected_tex + (size_t)y * PROBE_TEX_PIX_ROW, PROBE_TEX_PIX_ROW) != 0) two_ok = 0;
        if (memcmp((const uint8_t *)readback.contents + (size_t)y * PROBE_TEX_ROW,
                   expected_tex + (size_t)y * PROBE_TEX_PIX_ROW, PROBE_TEX_PIX_ROW) != 0) rb_ok = 0;
    }
    free(expected_tex); free(read_tex); free(read_two);

    const int pass = dst_ok && tex_ok && two_ok && rb_ok;
    printf("metal_native_bus_takeover_probe: MODE=live scene=blit_sync_takeover takeover_mode=%s "
           "expected_contract=%s dst_ok=%d tex_ok=%d tex2_ok=%d readback_ok=%d "
           "blit_ops=6 sync_ops=2 gpu_calls=1 state=%s\n",
           probe_mode_name(mode), expect_native ? "native_bus_takeover" : "radv_fallback",
           dst_ok, tex_ok, two_ok, rb_ok, pass ? "ok" : "fail");
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) want_help = 1;
        else if (strcmp(argv[i], "--dry-run") == 0) want_dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) want_self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) want_validate = 1;
        else if (strcmp(argv[i], "--live") == 0) want_live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack_live = 1;
        else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }
    if (want_help) { print_usage(argv[0]); return 0; }
    const int mode_count = want_dry + want_self + want_validate + want_live;
    if (mode_count != 1) { print_usage(argv[0]); return 2; }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_dry) { print_dry_run(); return 0; }
    if (want_self) return run_self_test();
    if (want_validate) return run_validate_source();
    if (!ack_live) {
        printf("metal_native_bus_takeover_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }
    @autoreleasepool { return live_main(); }
}
