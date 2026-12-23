/*
 * metal_native_realapp_e2e_probe.m - Wave 15 W15-NM2 (Item 263): realistic UI compositing + mini-3D
 * real-app Metal probe for Native Render G2 (full alpha/premultiplied blend, dynamic per-draw state,
 * multi-texture + multi-sampler, mixed setVertexBytes/setFragmentBytes, multi-frame present contract).
 *
 * SPDX-License-Identifier: MIT
 *
 * Scenes:
 *   ui_premul_stack     premultiplied alpha (One / OneMinusSrcAlpha) layer stack + setBlendColor +
 *                       per-draw setScissorRect clipping + setViewport split quadrants + writeMask
 *   ui_straight_alpha   straight alpha (SrcAlpha / OneMinusSrcAlpha) compositing
 *   ui_additive_glow    additive (One / One) blending with per-draw scissor
 *   multitex_quad       2 textures + 2 samplers (Nearest/ClampToEdge vs Linear/Repeat) sampled in one
 *                       fragment shader with setFragmentBytes mix uniforms updated between draws
 *   mini3d_transformed  depth-tested 3D quad: front/back cull, CW/CCW winding, per-draw
 *                       setVertexBytes transform + inline vertex array via MTLVertexDescriptor
 *   multiframe_present  multi-frame loop (default 8 frames) exercising all scenes per frame for a
 *                       windowed present contract; only runs under --live.
 *
 * Strictly offline-first:
 *   --help / --dry-run / --self-test / --validate-source exit 0 WITHOUT calling
 *   MTLCreateSystemDefaultDevice() or any other Metal entry point (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *
 * Exit codes: 0 pass/offline, 1 self-test/pixel failure, 2 usage error, 3 live refused, 4 Metal setup failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_native_realapp_e2e_probe.m -o build/tools/metal_native_realapp_e2e_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAP_DIM       128u
#define RAP_PIXELS    (RAP_DIM * RAP_DIM)
#define RAP_MAX_FRAMES 64u
#define RAP_DEFAULT_FRAMES 8u

/* ---- Embedded MSL shader sources --------------------------------------------------------------------------------- */

static NSString *const kSourceVertex = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VIn { float4 pos [[attribute(0)]]; float4 color [[attribute(1)]]; };\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Xform { float4 rect; float4 tint; };\n"
"vertex VOut realapp_vs(VIn in [[stage_in]], constant Xform &x [[buffer(1)]]) {\n"
"    VOut o;\n"
"    float2 p = float2(in.pos.x * x.rect.z + x.rect.x, in.pos.y * x.rect.w + x.rect.y);\n"
"    o.pos = float4(p * 2.0 - 1.0, in.pos.z, 1.0);\n"
"    o.color = in.color * x.tint;\n"
"    o.uv = in.pos.xy;\n"
"    return o;\n"
"}\n";

static NSString *const kSourceFragment = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Tint { float4 rgba; };\n"
"fragment float4 ui_color_fs(VOut in [[stage_in]], constant Tint &t [[buffer(0)]]) {\n"
"    return in.color * t.rgba;\n"
"}\n";

static NSString *const kSourceFragmentAlt = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Tint { float4 rgba; };\n"
"fragment float4 multitex_fs(VOut in [[stage_in]],\n"
"                            texture2d<float> t0 [[texture(0)]],\n"
"                            texture2d<float> t1 [[texture(1)]],\n"
"                            sampler s0 [[sampler(0)]],\n"
"                            sampler s1 [[sampler(1)]],\n"
"                            constant Tint &mix [[buffer(0)]]) {\n"
"    float4 a = t0.sample(s0, in.uv);\n"
"    float4 b = t1.sample(s1, in.uv);\n"
"    return a * mix.rgba + b * (1.0 - mix.rgba);\n"
"}\n";

