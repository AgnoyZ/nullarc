/*
 * metal_air_tex_probe.m - Wave 6 standalone Metal 2D texture AIR probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Compiles two real MSL 2D texture compute kernels through the standard public Metal API
 * ([MTLDevice newLibraryWithSource:...]) and runs them with deterministic 64x64 RGBA32Float
 * input data:
 *
 *   tex_copy_f32   texture2d<float, access::read>  -> device float4 *dst [[buffer(0)]]
 *   tex_sample_f32 texture2d<float, access::sample> + sampler [[sampler(0)]] -> device float4 *dst
 *
 * Both kernels take `constant uint2 &dims [[buffer(1)]]` and verify 4096 / 4096 pixels:
 * tex_copy_f32 must be bit-exact; tex_sample_f32 samples texel centers with a linear
 * clamp-to-edge sampler and passes within the fixed absolute tolerance (and reports exact count).
 *
 * OFFLINE-FIRST: `--dry-run` and `--help` exit 0 without calling MTLCreateSystemDefaultDevice()
 * or any other Metal entry point (0 GPU calls). `--live` requires the explicit
 * `--i-understand-live-gpu` acknowledgement or exits 3 with 0 GPU calls. This tool never
 * installs, replaces, signs or reloads a driver bundle and never touches AuxKC/EFI/NVRAM.
 *
 * Exit codes: 0 pass (or help/dry-run); 1 kernel verification failure; 2 usage error;
 *             3 --live refused without --i-understand-live-gpu; 4 Metal setup/runtime failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_air_tex_probe.m -o build/tools/metal_air_tex_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_DIM        64u
#define PROBE_PIXELS     (PROBE_DIM * PROBE_DIM)
#define PROBE_TG         16u
#define PROBE_TOL        1e-3f

static const char *const kCopyKernel = "tex_copy_f32";
static const char *const kSampleKernel = "tex_sample_f32";

static NSString *const kProbeKernelSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "kernel void tex_copy_f32(texture2d<float, access::read> src [[texture(0)]],\n"
     "                         device float4 *dst [[buffer(0)]],\n"
     "                         constant uint2 &dims [[buffer(1)]],\n"
     "                         uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dims.x || gid.y >= dims.y) return;\n"
     "    dst[gid.y * dims.x + gid.x] = src.read(gid);\n"
     "}\n"
     "\n"
     "kernel void tex_sample_f32(texture2d<float, access::sample> src [[texture(0)]],\n"
     "                           sampler s [[sampler(0)]],\n"
     "                           device float4 *dst [[buffer(0)]],\n"
     "                           constant uint2 &dims [[buffer(1)]],\n"
     "                           uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dims.x || gid.y >= dims.y) return;\n"
     "    float2 uv = (float2(gid) + 0.5f) / float2(float(dims.x), float(dims.y));\n"
     "    dst[gid.y * dims.x + gid.x] = src.sample(s, uv);\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print the planned probes and active env, call no Metal API\n");
    printf("  --live                     run both 2D texture kernels on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_COMPUTE_BACKEND=%s NVMTL_AIR_COMPILER=%s NVMTL_AIR_COMPILER_TEX=%s "
           "NVMTL_COMPUTE_WAVE_SIZE=%s\n",
           env_or_unset("NVMTL_COMPUTE_BACKEND"), env_or_unset("NVMTL_AIR_COMPILER"),
           env_or_unset("NVMTL_AIR_COMPILER_TEX"), env_or_unset("NVMTL_COMPUTE_WAVE_SIZE"));
}

static void print_dry_run(void)
{
    printf("metal_air_tex_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: kernel=%s texture=%ux%u format=RGBA32Float buffer_bytes=%zu pixels=%u exact_required=1\n",
           kCopyKernel, PROBE_DIM, PROBE_DIM, (size_t)PROBE_PIXELS * sizeof(float) * 4u, PROBE_PIXELS);
    printf("plan: kernel=%s texture=%ux%u format=RGBA32Float sampler=linear_clamp_to_edge "
           "buffer_bytes=%zu pixels=%u tolerance=%.6f\n",
           kSampleKernel, PROBE_DIM, PROBE_DIM, (size_t)PROBE_PIXELS * sizeof(float) * 4u, PROBE_PIXELS,
           (double)PROBE_TOL);
}

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

/* Deterministic small-integer RGBA32Float pattern; values are exact in float and well-conditioned. */
static void fill_expected(float *dst)
{
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            const size_t o = ((size_t)y * PROBE_DIM + (size_t)x) * 4u;
            dst[o + 0u] = (float)x;
            dst[o + 1u] = (float)y;
            dst[o + 2u] = (float)((x * 7u + y * 13u) & 63u);
            dst[o + 3u] = ((x + y) & 1u) ? 1.0f : 0.5f;
        }
    }
}

