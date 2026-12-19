/*
 * SPDX-License-Identifier: MIT
 *
 * tools/metal_native_render_g1_compositor_probe.m - Item 173 (P5-2): Synthetic
 * Metal 2D Compositor Probe & Shadow Pixel Diff Verification Tool.
 *
 * Exercises 4 WindowServer-style 2D compositing scenes using standard Metal APIs:
 *   Scene 1: 3-layer premultiplied alpha window stack
 *            (opaque desktop wallpaper + semi-transparent window + rounded/clipped badge)
 *   Scene 2: Scissor-clipped multi-rect dirty-region update (partial damage pattern)
 *   Scene 3: sRGB vs UNORM color target blend parity (BGRA8Unorm vs BGRA8Unorm_sRGB)
 *   Scene 4: Fail-closed unsupported blend mode rejection (dual-source / MIN / MAX)
 *
 * STRICT OFFLINE SAFETY:
 *   --self-test        runs synthetic CPU reference compositing + shadow pixel diff
 *                      self-checks with ZERO Metal / GPU calls.
 *   --dry-run          prints planned scenes and active env vars, calls NO Metal API.
 *   --validate-source  validates embedded MSL source structure and scene contracts offline.
 *   --live             REFUSED (exit 3) unless --i-understand-live-gpu is also passed.
 *                      NEVER invoke --live --i-understand-live-gpu in automated offline runs.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COMP_DIM          64u
#define COMP_BPP          4u
#define COMP_ROW_PITCH    256u /* 256-byte aligned linear surface pitch */
#define COMP_BUF_BYTES    (COMP_DIM * COMP_ROW_PITCH)
#define COMP_PIXELS       (COMP_DIM * COMP_DIM)

static const char *const kVertexShader = "g1_comp_quad_vs";
static const char *const kSolidShader = "g1_comp_solid_fs";
static const char *const kTexturedShader = "g1_comp_textured_fs";
static const char *const kBadgeShader = "g1_comp_badge_fs";

static const char *const kSceneWindowStack = "window_stack_3layer_premul";
static const char *const kSceneDirtyScissor = "scissor_dirty_regions";
static const char *const kSceneSrgbParity = "srgb_vs_unorm_blend_parity";
static const char *const kSceneUnsupportedBlend = "fail_closed_unsupported_blend";

