/*
 * metal_native_render_g1_probe.m - Item 166 offscreen Metal API probe for Native Render G1.
 *
 * SPDX-License-Identifier: MIT
 *
 * Exercises three offscreen BGRA8Unorm 64x64 scenes through the standard public Metal API
 * ([MTLDevice newLibraryWithSource:...], render command encoders, buffer-backed textures):
 *
 *   solid_quad         g1_quad_vs + g1_solid_fill_fs        fullscreen solid green fill
 *   textured_quad      g1_quad_vs + g1_textured_quad_fs     nearest-clamped 1D column texture * white tint
 *   rounded_rect_clip  g1_quad_vs + g1_rounded_rect_clip_fs SDF rounded-rect clip (discard_fragment) on blue clear
 *
 * Each scene runs in its own MTLCommandBuffer with a single MTLRenderCommandEncoder and is verified
 * pixel-exact against 4096 / 4096 pixels. The probe is designed to run in two configurations:
 *
 *   control (RADV):    no NVMTL_RENDER_* environment variables
 *   opt-in  (native):  NVMTL_RENDER_BACKEND=native
 *                      NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe
 *                      NVMTL_AIR_GRAPHICS_COMPILER=nir
 *                      (NVMTL_NO_NATIVE_RENDER=1 is the kill switch and overrides everything)
 *
 * Offscreen render targets and the sampled texture are created from shared MTLBuffers with
 * [buffer newTextureWithDescriptor:offset:bytesPerRow:] so the native G1a path sees linear
 * VMID B buffer-backed surfaces; uniform data uses plain shared MTLBuffers bound with
 * setVertexBuffer:/setFragmentBuffer:. The rounded-rect scene is G1b (SDF clip + discard):
 * under the G1a runtime it fails closed to RADV while remaining pixel-exact.
 *
 * OFFLINE-FIRST: `--dry-run` and `--help` exit 0 without calling MTLCreateSystemDefaultDevice()
 * or any other Metal entry point (0 GPU calls). `--live` requires the explicit
 * `--i-understand-live-gpu` acknowledgement or exits 3 with 0 GPU calls. This tool never
 * installs, replaces, signs or reloads a driver bundle and never touches AuxKC/EFI/NVRAM.
 *
 * Exit codes: 0 pass (or help/dry-run); 1 pixel verification failure; 2 usage error;
 *             3 --live refused without --i-understand-live-gpu; 4 Metal setup/runtime failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_native_render_g1_probe.m -o build/tools/metal_native_render_g1_probe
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
#define PROBE_BPP        4u
#define PROBE_ROW_PITCH  (PROBE_DIM * PROBE_BPP)          /* 256-byte aligned linear row pitch */
#define PROBE_BUF_BYTES  (PROBE_ROW_PITCH * PROBE_DIM)    /* 16384 bytes per 64x64 BGRA8 image */

static const char *const kVertexShader = "g1_quad_vs";
static const char *const kSolidShader = "g1_solid_fill_fs";
static const char *const kTexturedShader = "g1_textured_quad_fs";
static const char *const kRoundedShader = "g1_rounded_rect_clip_fs";

static const char *const kSceneSolid = "solid_quad";
static const char *const kSceneTextured = "textured_quad";
static const char *const kSceneRounded = "rounded_rect_clip";

enum {
    PROBE_SCENE_SOLID = 0,
    PROBE_SCENE_TEXTURED = 1,
    PROBE_SCENE_ROUNDED = 2
};

