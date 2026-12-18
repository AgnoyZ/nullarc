/*
 * native_blit_metal_e2e.m - Native Compute P3B: real Metal API end-to-end blit harness.
 *
 * Exercises MTLBlitCommandEncoder across all 5 native-wired operations plus chained Blit <-> Compute
 * coherency and fail-closed fallback cases:
 *   1. Buffer -> Buffer copy (full, offset/unaligned, multi-chunk > 32736 B, disjoint same-buffer copy)
 *   2. fillBuffer:range:value: (4-byte aligned multi-chunk 0x00, 0xA5, 0xFF)
 *   3. Buffer -> 2D linear Texture (buffer-backed MTLTexture, full + sub-rect)
 *   4. 2D linear Texture -> Buffer (buffer-backed MTLTexture, full + sub-rect readback)
 *   5. 2D linear Texture -> 2D linear Texture (buffer-backed MTLTexture, matching format + sub-rect)
 *   6. Blit -> Compute -> Blit chained coherency (fill/copy -> add_const_u32 compute -> copy readback)
 *   7. Fail-closed fallback sanity: unaligned fillBuffer (offset/length), optimal-tiled 2D texture blit
 *      (both must execute cleanly via RADV with bit-exact results and increment fallback counters).
 *
 * Offline build only via Makefile; do NOT run against a live GPU without explicit owner approval and
 * the Wave32 compute interlock environment (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing
 * `cswave32`). Never installs, signs, or modifies any system bundle/kext/AuxKC/EFI/nvrm610.conf.
 *
 * Exit codes:
 *   0 PASS
 *   2 usage / env interlock missing
 *   3 device / fault snapshot error
 *   4 queue / library / pipeline error
 *   5 allocation error
 *   6 command buffer execution error
 *   7 bit-exact verification mismatch
 *   8 fault counter or WindowServer PID drift
 *   9 native blit telemetry proof missing (when --require-native is set)
 *
 * Build:
 *   make native-blit-metal-e2e-build
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#include "nvmtl_pm4_gfx11_blit.h"
#include "nvmtl_compute_backend.h"

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
static const int kFaultCount = (int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]);

static NSString *const kAddConstMSL =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void add_const_u32(device const uint *src [[buffer(0)]],\n"
     "                          device uint *dst       [[buffer(1)]],\n"
     "                          uint gid               [[thread_position_in_grid]]) {\n"
     "    dst[gid] = src[gid] + 0x11223344u;\n"
     "}\n";

typedef struct {
    int      valid;
    uint64_t vals[5];
    int      ws_pid;
} FaultSnapshot;

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    size_t sz = sizeof(*out);
    uint64_t v = 0;
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return -1;
    *out = v;
    return 0;
}

static FaultSnapshot take_snapshot(void)
{
    FaultSnapshot s;
    memset(&s, 0, sizeof s);
    s.valid = 1;
    for (int i = 0; i < kFaultCount; i++) {
        if (read_sysctl_u64(kFaultSysctls[i], &s.vals[i]) != 0) {
            s.valid = 0;
            break;
        }
    }
    return s;
}

static int check_no_drift(const FaultSnapshot *before, const char *stage)
{
    if (!before->valid) return 0;
    FaultSnapshot after = take_snapshot();
    if (!after.valid) {
        fprintf(stderr, "ERROR [%s]: failed to re-read debug.phx* fault counters\n", stage);
        return -1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.vals[i] != before->vals[i]) {
            fprintf(stderr, "ERROR [%s]: %s drifted %llu -> %llu\n",
                    stage, kFaultSysctls[i],
                    (unsigned long long)before->vals[i],
                    (unsigned long long)after.vals[i]);
            return -1;
        }
    }
    return 0;
}

static int check_cb(id<MTLCommandBuffer> cb, const char *name)
{
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        fprintf(stderr, "ERROR [%s]: CB status=%ld error=%s\n",
                name, (long)cb.status,
                cb.error ? cb.error.localizedDescription.UTF8String : "none");
        return -1;
    }
    return 0;
}

static int verify_bytes(const uint8_t *got, const uint8_t *exp, size_t n, const char *label)
{
    for (size_t i = 0; i < n; i++) {
        if (got[i] != exp[i]) {
            fprintf(stderr, "MISMATCH [%s]: byte %zu got 0x%02X expected 0x%02X\n",
                    label, i, got[i], exp[i]);
            return -1;
        }
    }
    return 0;
}

static int check_wave32_interlock(void)
{
    const char *ws = getenv("NVMTL_COMPUTE_WAVE_SIZE");
    const char *rp = getenv("RADV_PERFTEST");
    if (!ws || strcmp(ws, "32") != 0) {
        fprintf(stderr, "ERROR: NVMTL_COMPUTE_WAVE_SIZE=32 is required (Wave32 interlock)\n");
        return -1;
    }
    if (!rp || strstr(rp, "cswave32") == NULL) {
        fprintf(stderr, "ERROR: RADV_PERFTEST containing cswave32 is required (Wave32 interlock)\n");
        return -1;
    }
    return 0;
}

typedef void (*blit_stats_fn)(NVMTLNativeBlitStats *);
typedef void (*compute_stats_fn)(NVMTLNativeComputeStats *);

static int query_blit_stats(NVMTLNativeBlitStats *out)
{
    blit_stats_fn fn = (blit_stats_fn)dlsym(RTLD_DEFAULT, "nvmtl_vk_native_blit_stats");
    if (!fn) return 0;
    fn(out);
    return 1;
}

static int query_compute_stats(NVMTLNativeComputeStats *out)
{
    compute_stats_fn fn = (compute_stats_fn)dlsym(RTLD_DEFAULT, "nvmtl_vk_native_compute_stats");
    if (!fn) return 0;
    fn(out);
    return 1;
}

static void print_blit_stats(const NVMTLNativeBlitStats *st, const char *tag)
{
    printf("blit_stats[%s]: ok=%llu fallback=%llu cbs=%llu bytes=%llu "
           "(copy_buf=%llu fill_buf=%llu b2t=%llu t2b=%llu t2t=%llu)\n",
           tag,
           (unsigned long long)st->blits_native_ok,
           (unsigned long long)st->blits_native_fallback,
           (unsigned long long)st->blits_native_cb_submitted,
           (unsigned long long)st->blits_native_bytes,
           (unsigned long long)st->blits_native_copy_buf,
           (unsigned long long)st->blits_native_fill_buf,
           (unsigned long long)st->blits_native_buf_to_tex,
           (unsigned long long)st->blits_native_tex_to_buf,
           (unsigned long long)st->blits_native_tex_to_tex);
    for (int i = 1; i < (int)NVMTL_BLIT_FB_REASON_COUNT; i++) {
        if (st->blits_native_fallback_reasons[i] > 0) {
            printf("  fallback_reason[%d] = %llu\n",
                   i, (unsigned long long)st->blits_native_fallback_reasons[i]);
        }
    }
}

static id<MTLTexture> make_linear_rgba8(id<MTLDevice> dev, NSUInteger w, NSUInteger h,
                                        NSUInteger *out_bpr, id<MTLBuffer> *out_backing)
{
    NSUInteger bpr = ((w * 4u) + 255u) & ~(NSUInteger)255u;
    NSUInteger bytes = bpr * h;
    id<MTLBuffer> buf = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!buf) return nil;
    memset(buf.contents, 0, bytes);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
    if (!tex) return nil;
    *out_bpr = bpr;
    *out_backing = buf;
    return tex;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        int require_native = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--require-native") == 0) {
                require_native = 1;
            } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                printf("Usage: %s [--require-native]\n", argv[0]);
                return 0;
            } else {
                fprintf(stderr, "Unknown argument: %s\n", argv[i]);
                return 2;
            }
        }

        if (check_wave32_interlock() != 0) return 2;

        const char *bb = getenv("NVMTL_BLIT_BACKEND");
        const char *cb_env = getenv("NVMTL_COMPUTE_BACKEND");
        printf("native_blit_metal_e2e: NVMTL_BLIT_BACKEND=%s NVMTL_COMPUTE_BACKEND=%s\n",
               bb ? bb : "(unset)", cb_env ? cb_env : "(unset)");

        FaultSnapshot snap0 = take_snapshot();

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "ERROR: MTLCreateSystemDefaultDevice() returned nil\n");
            return 3;
        }
        printf("device: %s\n", dev.name.UTF8String);

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) {
            fprintf(stderr, "ERROR: newCommandQueue returned nil\n");
            return 4;
        }

        NVMTLNativeBlitStats st_before;
        memset(&st_before, 0, sizeof st_before);
        const int have_blit_stats = query_blit_stats(&st_before);

        /* ---- Test 1: Buffer -> Buffer copy (multi-chunk > 32736 B + unaligned offset + same-buffer disjoint) ---- */
        {
            const size_t sz = 128u * 1024u + 17u;
            id<MTLBuffer> src = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
            id<MTLBuffer> dst = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
            if (!src || !dst) return 5;
            uint8_t *sp = (uint8_t *)src.contents;
            uint8_t *dp = (uint8_t *)dst.contents;
            for (size_t i = 0; i < sz; i++) sp[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
            memset(dp, 0xCC, sz);

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
            [enc copyFromBuffer:src sourceOffset:3 toBuffer:dst destinationOffset:5 size:sz - 8];
            [enc endEncoding];
            if (check_cb(cb, "copy_buf_unaligned_multichunk") != 0) return 6;
            if (verify_bytes(dp + 5, sp + 3, sz - 8, "copy_buf_unaligned_multichunk") != 0) return 7;
            if (dp[0] != 0xCC || dp[4] != 0xCC || dp[sz - 1] != 0xCC) {
                fprintf(stderr, "MISMATCH [copy_buf_guard]: guard byte corrupted\n");
                return 7;
            }

            /* Same-buffer disjoint copy: [0..4096) -> [8192..12288) */
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            id<MTLBlitCommandEncoder> enc2 = [cb2 blitCommandEncoder];
            [enc2 copyFromBuffer:src sourceOffset:0 toBuffer:src destinationOffset:8192 size:4096];
            [enc2 endEncoding];
            if (check_cb(cb2, "copy_buf_same_disjoint") != 0) return 6;
            if (verify_bytes(sp + 8192, sp, 4096, "copy_buf_same_disjoint") != 0) return 7;
            if (check_no_drift(&snap0, "test1_copy_buf") != 0) return 8;
            printf("PASS test 1: copyFromBuffer (multi-chunk, unaligned, same-buffer disjoint)\n");
        }

        /* ---- Test 2: fillBuffer:range:value: (4-byte aligned multi-chunk) ---- */
        {
            const size_t sz = 96u * 1024u;
            id<MTLBuffer> buf = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
            if (!buf) return 5;
            uint8_t *bp = (uint8_t *)buf.contents;
            memset(bp, 0x11, sz);

            const uint8_t vals[3] = { 0x00, 0xA5, 0xFF };
            for (int v = 0; v < 3; v++) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                [enc fillBuffer:buf range:NSMakeRange(16, sz - 32) value:vals[v]];
                [enc endEncoding];
                if (check_cb(cb, "fill_buf_aligned") != 0) return 6;
                for (size_t i = 16; i < sz - 16; i++) {
                    if (bp[i] != vals[v]) {
                        fprintf(stderr, "MISMATCH [fill_buf v=0x%02X] at %zu: got 0x%02X\n",
                                vals[v], i, bp[i]);
                        return 7;
                    }
                }
                if (bp[0] != 0x11 || bp[15] != 0x11 || bp[sz - 16] != 0x11 || bp[sz - 1] != 0x11) {
                    fprintf(stderr, "MISMATCH [fill_buf_guard]: guard byte corrupted\n");
                    return 7;
                }
            }
            if (check_no_drift(&snap0, "test2_fill_buf") != 0) return 8;
            printf("PASS test 2: fillBuffer (aligned multi-chunk 0x00/0xA5/0xFF)\n");
        }

        /* ---- Tests 3, 4, 5: Buffer -> 2D Linear Tex, Tex -> Tex, Tex -> Buffer ---- */
        {
            const NSUInteger W = 32, H = 24;
            NSUInteger bprA = 0, bprB = 0;
            id<MTLBuffer> backA = nil, backB = nil;
            id<MTLTexture> texA = make_linear_rgba8(dev, W, H, &bprA, &backA);
            id<MTLTexture> texB = make_linear_rgba8(dev, W, H, &bprB, &backB);
            if (!texA || !texB) return 5;

            const NSUInteger subW = 13, subH = 11;
            const NSUInteger srcBPR = subW * 4u + 16u; /* intentionally padded */
            const NSUInteger dstBPR = subW * 4u + 8u;
            id<MTLBuffer> stageIn = [dev newBufferWithLength:srcBPR * subH + 64u options:MTLResourceStorageModeShared];
            id<MTLBuffer> stageOut = [dev newBufferWithLength:dstBPR * subH + 64u options:MTLResourceStorageModeShared];
            if (!stageIn || !stageOut) return 5;

            uint8_t *inP = (uint8_t *)stageIn.contents;
            uint8_t *outP = (uint8_t *)stageOut.contents;
            memset(inP, 0xEE, stageIn.length);
            memset(outP, 0xDD, stageOut.length);
            for (NSUInteger y = 0; y < subH; y++) {
                for (NSUInteger x = 0; x < subW * 4u; x++) {
                    inP[32u + y * srcBPR + x] = (uint8_t)((y * 37u + x * 13u + 5u) & 0xFFu);
                }
            }

            /* Test 3: Buffer -> TexA at (5, 7) */
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
            [enc copyFromBuffer:stageIn
                   sourceOffset:32u
              sourceBytesPerRow:srcBPR
            sourceBytesPerImage:srcBPR * subH
                     sourceSize:MTLSizeMake(subW, subH, 1)
                      toTexture:texA
               destinationSlice:0
               destinationLevel:0
              destinationOrigin:MTLOriginMake(5, 7, 0)];
            [enc endEncoding];
            if (check_cb(cb, "buf_to_tex2d") != 0) return 6;

            /* Test 5: TexA (5, 7) -> TexB (9, 4) */
            cb = [queue commandBuffer];
            enc = [cb blitCommandEncoder];
            [enc copyFromTexture:texA
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(5, 7, 0)
                      sourceSize:MTLSizeMake(subW, subH, 1)
                       toTexture:texB
                destinationSlice:0
                destinationLevel:0
               destinationOrigin:MTLOriginMake(9, 4, 0)];
            [enc endEncoding];
            if (check_cb(cb, "tex2d_to_tex2d") != 0) return 6;

            /* Test 4: TexB (9, 4) -> Buffer */
            cb = [queue commandBuffer];
            enc = [cb blitCommandEncoder];
            [enc copyFromTexture:texB
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(9, 4, 0)
                      sourceSize:MTLSizeMake(subW, subH, 1)
                        toBuffer:stageOut
               destinationOffset:16u
          destinationBytesPerRow:dstBPR
        destinationBytesPerImage:dstBPR * subH];
            [enc endEncoding];
            if (check_cb(cb, "tex2d_to_buf") != 0) return 6;

            for (NSUInteger y = 0; y < subH; y++) {
                if (verify_bytes(outP + 16u + y * dstBPR,
                                 inP + 32u + y * srcBPR,
                                 subW * 4u, "tex2d_roundtrip_row") != 0) {
                    return 7;
                }
            }
            if (check_no_drift(&snap0, "tests345_tex2d") != 0) return 8;
            printf("PASS tests 3/4/5: Buffer -> 2D Linear Tex -> 2D Linear Tex -> Buffer (sub-rect %lux%lu)\n",
                   (unsigned long)subW, (unsigned long)subH);
        }

        /* ---- Test 6: Blit -> Compute -> Blit chained coherency ---- */
        {
            NSError *err = nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:kAddConstMSL options:nil error:&err];
            if (!lib) {
                fprintf(stderr, "ERROR: MSL compile failed: %s\n",
                        err ? err.localizedDescription.UTF8String : "unknown");
                return 4;
            }
            id<MTLFunction> fn = [lib newFunctionWithName:@"add_const_u32"];
            id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (!pso) {
                fprintf(stderr, "ERROR: pipeline creation failed: %s\n",
                        err ? err.localizedDescription.UTF8String : "unknown");
                return 4;
            }

            const NSUInteger count = 4096u;
            const NSUInteger bytes = count * sizeof(uint32_t);
            id<MTLBuffer> bufA = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> bufB = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> bufC = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (!bufA || !bufB || !bufC) return 5;
            memset(bufA.contents, 0, bytes);
            memset(bufB.contents, 0, bytes);
            memset(bufC.contents, 0, bytes);

            /* CB 1: Blit fill bufA with 0x5A5A5A5A */
            id<MTLCommandBuffer> cb1 = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b1 = [cb1 blitCommandEncoder];
            [b1 fillBuffer:bufA range:NSMakeRange(0, bytes) value:0x5A];
            [b1 endEncoding];

            /* CB 2: Compute bufB = bufA + 0x11223344 */
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            id<MTLComputeCommandEncoder> c2 = [cb2 computeCommandEncoder];
            [c2 setComputePipelineState:pso];
            [c2 setBuffer:bufA offset:0 atIndex:0];
            [c2 setBuffer:bufB offset:0 atIndex:1];
            [c2 dispatchThreadgroups:MTLSizeMake(count / 64u, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64u, 1, 1)];
            [c2 endEncoding];

            /* CB 3: Blit copy bufB -> bufC */
            id<MTLCommandBuffer> cb3 = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b3 = [cb3 blitCommandEncoder];
            [b3 copyFromBuffer:bufB sourceOffset:0 toBuffer:bufC destinationOffset:0 size:bytes];
            [b3 endEncoding];

            [cb1 commit];
            [cb2 commit];
            [cb3 commit];
            [cb3 waitUntilCompleted];
            if (cb1.status == MTLCommandBufferStatusError ||
                cb2.status == MTLCommandBufferStatusError ||
                cb3.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "ERROR [blit_compute_blit]: chain failed\n");
                return 6;
            }

            const uint32_t expected = 0x5A5A5A5Au + 0x11223344u;
            const uint32_t *cp = (const uint32_t *)bufC.contents;
            for (NSUInteger i = 0; i < count; i++) {
                if (cp[i] != expected) {
                    fprintf(stderr, "MISMATCH [blit_compute_blit] at %lu: got 0x%08X expected 0x%08X\n",
                            (unsigned long)i, cp[i], expected);
                    return 7;
                }
            }

            /* Test 6b: Single-CB mixed Blit1 -> Compute -> Blit2 (must stay ordered on RADV) */
            memset(bufA.contents, 0, bytes);
            memset(bufB.contents, 0, bytes);
            memset(bufC.contents, 0, bytes);
            id<MTLCommandBuffer> cbMixed = [queue commandBuffer];
            id<MTLBlitCommandEncoder> mb1 = [cbMixed blitCommandEncoder];
            [mb1 fillBuffer:bufA range:NSMakeRange(0, bytes) value:0x3C];
            [mb1 endEncoding];
            id<MTLComputeCommandEncoder> mc = [cbMixed computeCommandEncoder];
            [mc setComputePipelineState:pso];
            [mc setBuffer:bufA offset:0 atIndex:0];
            [mc setBuffer:bufB offset:0 atIndex:1];
            [mc dispatchThreadgroups:MTLSizeMake(count / 64u, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64u, 1, 1)];
            [mc endEncoding];
            id<MTLBlitCommandEncoder> mb2 = [cbMixed blitCommandEncoder];
            [mb2 copyFromBuffer:bufB sourceOffset:0 toBuffer:bufC destinationOffset:0 size:bytes];
            [mb2 endEncoding];
            if (check_cb(cbMixed, "blit_compute_blit_single_cb") != 0) return 6;

            const uint32_t expectedMixed = 0x3C3C3C3Cu + 0x11223344u;
            for (NSUInteger i = 0; i < count; i++) {
                if (cp[i] != expectedMixed) {
                    fprintf(stderr, "MISMATCH [blit_compute_blit_single_cb] at %lu: got 0x%08X expected 0x%08X\n",
                            (unsigned long)i, cp[i], expectedMixed);
                    return 7;
                }
            }
            if (check_no_drift(&snap0, "test6_blit_compute_blit") != 0) return 8;
            printf("PASS test 6: Blit -> Compute -> Blit chained + single-CB coherency (%lu u32)\n", (unsigned long)count);
        }

        /* ---- Test 7: Fail-closed fallback sanity (unaligned fill + optimal-tiled texture) ---- */
        {
            id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            if (!buf) return 5;
            uint8_t *bp = (uint8_t *)buf.contents;
            memset(bp, 0x22, 256);

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
            [enc fillBuffer:buf range:NSMakeRange(3, 17) value:0x77]; /* unaligned -> RADV fallback */
            [enc endEncoding];
            if (check_cb(cb, "fallback_unaligned_fill") != 0) return 6;
            for (int i = 0; i < 256; i++) {
                const uint8_t exp = (i >= 3 && i < 20) ? 0x77 : 0x22;
                if (bp[i] != exp) {
                    fprintf(stderr, "MISMATCH [fallback_unaligned_fill] at %d: got 0x%02X expected 0x%02X\n",
                            i, bp[i], exp);
                    return 7;
                }
            }

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:8
                                                                                         height:8
                                                                                      mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tiled = [dev newTextureWithDescriptor:td];
            id<MTLBuffer> rb = [dev newBufferWithLength:8 * 8 * 4 options:MTLResourceStorageModeShared];
            if (!tiled || !rb) return 5;
            memset(rb.contents, 0x33, rb.length);
            cb = [queue commandBuffer];
            enc = [cb blitCommandEncoder];
            [enc copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256
                     sourceSize:MTLSizeMake(8, 8, 1) toTexture:tiled
               destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [enc copyFromTexture:tiled sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(8, 8, 1) toBuffer:rb
               destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
            [enc endEncoding];
            if (check_cb(cb, "fallback_tiled_tex") != 0) return 6;
            if (verify_bytes((const uint8_t *)rb.contents, bp, 256, "fallback_tiled_tex") != 0) return 7;
            if (check_no_drift(&snap0, "test7_fallback") != 0) return 8;
            printf("PASS test 7: fail-closed fallback (unaligned fill + tiled 2D texture)\n");
        }

        if (have_blit_stats) {
            NVMTLNativeBlitStats st_after;
            memset(&st_after, 0, sizeof st_after);
            query_blit_stats(&st_after);
            print_blit_stats(&st_after, "after");
            const uint64_t delta_ok = st_after.blits_native_ok - st_before.blits_native_ok;
            const uint64_t delta_fb = st_after.blits_native_fallback - st_before.blits_native_fallback;
            if (require_native && bb && strcmp(bb, "native") == 0) {
                if (delta_ok < 10u || delta_fb < 2u ||
                    st_after.blits_native_copy_buf - st_before.blits_native_copy_buf < 3u ||
                    st_after.blits_native_fill_buf - st_before.blits_native_fill_buf < 4u ||
                    st_after.blits_native_buf_to_tex - st_before.blits_native_buf_to_tex < 1u ||
                    st_after.blits_native_tex_to_buf - st_before.blits_native_tex_to_buf < 1u ||
                    st_after.blits_native_tex_to_tex - st_before.blits_native_tex_to_tex < 1u) {
                    fprintf(stderr, "ERROR: --require-native proof failed (delta_ok=%llu delta_fb=%llu)\n",
                            (unsigned long long)delta_ok, (unsigned long long)delta_fb);
                    return 9;
                }
            }
        } else {
            printf("blit_stats: nvmtl_vk_native_blit_stats symbol not exported (pre-P3B driver)\n");
            if (require_native) return 9;
        }

        NVMTLNativeComputeStats cst;
        if (query_compute_stats(&cst)) {
            printf("compute_stats: dispatches_native=%llu dispatches_radv=%llu\n",
                   (unsigned long long)cst.dispatches_native,
                   (unsigned long long)cst.dispatches_radv);
        }

        printf("native_blit_metal_e2e: ALL PASS\n");
        return 0;
    }
}