static void compare_output(const float *got_components, const float *expected, uint32_t *out_exact,
                           float *out_max_delta)
{
    uint32_t exact = 0u;
    float max_delta = 0.0f;
    for (uint32_t p = 0; p < PROBE_PIXELS; p++) {
        int pixel_exact = 1;
        for (uint32_t c = 0; c < 4u; c++) {
            const float g = got_components[p * 4u + c];
            const float e = expected[p * 4u + c];
            if (memcmp(&g, &e, sizeof(float)) != 0) pixel_exact = 0;
            const float d = fabsf(g - e);
            if (!(d <= max_delta)) max_delta = d;
        }
        if (pixel_exact) exact++;
    }
    *out_exact = exact;
    *out_max_delta = max_delta;
}

static int run_kernel(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pso,
                      id<MTLTexture> texture, id<MTLSamplerState> sampler, id<MTLBuffer> out_buffer,
                      id<MTLBuffer> dims_buffer, const float *expected, int is_sample, const char *name)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("kernel %s: FAIL error=no_command_buffer gpu_calls=0\n", name);
        return 1;
    }
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!enc) {
        printf("kernel %s: FAIL error=no_compute_encoder gpu_calls=0\n", name);
        return 1;
    }
    [enc setComputePipelineState:pso];
    [enc setTexture:texture atIndex:0];
    if (is_sample) [enc setSamplerState:sampler atIndex:0];
    [enc setBuffer:out_buffer offset:0 atIndex:0];
    [enc setBuffer:dims_buffer offset:0 atIndex:1];
    [enc dispatchThreads:MTLSizeMake(PROBE_DIM, PROBE_DIM, 1)
        threadsPerThreadgroup:MTLSizeMake(PROBE_TG, PROBE_TG, 1)];
    [enc endEncoding];

    const double t0 = now_ms();
    [cb commit];
    [cb waitUntilCompleted];
    const double elapsed = now_ms() - t0;
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSError *err = cb.error;
        printf("kernel %s: FAIL error=command_buffer_status_%ld detail=%s elapsed_ms=%.3f gpu_calls=1\n",
               name, (long)cb.status, err ? err.localizedDescription.UTF8String : "none", elapsed);
        return 1;
    }

    float *got = (float *)calloc((size_t)PROBE_PIXELS * 4u, sizeof(float));
    if (!got) {
        printf("kernel %s: FAIL error=nomem elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 1;
    }
    memcpy(got, out_buffer.contents, (size_t)PROBE_PIXELS * 4u * sizeof(float));
    uint32_t exact = 0u;
    float max_delta = 0.0f;
    compare_output(got, expected, &exact, &max_delta);
    free(got);

    const int pass = is_sample ? (max_delta <= PROBE_TOL) : (exact == PROBE_PIXELS && max_delta == 0.0f);
    printf("kernel %s: %s pixels=%u exact=%u/%u max_delta=%.6f tolerance=%.6f elapsed_ms=%.3f gpu_calls=1\n",
           name, pass ? "PASS" : "FAIL", PROBE_PIXELS, exact, PROBE_PIXELS, (double)max_delta,
           is_sample ? (double)PROBE_TOL : 0.0, elapsed);
    return pass ? 0 : 1;
}