/* Rounded-rect SDF constants shared by the MSL shader parameters and the CPU reference verifier. */
#define PROBE_RR_CENTER_X  32.0f
#define PROBE_RR_CENTER_Y  32.0f
#define PROBE_RR_HALF      24.0f
#define PROBE_RR_RADIUS     4.0f

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct G1VSOut {\n"
     "    float4 position [[position]];\n"
     "    float2 uv;\n"
     "};\n"
     "\n"
     "vertex G1VSOut g1_quad_vs(uint vid [[vertex_id]]) {\n"
     "    float2 pos = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);\n"
     "    G1VSOut out;\n"
     "    out.position = float4(pos, 0.0f, 1.0f);\n"
     "    out.uv = pos * 0.5f + 0.5f;\n"
     "    return out;\n"
     "}\n"
     "\n"
     "fragment float4 g1_solid_fill_fs(G1VSOut in [[stage_in]],\n"
     "                                 constant float4 &color [[buffer(0)]]) {\n"
     "    (void)in;\n"
     "    return color;\n"
     "}\n"
     "\n"
     "fragment float4 g1_textured_quad_fs(G1VSOut in [[stage_in]],\n"
     "                                    texture2d<float, access::sample> tex [[texture(0)]],\n"
     "                                    sampler samp [[sampler(0)]],\n"
     "                                    constant float4 &tint [[buffer(0)]]) {\n"
     "    return tex.sample(samp, in.uv) * tint;\n"
     "}\n"
     "\n"
     "fragment float4 g1_rounded_rect_clip_fs(G1VSOut in [[stage_in]],\n"
     "                                        constant float4 &fill [[buffer(0)]],\n"
     "                                        constant float4 &params [[buffer(1)]]) {\n"
     "    float2 p = in.position.xy;\n"
     "    float2 center = params.xy;\n"
     "    float half_size = params.z;\n"
     "    float radius = params.w;\n"
     "    float2 q = abs(p - center) - float2(half_size - radius);\n"
     "    float d = length(max(q, float2(0.0f))) + min(max(q.x, q.y), 0.0f) - radius;\n"
     "    if (d > 0.0f) discard_fragment();\n"
     "    return fill;\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int env_optin_selected(void)
{
    const char *backend = getenv("NVMTL_RENDER_BACKEND");
    const char *allow = getenv("NVMTL_RENDER_ALLOW_PROC");
    const char *kill = getenv("NVMTL_NO_NATIVE_RENDER");
    if (!backend || strcmp(backend, "native") != 0) return 0;
    if (!allow || !allow[0]) return 0;
    if (kill && strcmp(kill, "1") == 0) return 0;
    return 1;
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print the planned scenes and active env, call no Metal API\n");
    printf("  --live                     run solid, textured and rounded-rect offscreen scenes on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s NVMTL_NO_NATIVE_RENDER=%s "
           "NVMTL_RENDER_ALLOW_G1B=%s NVMTL_AIR_GRAPHICS_COMPILER=%s "
           "NVMTL_RENDER_SHADOW_DIFF=%s NVMTL_RENDER_SHADOW_DIFF_TOL=%s render_mode=%s\n",
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_NO_NATIVE_RENDER"), env_or_unset("NVMTL_RENDER_ALLOW_G1B"),
           env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF_TOL"),
           env_optin_selected() ? "optin" : "control");
}

static void print_dry_run(void)
{
    printf("metal_native_render_g1_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm target=%ux%u pixels=%u "
           "load=dontcare store=store blend=disabled expected=green_bgra_0_255_0_255 exact_required=1\n",
           kSceneSolid, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    printf("plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm target=%ux%u pixels=%u "
           "load=dontcare store=store blend=disabled texture=buffer_backed sampler=nearest_clamp_to_edge "
           "expected=column_pattern_bgra exact_required=1\n",
           kSceneTextured, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    printf("plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm target=%ux%u pixels=%u "
           "load=clear_blue store=store blend=disabled clip=sdf_discard g1b_fallback=radv "
           "expected=red_on_blue_bgra exact_required=1\n",
           kSceneRounded, kVertexShader, kRoundedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    printf("plan: control_env=unset optin_env=NVMTL_RENDER_BACKEND=native "
           "NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe NVMTL_AIR_GRAPHICS_COMPILER=nir "
           "kill_switch=NVMTL_NO_NATIVE_RENDER=1\n");
}

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static id<MTLBuffer> alloc_shared_buffer(id<MTLDevice> device, NSUInteger len)
{
    return [device newBufferWithLength:len options:MTLResourceStorageModeShared];
}

static id<MTLBuffer> make_float4_buffer(id<MTLDevice> device, float x, float y, float z, float w)
{
    id<MTLBuffer> b = alloc_shared_buffer(device, 16);
    if (!b) return nil;
    void *p = b.contents;
    if (!p) return nil;
    const float v[4] = { x, y, z, w };
    memcpy(p, v, sizeof v);
    return b;
}

static id<MTLTexture> make_buffer_texture(id<MTLBuffer> buffer, MTLPixelFormat fmt,
                                          NSUInteger width, NSUInteger height,
                                          NSUInteger bytes_per_row, MTLTextureUsage usage)
{
    if (!buffer) return nil;
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                           width:width
                                                          height:height
                                                       mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    return [buffer newTextureWithDescriptor:td offset:0 bytesPerRow:bytes_per_row];
}

static id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> device,
                                                id<MTLFunction> vs, id<MTLFunction> fs,
                                                NSString *label, NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = 1;
    MTLRenderPipelineColorAttachmentDescriptor *ca0 = pd.colorAttachments[0];
    ca0.pixelFormat = MTLPixelFormatBGRA8Unorm;
    ca0.writeMask = MTLColorWriteMaskAll;
    ca0.blendingEnabled = NO;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

/* Deterministic column pattern, row-invariant so texture y orientation cannot affect the result.
 * Memory layout is BGRA8 (B,G,R,A); x in [0,63] stays strictly inside 0..255. */
static void fill_texture_pattern(uint8_t *dst)
{
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            uint8_t *p = dst + (size_t)y * PROBE_ROW_PITCH + (size_t)x * PROBE_BPP;
            const uint32_t r = (x * 4u) & 0xFFu;
            p[0] = (uint8_t)(64u + x * 2u);   /* B */
            p[1] = (uint8_t)(255u - r);       /* G */
            p[2] = (uint8_t)r;                /* R */
            p[3] = 255u;                      /* A */
        }
    }
}

static int rounded_rect_inside(double px, double py)
{
    const double inner = (double)PROBE_RR_HALF - (double)PROBE_RR_RADIUS;
    const double qx = fabs(px - (double)PROBE_RR_CENTER_X) - inner;
    const double qy = fabs(py - (double)PROBE_RR_CENTER_Y) - inner;
    const double ax = qx > 0.0 ? qx : 0.0;
    const double ay = qy > 0.0 ? qy : 0.0;
    const double m = qx > qy ? qx : qy;
    const double d = sqrt(ax * ax + ay * ay) + (m < 0.0 ? m : 0.0) - (double)PROBE_RR_RADIUS;
    return d <= 0.0;
}

typedef struct {
    uint32_t exact;
    int      has_mismatch;
    uint32_t first_x;
    uint32_t first_y;
    uint8_t  got[4];
    uint8_t  want[4];
} verify_result;

static void verify_pixels(int scene_kind, const uint8_t *pixels, verify_result *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        const uint8_t *row = pixels + (size_t)y * PROBE_ROW_PITCH;
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            const uint8_t *p = row + (size_t)x * PROBE_BPP;
            uint8_t want[4];
            if (scene_kind == PROBE_SCENE_SOLID) {
                want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u;
            } else if (scene_kind == PROBE_SCENE_TEXTURED) {
                const uint32_t r = (x * 4u) & 0xFFu;
                want[0] = (uint8_t)(64u + x * 2u);
                want[1] = (uint8_t)(255u - r);
                want[2] = (uint8_t)r;
                want[3] = 255u;
            } else {
                const int inside = rounded_rect_inside((double)x + 0.5, (double)y + 0.5);
                if (inside) {
                    want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u;
                } else {
                    want[0] = 255u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
                }
            }
            if (memcmp(p, want, 4u) == 0) {
                out->exact++;
            } else if (!out->has_mismatch) {
                out->has_mismatch = 1;
                out->first_x = x;
                out->first_y = y;
                memcpy(out->got, p, 4u);
                memcpy(out->want, want, 4u);
            }
        }
    }
}