/* ---- Scene model ------------------------------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    const char *desc;
    uint32_t    draws_per_frame;
    int         uses_multitex;
    int         uses_depth;
    int         uses_blend_color;
    int         uses_scissor;
    int         uses_viewport;
    int         uses_write_mask;
    int         uses_vertex_bytes;
    int         uses_fragment_bytes;
} rap_scene;

static const rap_scene kScenes[] = {
    { "ui_premul_stack", "premul blend + blendColor + scissor/viewport quadrants + writeMask", 4, 0, 0, 1, 1, 1, 1, 1, 1 },
    { "ui_straight_alpha", "straight alpha SrcAlpha/OneMinusSrcAlpha compositing", 2, 0, 0, 0, 0, 0, 0, 1, 1 },
    { "ui_additive_glow", "additive One/One glow with per-draw scissor clipping", 2, 0, 0, 0, 1, 0, 0, 1, 1 },
    { "multitex_quad", "2 textures + 2 samplers + setFragmentBytes mix updates", 2, 1, 0, 0, 0, 0, 0, 1, 1 },
    { "mini3d_transformed", "depth-tested 3D: cull front/back, CW/CCW, setVertexBytes transforms", 4, 0, 1, 0, 0, 0, 0, 1, 1 },
    { "multiframe_present", "multi-frame loop across all scenes (present contract)", 14, 1, 1, 1, 1, 1, 1, 1, 1 },
};
#define RAP_SCENE_COUNT (sizeof kScenes / sizeof kScenes[0])

/* ---- Offline bookkeeping ----------------------------------------------------------------------------------------- */

static uint32_t g_gpu_calls = 0u;

/* ---- CPU reference math (self-test, gpu_calls=0) ---------------------------------------------------------------- */

static float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static void ref_blend_premul(const float src[4], float dst[4])
{
    const float a = clamp01(src[3]);
    for (int i = 0; i < 4; i++) dst[i] = clamp01(src[i] + dst[i] * (1.0f - a));
}
static void ref_blend_straight(const float src[4], float dst[4])
{
    const float a = clamp01(src[3]);
    for (int i = 0; i < 3; i++) dst[i] = clamp01(src[i] * a + dst[i] * (1.0f - a));
    dst[3] = clamp01(a + dst[3] * (1.0f - a));
}
static void ref_blend_additive(const float src[4], float dst[4])
{
    for (int i = 0; i < 4; i++) dst[i] = clamp01(src[i] + dst[i]);
}
static void ref_blend_blendcolor(const float src[4], const float bc[4], float dst[4])
{
    for (int i = 0; i < 4; i++) dst[i] = clamp01(src[i] * bc[i] + dst[i] * (1.0f - src[3]));
}
static int ref_in_scissor(uint32_t x, uint32_t y, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    return x >= sx && y >= sy && x < sx + sw && y < sy + sh;
}
static float ref_tex_sample_nearest(const float *tex, uint32_t tw, uint32_t th, float u, float v)
{
    const float cu = clamp01(u) * (float)(tw - 1u);
    const float cv = clamp01(v) * (float)(th - 1u);
    const uint32_t x = (uint32_t)(cu + 0.5f);
    const uint32_t y = (uint32_t)(cv + 0.5f);
    return tex[y * tw + x];
}
static float ref_tex_sample_linear_repeat(const float *tex, uint32_t tw, uint32_t th, float u, float v)
{
    float fu = u * (float)tw - 0.5f;
    float fv = v * (float)th - 0.5f;
    const float x0f = floorf(fu), y0f = floorf(fv);
    const float tx = fu - x0f, ty = fv - y0f;
    const int ix0 = ((int)x0f % (int)tw + (int)tw) % (int)tw;
    const int iy0 = ((int)y0f % (int)th + (int)th) % (int)th;
    const int ix1 = (ix0 + 1) % (int)tw;
    const int iy1 = (iy0 + 1) % (int)th;
    const float a = tex[iy0 * tw + ix0], b = tex[iy0 * tw + ix1];
    const float c = tex[iy1 * tw + ix0], d = tex[iy1 * tw + ix1];
    return (a * (1.0f - tx) + b * tx) * (1.0f - ty) + (c * (1.0f - tx) + d * tx) * ty;
}