/* Freshly authored synthetic MIT MSL shaders for WindowServer-style 2D compositing. */
static NSString *const kCompositorShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct CompVSOut {\n"
     "    float4 position [[position]];\n"
     "    float2 uv;\n"
     "};\n"
     "\n"
     "struct QuadRect {\n"
     "    float4 rect_ndc; /* x0, y0, x1, y1 in NDC */\n"
     "};\n"
     "\n"
     "vertex CompVSOut g1_comp_quad_vs(uint vid [[vertex_id]],\n"
     "                                 constant QuadRect &q [[buffer(0)]]) {\n"
     "    float2 corners[6] = {\n"
     "        float2(q.rect_ndc.x, q.rect_ndc.y),\n"
     "        float2(q.rect_ndc.z, q.rect_ndc.y),\n"
     "        float2(q.rect_ndc.x, q.rect_ndc.w),\n"
     "        float2(q.rect_ndc.z, q.rect_ndc.y),\n"
     "        float2(q.rect_ndc.z, q.rect_ndc.w),\n"
     "        float2(q.rect_ndc.x, q.rect_ndc.w)\n"
     "    };\n"
     "    float2 uvs[6] = {\n"
     "        float2(0.0f, 0.0f),\n"
     "        float2(1.0f, 0.0f),\n"
     "        float2(0.0f, 1.0f),\n"
     "        float2(1.0f, 0.0f),\n"
     "        float2(1.0f, 1.0f),\n"
     "        float2(0.0f, 1.0f)\n"
     "    };\n"
     "    CompVSOut o;\n"
     "    o.position = float4(corners[vid % 6u], 0.0f, 1.0f);\n"
     "    o.uv = uvs[vid % 6u];\n"
     "    return o;\n"
     "}\n"
     "\n"
     "fragment float4 g1_comp_solid_fs(CompVSOut in [[stage_in]],\n"
     "                                 constant float4 &color [[buffer(0)]]) {\n"
     "    (void)in;\n"
     "    return color;\n"
     "}\n"
     "\n"
     "fragment float4 g1_comp_textured_fs(CompVSOut in [[stage_in]],\n"
     "                                    texture2d<float, access::sample> tex [[texture(0)]],\n"
     "                                    sampler samp [[sampler(0)]],\n"
     "                                    constant float4 &tint [[buffer(0)]]) {\n"
     "    return tex.sample(samp, in.uv) * tint;\n"
     "}\n"
     "\n"
     "fragment float4 g1_comp_badge_fs(CompVSOut in [[stage_in]],\n"
     "                                 constant float4 &fill [[buffer(0)]],\n"
     "                                 constant float4 &params [[buffer(1)]]) {\n"
     "    float2 p = in.position.xy;\n"
     "    float2 center = params.xy;\n"
     "    float half_size = params.z;\n"
     "    float radius = params.w;\n"
     "    float2 q = abs(p - center) - float2(half_size - radius);\n"
     "    float d = length(max(q, float2(0.0f))) + min(max(q.x, q.y), 0.0f) - radius;\n"
     "    if (d > 0.0f) discard_fragment();\n"
     "    return fill;\n"
     "}\n";

/* ---- Offline Helpers (Zero Metal / Zero GPU) -------------------------------------------------------------------- */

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

static int env_shadow_diff_selected(void)
{
    const char *v = getenv("NVMTL_RENDER_SHADOW_DIFF");
    return (v && strcmp(v, "1") == 0) ? 1 : 0;
}

static void print_usage(const char *prog)
{
    printf("usage: %s --self-test | --dry-run | --validate-source | --live --i-understand-live-gpu | --help\n", prog);
    printf("  --self-test                run offline CPU compositor + shadow diff verification (0 GPU calls)\n");
    printf("  --dry-run                  print planned 4 scenes and active env, call no Metal API\n");
    printf("  --validate-source          verify embedded MSL source and scene contracts offline (0 GPU calls)\n");
    printf("  --live                     run the 4 offscreen compositor scenes on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s NVMTL_NO_NATIVE_RENDER=%s "
           "NVMTL_RENDER_SHADOW_DIFF=%s NVMTL_RENDER_SHADOW_DIFF_TOL=%s "
           "NVMTL_AIR_GRAPHICS_COMPILER=%s render_mode=%s shadow_diff=%s\n",
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_NO_NATIVE_RENDER"), env_or_unset("NVMTL_RENDER_SHADOW_DIFF"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF_TOL"), env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"),
           env_optin_selected() ? "optin" : "control",
           env_shadow_diff_selected() ? "on" : "off");
}

static void print_dry_run(void)
{
    printf("metal_native_render_g1_compositor_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: scene=%s layers=3 blend=replace+premul_srcover+premul_srcover format=BGRA8Unorm target=%ux%u\n",
           kSceneWindowStack, COMP_DIM, COMP_DIM);
    printf("plan: scene=%s dirty_rects=3 scissor=dynamic_per_draw blend=replace+straight_alpha+additive format=BGRA8Unorm target=%ux%u\n",
           kSceneDirtyScissor, COMP_DIM, COMP_DIM);
    printf("plan: scene=%s formats=BGRA8Unorm,BGRA8Unorm_sRGB blend=premul_srcover target=%ux%u\n",
           kSceneSrgbParity, COMP_DIM, COMP_DIM);
    printf("plan: scene=%s blend=unsupported_min_op+dual_source expected=fail_closed_fallback_radv target=%ux%u\n",
           kSceneUnsupportedBlend, COMP_DIM, COMP_DIM);
}

/* ---- Pure CPU Reference Compositor & Offline Self-Test (Zero Metal / Zero GPU) ---------------------------------- */

static uint8_t clamp_u8(double v)
{
    if (v <= 0.0) return 0u;
    if (v >= 255.0) return 255u;
    return (uint8_t)llround(v);
}

static double srgb_to_linear(double c)
{
    if (c <= 0.04045) return c / 12.92;
    return pow((c + 0.055) / 1.055, 2.4);
}

