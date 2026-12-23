/*
 * metal_realapp_mtkview_probe.m - Wave 16 W16-NM3 (Item 266): minimal MTKView / CAMetalLayer real-app
 * harness for the Native Render G2 opt-in stack (private depth + sRGB drawable + multiple pipelines and
 * draws per frame).
 *
 * SPDX-License-Identifier: MIT
 *
 * Purpose: exercise the real-app MetalKit path a macOS app uses (MTKView -> CAMetalLayer ->
 * BGRA8Unorm_sRGB drawable + MTLPixelFormatDepth32Float private depth texture) with several render
 * pipelines and multiple draws inside one render encoder per frame. Native Render G2 either executes
 * the frame natively (eligible 1x drawable + depth) or fails closed to RADV with an explicit refusal
 * reason bucket; the app must never crash and must present every frame.
 *
 * Strictly offline-first:
 *   --help / --dry-run / --self-test / --validate-source exit 0 WITHOUT calling MTKView, NSApplication
 *   or any other Metal/AppKit entry point (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *
 * Exit codes: 0 pass/offline, 1 self-test/pixel failure, 2 usage error, 3 live refused, 4 Metal/AppKit
 * setup failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework MetalKit \
 *       -framework AppKit -framework QuartzCore -framework Foundation \
 *       tools/metal_realapp_mtkview_probe.m -o build/tools/metal_realapp_mtkview_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <AppKit/AppKit.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MTKP_DIM             128u
#define MTKP_DEFAULT_FRAMES  8u
#define MTKP_MAX_FRAMES      64u
#define MTKP_DRAWABLE_POOL   3u
#define MTKP_G2_FB_UNSUPPORTED_MSAA    (1ull << 10) /* 0x400 */
#define MTKP_G2_FB_UNSUPPORTED_RESOLVE (1ull << 11) /* 0x800 */

static uint32_t g_gpu_calls = 0u;

/* ---- Embedded MSL sources (each self-contained with exactly one struct VOut) ------------------------------------ */

static NSString *const kMtkSourceVertex = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VIn { float4 pos [[attribute(0)]]; float4 color [[attribute(1)]]; };\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Xform { float4 rect; float4 tint; };\n"
"vertex VOut mtk_vs(VIn in [[stage_in]], constant Xform &x [[buffer(1)]]) {\n"
"    VOut o;\n"
"    float2 p = float2(in.pos.x * x.rect.z + x.rect.x, in.pos.y * x.rect.w + x.rect.y);\n"
"    o.pos = float4(p * 2.0 - 1.0, in.pos.z, 1.0);\n"
"    o.color = in.color * x.tint;\n"
"    o.uv = in.pos.xy;\n"
"    return o;\n"
"}\n";

static NSString *const kMtkSourceFragmentOpaque = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Tint { float4 rgba; };\n"
"fragment float4 mtk_opaque_fs(VOut in [[stage_in]], constant Tint &t [[buffer(0)]]) {\n"
"    return in.color * t.rgba;\n"
"}\n";

static NSString *const kMtkSourceFragmentPremul = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Tint { float4 rgba; };\n"
"fragment float4 mtk_premul_fs(VOut in [[stage_in]], constant Tint &t [[buffer(0)]]) {\n"
"    float4 c = in.color * t.rgba;\n"
"    return float4(c.rgb * c.a, c.a);\n"
"}\n";

static NSString *const kMtkSourceFragmentDepth = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct Tint { float4 rgba; };\n"
"fragment float4 mtk_depth_fs(VOut in [[stage_in]], constant Tint &t [[buffer(0)]]) {\n"
"    return in.color * t.rgba;\n"
"}\n";