static int run_scene(id<MTLCommandQueue> queue,
                     const char *name,
                     int scene_kind,
                     id<MTLRenderPipelineState> pso,
                     id<MTLTexture> rt_tex,
                     id<MTLBuffer> rt_buf,
                     id<MTLBuffer> vb0,
                     id<MTLBuffer> fb0,
                     id<MTLBuffer> fb1,
                     id<MTLTexture> tex0,
                     id<MTLSamplerState> sampler0,
                     int load_clear,
                     MTLClearColor clear_color,
                     int read_via_getbytes)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", name);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = load_clear ? MTLLoadActionClear : MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = clear_color;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", name);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setVertexBuffer:vb0 offset:0 atIndex:0];
    [enc setFragmentBuffer:fb0 offset:0 atIndex:0];
    if (fb1) [enc setFragmentBuffer:fb1 offset:0 atIndex:1];
    if (tex0) [enc setFragmentTexture:tex0 atIndex:0];
    if (sampler0) [enc setFragmentSamplerState:sampler0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    const double t0 = now_ms();
    [cb commit];
    [cb waitUntilCompleted];
    const double elapsed = now_ms() - t0;
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSError *err = cb.error;
        printf("scene %s: FAIL error=command_buffer_status_%ld detail=%s elapsed_ms=%.3f gpu_calls=1\n",
               name, (long)cb.status, err ? err.localizedDescription.UTF8String : "none", elapsed);
        return 4;
    }

    uint8_t *readback = NULL;
    const uint8_t *pixels = NULL;
    if (read_via_getbytes) {
        readback = (uint8_t *)calloc(1u, (size_t)PROBE_BUF_BYTES);
        if (!readback) {
            printf("scene %s: FAIL error=nomem elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
            return 4;
        }
        [rt_tex getBytes:readback
             bytesPerRow:PROBE_ROW_PITCH
              fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM)
             mipmapLevel:0];
        pixels = readback;
    } else {
        pixels = (const uint8_t *)rt_buf.contents;
        if (!pixels) {
            printf("scene %s: FAIL error=no_cpu_readback elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
            return 4;
        }
    }

    verify_result vr;
    verify_pixels(scene_kind, pixels, &vr);
    const int pass = (vr.exact == PROBE_PIXELS) && !vr.has_mismatch;
    printf("scene %s: %s pixels=%u exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           name, pass ? "PASS" : "FAIL", PROBE_PIXELS, vr.exact, PROBE_PIXELS, elapsed);
    if (!pass) {
        printf("scene %s: first_mismatch x=%u y=%u got_bgra=%u,%u,%u,%u want_bgra=%u,%u,%u,%u\n",
               name, vr.first_x, vr.first_y, vr.got[0], vr.got[1], vr.got[2], vr.got[3],
               vr.want[0], vr.want[1], vr.want[2], vr.want[3]);
    }
    free(readback);
    return pass ? 0 : 1;
}

static int live_main(void)
{
    printf("metal_native_render_g1_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    const double total_t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_render_g1_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");

    NSError *err = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!library) {
        printf("metal_native_render_g1_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLFunction> vs_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kVertexShader]];
    id<MTLFunction> solid_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kSolidShader]];
    id<MTLFunction> tex_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kTexturedShader]];
    id<MTLFunction> round_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kRoundedShader]];
    if (!vs_fn || !solid_fn || !tex_fn || !round_fn) {
        printf("metal_native_render_g1_probe: FAIL error=missing_shader_function vs=%d solid=%d textured=%d rounded=%d\n",
               vs_fn ? 1 : 0, solid_fn ? 1 : 0, tex_fn ? 1 : 0, round_fn ? 1 : 0);
        return 4;
    }
    id<MTLRenderPipelineState> solid_pso =
        make_pipeline(device, vs_fn, solid_fn, @"g1_solid_fill", &err);
    id<MTLRenderPipelineState> tex_pso =
        make_pipeline(device, vs_fn, tex_fn, @"g1_textured_quad", &err);
    id<MTLRenderPipelineState> round_pso =
        make_pipeline(device, vs_fn, round_fn, @"g1_rounded_rect_clip", &err);
    if (!solid_pso || !tex_pso || !round_pso) {
        printf("metal_native_render_g1_probe: FAIL error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_render_g1_probe: FAIL error=no_command_queue\n");
        return 4;
    }

    /* Per-scene render-target backings: buffer-backed BGRA8 textures (linear VMID B surfaces). */
    id<MTLBuffer> solid_rt_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLTexture> solid_rt = make_buffer_texture(solid_rt_buf, MTLPixelFormatBGRA8Unorm,
                                                  PROBE_DIM, PROBE_DIM, PROBE_ROW_PITCH,
                                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLBuffer> tex_rt_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLTexture> tex_rt = make_buffer_texture(tex_rt_buf, MTLPixelFormatBGRA8Unorm,
                                                PROBE_DIM, PROBE_DIM, PROBE_ROW_PITCH,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLBuffer> round_rt_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLTexture> round_rt = make_buffer_texture(round_rt_buf, MTLPixelFormatBGRA8Unorm,
                                                  PROBE_DIM, PROBE_DIM, PROBE_ROW_PITCH,
                                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    /* Sampled texture backing + deterministic pattern. */
    id<MTLBuffer> src_tex_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLTexture> src_tex = make_buffer_texture(src_tex_buf, MTLPixelFormatBGRA8Unorm,
                                                 PROBE_DIM, PROBE_DIM, PROBE_ROW_PITCH,
                                                 MTLTextureUsageShaderRead);
    if (!solid_rt_buf || !solid_rt || !tex_rt_buf || !tex_rt ||
        !round_rt_buf || !round_rt || !src_tex_buf || !src_tex) {
        printf("metal_native_render_g1_probe: FAIL error=texture_or_buffer_alloc\n");
        return 4;
    }
    void *src_host = src_tex_buf.contents;
    if (!src_host) {
        printf("metal_native_render_g1_probe: FAIL error=no_texture_cpu_pointer\n");
        return 4;
    }
    fill_texture_pattern((uint8_t *)src_host);

    /* Uniform buffers: solid green, textured white tint, rounded red fill + SDF params. */
    id<MTLBuffer> vb0 = alloc_shared_buffer(device, 16);
    id<MTLBuffer> solid_color_buf = make_float4_buffer(device, 0.0f, 1.0f, 0.0f, 1.0f);
    id<MTLBuffer> tex_tint_buf = make_float4_buffer(device, 1.0f, 1.0f, 1.0f, 1.0f);
    id<MTLBuffer> round_fill_buf = make_float4_buffer(device, 1.0f, 0.0f, 0.0f, 1.0f);
    id<MTLBuffer> round_params_buf = make_float4_buffer(device, PROBE_RR_CENTER_X, PROBE_RR_CENTER_Y,
                                                         PROBE_RR_HALF, PROBE_RR_RADIUS);
    if (!vb0 || !solid_color_buf || !tex_tint_buf || !round_fill_buf || !round_params_buf) {
        printf("metal_native_render_g1_probe: FAIL error=uniform_buffer_alloc\n");
        return 4;
    }

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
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
        printf("metal_native_render_g1_probe: FAIL error=sampler_alloc\n");
        return 4;
    }

    const MTLClearColor clear_blue = { 0.0, 0.0, 1.0, 1.0 };
    const MTLClearColor clear_black = { 0.0, 0.0, 0.0, 0.0 };

    /* Solid and textured scenes are G1a-native candidates: under opt-in read the native-backed
     * render-target buffer directly; under control (RADV) the same buffer contents are the RADV
     * backing map. The rounded-rect scene is G1b and always falls back to RADV, so read it through
     * -[MTLTexture getBytes:...] in both modes. */
    const int rc_solid = run_scene(queue, kSceneSolid, PROBE_SCENE_SOLID, solid_pso,
                                   solid_rt, solid_rt_buf, vb0, solid_color_buf, nil, nil, nil,
                                   0, clear_black, 0);
    const int rc_tex = run_scene(queue, kSceneTextured, PROBE_SCENE_TEXTURED, tex_pso,
                                 tex_rt, tex_rt_buf, vb0, tex_tint_buf, nil, src_tex, sampler,
                                 0, clear_black, 0);
    const int rc_round = run_scene(queue, kSceneRounded, PROBE_SCENE_ROUNDED, round_pso,
                                   round_rt, round_rt_buf, vb0, round_fill_buf, round_params_buf,
                                   nil, nil, 1, clear_blue, 1);

    const double total_ms = now_ms() - total_t0;
    const int passed = (rc_solid == 0 ? 1 : 0) + (rc_tex == 0 ? 1 : 0) + (rc_round == 0 ? 1 : 0);
    const int failed = 3 - passed;
    const int setup_failed = (rc_solid == 4 || rc_tex == 4 || rc_round == 4);
    printf("summary: scenes=3 passed=%d failed=%d pixels_each=%u format=BGRA8Unorm target=%ux%u "
           "elapsed_ms=%.3f gpu_calls=3\n",
           passed, failed, PROBE_PIXELS, PROBE_DIM, PROBE_DIM, total_ms);
    if (setup_failed) return 4;
    return failed ? 1 : 0;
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
        printf("metal_native_render_g1_probe: MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }

    @autoreleasepool {
        return live_main();
    }
}