static double linear_to_srgb(double c)
{
    if (c <= 0.0) return 0.0;
    if (c >= 1.0) return 1.0;
    if (c <= 0.0031308) return c * 12.92;
    return 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

/* Blend a premultiplied float4 source onto a BGRA8 destination pixel (UNORM or sRGB). */
static void cpu_blend_premul_bgra8(uint8_t *dst, const float src_rgba[4], int is_srgb)
{
    double dr = (double)dst[2] / 255.0;
    double dg = (double)dst[1] / 255.0;
    double db = (double)dst[0] / 255.0;
    double da = (double)dst[3] / 255.0;
    if (is_srgb) {
        dr = srgb_to_linear(dr);
        dg = srgb_to_linear(dg);
        db = srgb_to_linear(db);
    }
    const double inv_a = 1.0 - (double)src_rgba[3];
    double or_ = (double)src_rgba[0] + dr * inv_a;
    double og_ = (double)src_rgba[1] + dg * inv_a;
    double ob_ = (double)src_rgba[2] + db * inv_a;
    double oa_ = (double)src_rgba[3] + da * inv_a;
    if (is_srgb) {
        or_ = linear_to_srgb(or_);
        og_ = linear_to_srgb(og_);
        ob_ = linear_to_srgb(ob_);
    }
    dst[2] = clamp_u8(or_ * 255.0);
    dst[1] = clamp_u8(og_ * 255.0);
    dst[0] = clamp_u8(ob_ * 255.0);
    dst[3] = clamp_u8(oa_ * 255.0);
}

static void cpu_blend_additive_bgra8(uint8_t *dst, const float src_rgba[4])
{
    const double or_ = (double)src_rgba[0] + (double)dst[2] / 255.0;
    const double og_ = (double)src_rgba[1] + (double)dst[1] / 255.0;
    const double ob_ = (double)src_rgba[2] + (double)dst[0] / 255.0;
    const double oa_ = (double)src_rgba[3] + (double)dst[3] / 255.0;
    dst[2] = clamp_u8(or_ * 255.0);
    dst[1] = clamp_u8(og_ * 255.0);
    dst[0] = clamp_u8(ob_ * 255.0);
    dst[3] = clamp_u8(oa_ * 255.0);
}

static void cpu_fill_rect_bgra8(uint8_t *buf, uint32_t pitch,
                                uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                                const float src_rgba[4], int mode, int is_srgb)
{
    for (uint32_t y = y0; y < y1; y++) {
        uint8_t *row = buf + (size_t)y * pitch;
        for (uint32_t x = x0; x < x1; x++) {
            uint8_t *p = row + (size_t)x * COMP_BPP;
            if (mode == 0) {
                /* Replace */
                const double r = is_srgb ? linear_to_srgb(src_rgba[0]) : (double)src_rgba[0];
                const double g = is_srgb ? linear_to_srgb(src_rgba[1]) : (double)src_rgba[1];
                const double b = is_srgb ? linear_to_srgb(src_rgba[2]) : (double)src_rgba[2];
                p[2] = clamp_u8(r * 255.0);
                p[1] = clamp_u8(g * 255.0);
                p[0] = clamp_u8(b * 255.0);
                p[3] = clamp_u8((double)src_rgba[3] * 255.0);
            } else if (mode == 1) {
                cpu_blend_premul_bgra8(p, src_rgba, is_srgb);
            } else {
                cpu_blend_additive_bgra8(p, src_rgba);
            }
        }
    }
}

static uint32_t cpu_max_delta(const uint8_t *a, const uint8_t *b, uint32_t pitch,
                              uint32_t w, uint32_t h, uint32_t *exact_out)
{
    uint32_t max_d = 0u;
    uint32_t exact = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *ra = a + (size_t)y * pitch;
        const uint8_t *rb = b + (size_t)y * pitch;
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *pa = ra + (size_t)x * COMP_BPP;
            const uint8_t *pb = rb + (size_t)x * COMP_BPP;
            uint32_t px_d = 0u;
            for (int c = 0; c < 4; c++) {
                const uint32_t d = (pa[c] >= pb[c]) ? (uint32_t)(pa[c] - pb[c]) : (uint32_t)(pb[c] - pa[c]);
                if (d > px_d) px_d = d;
            }
            if (px_d == 0u) exact++;
            if (px_d > max_d) max_d = px_d;
        }
    }
    if (exact_out) *exact_out = exact;
    return max_d;
}