/* ---- Offline policy + CPU reference math ------------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *desc;
    uint32_t    draws;
    int         has_depth;
    int         premul_blend;
} mtk_pipeline_plan;

static const mtk_pipeline_plan kMtkPipelines[3] = {
    { "mtk_opaque_ui", "opaque BGRA8_sRGB UI quads (color-only pass)", 2u, 0, 0 },
    { "mtk_premul_ui", "premultiplied alpha stack (One / OneMinusSrcAlpha)", 2u, 0, 1 },
    { "mtk_depth3d",   "depth-tested 3D quads (D32F private depth, LessEqual, write)", 2u, 1, 0 },
};
#define MTKP_PIPELINE_COUNT (sizeof kMtkPipelines / sizeof kMtkPipelines[0])

typedef struct {
    MTLPixelFormat colorFormat;
    MTLPixelFormat depthFormat;
    MTLStorageMode depthStorage;
    NSUInteger     sampleCount;
    NSUInteger     drawables;
} mtk_view_contract;

static mtk_view_contract mtk_planned_contract(int msaa4x)
{
    mtk_view_contract c;
    c.colorFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    c.depthFormat = MTLPixelFormatDepth32Float;
    c.depthStorage = MTLStorageModePrivate;
    c.sampleCount = msaa4x ? 4u : 1u;
    c.drawables = MTKP_DRAWABLE_POOL;
    return c;
}

static int mtk_contract_valid(const mtk_view_contract *c)
{
    if (!c) return 0;
    if (c->colorFormat != MTLPixelFormatBGRA8Unorm_sRGB) return 0;
    if (c->depthFormat != MTLPixelFormatDepth32Float) return 0;
    if (c->depthStorage != MTLStorageModePrivate) return 0;
    if (c->sampleCount != 1u) return 0; /* 4x MSAA is deferred to Wave 17 (G2 fail-closed 0x400) */
    if (c->drawables == 0u || c->drawables > 4u) return 0;
    return 1;
}

static uint64_t mtk_classify_msaa_refusal(uint32_t sample_count, int has_resolve)
{
    if (sample_count <= 1u) return 0ull;
    return has_resolve ? MTKP_G2_FB_UNSUPPORTED_RESOLVE : MTKP_G2_FB_UNSUPPORTED_MSAA;
}

static uint32_t mtk_planned_draws_per_frame(void)
{
    uint32_t n = 0u;
    for (size_t i = 0u; i < MTKP_PIPELINE_COUNT; i++) n += kMtkPipelines[i].draws;
    return n;
}

static float mtk_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static void mtk_ref_premul(const float src[4], float dst[4])
{
    const float a = mtk_clamp01(src[3]);
    for (int i = 0; i < 4; i++) dst[i] = mtk_clamp01(src[i] + dst[i] * (1.0f - a));
}

static double mtk_srgb_encode(double lin)
{
    lin = lin < 0.0 ? 0.0 : (lin > 1.0 ? 1.0 : lin);
    const double s = (lin <= 0.0031308) ? (lin * 12.92) : (1.055 * pow(lin, 1.0 / 2.4) - 0.055);
    return s < 0.0 ? 0.0 : (s > 1.0 ? 1.0 : s);
}

/* ---- Offline modes (gpu_calls = 0) ------------------------------------------------------------------------------ */