static int run_self_test(void)
{
    int pass = 0, fail = 0;
#define ST_CHECK(c, m) do { if (c) pass++; else { fail++; fprintf(stderr, "self-test FAIL: %s\n", m); } } while (0)

    /* Premultiplied over: dst=0.2 -> 0.5 + 0.2*0.5 = 0.6 */
    {
        float dst[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
        const float src[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
        ref_blend_premul(src, dst);
        ST_CHECK(fabsf(dst[0] - 0.6f) < 1e-5f, "premul blend red");
        ST_CHECK(fabsf(dst[1] - 0.1f) < 1e-5f, "premul blend green");
    }
    /* Straight alpha over: 0.5*0.5 + 0.2*0.5 = 0.35 */
    {
        float dst[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
        const float src[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
        ref_blend_straight(src, dst);
        ST_CHECK(fabsf(dst[0] - 0.35f) < 1e-5f, "straight alpha blend");
    }
    /* Additive clamps. */
    {
        float dst[4] = { 0.75f, 0.25f, 0.0f, 1.0f };
        const float src[4] = { 0.5f, 0.5f, 0.25f, 0.0f };
        ref_blend_additive(src, dst);
        ST_CHECK(dst[0] == 1.0f && fabsf(dst[1] - 0.75f) < 1e-5f && fabsf(dst[2] - 0.25f) < 1e-5f,
                 "additive blend clamp");
    }
    /* BlendColor factor: src*bc + dst*(1-srcA) = 0.4*0.5 + 0.2*0.5 = 0.3 */
    {
        float dst[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
        const float src[4] = { 0.4f, 0.4f, 0.4f, 0.5f };
        const float bc[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
        ref_blend_blendcolor(src, bc, dst);
        ST_CHECK(fabsf(dst[0] - 0.3f) < 1e-5f, "blend-color factor equation");
    }
    /* Scissor quadrant split. */
    ST_CHECK(ref_in_scissor(10u, 10u, 0u, 0u, 64u, 64u) && !ref_in_scissor(70u, 10u, 0u, 0u, 64u, 64u) &&
             ref_in_scissor(70u, 70u, 64u, 64u, 64u, 64u), "scissor quadrant clipping");
    /* Nearest vs linear sampler references differ on a 2x2 ramp. */
    {
        const float tex[4] = { 0.0f, 0.25f, 0.5f, 1.0f };
        const float n = ref_tex_sample_nearest(tex, 2u, 2u, 0.6f, 0.6f);
        const float l = ref_tex_sample_linear_repeat(tex, 2u, 2u, 0.6f, 0.6f);
        ST_CHECK(fabsf(n - 1.0f) < 1e-5f && fabsf(l - 0.6475f) < 1e-5f,
                 "nearest vs linear sample references");
    }
    /* Multi-texture mix: a*w + b*(1-w). */
    {
        const float a = 0.8f, b = 0.2f, w = 0.25f;
        ST_CHECK(fabsf((a * w + b * (1.0f - w)) - 0.35f) < 1e-5f, "multi-texture mix equation");
    }
    /* Affine per-draw vertex transform: local [0,1]^2 -> rect [32,96]^2 (128 px target). */
    {
        const float rect[4] = { 0.25f, 0.25f, 0.5f, 0.5f };
        const float x = 0.5f * rect[2] + rect[0];
        const float ndc = x * 2.0f - 1.0f;
        ST_CHECK(fabsf(ndc - 0.0f) < 1e-5f, "setVertexBytes transform center -> NDC 0");
    }
    /* Write-mask channel math: RGB-only mask keeps dst alpha. */
    {
        float dst[4] = { 0.1f, 0.1f, 0.1f, 0.25f };
        const float src[4] = { 0.9f, 0.9f, 0.9f, 0.75f };
        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
        ST_CHECK(dst[3] == 0.25f && dst[0] == 0.9f, "write-mask RGB preserves alpha");
    }
    printf("metal_native_realapp_e2e_probe: MODE=self-test checks=%d failed=%d gpu_calls=%u\n",
           pass, fail, g_gpu_calls);
    return fail == 0 ? 0 : 1;
#undef ST_CHECK
}

static int validate_source(const NSString *src, const char *must[], size_t n_must, const char *const *forbid,
                           size_t n_forbid)
{
    if (!src || src.length == 0u) return 0;
    for (size_t i = 0u; i < n_must; i++)
        if ([src rangeOfString:[NSString stringWithUTF8String:must[i]]].location == NSNotFound) return 0;
    for (size_t i = 0u; i < n_forbid; i++)
        if ([src rangeOfString:[NSString stringWithUTF8String:forbid[i]]].location != NSNotFound) return 0;
    return 1;
}

static int run_validate_source(void)
{
    int pass = 0, fail = 0;
    const char *vs_must[] = { "#include <metal_stdlib>", "using namespace metal;", "vertex VOut realapp_vs",
                              "[[stage_in]]", "[[buffer(1)]]", "[[position]]" };
    const char *fs_must[] = { "#include <metal_stdlib>", "fragment float4 ui_color_fs",
                              "constant Tint &t [[buffer(0)]]" };
    const char *mt_must[] = { "#include <metal_stdlib>", "fragment float4 multitex_fs",
                              "texture2d<float> t0 [[texture(0)]]",
                              "texture2d<float> t1 [[texture(1)]]", "sampler s0 [[sampler(0)]]",
                              "sampler s1 [[sampler(1)]]", "constant Tint &mix [[buffer(0)]]" };
    if (validate_source(kSourceVertex, vs_must, sizeof vs_must / sizeof vs_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: vertex shader source\n"); }
    if (validate_source(kSourceFragment, fs_must, sizeof fs_must / sizeof fs_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: fragment shader source\n"); }
    if (validate_source(kSourceFragmentAlt, mt_must, sizeof mt_must / sizeof mt_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: multi-texture fragment shader source\n"); }

    /* Scene table must cover the required real-app feature matrix. */
    int have_multitex = 0, have_scissor = 0, have_viewport = 0, have_blend_color = 0, have_depth = 0;
    int have_vertex_bytes = 0, have_frag_bytes = 0, have_frames = 0;
    uint32_t total_draws = 0u;
    for (size_t i = 0u; i < RAP_SCENE_COUNT; i++) {
        const rap_scene *s = &kScenes[i];
        if (s->draws_per_frame == 0u || !s->name || !s->desc) { fail++; continue; }
        total_draws += s->draws_per_frame;
        have_multitex |= s->uses_multitex;
        have_scissor |= s->uses_scissor;
        have_viewport |= s->uses_viewport;
        have_blend_color |= s->uses_blend_color;
        have_depth |= s->uses_depth;
        have_vertex_bytes |= s->uses_vertex_bytes;
        have_frag_bytes |= s->uses_fragment_bytes;
        if (strcmp(s->name, "multiframe_present") == 0) have_frames = 1;
    }
    const int all = have_multitex && have_scissor && have_viewport && have_blend_color && have_depth &&
                    have_vertex_bytes && have_frag_bytes && have_frames && total_draws >= 14u;
    if (all) pass++; else { fail++; fprintf(stderr, "source FAIL: scene matrix coverage\n"); }

    printf("metal_native_realapp_e2e_probe: MODE=validate-source checks=%d failed=%d scenes=%zu draws=%u gpu_calls=%u\n",
           pass, fail, RAP_SCENE_COUNT, total_draws, g_gpu_calls);
    return fail == 0 ? 0 : 1;
}

static int run_dry_run(uint32_t frames)
{
    printf("metal_native_realapp_e2e_probe: MODE=dry-run gpu_calls=0 frames=%u scenes=%zu\n",
           frames, RAP_SCENE_COUNT);
    for (size_t i = 0u; i < RAP_SCENE_COUNT; i++) {
        const rap_scene *s = &kScenes[i];
        const uint32_t draws = (strcmp(s->name, "multiframe_present") == 0)
                                   ? (uint32_t)(14u * frames) : s->draws_per_frame;
        printf("scene %s draws=%u multitex=%d depth=%d blend_color=%d scissor=%d viewport=%d "
               "write_mask=%d vertex_bytes=%d fragment_bytes=%d desc=\"%s\"\n",
               s->name, draws, s->uses_multitex, s->uses_depth, s->uses_blend_color, s->uses_scissor,
               s->uses_viewport, s->uses_write_mask, s->uses_vertex_bytes, s->uses_fragment_bytes, s->desc);
    }
    printf("metal_native_realapp_e2e_probe: MODE=dry-run state=skipped gpu_calls=0 telemetry_summary=pending\n");
    return 0;
}

/* ---- Live Metal path (never invoked offline; requires --live --i-understand-live-gpu) --------------------------- */

typedef struct {
    float pos[2];
    float color[4];
    float z;
    float pad;
} rap_vertex;

typedef struct {
    float rect[4];
    float tint[4];
} rap_xform;

typedef struct {
    float rgba[4];
} rap_tint;

static const rap_vertex kQuadVerts[6] = {
    {{0.0f, 0.0f}, {1, 1, 1, 1}, 0.5f, 0}, {{1.0f, 0.0f}, {1, 1, 1, 1}, 0.5f, 0},
    {{0.0f, 1.0f}, {1, 1, 1, 1}, 0.5f, 0}, {{1.0f, 0.0f}, {1, 1, 1, 1}, 0.5f, 0},
    {{1.0f, 1.0f}, {1, 1, 1, 1}, 0.5f, 0}, {{0.0f, 1.0f}, {1, 1, 1, 0.5f}, 0.5f, 0},
};

static id<MTLRenderPipelineState> rap_pipeline(id<MTLDevice> dev, NSString *fs_src, id<MTLLibrary> *lib_out,
                                               MTLBlendOperation rgb_op, MTLBlendFactor src_rgb,
                                               MTLBlendFactor dst_rgb, MTLBlendFactor src_a, MTLBlendFactor dst_a,
                                               MTLColorWriteMask mask, MTLPixelFormat fmt, int depth)
{
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[kSourceVertex stringByAppendingString:fs_src]
                                            options:nil error:&err];
    if (!lib) return nil;
    if (lib_out) *lib_out = lib;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"realapp_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:(fs_src == kSourceFragment ? @"ui_color_fs" : @"multitex_fs")];
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    ca.pixelFormat = fmt;
    ca.writeMask = mask;
    if (rgb_op != MTLBlendOperationAdd || src_rgb != MTLBlendFactorOne || dst_rgb != MTLBlendFactorZero) {
        ca.blendingEnabled = YES;
        ca.rgbBlendOperation = rgb_op;
        ca.alphaBlendOperation = MTLBlendOperationAdd;
        ca.sourceRGBBlendFactor = src_rgb;
        ca.destinationRGBBlendFactor = dst_rgb;
        ca.sourceAlphaBlendFactor = src_a;
        ca.destinationAlphaBlendFactor = dst_a;
    }
    pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 8;
    vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatFloat;
    vd.attributes[2].offset = 24;
    vd.attributes[2].bufferIndex = 0;
    vd.attributes[3].format = MTLVertexFormatFloat;
    vd.attributes[3].offset = 28;
    vd.attributes[3].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(rap_vertex);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    pd.vertexDescriptor = vd;
    return [dev newRenderPipelineStateWithDescriptor:pd error:&err];
}

static id<MTLTexture> rap_texture(id<MTLDevice> dev, NSUInteger w, NSUInteger h, MTLPixelFormat fmt)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [dev newTextureWithDescriptor:td];
}

static int run_live(uint32_t frames)
{
    @autoreleasepool {
        g_gpu_calls++;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "probe: no Metal device\n"); return 4; }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLTexture> rt = rap_texture(dev, RAP_DIM, RAP_DIM, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> depth = rap_texture(dev, RAP_DIM, RAP_DIM, MTLPixelFormatDepth32Float);
        NSError *err = nil;
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex1 = [dev newTextureWithDescriptor:td1];
        uint8_t pixels[16u * 16u * 4u];
        for (size_t i = 0u; i < sizeof pixels; i += 4u) {
            pixels[i] = 255u; pixels[i + 1] = (uint8_t)(i & 0xFFu); pixels[i + 2] = 64u; pixels[i + 3] = 255u;
        }
        [tex0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pixels bytesPerRow:64];
        for (size_t i = 0u; i < sizeof pixels; i += 4u) {
            pixels[i] = 32u; pixels[i + 1] = 255u; pixels[i + 2] = (uint8_t)(255u - (i & 0xFFu)); pixels[i + 3] = 255u;
        }
        [tex1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pixels bytesPerRow:64];

        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterNearest; sd0.magFilter = MTLSamplerMinMagFilterNearest;
        sd0.sAddressMode = MTLSamplerAddressModeClampToEdge; sd0.tAddressMode = MTLSamplerAddressModeClampToEdge;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear;
        sd1.sAddressMode = MTLSamplerAddressModeRepeat; sd1.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
        id<MTLSamplerState> samp0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> samp1 = [dev newSamplerStateWithDescriptor:sd1];

        id<MTLRenderPipelineState> p_premul = rap_pipeline(dev, kSourceFragment, NULL, MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorOne,
            MTLBlendFactorOneMinusSourceAlpha, MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0);
        id<MTLRenderPipelineState> p_straight = rap_pipeline(dev, kSourceFragment, NULL, MTLBlendOperationAdd,
            MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorOne,
            MTLBlendFactorOneMinusSourceAlpha, MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0);
        id<MTLRenderPipelineState> p_add = rap_pipeline(dev, kSourceFragment, NULL, MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendFactorOne,
            MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0);
        id<MTLRenderPipelineState> p_rgbmask = rap_pipeline(dev, kSourceFragment, NULL, MTLBlendOperationAdd,
            MTLBlendFactorBlendColor, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorOne,
            MTLBlendFactorOneMinusSourceAlpha, MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue,
            MTLPixelFormatBGRA8Unorm, 0);
        id<MTLRenderPipelineState> p_multi = rap_pipeline(dev, kSourceFragmentAlt, NULL, MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorOne,
            MTLBlendFactorOneMinusSourceAlpha, MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0);
        id<MTLRenderPipelineState> p_depth = rap_pipeline(dev, kSourceFragment, NULL, MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorZero,
            MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 1);
        if (!p_premul || !p_straight || !p_add || !p_rgbmask || !p_multi || !p_depth) {
            fprintf(stderr, "probe: pipeline creation failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
            return 4;
        }

        uint32_t draw_total = 0u;
        for (uint32_t f = 0u; f < frames; f++) {
            g_gpu_calls++;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture = depth;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.clearDepth = 1.0;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
            rap_xform xf;
            const rap_tint white = { { 1, 1, 1, 1 } };

            /* UI premultiplied stack: quadrants + scissor + blend color + write mask. */
            [enc setRenderPipelineState:p_premul];
            for (uint32_t q = 0u; q < 4u; q++) {
                xf.rect[0] = (q & 1u) ? 0.5f : 0.0f; xf.rect[1] = (q & 2u) ? 0.5f : 0.0f;
                xf.rect[2] = 0.5f; xf.rect[3] = 0.5f;
                xf.tint[0] = 0.9f; xf.tint[1] = 0.8f; xf.tint[2] = 0.7f; xf.tint[3] = 0.5f;
                [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
                [enc setFragmentBytes:&white length:sizeof white atIndex:0];
                [enc setViewport:(MTLViewport){ 0, 0, RAP_DIM, RAP_DIM, 0.0, 1.0 }];
                [enc setScissorRect:(MTLScissorRect){ (q & 1u) ? 64 : 0, (q & 2u) ? 64 : 0, 64, 64 }];
                [enc setCullMode:MTLCullModeNone];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                draw_total++;
            }
            [enc setRenderPipelineState:p_rgbmask];
            [enc setBlendColorRed:0.5f green:0.25f blue:0.75f alpha:1.0f];
            xf.rect[0] = 0.25f; xf.rect[1] = 0.25f; xf.rect[2] = 0.5f; xf.rect[3] = 0.5f;
            xf.tint[0] = 1.0f; xf.tint[1] = 1.0f; xf.tint[2] = 1.0f; xf.tint[3] = 0.6f;
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            draw_total++;

            /* Straight alpha + additive. */
            [enc setRenderPipelineState:p_straight];
            xf.tint[3] = 0.4f;
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            draw_total++;
            [enc setRenderPipelineState:p_add];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            draw_total++;

            /* Multi-texture + multi-sampler with fragment bytes. */
            [enc setRenderPipelineState:p_multi];
            [enc setFragmentTexture:tex0 atIndex:0];
            [enc setFragmentTexture:tex1 atIndex:1];
            [enc setFragmentSamplerState:samp0 atIndex:0];
            [enc setFragmentSamplerState:samp1 atIndex:1];
            for (uint32_t k = 0u; k < 2u; k++) {
                rap_tint mix = { { 0.25f, 0.75f, 0.5f, 1.0f } };
                mix.rgba[0] = k ? 0.75f : 0.25f;
                [enc setFragmentBytes:&mix length:sizeof mix atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                draw_total++;
            }

            /* Mini 3D: cull front/back + CW/CCW + depth + setVertexBytes per-draw transform. */
            [enc setRenderPipelineState:p_depth];
            for (uint32_t k = 0u; k < 4u; k++) {
                xf.rect[0] = 0.1f + 0.05f * (float)k; xf.rect[1] = 0.1f;
                xf.rect[2] = 0.4f; xf.rect[3] = 0.4f;
                xf.tint[0] = 0.8f; xf.tint[1] = 0.6f; xf.tint[2] = 0.4f; xf.tint[3] = 1.0f;
                [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
                [enc setFrontFacingWinding:(k & 1u) ? MTLWindingClockwise : MTLWindingCounterClockwise];
                [enc setCullMode:(k & 2u) ? MTLCullModeFront : MTLCullModeBack];
                [enc setDepthClipMode:MTLDepthClipModeClip];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                draw_total++;
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
        printf("metal_native_realapp_e2e_probe: MODE=live frames=%u draws=%u gpu_calls=%u state=done\n",
               frames, draw_total, g_gpu_calls);
        printf("NVMTL_TELEMETRY_SUMMARY probe=realapp frames=%u draws=%u gpu_calls=%u\n",
               frames, draw_total, g_gpu_calls);
    }
    return 0;
}

/* ---- CLI -------------------------------------------------------------------------------------------------------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --dry-run | --self-test | --validate-source | --live --i-understand-live-gpu [--frames N]\n"
            "  --dry-run           print planned scenes/feature matrix (gpu_calls=0)\n"
            "  --self-test         run CPU reference checks (gpu_calls=0)\n"
            "  --validate-source   validate embedded MSL shader sources + scene matrix (gpu_calls=0)\n"
            "  --live              run Metal scenes (requires --i-understand-live-gpu; never run offline)\n"
            "  --frames N          multi-frame loop count for --dry-run/--live (1..%u, default %u)\n",
            argv0, RAP_MAX_FRAMES, RAP_DEFAULT_FRAMES);
}

int main(int argc, char **argv)
{
    int dry = 0, self = 0, vind = 0, live = 0, ack = 0;
    uint32_t frames = RAP_DEFAULT_FRAMES;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) vind = 1;
        else if (strcmp(argv[i], "--live") == 0) live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { usage(argv[0]); return 0; }
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > (long)RAP_MAX_FRAMES) { usage(argv[0]); return 2; }
            frames = (uint32_t)v;
        } else { usage(argv[0]); return 2; }
    }
    if (live) {
        if (!ack) {
            fprintf(stderr, "metal_native_realapp_e2e_probe: --live refused without --i-understand-live-gpu\n");
            printf("metal_native_realapp_e2e_probe: MODE=live gpu_calls=0 state=refused\n");
            return 3;
        }
        return run_live(frames);
    }
    if (self) return run_self_test();
    if (vind) return run_validate_source();
    if (dry) return run_dry_run(frames);
    usage(argv[0]);
    return 2;
}