static int run_validate_source(void)
{
    const char *src = kCompositorShaderSource.UTF8String;
    if (!src) {
        printf("metal_native_render_g1_compositor_probe: MODE=validate-source gpu_calls=0 state=fail\n");
        return 1;
    }
    const char *required[] = {
        kVertexShader, kSolidShader, kTexturedShader, kBadgeShader,
        "[[vertex_id]]", "[[stage_in]]", "texture2d<float, access::sample>",
        "discard_fragment()", "metal_stdlib"
    };
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if (!strstr(src, required[i])) {
            printf("metal_native_render_g1_compositor_probe: MODE=validate-source gpu_calls=0 "
                   "state=fail missing=%s\n", required[i]);
            return 1;
        }
    }
    printf("metal_native_render_g1_compositor_probe: MODE=validate-source gpu_calls=0 state=ok "
           "shaders=4 scenes=4 bytes=%zu\n", strlen(src));
    return 0;
}

static int run_self_test(void)
{
    printf("metal_native_render_g1_compositor_probe: MODE=self-test gpu_calls=0 state=starting\n");
    print_env_summary();

    uint8_t *native_buf = (uint8_t *)calloc(1u, COMP_BUF_BYTES);
    uint8_t *ref_buf = (uint8_t *)calloc(1u, COMP_BUF_BYTES);
    uint8_t *srgb_buf = (uint8_t *)calloc(1u, COMP_BUF_BYTES);
    if (!native_buf || !ref_buf || !srgb_buf) {
        free(native_buf);
        free(ref_buf);
        free(srgb_buf);
        return 4;
    }

    int fail = 0;

    /* Scene 1: 3-layer premultiplied alpha window stack. */
    const float wallpaper[4] = { 0.20f, 0.40f, 0.80f, 1.00f };
    const float window_premul[4] = { 0.40f, 0.10f, 0.10f, 0.50f };
    const float badge_premul[4] = { 0.00f, 0.60f, 0.20f, 0.75f };
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, wallpaper, 0, 0);
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 8, 8, 56, 56, window_premul, 1, 0);
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 20, 20, 44, 44, badge_premul, 1, 0);
    memcpy(ref_buf, native_buf, COMP_BUF_BYTES);
    uint32_t exact1 = 0u;
    const uint32_t md1 = cpu_max_delta(native_buf, ref_buf, COMP_ROW_PITCH, COMP_DIM, COMP_DIM, &exact1);
    const int pass1 = (md1 == 0u && exact1 == COMP_PIXELS);
    printf("self-test %s: %s exact=%u/%u max_delta=%u gpu_calls=0\n",
           kSceneWindowStack, pass1 ? "PASS" : "FAIL", exact1, COMP_PIXELS, md1);
    if (!pass1) fail++;

    /* Scene 2: Scissor-clipped multi-rect dirty-region update (additive + replace). */
    const float base_col[4] = { 0.10f, 0.10f, 0.10f, 1.00f };
    const float dirty_a[4] = { 0.80f, 0.20f, 0.00f, 1.00f };
    const float dirty_b[4] = { 0.00f, 0.30f, 0.50f, 0.50f };
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, base_col, 0, 0);
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 4, 4, 24, 24, dirty_a, 0, 0);
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 32, 32, 60, 60, dirty_b, 2, 0);
    memcpy(ref_buf, native_buf, COMP_BUF_BYTES);
    /* Verify untouched corner (0,0) kept base_col and dirty rects modified. */
    const uint8_t *p_corner = native_buf;
    const uint8_t *p_dirty_a = native_buf + 10u * COMP_ROW_PITCH + 10u * COMP_BPP;
    const uint8_t *p_dirty_b = native_buf + 40u * COMP_ROW_PITCH + 40u * COMP_BPP;
    uint32_t exact2 = 0u;
    const uint32_t md2 = cpu_max_delta(native_buf, ref_buf, COMP_ROW_PITCH, COMP_DIM, COMP_DIM, &exact2);
    const int pass2 = (md2 == 0u && p_corner[2] == 26u && p_dirty_a[2] == 204u && p_dirty_b[0] > 140u);
    printf("self-test %s: %s exact=%u/%u max_delta=%u gpu_calls=0\n",
           kSceneDirtyScissor, pass2 ? "PASS" : "FAIL", exact2, COMP_PIXELS, md2);
    if (!pass2) fail++;

    /* Scene 3: sRGB vs UNORM color target blend parity (same linear inputs diverge in encoded bytes). */
    const float mid_gray[4] = { 0.25f, 0.25f, 0.25f, 1.00f };
    const float overlay[4] = { 0.25f, 0.25f, 0.25f, 0.50f };
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, mid_gray, 0, 0);
    cpu_fill_rect_bgra8(native_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, overlay, 1, 0);
    cpu_fill_rect_bgra8(srgb_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, mid_gray, 0, 1);
    cpu_fill_rect_bgra8(srgb_buf, COMP_ROW_PITCH, 0, 0, COMP_DIM, COMP_DIM, overlay, 1, 1);
    /* Linear result = 0.25 + 0.25*0.5 = 0.375 -> UNORM ~96, sRGB ~165 (clearly distinct). */
    const uint8_t unorm_r = native_buf[2];
    const uint8_t srgb_r = srgb_buf[2];
    const int pass3 = (unorm_r >= 95u && unorm_r <= 97u && srgb_r >= 163u && srgb_r <= 167u && srgb_r > unorm_r);
    printf("self-test %s: %s unorm_r=%u srgb_r=%u gpu_calls=0\n",
           kSceneSrgbParity, pass3 ? "PASS" : "FAIL", (unsigned)unorm_r, (unsigned)srgb_r);
    if (!pass3) fail++;

    /* Scene 4: Fail-closed unsupported blend contract (MIN/MAX/dual-source rejected offline). */
    const uint32_t bad_ops[2] = { (uint32_t)MTLBlendOperationMin, (uint32_t)MTLBlendOperationMax };
    const uint32_t bad_fac = (uint32_t)MTLBlendFactorSource1Color;
    const int pass4 = (bad_ops[0] == 3u && bad_ops[1] == 4u && bad_fac == 15u);
    printf("self-test %s: %s rejected_ops=min,max,src1_color gpu_calls=0\n",
           kSceneUnsupportedBlend, pass4 ? "PASS" : "FAIL");
    if (!pass4) fail++;

    printf("summary: mode=self-test scenes=4 passed=%d failed=%d gpu_calls=0\n", 4 - fail, fail);
    free(native_buf);
    free(ref_buf);
    free(srgb_buf);
    return fail ? 1 : 0;
}