static int run_self_test(void)
{
    int pass = 0, fail = 0;
#define MTK_CHECK(c, m) do { if (c) pass++; else { fail++; fprintf(stderr, "self-test FAIL: %s\n", m); } } while (0)
    const mtk_view_contract ok = mtk_planned_contract(0);
    MTK_CHECK(mtk_contract_valid(&ok), "planned 1x MTKView contract valid");
    const mtk_view_contract msaa = mtk_planned_contract(1);
    MTK_CHECK(!mtk_contract_valid(&msaa), "planned 4x MSAA MTKView contract refused fail-closed");
    MTK_CHECK(mtk_classify_msaa_refusal(4u, 0) == MTKP_G2_FB_UNSUPPORTED_MSAA, "4x MSAA classifies 0x400");
    MTK_CHECK(mtk_classify_msaa_refusal(4u, 1) == MTKP_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA resolve classifies 0x800");
    MTK_CHECK(mtk_classify_msaa_refusal(1u, 1) == 0ull, "1x no MSAA refusal");
    MTK_CHECK(mtk_planned_draws_per_frame() == 6u, "planned 6 draws/frame across 3 pipelines");
    {
        int ui = 0, premul = 0, depth = 0;
        for (size_t i = 0u; i < MTKP_PIPELINE_COUNT; i++) {
            if (kMtkPipelines[i].draws == 0u) fail++;
            ui |= !kMtkPipelines[i].has_depth && !kMtkPipelines[i].premul_blend;
            premul |= kMtkPipelines[i].premul_blend;
            depth |= kMtkPipelines[i].has_depth;
        }
        MTK_CHECK(ui && premul && depth, "pipeline matrix covers opaque / premul / depth");
    }
    {
        float dst[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
        const float src[4] = { 0.5f, 0.1f, 0.0f, 0.5f };
        mtk_ref_premul(src, dst);
        MTK_CHECK(fabsf(dst[0] - 0.6f) < 1e-5f && fabsf(dst[3] - 1.0f) < 1e-5f, "premul reference blend");
    }
    MTK_CHECK(fabs(mtk_srgb_encode(0.5) - 0.7353569830524495) < 1e-6 && mtk_srgb_encode(0.0) == 0.0 &&
              fabs(mtk_srgb_encode(1.0) - 1.0) < 1e-9, "sRGB drawable transfer reference");
    MTK_CHECK(ok.colorFormat == MTLPixelFormatBGRA8Unorm_sRGB && ok.depthFormat == MTLPixelFormatDepth32Float &&
              ok.depthStorage == MTLStorageModePrivate, "sRGB drawable + private D32F depth contract");
    printf("metal_realapp_mtkview_probe: MODE=self-test checks=%d failed=%d gpu_calls=%u\n",
           pass, fail, g_gpu_calls);
    return fail == 0 ? 0 : 1;
#undef MTK_CHECK
}

static int validate_source(const NSString *src, const char *must[], size_t n_must)
{
    if (!src || src.length == 0u) return 0;
    for (size_t i = 0u; i < n_must; i++)
        if ([src rangeOfString:[NSString stringWithUTF8String:must[i]]].location == NSNotFound) return 0;
    return 1;
}

static int run_validate_source(void)
{
    int pass = 0, fail = 0;
    const char *vs_must[] = { "#include <metal_stdlib>", "using namespace metal;", "vertex VOut mtk_vs",
                              "[[stage_in]]", "[[buffer(1)]]", "[[position]]" };
    const char *op_must[] = { "#include <metal_stdlib>", "fragment float4 mtk_opaque_fs",
                              "constant Tint &t [[buffer(0)]]" };
    const char *pm_must[] = { "#include <metal_stdlib>", "fragment float4 mtk_premul_fs",
                              "constant Tint &t [[buffer(0)]]" };
    const char *dp_must[] = { "#include <metal_stdlib>", "fragment float4 mtk_depth_fs",
                              "constant Tint &t [[buffer(0)]]" };
    if (validate_source(kMtkSourceVertex, vs_must, sizeof vs_must / sizeof vs_must[0])) pass++;
    else { fail++; fprintf(stderr, "source FAIL: vertex shader source\n"); }
    if (validate_source(kMtkSourceFragmentOpaque, op_must, sizeof op_must / sizeof op_must[0])) pass++;
    else { fail++; fprintf(stderr, "source FAIL: opaque fragment source\n"); }
    if (validate_source(kMtkSourceFragmentPremul, pm_must, sizeof pm_must / sizeof pm_must[0])) pass++;
    else { fail++; fprintf(stderr, "source FAIL: premul fragment source\n"); }
    if (validate_source(kMtkSourceFragmentDepth, dp_must, sizeof dp_must / sizeof dp_must[0])) pass++;
    else { fail++; fprintf(stderr, "source FAIL: depth fragment source\n"); }
    const int matrix_ok = (MTKP_PIPELINE_COUNT == 3u) && (mtk_planned_draws_per_frame() >= 5u);
    if (matrix_ok) pass++; else { fail++; fprintf(stderr, "source FAIL: pipeline matrix coverage\n"); }
    printf("metal_realapp_mtkview_probe: MODE=validate-source checks=%d failed=%d pipelines=%zu draws=%u "
           "gpu_calls=%u\n", pass, fail, MTKP_PIPELINE_COUNT, mtk_planned_draws_per_frame(), g_gpu_calls);
    return fail == 0 ? 0 : 1;
}

static int run_dry_run(uint32_t frames)
{
    printf("metal_realapp_mtkview_probe: MODE=dry-run gpu_calls=0 frames=%u dim=%u pipelines=%zu "
           "draws_per_frame=%u\n", frames, MTKP_DIM, MTKP_PIPELINE_COUNT, mtk_planned_draws_per_frame());
    for (size_t i = 0u; i < MTKP_PIPELINE_COUNT; i++) {
        const mtk_pipeline_plan *p = &kMtkPipelines[i];
        printf("pipeline %s draws=%u depth=%d premul=%d desc=\"%s\"\n",
               p->name, p->draws, p->has_depth, p->premul_blend, p->desc);
    }
    printf("mtkview_plan: view=MTKView layer=CAMetalLayer color_format=BGRA8Unorm_sRGB depth_format=Depth32Float "
           "depth_storage=MTLStorageModePrivate depth_store_action=Store sample_count=1 drawable_pool=%u "
           "resize=1 msaa4x_mask=0x%llx gpu_calls=0\n",
           MTKP_DRAWABLE_POOL, (unsigned long long)MTKP_G2_FB_UNSUPPORTED_MSAA);
    printf("metal_realapp_mtkview_probe: MODE=dry-run state=skipped gpu_calls=0 telemetry_summary=pending\n");
    return 0;
}

/* ---- Live MTKView path (owner-gated --live --i-understand-live-gpu only) ---------------------------------------- */

typedef struct {
    float pos[4];
    float color[4];
} mtk_vertex;
_Static_assert(sizeof(mtk_vertex) == 32u, "mtk_vertex must be 32 bytes");

typedef struct {
    float rect[4];
    float tint[4];
} mtk_xform;

typedef struct {
    float rgba[4];
} mtk_tint;

static const mtk_vertex kMtkQuadVerts[6] = {
    {{ 0.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 0.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 0.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
};

static const char *mtk_err_desc(NSError *err)
{
    if (!err) return "(no NSError)";
    const char *d = err.localizedDescription.UTF8String;
    return (d && d[0]) ? d : "(empty error description)";
}

@interface MTKProbeRenderer : NSObject <MTKViewDelegate>
@property (nonatomic, strong) id<MTLDevice> device;
@property (nonatomic, strong) id<MTLCommandQueue> queue;
@property (nonatomic, strong) id<MTLRenderPipelineState> pOpaque;
@property (nonatomic, strong) id<MTLRenderPipelineState> pPremul;
@property (nonatomic, strong) id<MTLRenderPipelineState> pDepth;
@property (nonatomic, strong) id<MTLDepthStencilState> dsLe;
@property (nonatomic, assign) uint32_t framesDone;
@property (nonatomic, assign) uint32_t framesTarget;
@property (nonatomic, assign) uint32_t draws;
@property (nonatomic, assign) uint32_t presents;
@end

@implementation MTKProbeRenderer

static id<MTLRenderPipelineState> mtk_pipeline(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs,
                                               MTLPixelFormat fmt, int depth, int premul, NSError **err_out)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.rasterSampleCount = 1;
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    ca.pixelFormat = fmt;
    ca.writeMask = MTLColorWriteMaskAll;
    ca.blendingEnabled = premul ? YES : NO;
    ca.rgbBlendOperation = MTLBlendOperationAdd;
    ca.alphaBlendOperation = MTLBlendOperationAdd;
    ca.sourceRGBBlendFactor = MTLBlendFactorOne;
    ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
    ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(mtk_vertex);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;
    pd.vertexDescriptor = vd;
    NSError *e = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!pso) {
        fprintf(stderr, "mtkview_probe: pipeline creation failed: %s\n", mtk_err_desc(e));
        if (err_out) *err_out = e;
    }
    return pso;
}

- (BOOL)setupWithDevice:(id<MTLDevice>)dev
{
    self.device = dev;
    self.queue = [dev newCommandQueue];
    if (!self.queue) return NO;
    NSError *e = nil;
    id<MTLLibrary> vlib = [dev newLibraryWithSource:kMtkSourceVertex options:nil error:&e];
    if (!vlib) { fprintf(stderr, "mtkview_probe: library[vertex] failed: %s\n", mtk_err_desc(e)); return NO; }
    id<MTLLibrary> olib = [dev newLibraryWithSource:kMtkSourceFragmentOpaque options:nil error:&e];
    if (!olib) { fprintf(stderr, "mtkview_probe: library[fragment_opaque] failed: %s\n", mtk_err_desc(e)); return NO; }
    id<MTLLibrary> plib = [dev newLibraryWithSource:kMtkSourceFragmentPremul options:nil error:&e];
    if (!plib) { fprintf(stderr, "mtkview_probe: library[fragment_premul] failed: %s\n", mtk_err_desc(e)); return NO; }
    id<MTLLibrary> dlib = [dev newLibraryWithSource:kMtkSourceFragmentDepth options:nil error:&e];
    if (!dlib) { fprintf(stderr, "mtkview_probe: library[fragment_depth] failed: %s\n", mtk_err_desc(e)); return NO; }
    id<MTLFunction> vs = [vlib newFunctionWithName:@"mtk_vs"];
    id<MTLFunction> fo = [olib newFunctionWithName:@"mtk_opaque_fs"];
    id<MTLFunction> fp = [plib newFunctionWithName:@"mtk_premul_fs"];
    id<MTLFunction> fd = [dlib newFunctionWithName:@"mtk_depth_fs"];
    if (!vs || !fo || !fp || !fd) return NO;
    self.pOpaque = mtk_pipeline(dev, vs, fo, MTLPixelFormatBGRA8Unorm_sRGB, 0, 0, &e);
    self.pPremul = mtk_pipeline(dev, vs, fp, MTLPixelFormatBGRA8Unorm_sRGB, 0, 1, &e);
    self.pDepth = mtk_pipeline(dev, vs, fd, MTLPixelFormatBGRA8Unorm_sRGB, 1, 0, &e);
    if (!self.pOpaque || !self.pPremul || !self.pDepth) return NO;
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
    dsd.depthWriteEnabled = YES;
    self.dsLe = [dev newDepthStencilStateWithDescriptor:dsd];
    return self.dsLe != nil;
}

- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size
{
    (void)view;
    (void)size;
}

- (void)drawInMTKView:(MTKView *)view
{
    /* MTKView-driven draw callback (used only if the view is unpaused externally). */
    (void)[self encodeFrameIntoView:view];
}

/* Explicit single-frame encode used by the live driver below (three pipelines, six draws). */
- (BOOL)encodeFrameIntoView:(MTKView *)view
{
    id<CAMetalDrawable> dr = [view currentDrawable];
    if (!dr || !dr.texture) return NO;
    /* Wave 17 W17-NM1: make frame-1 drawable vs depth dimension parity observable so a transient
     * drawable/depth size disagreement can be diagnosed empirically (never silently assumed). */
    {
        id<MTLTexture> dtex = view.depthStencilTexture;
        const CGSize dsz = view.drawableSize;
        fprintf(stderr, "mtkview_probe: frame=%u drawable_w=%lu drawable_h=%lu depth_w=%lu depth_h=%lu "
                        "drawableSize=%gx%g\n",
                self.framesDone, (unsigned long)dr.texture.width, (unsigned long)dr.texture.height,
                (unsigned long)(dtex ? dtex.width : 0u), (unsigned long)(dtex ? dtex.height : 0u),
                (double)dsz.width, (double)dsz.height);
    }
    id<MTLCommandBuffer> cb = [self.queue commandBuffer];
    if (!cb) return NO;
    MTLRenderPassDescriptor *rp = view.currentRenderPassDescriptor;
    if (!rp) return NO;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return NO;
    const mtk_tint white = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    const CGSize sz = view.drawableSize;
    const MTLViewport vp = { 0.0, 0.0, (double)sz.width, (double)sz.height, 0.0, 1.0 };
    const MTLScissorRect sc = { 0u, 0u, (NSUInteger)sz.width, (NSUInteger)sz.height };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBytes:kMtkQuadVerts length:sizeof kMtkQuadVerts atIndex:0];

    /* Pipeline 1: opaque UI quads. */
    [enc setRenderPipelineState:self.pOpaque];
    [enc setFragmentBytes:&white length:sizeof white atIndex:0];
    for (uint32_t k = 0u; k < 2u; k++) {
        mtk_xform x = { { k ? 0.5f : 0.0f, 0.0f, 0.5f, 0.5f }, { 0.8f, 0.2f, 0.2f, 1.0f } };
        [enc setVertexBytes:&x length:sizeof x atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        self.draws++;
    }
    /* Pipeline 2: premultiplied alpha stack. */
    [enc setRenderPipelineState:self.pPremul];
    [enc setFragmentBytes:&white length:sizeof white atIndex:0];
    for (uint32_t k = 0u; k < 2u; k++) {
        mtk_xform x = { { 0.25f, 0.25f, 0.5f, 0.5f }, { 0.2f, 0.6f, 0.8f, 0.5f } };
        [enc setVertexBytes:&x length:sizeof x atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        self.draws++;
    }
    /* Pipeline 3: depth-tested 3D quads (private D32F depth attachment). */
    [enc setRenderPipelineState:self.pDepth];
    [enc setDepthStencilState:self.dsLe];
    [enc setFragmentBytes:&white length:sizeof white atIndex:0];
    for (uint32_t k = 0u; k < 2u; k++) {
        mtk_xform x = { { 0.0f, 0.5f, 0.5f, 0.5f }, { 0.2f, 0.8f, 0.2f, 1.0f } };
        x.tint[3] = k ? 0.8f : 1.0f;
        [enc setVertexBytes:&x length:sizeof x atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        self.draws++;
    }
    [enc endEncoding];
    [cb presentDrawable:dr];
    [cb commit];
    g_gpu_calls++;
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusError) {
        fprintf(stderr, "mtkview_probe: command buffer error: %s\n", mtk_err_desc(cb.error));
        return NO;
    }
    self.presents++;
    self.framesDone++;
    return YES;
}
@end

static int run_live(uint32_t frames)
{
    @autoreleasepool {
        g_gpu_calls++;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "mtkview_probe: MTLCreateSystemDefaultDevice returned nil\n");
            return 4;
        }
        const mtk_view_contract contract = mtk_planned_contract(0);
        if (!mtk_contract_valid(&contract)) return 4;

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        const NSRect rect = NSMakeRect(0.0, 0.0, (CGFloat)MTKP_DIM, (CGFloat)MTKP_DIM);
        NSWindow *win = [[NSWindow alloc] initWithContentRect:rect
                                                    styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        if (!win) { fprintf(stderr, "mtkview_probe: NSWindow creation failed\n"); return 4; }
        MTKView *view = [[MTKView alloc] initWithFrame:rect device:dev];
        if (!view) { fprintf(stderr, "mtkview_probe: MTKView creation failed\n"); return 4; }
        view.colorPixelFormat = contract.colorFormat;
        view.depthStencilPixelFormat = contract.depthFormat;
        view.depthStencilStorageMode = contract.depthStorage;
        view.sampleCount = contract.sampleCount;
        view.framebufferOnly = YES;
        /* Wave 17 W17-NM1: pin the drawable to the exact requested size before ordering the window so a
         * backing-scale auto-resize cannot desynchronise the lazily created depth texture on frame 1. */
        view.autoResizeDrawable = NO;
        view.drawableSize = CGSizeMake((CGFloat)MTKP_DIM, (CGFloat)MTKP_DIM);
        view.clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
        view.paused = YES;
        view.enableSetNeedsDisplay = NO;

        MTKProbeRenderer *r = [MTKProbeRenderer new];
        if (![r setupWithDevice:dev]) {
            fprintf(stderr, "mtkview_probe: renderer setup failed\n");
            return 4;
        }
        r.framesTarget = frames;
        view.delegate = r;
        win.contentView = view;
        [win makeKeyAndOrderFront:nil];

        for (uint32_t f = 0u; f < frames; f++) {
            MTKProbeRenderer *rr = r;
            if (![rr encodeFrameIntoView:view]) {
                fprintf(stderr, "mtkview_probe: frame %u encode failed\n", f);
                return 4;
            }
        }
        printf("metal_realapp_mtkview_probe: MODE=live frames=%u presents=%u draws=%u pipelines=%zu "
               "color_format=BGRA8Unorm_sRGB depth_format=Depth32Float depth_storage=Private gpu_calls=%u state=done\n",
               frames, r.presents, r.draws, MTKP_PIPELINE_COUNT, g_gpu_calls);
        [win orderOut:nil];
        return (r.presents == frames) ? 0 : 1;
    }
}

/* ---- CLI -------------------------------------------------------------------------------------------------------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --dry-run | --self-test | --validate-source | --live --i-understand-live-gpu [--frames N]\n"
            "  --dry-run           print planned MTKView contract, pipelines and draw counts (gpu_calls=0)\n"
            "  --self-test         run CPU contract + reference checks (gpu_calls=0)\n"
            "  --validate-source   validate embedded MSL shader sources + pipeline matrix (gpu_calls=0)\n"
            "  --live              run the MTKView app (requires --i-understand-live-gpu; never run offline)\n"
            "  --frames N          frame loop count (1..%u, default %u)\n",
            argv0, MTKP_MAX_FRAMES, MTKP_DEFAULT_FRAMES);
}

int main(int argc, char **argv)
{
    int dry = 0, self = 0, vind = 0, live = 0, ack = 0;
    uint32_t frames = MTKP_DEFAULT_FRAMES;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) vind = 1;
        else if (strcmp(argv[i], "--live") == 0) live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { usage(argv[0]); return 0; }
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > (long)MTKP_MAX_FRAMES) { usage(argv[0]); return 2; }
            frames = (uint32_t)v;
        } else { usage(argv[0]); return 2; }
    }
    if (live) {
        if (!ack) {
            fprintf(stderr, "metal_realapp_mtkview_probe: --live refused without --i-understand-live-gpu\n");
            printf("metal_realapp_mtkview_probe: MODE=live gpu_calls=0 state=refused\n");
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