static int live_main(void)
{
    printf("metal_air_tex_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    const double total_t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_air_tex_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");

    NSError *err = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kProbeKernelSource options:nil error:&err];
    if (!library) {
        printf("metal_air_tex_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLFunction> copy_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kCopyKernel]];
    id<MTLFunction> sample_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kSampleKernel]];
    if (!copy_fn || !sample_fn) {
        printf("metal_air_tex_probe: FAIL error=missing_kernel_function copy=%d sample=%d\n",
               copy_fn ? 1 : 0, sample_fn ? 1 : 0);
        return 4;
    }
    id<MTLComputePipelineState> copy_pso = [device newComputePipelineStateWithFunction:copy_fn error:&err];
    if (!copy_pso) {
        printf("metal_air_tex_probe: FAIL error=copy_pipeline detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLComputePipelineState> sample_pso = [device newComputePipelineStateWithFunction:sample_fn error:&err];
    if (!sample_pso) {
        printf("metal_air_tex_probe: FAIL error=sample_pipeline detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    float *expected = (float *)calloc((size_t)PROBE_PIXELS * 4u, sizeof(float));
    if (!expected) {
        printf("metal_air_tex_probe: FAIL error=nomem\n");
        return 4;
    }
    fill_expected(expected);

    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                           width:PROBE_DIM height:PROBE_DIM mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [device newTextureWithDescriptor:td];
    if (!texture) {
        free(expected);
        printf("metal_air_tex_probe: FAIL error=texture_alloc\n");
        return 4;
    }
    [texture replaceRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM)
               mipmapLevel:0
                 withBytes:expected
               bytesPerRow:(NSUInteger)(PROBE_DIM * 4u * sizeof(float))];

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.maxAnisotropy = 1u;
    sd.normalizedCoordinates = YES;
    sd.lodMinClamp = 0.0f;
    sd.lodMaxClamp = 0.0f;
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
    if (!sampler) {
        free(expected);
        printf("metal_air_tex_probe: FAIL error=sampler_alloc\n");
        return 4;
    }

    const NSUInteger out_len = (NSUInteger)PROBE_PIXELS * 4u * sizeof(float);
    id<MTLBuffer> out_buf = [device newBufferWithLength:out_len options:MTLResourceStorageModeShared];
    uint32_t dims[2] = { PROBE_DIM, PROBE_DIM };
    id<MTLBuffer> dims_buf = [device newBufferWithBytes:dims length:sizeof(dims)
                                                options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!out_buf || !dims_buf || !queue) {
        free(expected);
        printf("metal_air_tex_probe: FAIL error=buffer_or_queue_alloc\n");
        return 4;
    }

    int fail_copy = run_kernel(queue, copy_pso, texture, sampler, out_buf, dims_buf, expected, 0,
                               kCopyKernel);
    memset(out_buf.contents, 0, out_len);
    int fail_sample = run_kernel(queue, sample_pso, texture, sampler, out_buf, dims_buf, expected, 1,
                                 kSampleKernel);
    const double total_ms = now_ms() - total_t0;
    free(expected);

    printf("summary: kernels=2 passed=%d failed=%d pixels_each=%u dispatches=2 elapsed_ms=%.3f\n",
           (fail_copy ? 0 : 1) + (fail_sample ? 0 : 1), (fail_copy ? 1 : 0) + (fail_sample ? 1 : 0),
           PROBE_PIXELS, total_ms);
    return (fail_copy || fail_sample) ? 1 : 0;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_live = 0, ack_live = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            want_help = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            want_dry = 1;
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
    if ((want_dry && want_live) || (!want_dry && !want_live)) {
        print_usage(argv[0]);
        return 2;
    }
    if (want_dry) {
        if (ack_live) {
            fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
            return 2;
        }
        print_dry_run();
        return 0;
    }
    if (!ack_live) {
        printf("metal_air_tex_probe: MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }

    @autoreleasepool {
        return live_main();
    }
}