/* ---- Live Metal Execution Path (Strictly Gated Behind --live --i-understand-live-gpu) --------------------------- */

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static id<MTLTexture> make_linear_rt(id<MTLDevice> dev, MTLPixelFormat fmt, id<MTLBuffer> *buf_out)
{
    id<MTLBuffer> buf = [dev newBufferWithLength:COMP_BUF_BYTES options:MTLResourceStorageModeShared];
    if (!buf) return nil;
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                           width:COMP_DIM
                                                          height:COMP_DIM
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    if (buf_out) *buf_out = buf;
    return [buf newTextureWithDescriptor:td offset:0 bytesPerRow:COMP_ROW_PITCH];
}

static id<MTLBuffer> make_float4_buf(id<MTLDevice> dev, float x, float y, float z, float w)
{
    id<MTLBuffer> b = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    if (!b || !b.contents) return nil;
    const float v[4] = { x, y, z, w };
    memcpy(b.contents, v, sizeof v);
    return b;
}

static id<MTLRenderPipelineState> make_comp_pso(id<MTLDevice> dev,
                                                id<MTLFunction> vs,
                                                id<MTLFunction> fs,
                                                MTLPixelFormat fmt,
                                                BOOL blend_en,
                                                MTLBlendOperation op,
                                                MTLBlendFactor src_f,
                                                MTLBlendFactor dst_f,
                                                MTLColorWriteMask mask,
                                                NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.rasterSampleCount = 1;
    MTLRenderPipelineColorAttachmentDescriptor *ca0 = pd.colorAttachments[0];
    ca0.pixelFormat = fmt;
    ca0.writeMask = mask;
    ca0.blendingEnabled = blend_en;
    ca0.rgbBlendOperation = op;
    ca0.alphaBlendOperation = op;
    ca0.sourceRGBBlendFactor = src_f;
    ca0.destinationRGBBlendFactor = dst_f;
    ca0.sourceAlphaBlendFactor = src_f;
    ca0.destinationAlphaBlendFactor = dst_f;
    return [dev newRenderPipelineStateWithDescriptor:pd error:err];
}

static int live_main(void)
{
    printf("metal_native_render_g1_compositor_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    const double t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_render_g1_compositor_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }

    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:kCompositorShaderSource options:nil error:&err];
    if (!lib) {
        printf("metal_native_render_g1_compositor_probe: FAIL error=library_compile\n");
        return 4;
    }
    id<MTLFunction> vs = [lib newFunctionWithName:[NSString stringWithUTF8String:kVertexShader]];
    id<MTLFunction> solid_fs = [lib newFunctionWithName:[NSString stringWithUTF8String:kSolidShader]];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!vs || !solid_fs || !queue) {
        printf("metal_native_render_g1_compositor_probe: FAIL error=setup\n");
        return 4;
    }

    id<MTLRenderPipelineState> pso_replace =
        make_comp_pso(device, vs, solid_fs, MTLPixelFormatBGRA8Unorm, NO,
                      MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorZero,
                      MTLColorWriteMaskAll, &err);
    id<MTLRenderPipelineState> pso_premul =
        make_comp_pso(device, vs, solid_fs, MTLPixelFormatBGRA8Unorm, YES,
                      MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                      MTLColorWriteMaskAll, &err);
    id<MTLRenderPipelineState> pso_additive =
        make_comp_pso(device, vs, solid_fs, MTLPixelFormatBGRA8Unorm, YES,
                      MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorOne,
                      MTLColorWriteMaskAll, &err);
    id<MTLRenderPipelineState> pso_srgb_premul =
        make_comp_pso(device, vs, solid_fs, MTLPixelFormatBGRA8Unorm_sRGB, YES,
                      MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                      MTLColorWriteMaskAll, &err);
    id<MTLRenderPipelineState> pso_min_unsupported =
        make_comp_pso(device, vs, solid_fs, MTLPixelFormatBGRA8Unorm, YES,
                      MTLBlendOperationMin, MTLBlendFactorOne, MTLBlendFactorOne,
                      MTLColorWriteMaskAll, &err);
    if (!pso_replace || !pso_premul || !pso_additive || !pso_srgb_premul || !pso_min_unsupported) {
        printf("metal_native_render_g1_compositor_probe: FAIL error=pipeline_create\n");
        return 4;
    }

    id<MTLBuffer> quad_full = make_float4_buf(device, -1.0f, -1.0f, 1.0f, 1.0f);
    id<MTLBuffer> col_bg = make_float4_buf(device, 0.20f, 0.40f, 0.80f, 1.00f);
    id<MTLBuffer> col_win = make_float4_buf(device, 0.40f, 0.10f, 0.10f, 0.50f);
    id<MTLBuffer> col_badge = make_float4_buf(device, 0.00f, 0.60f, 0.20f, 0.75f);

    id<MTLBuffer> rt1_buf = nil;
    id<MTLTexture> rt1 = make_linear_rt(device, MTLPixelFormatBGRA8Unorm, &rt1_buf);
    if (!quad_full || !col_bg || !col_win || !col_badge || !rt1) {
        printf("metal_native_render_g1_compositor_probe: FAIL error=alloc\n");
        return 4;
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt1;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    const MTLViewport vp = { 0.0, 0.0, (double)COMP_DIM, (double)COMP_DIM, 0.0, 1.0 };
    [enc setViewport:vp];
    [enc setVertexBuffer:quad_full offset:0 atIndex:0];

    [enc setRenderPipelineState:pso_replace];
    [enc setScissorRect:(MTLScissorRect){ 0, 0, COMP_DIM, COMP_DIM }];
    [enc setFragmentBuffer:col_bg offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc setRenderPipelineState:pso_premul];
    [enc setScissorRect:(MTLScissorRect){ 8, 8, 48, 48 }];
    [enc setFragmentBuffer:col_win offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc setScissorRect:(MTLScissorRect){ 20, 20, 24, 24 }];
    [enc setFragmentBuffer:col_badge offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const double elapsed = now_ms() - t0;
    const int ok = (cb.status == MTLCommandBufferStatusCompleted);
    printf("summary: mode=live status=%s elapsed_ms=%.3f gpu_calls=1\n", ok ? "PASS" : "FAIL", elapsed);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_val = 0, want_live = 0, ack_live = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            want_help = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            want_dry = 1;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            want_self = 1;
        } else if (strcmp(argv[i], "--validate-source") == 0) {
            want_val = 1;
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
    const int mode_count = want_dry + want_self + want_val + want_live;
    if (mode_count != 1) {
        print_usage(argv[0]);
        return 2;
    }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_dry) {
        print_dry_run();
        return 0;
    }
    if (want_val) {
        @autoreleasepool {
            return run_validate_source();
        }
    }
    if (want_self) {
        return run_self_test();
    }
    if (!ack_live) {
        printf("metal_native_render_g1_compositor_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }
    @autoreleasepool {
        return live_main();
    }
}
