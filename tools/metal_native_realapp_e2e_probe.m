/*
 * metal_native_realapp_e2e_probe.m - Wave 15 W15-NM2 (Item 263): realistic UI compositing + mini-3D
 * real-app Metal probe for Native Render G2 (full alpha/premultiplied blend, dynamic per-draw state,
 * multi-texture + multi-sampler, mixed setVertexBytes/setFragmentBytes, multi-frame loop).
 *
 * SPDX-License-Identifier: MIT
 *
 * Scenes (each renders into a 128x128 BGRA8Unorm shared render target, reads back with getBytes:
 * and verifies EVERY pixel against a deterministic CPU reference within a per-scene LSB tolerance):
 *   ui_premul_stack     premultiplied alpha (One / OneMinusSrcAlpha) 4-quadrant stack: top quadrants
 *                       clipped by per-draw setScissorRect, bottom quadrants placed by setViewport,
 *                       then setBlendColor + MTLColorWriteMask RGB-only over the center rect
 *   ui_straight_alpha   straight alpha (SrcAlpha / OneMinusSrcAlpha) full-screen + center rect
 *   ui_additive_glow    additive (One / One) blending with per-draw scissor (left/right) + saturation
 *   multitex_quad       2 textures + 2 samplers (Nearest/ClampToEdge vs Linear/Repeat) sampled in one
 *                       fragment shader with setFragmentBytes mix uniforms updated between draws
 *   mini3d_transformed  depth-tested (D32F, LessEqual, write) 3D quads: near-over-far depth test,
 *                       cull front/back, CW/CCW winding, per-draw setVertexBytes transform + inline
 *                       vertex array via MTLVertexDescriptor
 *   multiframe_present  multi-frame loop (default 8 frames) exercising all 5 feature scenes per frame
 *                       with readback verification on every frame
 *
 * Root-cause fixes over the original probe:
 *   - Vertex / UI-fragment / multi-texture-fragment MSL sources are compiled as SEPARATE libraries so
 *     each self-contained source has exactly one `struct VOut` (no duplicate-symbol MSL failure).
 *   - NSError is propagated from every Metal creation step and the exact stage + pipeline tag + error
 *     description is always logged (never `?`).
 *   - rap_vertex is { float pos[4]; float color[4]; } (32 B) with attributes 0/1 as Float4 @ 0/16,
 *     matching `struct VIn` 1:1.
 *   - Color-only pipelines render in color-only passes; the depth pipeline renders in a color+depth
 *     pass with an explicit MTLDepthStencilState.
 *   - The color target and the two sampled textures are buffer-backed MTLStorageModeShared linear
 *     textures with 256-byte-aligned rows, matching the other G2 probes' eligible-target convention.
 *     Wave 16 W16-NM3 adds a plain MTLStorageModePrivate drawable + plain private-RT windowed mode
 *     (`--windowed` / `--plain-rt`) exercising the new color VMID-B backing planner and sRGB drawables.
 *
 * Strictly offline-first:
 *   --help / --dry-run / --self-test / --validate-source exit 0 WITHOUT calling
 *   MTLCreateSystemDefaultDevice() or any other Metal entry point (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *
 * Wave 16 W16-NM3 (Item 266) additions:
 *   --windowed   live: windowed CAMetalLayer (runtime class lookup, no QuartzCore link dependency),
 *                sRGB BGRA8Unorm_sRGB drawable, drawable resize sequence, plain private color+depth RT
 *                with CPU readback verification; dry-run prints the planned windowed matrix.
 *   --plain-rt   live: single plain MTLStorageModePrivate RT + private D32F depth scene, no drawable.
 *                Offline: --dry-run prints the plain private-RT plan; --self-test adds sRGB/descriptor
 *                policy checks (gpu_calls=0).
 *
 * Exit codes: 0 pass/offline, 1 self-test/pixel failure, 2 usage error, 3 live refused, 4 Metal setup failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_native_realapp_e2e_probe.m -o build/tools/metal_native_realapp_e2e_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RAP_DIM        128u
#define RAP_PIXELS     (RAP_DIM * RAP_DIM)
#define RAP_TEX_DIM    16u
#define RAP_TEX_BPR    256u
#define RAP_MAX_FRAMES 64u
#define RAP_DEFAULT_FRAMES 8u

/* ---- Embedded MSL shader sources (each compiled as its OWN library) ---------------------------------------------- */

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
"                            constant Tint &mix_u [[buffer(0)]]) {\n"
"    float4 a = t0.sample(s0, in.uv);\n"
"    float4 b = t1.sample(s1, in.uv);\n"
"    return a * mix_u.rgba + b * (1.0 - mix_u.rgba);\n"
"}\n";

/* Wave 16 W16-NM3: plain private-RT / sRGB drawable scene fragment shader (own library, one struct VOut). */
static NSString *const kSourceFragmentPlainRT = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float4 color; float2 uv; };\n"
"struct RtTint { float4 rgba; };\n"
"fragment float4 plain_rt_fs(VOut in [[stage_in]], constant RtTint &t [[buffer(0)]]) {\n"
"    return in.color * t.rgba;\n"
"}\n";

/* ---- Wave 16 W16-NM3 offline windowed / plain-RT policy (pure CPU; gpu_calls=0) ---------------------------------- */

#define RAP_WINDOW_DIM            128u
#define RAP_WINDOW_MAX_FRAMES     32u
#define RAP_WINDOW_DRAWABLE_POOL  3u
/* G2 refusal mask bits mirrored for offline policy checks (nvmtl_native_render_g2_runtime.h). */
#define RAP_G2_FB_UNSUPPORTED_MSAA   (1ull << 10)   /* 0x400 */
#define RAP_G2_FB_UNSUPPORTED_RESOLVE (1ull << 11)  /* 0x800 */

typedef struct {
    uint32_t width;
    uint32_t height;
} rap_window_size;

static const rap_window_size kRapWindowResizeSequence[3] = {
    { RAP_WINDOW_DIM, RAP_WINDOW_DIM },
    { RAP_WINDOW_DIM * 2u, RAP_WINDOW_DIM },
    { RAP_WINDOW_DIM / 2u, RAP_WINDOW_DIM / 2u },
};

static MTLPixelFormat rap_drawable_pixel_format(int srgb)
{
    return srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm;
}

/* Linear [0,1] -> sRGB byte (IEC 61966-2-1 transfer). Pure CPU reference for sRGB drawable checks. */
static double rap_srgb_encode_cpu(double lin)
{
    lin = lin < 0.0 ? 0.0 : (lin > 1.0 ? 1.0 : lin);
    const double s = (lin <= 0.0031308) ? (lin * 12.92) : (1.055 * pow(lin, 1.0 / 2.4) - 0.055);
    return s < 0.0 ? 0.0 : (s > 1.0 ? 1.0 : s);
}

/* Plain private RT descriptor contract: 2D BGRA8Unorm, MTLStorageModePrivate, RenderTarget|ShaderRead,
 * 1 mip, 1 sample. Anything else is refused fail-closed (MSAA 4x -> G2 UNSUPPORTED_MSAA 0x400). */
static int rap_plain_private_rt_descriptor_valid(MTLPixelFormat fmt, MTLStorageMode storage,
                                                 MTLTextureUsage usage, NSUInteger mips,
                                                 NSUInteger samples)
{
    if (fmt != MTLPixelFormatBGRA8Unorm) return 0;
    if (storage != MTLStorageModePrivate) return 0;
    if ((usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)) !=
        (MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead))
        return 0;
    if (mips != 1u || samples != 1u) return 0;
    return 1;
}

/* G2 fail-closed mask classification for a 4x MSAA drawable/pass (Wave 14C fix #1; deferred to Wave 17). */
static uint64_t rap_classify_msaa_refusal(uint32_t sample_count, int has_resolve)
{
    if (sample_count <= 1u) return 0ull;
    return has_resolve ? RAP_G2_FB_UNSUPPORTED_RESOLVE : RAP_G2_FB_UNSUPPORTED_MSAA;
}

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
    { "ui_premul_stack", "premul blend + blendColor + scissor/viewport quadrants + writeMask", 5, 0, 0, 1, 1, 1, 1, 1, 1 },
    { "ui_straight_alpha", "straight alpha SrcAlpha/OneMinusSrcAlpha compositing", 2, 0, 0, 0, 0, 0, 0, 1, 1 },
    { "ui_additive_glow", "additive One/One glow with per-draw scissor clipping", 2, 0, 0, 0, 1, 0, 0, 1, 1 },
    { "multitex_quad", "2 textures + 2 samplers + setFragmentBytes mix updates", 2, 1, 0, 0, 0, 0, 0, 1, 1 },
    { "mini3d_transformed", "depth-tested 3D: cull front/back, CW/CCW, setVertexBytes transforms", 4, 0, 1, 0, 0, 0, 0, 1, 1 },
    { "multiframe_present", "multi-frame loop across all scenes (present contract)", 15, 1, 1, 1, 1, 1, 1, 1, 1 },
};
#define RAP_SCENE_COUNT (sizeof kScenes / sizeof kScenes[0])

enum {
    RAP_SCENE_PREMUL = 0,
    RAP_SCENE_STRAIGHT,
    RAP_SCENE_ADDITIVE,
    RAP_SCENE_MULTITEX,
    RAP_SCENE_MINI3D,
    RAP_SCENE_FRAMES,
    RAP_FEATURE_SCENES = 5
};

/* ---- Offline bookkeeping ----------------------------------------------------------------------------------------- */

static uint32_t g_gpu_calls = 0u;

/* ---- CPU reference math (offline self-test + live pixel verification; gpu_calls=0) ------------------------------ */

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
    u = clamp01(u); v = clamp01(v);
    int x = (int)floorf(u * (float)tw);
    int y = (int)floorf(v * (float)th);
    if (x >= (int)tw) x = (int)tw - 1;
    if (y >= (int)th) y = (int)th - 1;
    return tex[(size_t)y * tw + (size_t)x];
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

/* ---- Texture data + sampling references shared by live upload and CPU expected frames ---------------------------- */

static void rap_fill_tex0(uint8_t *t)
{
    for (uint32_t y = 0u; y < RAP_TEX_DIM; y++) {
        for (uint32_t x = 0u; x < RAP_TEX_DIM; x++) {
            uint8_t *p = t + ((size_t)y * RAP_TEX_DIM + x) * 4u;
            if (x < 8u && y < 8u)      { p[0] = 255u; p[1] = 0u;   p[2] = 0u;   }
            else if (x >= 8u && y < 8u) { p[0] = 0u;   p[1] = 255u; p[2] = 0u;   }
            else if (x < 8u)           { p[0] = 0u;   p[1] = 0u;   p[2] = 255u; }
            else                       { p[0] = 255u; p[1] = 255u; p[2] = 0u;   }
            p[3] = 255u;
        }
    }
}

static void rap_fill_tex1(uint8_t *t)
{
    for (uint32_t y = 0u; y < RAP_TEX_DIM; y++) {
        for (uint32_t x = 0u; x < RAP_TEX_DIM; x++) {
            uint8_t *p = t + ((size_t)y * RAP_TEX_DIM + x) * 4u;
            if (x < 8u) { p[0] = 0u;   p[1] = 255u; p[2] = 255u; } /* cyan */
            else        { p[0] = 255u; p[1] = 0u;   p[2] = 255u; } /* magenta */
            p[3] = 255u;
        }
    }
}

static void rap_tex_nearest_rgba(const uint8_t *tex, float u, float v, float out[4])
{
    u = clamp01(u); v = clamp01(v);
    int x = (int)floorf(u * (float)RAP_TEX_DIM);
    int y = (int)floorf(v * (float)RAP_TEX_DIM);
    if (x >= (int)RAP_TEX_DIM) x = (int)RAP_TEX_DIM - 1;
    if (y >= (int)RAP_TEX_DIM) y = (int)RAP_TEX_DIM - 1;
    const uint8_t *p = tex + ((size_t)y * RAP_TEX_DIM + (size_t)x) * 4u;
    for (int c = 0; c < 4; c++) out[c] = (float)p[c] / 255.0f;
}

static void rap_tex_linear_repeat_rgba(const uint8_t *tex, float u, float v, float out[4])
{
    const float fu = u * (float)RAP_TEX_DIM - 0.5f;
    const float fv = v * (float)RAP_TEX_DIM - 0.5f;
    const float x0f = floorf(fu), y0f = floorf(fv);
    const float tx = fu - x0f, ty = fv - y0f;
    const int ix0 = ((int)x0f % (int)RAP_TEX_DIM + (int)RAP_TEX_DIM) % (int)RAP_TEX_DIM;
    const int iy0 = ((int)y0f % (int)RAP_TEX_DIM + (int)RAP_TEX_DIM) % (int)RAP_TEX_DIM;
    const int ix1 = (ix0 + 1) % (int)RAP_TEX_DIM;
    const int iy1 = (iy0 + 1) % (int)RAP_TEX_DIM;
    for (int c = 0; c < 4; c++) {
        const float a = (float)tex[((size_t)iy0 * RAP_TEX_DIM + (size_t)ix0) * 4u + (size_t)c] / 255.0f;
        const float b = (float)tex[((size_t)iy0 * RAP_TEX_DIM + (size_t)ix1) * 4u + (size_t)c] / 255.0f;
        const float cc = (float)tex[((size_t)iy1 * RAP_TEX_DIM + (size_t)ix0) * 4u + (size_t)c] / 255.0f;
        const float d = (float)tex[((size_t)iy1 * RAP_TEX_DIM + (size_t)ix1) * 4u + (size_t)c] / 255.0f;
        out[c] = (a * (1.0f - tx) + b * tx) * (1.0f - ty) + (cc * (1.0f - tx) + d * tx) * ty;
    }
}

/* ---- CPU framebuffer simulator for deterministic per-scene expected frames -------------------------------------- */

enum { RAP_BLEND_NONE = 0, RAP_BLEND_PREMUL, RAP_BLEND_STRAIGHT, RAP_BLEND_ADDITIVE, RAP_BLEND_RGBMASK };
enum { RAP_CULL_NONE = 0, RAP_CULL_FRONT, RAP_CULL_BACK };

typedef struct {
    float fb[RAP_DIM][RAP_DIM][4];
    float depth[RAP_DIM][RAP_DIM];
} rap_sim;

static uint8_t rap_q8(float v)
{
    v = clamp01(v);
    return (uint8_t)(int)(v * 255.0f + 0.5f);
}

static void rap_sim_init(rap_sim *s, const float clear[4])
{
    for (uint32_t y = 0u; y < RAP_DIM; y++) {
        for (uint32_t x = 0u; x < RAP_DIM; x++) {
            for (int c = 0; c < 4; c++) s->fb[y][x][c] = clear[c];
            s->depth[y][x] = 1.0f;
        }
    }
}

static void rap_sim_bounds(const float rect[4], int vp_x, int vp_y, int vp_w, int vp_h,
                           int sc_x, int sc_y, int sc_w, int sc_h,
                           int *x0, int *x1, int *y0, int *y1)
{
    int ix0 = (int)lroundf(rect[0] * (float)vp_w + (float)vp_x);
    int ix1 = (int)lroundf((rect[0] + rect[2]) * (float)vp_w + (float)vp_x);
    int iy0 = (int)lroundf((1.0f - rect[1] - rect[3]) * (float)vp_h + (float)vp_y);
    int iy1 = (int)lroundf((1.0f - rect[1]) * (float)vp_h + (float)vp_y);
    if (ix0 < vp_x) ix0 = vp_x;
    if (iy0 < vp_y) iy0 = vp_y;
    if (ix1 > vp_x + vp_w) ix1 = vp_x + vp_w;
    if (iy1 > vp_y + vp_h) iy1 = vp_y + vp_h;
    if (ix0 < sc_x) ix0 = sc_x;
    if (iy0 < sc_y) iy0 = sc_y;
    if (ix1 > sc_x + sc_w) ix1 = sc_x + sc_w;
    if (iy1 > sc_y + sc_h) iy1 = sc_y + sc_h;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int)RAP_DIM) ix1 = (int)RAP_DIM;
    if (iy1 > (int)RAP_DIM) iy1 = (int)RAP_DIM;
    if (ix1 < ix0) ix1 = ix0;
    if (iy1 < iy0) iy1 = iy0;
    *x0 = ix0; *x1 = ix1; *y0 = iy0; *y1 = iy1;
}

/* Front-facing test in Metal framebuffer coordinates (origin top-left, y down). The probe quad vertex
 * order (0,0)->(1,0)->(0,1) is visually counter-clockwise in screen space (signed area < 0). */
static int rap_sim_front_facing(const float rect[4], int vp_w, int vp_h, int front_face_cw)
{
    const float x0 = rect[0] * (float)vp_w;
    const float y0 = (1.0f - rect[1]) * (float)vp_h;
    const float x1 = (rect[0] + rect[2]) * (float)vp_w;
    const float y1 = y0;
    const float x2 = x0;
    const float y2 = (1.0f - rect[1] - rect[3]) * (float)vp_h;
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    const int is_cw = area > 0.0f;
    return front_face_cw ? is_cw : !is_cw;
}

static void rap_sim_blend(float dst[4], const float src[4], int mode, const float bc[4])
{
    switch (mode) {
    case RAP_BLEND_NONE:
        for (int i = 0; i < 4; i++) dst[i] = clamp01(src[i]);
        break;
    case RAP_BLEND_PREMUL: {
        const float a = clamp01(src[3]);
        for (int i = 0; i < 3; i++) dst[i] = clamp01(src[i] + dst[i] * (1.0f - a));
        dst[3] = clamp01(src[3] + dst[3] * (1.0f - a));
        break;
    }
    case RAP_BLEND_STRAIGHT: {
        const float a = clamp01(src[3]);
        for (int i = 0; i < 3; i++) dst[i] = clamp01(src[i] * a + dst[i] * (1.0f - a));
        dst[3] = clamp01(src[3] + dst[3] * (1.0f - a));
        break;
    }
    case RAP_BLEND_ADDITIVE:
        for (int i = 0; i < 4; i++) dst[i] = clamp01(src[i] + dst[i]);
        break;
    case RAP_BLEND_RGBMASK: {
        const float a = clamp01(src[3]);
        for (int i = 0; i < 3; i++) dst[i] = clamp01(src[i] * bc[i] + dst[i] * (1.0f - a));
        /* Alpha is masked out by MTLColorWriteMaskRed|Green|Blue -> preserved. */
        break;
    }
    default:
        break;
    }
}

static void rap_sim_quad(rap_sim *s, const float rect[4], const float tint[4], float z,
                         int vp_x, int vp_y, int vp_w, int vp_h,
                         int sc_x, int sc_y, int sc_w, int sc_h,
                         int blend_mode, const float bc[4],
                         int depth_test, int cull_mode, int front_face_cw)
{
    if (cull_mode != RAP_CULL_NONE) {
        const int front = rap_sim_front_facing(rect, vp_w, vp_h, front_face_cw);
        if (cull_mode == RAP_CULL_BACK && !front) return;
        if (cull_mode == RAP_CULL_FRONT && front) return;
    }
    int x0, x1, y0, y1;
    rap_sim_bounds(rect, vp_x, vp_y, vp_w, vp_h, sc_x, sc_y, sc_w, sc_h, &x0, &x1, &y0, &y1);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (depth_test) {
                if (!(z <= s->depth[y][x])) continue;
                s->depth[y][x] = z;
            }
            rap_sim_blend(s->fb[y][x], tint, blend_mode, bc);
        }
    }
}

static void rap_sim_multitex_draw(rap_sim *s, const uint8_t *t0, const uint8_t *t1,
                                  const float rect[4], const float mixv[4],
                                  int vp_x, int vp_y, int vp_w, int vp_h)
{
    int x0, x1, y0, y1;
    rap_sim_bounds(rect, vp_x, vp_y, vp_w, vp_h, 0, 0, (int)RAP_DIM, (int)RAP_DIM, &x0, &x1, &y0, &y1);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            /* in.pos.xy (== uv) interpolates the local quad [0,1]^2: invert the rect transform, then
             * the viewport transform. Framebuffer y is top-down while local/NDC y is bottom-up. */
            const float px = ((float)x + 0.5f - (float)vp_x) / (float)vp_w;
            const float py = 1.0f - ((float)y + 0.5f - (float)vp_y) / (float)vp_h;
            const float u = (px - rect[0]) / rect[2];
            const float v = (py - rect[1]) / rect[3];
            float a[4], b[4], src[4];
            rap_tex_nearest_rgba(t0, u, v, a);
            rap_tex_linear_repeat_rgba(t1, u, v, b);
            for (int c = 0; c < 4; c++) src[c] = clamp01(a[c] * mixv[c] + b[c] * (1.0f - mixv[c]));
            rap_sim_blend(s->fb[y][x], src, RAP_BLEND_PREMUL, mixv);
        }
    }
}

/* Build the deterministic expected frame for a feature scene (BGRA8Unorm memory order). */
static void rap_expected_scene(int scene_id, uint8_t *out_bgra)
{
    rap_sim *s = (rap_sim *)calloc(1u, sizeof *s);
    if (!s) {
        memset(out_bgra, 0, RAP_PIXELS * 4u);
        return;
    }
    const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const float zero_bc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    switch (scene_id) {
    case RAP_SCENE_PREMUL: {
        const float clear[4] = { 0.1f, 0.1f, 0.1f, 0.0f };
        rap_sim_init(s, clear);
        const float tints[4][4] = {
            { 0.8f, 0.2f, 0.2f, 0.5f },   /* q0 top-left (scissor) */
            { 0.2f, 0.8f, 0.2f, 0.25f },  /* q1 top-right (scissor) */
            { 0.2f, 0.2f, 0.8f, 0.75f },  /* q2 bottom-left (viewport) */
            { 0.5f, 0.5f, 0.5f, 0.5f },   /* q3 bottom-right (viewport) */
        };
        rap_sim_quad(s, full, tints[0], 0.5f, 0, 0, 128, 128, 0, 0, 64, 64, RAP_BLEND_PREMUL, zero_bc, 0, RAP_CULL_NONE, 0);
        rap_sim_quad(s, full, tints[1], 0.5f, 0, 0, 128, 128, 64, 0, 64, 64, RAP_BLEND_PREMUL, zero_bc, 0, RAP_CULL_NONE, 0);
        rap_sim_quad(s, full, tints[2], 0.5f, 0, 64, 64, 64, 0, 0, 128, 128, RAP_BLEND_PREMUL, zero_bc, 0, RAP_CULL_NONE, 0);
        rap_sim_quad(s, full, tints[3], 0.5f, 64, 64, 64, 64, 0, 0, 128, 128, RAP_BLEND_PREMUL, zero_bc, 0, RAP_CULL_NONE, 0);
        const float mrect[4] = { 0.25f, 0.25f, 0.5f, 0.5f };
        const float mtint[4] = { 1.0f, 1.0f, 1.0f, 0.6f };
        const float bc[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
        rap_sim_quad(s, mrect, mtint, 0.5f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_RGBMASK, bc, 0, RAP_CULL_NONE, 0);
        break;
    }
    case RAP_SCENE_STRAIGHT: {
        const float clear[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
        rap_sim_init(s, clear);
        const float ta[4] = { 0.8f, 0.4f, 0.2f, 0.5f };
        rap_sim_quad(s, full, ta, 0.5f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_STRAIGHT, zero_bc, 0, RAP_CULL_NONE, 0);
        const float cbox[4] = { 0.25f, 0.25f, 0.5f, 0.5f };
        const float tb[4] = { 0.2f, 0.6f, 0.8f, 0.25f };
        rap_sim_quad(s, cbox, tb, 0.5f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_STRAIGHT, zero_bc, 0, RAP_CULL_NONE, 0);
        break;
    }
    case RAP_SCENE_ADDITIVE: {
        const float clear[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
        rap_sim_init(s, clear);
        const float ta[4] = { 0.95f, 0.2f, 0.2f, 0.0f };
        rap_sim_quad(s, full, ta, 0.5f, 0, 0, 128, 128, 0, 0, 64, 128, RAP_BLEND_ADDITIVE, zero_bc, 0, RAP_CULL_NONE, 0);
        const float tb[4] = { 0.2f, 0.95f, 0.2f, 0.0f };
        rap_sim_quad(s, full, tb, 0.5f, 0, 0, 128, 128, 64, 0, 64, 128, RAP_BLEND_ADDITIVE, zero_bc, 0, RAP_CULL_NONE, 0);
        break;
    }
    case RAP_SCENE_MULTITEX: {
        const float clear[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
        rap_sim_init(s, clear);
        uint8_t t0[RAP_TEX_DIM * RAP_TEX_DIM * 4u], t1[RAP_TEX_DIM * RAP_TEX_DIM * 4u];
        rap_fill_tex0(t0);
        rap_fill_tex1(t1);
        const float mix0[4] = { 0.25f, 0.25f, 0.25f, 1.0f };
        rap_sim_multitex_draw(s, t0, t1, full, mix0, 0, 0, 128, 128);
        const float cbox[4] = { 0.25f, 0.25f, 0.5f, 0.5f };
        const float mix1[4] = { 0.75f, 0.75f, 0.75f, 1.0f };
        rap_sim_multitex_draw(s, t0, t1, cbox, mix1, 0, 0, 128, 128);
        break;
    }
    case RAP_SCENE_MINI3D: {
        const float clear[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
        rap_sim_init(s, clear);
        const float rect_tl[4] = { 0.0f, 0.5f, 0.5f, 0.5f };
        const float rect_tr[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
        const float rect_bl[4] = { 0.0f, 0.0f, 0.5f, 0.5f };
        const float green[4] = { 0.2f, 0.8f, 0.2f, 1.0f };
        const float red[4] = { 0.8f, 0.2f, 0.2f, 1.0f };
        const float blue[4] = { 0.2f, 0.4f, 0.8f, 1.0f };
        const float yellow[4] = { 0.8f, 0.8f, 0.2f, 1.0f };
        /* near z=0.2 green (cull back, CCW front) -> visible */
        rap_sim_quad(s, rect_tl, green, 0.2f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_NONE, zero_bc, 1, RAP_CULL_BACK, 0);
        /* far z=0.8 red (same facing) -> fails LessEqual depth against 0.2 */
        rap_sim_quad(s, rect_tl, red, 0.8f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_NONE, zero_bc, 1, RAP_CULL_BACK, 0);
        /* TR blue: front face CW makes the quad back-facing; cull front keeps it -> visible */
        rap_sim_quad(s, rect_tr, blue, 0.4f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_NONE, zero_bc, 1, RAP_CULL_FRONT, 1);
        /* BL yellow: back-facing under CW, cull back removes it -> stays clear */
        rap_sim_quad(s, rect_bl, yellow, 0.4f, 0, 0, 128, 128, 0, 0, 128, 128, RAP_BLEND_NONE, zero_bc, 1, RAP_CULL_BACK, 1);
        break;
    }
    default:
        break;
    }
    for (uint32_t y = 0u; y < RAP_DIM; y++) {
        for (uint32_t x = 0u; x < RAP_DIM; x++) {
            const size_t i = ((size_t)y * RAP_DIM + x) * 4u;
            const float *c = s->fb[y][x];
            out_bgra[i + 0u] = rap_q8(c[2]); /* BGRA8Unorm memory order: B, G, R, A */
            out_bgra[i + 1u] = rap_q8(c[1]);
            out_bgra[i + 2u] = rap_q8(c[0]);
            out_bgra[i + 3u] = rap_q8(c[3]);
        }
    }
    free(s);
}

/* ---- Spot checks (named pixel assertions on top of the full-frame comparison) ------------------------------------ */

typedef struct { uint32_t x, y; } rap_spot;

static const rap_spot kSpotsPremul[] = {
    { 10u, 10u }, { 117u, 10u }, { 10u, 117u }, { 117u, 117u }, /* quadrants outside center mask */
    { 40u, 40u }, { 88u, 40u }, { 40u, 88u }, { 88u, 88u },     /* quadrants inside blendColor/mask */
    { 63u, 10u }, { 64u, 10u },                                 /* scissor split TL/TR */
};
static const rap_spot kSpotsStraight[] = {
    { 10u, 10u }, { 64u, 64u }, { 31u, 31u }, { 32u, 32u },
};
static const rap_spot kSpotsAdditive[] = {
    { 32u, 64u }, { 96u, 64u }, { 63u, 64u }, { 64u, 64u },
};
static const rap_spot kSpotsMultitex[] = {
    { 16u, 16u }, { 112u, 16u }, { 64u, 64u }, { 32u, 32u }, { 31u, 31u }, { 96u, 64u },
};
static const rap_spot kSpotsMini3d[] = {
    { 32u, 32u }, { 96u, 32u }, { 32u, 96u }, { 96u, 96u }, { 10u, 10u },
};

static void rap_scene_spots(int scene_id, const rap_spot **spots, size_t *count)
{
    switch (scene_id) {
    case RAP_SCENE_PREMUL: *spots = kSpotsPremul; *count = sizeof kSpotsPremul / sizeof kSpotsPremul[0]; break;
    case RAP_SCENE_STRAIGHT: *spots = kSpotsStraight; *count = sizeof kSpotsStraight / sizeof kSpotsStraight[0]; break;
    case RAP_SCENE_ADDITIVE: *spots = kSpotsAdditive; *count = sizeof kSpotsAdditive / sizeof kSpotsAdditive[0]; break;
    case RAP_SCENE_MULTITEX: *spots = kSpotsMultitex; *count = sizeof kSpotsMultitex / sizeof kSpotsMultitex[0]; break;
    case RAP_SCENE_MINI3D: *spots = kSpotsMini3d; *count = sizeof kSpotsMini3d / sizeof kSpotsMini3d[0]; break;
    default: *spots = NULL; *count = 0u; break;
    }
}

typedef struct {
    uint32_t exact;
    uint32_t within_tol;
    uint32_t mismatched;
    uint32_t max_delta;
    int      has_first;
    uint32_t first_x, first_y;
    uint8_t  first_got[4];
    uint8_t  first_want[4];
    uint32_t checks_pass;
    uint32_t checks_total;
    int      has_spot_fail;
    uint32_t spot_fail_x, spot_fail_y;
} rap_verify_result;

static uint32_t rap_px_delta(const uint8_t a[4], const uint8_t b[4])
{
    uint32_t m = 0u;
    for (int c = 0; c < 4; c++) {
        const int d = (int)a[c] - (int)b[c];
        const uint32_t ad = (uint32_t)(d < 0 ? -d : d);
        if (ad > m) m = ad;
    }
    return m;
}

static void rap_verify_scene(int scene_id, const uint8_t *got, const uint8_t *want, uint32_t tol,
                             rap_verify_result *r)
{
    memset(r, 0, sizeof *r);
    for (uint32_t y = 0u; y < RAP_DIM; y++) {
        for (uint32_t x = 0u; x < RAP_DIM; x++) {
            const size_t i = ((size_t)y * RAP_DIM + x) * 4u;
            const uint32_t d = rap_px_delta(got + i, want + i);
            if (d > r->max_delta) r->max_delta = d;
            if (d == 0u) r->exact++;
            if (d <= tol) {
                r->within_tol++;
            } else {
                r->mismatched++;
                if (!r->has_first) {
                    r->has_first = 1;
                    r->first_x = x; r->first_y = y;
                    memcpy(r->first_got, got + i, 4u);
                    memcpy(r->first_want, want + i, 4u);
                }
            }
        }
    }
    const rap_spot *spots = NULL;
    size_t nspots = 0u;
    rap_scene_spots(scene_id, &spots, &nspots);
    for (size_t k = 0u; k < nspots; k++) {
        const uint32_t x = spots[k].x, y = spots[k].y;
        if (x >= RAP_DIM || y >= RAP_DIM) continue;
        const size_t i = ((size_t)y * RAP_DIM + x) * 4u;
        r->checks_total++;
        if (rap_px_delta(got + i, want + i) <= tol) {
            r->checks_pass++;
        } else if (!r->has_spot_fail) {
            r->has_spot_fail = 1;
            r->spot_fail_x = x; r->spot_fail_y = y;
        }
    }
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
    /* CPU expected-frame spot values (pure CPU, gpu_calls=0). */
    {
        uint8_t *frame = (uint8_t *)calloc(1u, RAP_PIXELS * 4u);
        if (!frame) {
            fail++; fprintf(stderr, "self-test FAIL: out of memory\n");
        } else {
            rap_expected_scene(RAP_SCENE_PREMUL, frame);
            const size_t i_tl = ((size_t)10u * RAP_DIM + 10u) * 4u;
            /* q0 premul over clear(0.1, a=0): RGB (0.85,0.25,0.25), A 0.5 -> BGRA */
            ST_CHECK(rap_px_delta(frame + i_tl, (const uint8_t[4]){ 64u, 64u, 217u, 128u }) <= 1u,
                     "expected-frame premul TL quadrant");
            const size_t i_mask = ((size_t)40u * RAP_DIM + 40u) * 4u;
            /* writeMask RGB at TL: 0.5+0.34, 0.25+0.10, 0.75+0.10 = (0.84,0.35,0.85), alpha stays 0.5 */
            ST_CHECK(rap_px_delta(frame + i_mask, (const uint8_t[4]){ 217u, 89u, 214u, 128u }) <= 1u,
                     "expected-frame blendColor+writeMask center TL");

            rap_expected_scene(RAP_SCENE_MINI3D, frame);
            const size_t i_tr = ((size_t)32u * RAP_DIM + 96u) * 4u;
            const size_t i_bl = ((size_t)96u * RAP_DIM + 32u) * 4u;
            ST_CHECK(rap_px_delta(frame + i_tr, (const uint8_t[4]){ 204u, 102u, 51u, 255u }) <= 1u,
                     "expected-frame mini3d TR visible blue");
            ST_CHECK(rap_px_delta(frame + i_bl, (const uint8_t[4]){ 26u, 26u, 26u, 255u }) <= 1u,
                     "expected-frame mini3d BL culled -> clear");
            free(frame);
        }
    }
    /* Wave 16 W16-NM3: sRGB drawable + plain private-RT policy (pure CPU, gpu_calls=0). */
    ST_CHECK(rap_drawable_pixel_format(1) == MTLPixelFormatBGRA8Unorm_sRGB, "sRGB drawable format selection");
    ST_CHECK(rap_drawable_pixel_format(0) == MTLPixelFormatBGRA8Unorm, "linear drawable format selection");
    ST_CHECK(fabs(rap_srgb_encode_cpu(0.0) - 0.0) < 1e-9 && fabs(rap_srgb_encode_cpu(1.0) - 1.0) < 1e-9,
             "sRGB transfer endpoints");
    ST_CHECK(fabs(rap_srgb_encode_cpu(0.5) - 0.7353569830524495) < 1e-6, "sRGB transfer mid-grey 0.5 -> 0.735");
    ST_CHECK(rap_plain_private_rt_descriptor_valid(MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1u, 1u),
             "plain private RT descriptor accepted");
    ST_CHECK(!rap_plain_private_rt_descriptor_valid(MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1u, 1u),
             "shared RT descriptor is not plain-private");
    ST_CHECK(!rap_plain_private_rt_descriptor_valid(MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 2u, 1u),
             "mipmapped private RT refused");
    ST_CHECK(!rap_plain_private_rt_descriptor_valid(MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1u, 4u),
             "4x MSAA private RT refused");
    ST_CHECK(rap_classify_msaa_refusal(4u, 0) == RAP_G2_FB_UNSUPPORTED_MSAA, "4x MSAA classifies 0x400");
    ST_CHECK(rap_classify_msaa_refusal(4u, 1) == RAP_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA resolve classifies 0x800");
    ST_CHECK(rap_classify_msaa_refusal(1u, 1) == 0ull, "1x MSAA no refusal");
    ST_CHECK(kRapWindowResizeSequence[0].width == 128u && kRapWindowResizeSequence[1].width == 256u &&
             kRapWindowResizeSequence[2].width == 64u, "windowed resize sequence");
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
                              "sampler s1 [[sampler(1)]]", "constant Tint &mix_u [[buffer(0)]]" };
    if (validate_source(kSourceVertex, vs_must, sizeof vs_must / sizeof vs_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: vertex shader source\n"); }
    if (validate_source(kSourceFragment, fs_must, sizeof fs_must / sizeof fs_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: fragment shader source\n"); }
    if (validate_source(kSourceFragmentAlt, mt_must, sizeof mt_must / sizeof mt_must[0], NULL, 0u)) pass++;
    else { fail++; fprintf(stderr, "source FAIL: multi-texture fragment shader source\n"); }
    {
        const char *prt_must[] = { "#include <metal_stdlib>", "using namespace metal;",
                                   "fragment float4 plain_rt_fs", "constant RtTint &t [[buffer(0)]]" };
        if (validate_source(kSourceFragmentPlainRT, prt_must, sizeof prt_must / sizeof prt_must[0], NULL, 0u)) pass++;
        else { fail++; fprintf(stderr, "source FAIL: plain private-RT fragment shader source\n"); }
    }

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

    /* Wave 16 W16-NM3: windowed CAMetalLayer + sRGB drawable + plain private-RT policy token checks are also
     * enforced by the offline Python probe test; the shader source above is validated here (gpu_calls=0). */
    printf("metal_native_realapp_e2e_probe: MODE=validate-source checks=%d failed=%d scenes=%zu draws=%u gpu_calls=%u\n",
           pass, fail, RAP_SCENE_COUNT, total_draws, g_gpu_calls);
    return fail == 0 ? 0 : 1;
}

static int run_dry_run(uint32_t frames, int windowed, int plain_rt)
{
    printf("metal_native_realapp_e2e_probe: MODE=dry-run gpu_calls=0 frames=%u scenes=%zu\n",
           frames, RAP_SCENE_COUNT);
    for (size_t i = 0u; i < RAP_SCENE_COUNT; i++) {
        const rap_scene *s = &kScenes[i];
        const uint32_t draws = (strcmp(s->name, "multiframe_present") == 0)
                                   ? (uint32_t)(s->draws_per_frame * frames) : s->draws_per_frame;
        printf("scene %s draws=%u multitex=%d depth=%d blend_color=%d scissor=%d viewport=%d "
               "write_mask=%d vertex_bytes=%d fragment_bytes=%d desc=\"%s\"\n",
               s->name, draws, s->uses_multitex, s->uses_depth, s->uses_blend_color, s->uses_scissor,
               s->uses_viewport, s->uses_write_mask, s->uses_vertex_bytes, s->uses_fragment_bytes, s->desc);
    }
    if (windowed) {
        printf("windowed_plan: layer=CAMetalLayer drawable_format=BGRA8Unorm_sRGB drawable_format_raw=%u "
               "width=%u height=%u drawable_pool=%u resize_sequence=%ux%u,%ux%u,%ux%u plain_private_rt=1 "
               "sRGB=1 windowed=1 gpu_calls=0\n",
               (uint32_t)rap_drawable_pixel_format(1), RAP_WINDOW_DIM, RAP_WINDOW_DIM,
               RAP_WINDOW_DRAWABLE_POOL,
               kRapWindowResizeSequence[0].width, kRapWindowResizeSequence[0].height,
               kRapWindowResizeSequence[1].width, kRapWindowResizeSequence[1].height,
               kRapWindowResizeSequence[2].width, kRapWindowResizeSequence[2].height);
    }
    if (plain_rt) {
        printf("plain_private_rt_plan: format=BGRA8Unorm storage=MTLStorageModePrivate "
               "usage=RenderTarget|ShaderRead mips=1 samples=1 depth=Depth32Float depth_storage=Private "
               "native_backing=g2_color_planner msaa4x_mask=0x%llx gpu_calls=0\n",
               (unsigned long long)RAP_G2_FB_UNSUPPORTED_MSAA);
    }
    printf("metal_native_realapp_e2e_probe: MODE=dry-run state=skipped gpu_calls=0 telemetry_summary=pending\n");
    return 0;
}

/* ---- Live Metal path (never invoked offline; requires --live --i-understand-live-gpu) --------------------------- */

typedef struct {
    float pos[4];
    float color[4];
} rap_vertex;
_Static_assert(sizeof(rap_vertex) == 32u, "rap_vertex must be 32 bytes (float4 pos + float4 color)");

typedef struct {
    float rect[4];
    float tint[4];
} rap_xform;

typedef struct {
    float rgba[4];
} rap_tint;

static const rap_vertex kQuadVerts[6] = {
    {{ 0.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 0.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 0.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 1.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
    {{ 0.0f, 1.0f, 0.5f, 1.0f }, { 1, 1, 1, 1 }},
};

static void rap_make_quad_z(rap_vertex out[6], float z)
{
    static const float xy[6][2] = {
        { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f },
        { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f },
    };
    for (int i = 0; i < 6; i++) {
        out[i].pos[0] = xy[i][0];
        out[i].pos[1] = xy[i][1];
        out[i].pos[2] = z;
        out[i].pos[3] = 1.0f;
        out[i].color[0] = 1.0f; out[i].color[1] = 1.0f; out[i].color[2] = 1.0f; out[i].color[3] = 1.0f;
    }
}

static void rap_xf_set(rap_xform *xf, float rx, float ry, float rw, float rh,
                       float tr, float tg, float tb, float ta)
{
    xf->rect[0] = rx; xf->rect[1] = ry; xf->rect[2] = rw; xf->rect[3] = rh;
    xf->tint[0] = tr; xf->tint[1] = tg; xf->tint[2] = tb; xf->tint[3] = ta;
}

static const char *rap_err_desc(NSError *err)
{
    if (!err) return "(no NSError)";
    const char *d = err.localizedDescription.UTF8String;
    return (d && d[0]) ? d : "(empty error description)";
}

static double rap_now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static id<MTLLibrary> rap_library(id<MTLDevice> dev, NSString *src, const char *tag, NSError **err_out)
{
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) {
        fprintf(stderr, "probe: Metal setup failed stage=library[%s]: %s\n", tag, rap_err_desc(e));
        if (err_out) *err_out = e;
    }
    return lib;
}

static id<MTLFunction> rap_function(id<MTLLibrary> lib, NSString *name, const char *tag)
{
    if (!lib) return nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn)
        fprintf(stderr, "probe: Metal setup failed stage=function[%s] name=%s: entry point not found\n",
                tag, name.UTF8String);
    return fn;
}

static id<MTLRenderPipelineState> rap_pipeline(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs,
                                               const char *tag, MTLBlendOperation rgb_op,
                                               MTLBlendFactor src_rgb, MTLBlendFactor dst_rgb,
                                               MTLBlendFactor src_a, MTLBlendFactor dst_a,
                                               MTLColorWriteMask mask, MTLPixelFormat fmt, int depth,
                                               NSError **err_out)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = [NSString stringWithUTF8String:tag];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.rasterSampleCount = 1;
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    ca.pixelFormat = fmt;
    ca.writeMask = mask;
    ca.blendingEnabled = (rgb_op != MTLBlendOperationAdd || src_rgb != MTLBlendFactorOne ||
                          dst_rgb != MTLBlendFactorZero) ? YES : NO;
    ca.rgbBlendOperation = rgb_op;
    ca.alphaBlendOperation = MTLBlendOperationAdd;
    ca.sourceRGBBlendFactor = src_rgb;
    ca.destinationRGBBlendFactor = dst_rgb;
    ca.sourceAlphaBlendFactor = src_a;
    ca.destinationAlphaBlendFactor = dst_a;
    pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(rap_vertex);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;
    pd.vertexDescriptor = vd;
    NSError *e = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!pso) {
        fprintf(stderr, "probe: pipeline creation failed tag=%s stage=pipeline_state: %s\n",
                tag, rap_err_desc(e));
        if (err_out) *err_out = e;
    }
    return pso;
}

/* Buffer-backed shared linear texture (row pitch 256-byte aligned). Native Render G2 requires an
 * aligned linear backing VA for color attachments and sampled textures; a plain
 * [device newTextureWithDescriptor:] color texture has no G2 backing and fails closed with
 * "color attachment VA unaligned". MTLStorageModeShared also makes [rt getBytes:] deterministic. */
static id<MTLTexture> rap_buffer_texture(id<MTLDevice> dev, id<MTLBuffer> __strong *buf_out,
                                          NSUInteger w, NSUInteger h, NSUInteger bpr,
                                          MTLPixelFormat fmt, MTLTextureUsage usage)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w height:h mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    id<MTLBuffer> buf = [dev newBufferWithLength:bpr * h options:MTLResourceStorageModeShared];
    if (!buf) return nil;
    id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
    if (!tex) return nil;
    if (buf_out) *buf_out = buf;
    return tex;
}

static id<MTLTexture> rap_depth_texture(id<MTLDevice> dev, NSUInteger w, NSUInteger h)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:td];
}

static MTLRenderPassDescriptor *rap_color_pass_desc(id<MTLTexture> rt, MTLClearColor clear)
{
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = clear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    return rp;
}

typedef struct {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    id<MTLTexture> rt;
    id<MTLTexture> depth;
    id<MTLTexture> tex0;
    id<MTLTexture> tex1;
    id<MTLBuffer> rt_buf;
    id<MTLBuffer> tex0_buf;
    id<MTLBuffer> tex1_buf;
    id<MTLSamplerState> samp0;
    id<MTLSamplerState> samp1;
    id<MTLRenderPipelineState> p_premul;
    id<MTLRenderPipelineState> p_straight;
    id<MTLRenderPipelineState> p_add;
    id<MTLRenderPipelineState> p_rgbmask;
    id<MTLRenderPipelineState> p_multi;
    id<MTLRenderPipelineState> p_depth;
    id<MTLDepthStencilState> ds_le;
    uint32_t draws;
} rap_ctx;

/* Encode one scene into a fresh render pass. Returns 1 on success, 0 if the encoder is nil. */
static int rap_encode_scene(rap_ctx *c, int scene_id, id<MTLCommandBuffer> cb)
{
    const rap_tint white = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    const MTLViewport full_vp = { 0.0, 0.0, (double)RAP_DIM, (double)RAP_DIM, 0.0, 1.0 };
    const MTLScissorRect full_sc = { 0u, 0u, RAP_DIM, RAP_DIM };
    MTLRenderPassDescriptor *rp = nil;
    id<MTLRenderCommandEncoder> enc = nil;

    switch (scene_id) {
    case RAP_SCENE_PREMUL: {
        rp = rap_color_pass_desc(c->rt, MTLClearColorMake(0.1, 0.1, 0.1, 0.0));
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        [enc setRenderPipelineState:c->p_premul];
        [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
        [enc setFragmentBytes:&white length:sizeof white atIndex:0];
        [enc setCullMode:MTLCullModeNone];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        const float tints[4][4] = {
            { 0.8f, 0.2f, 0.2f, 0.5f },
            { 0.2f, 0.8f, 0.2f, 0.25f },
            { 0.2f, 0.2f, 0.8f, 0.75f },
            { 0.5f, 0.5f, 0.5f, 0.5f },
        };
        for (uint32_t q = 0u; q < 4u; q++) {
            MTLViewport vp = full_vp;
            MTLScissorRect sc = full_sc;
            if (q == 0u) sc = (MTLScissorRect){ 0u, 0u, 64u, 64u };
            else if (q == 1u) sc = (MTLScissorRect){ 64u, 0u, 64u, 64u };
            else if (q == 2u) vp = (MTLViewport){ 0.0, 64.0, 64.0, 64.0, 0.0, 1.0 };
            else vp = (MTLViewport){ 64.0, 64.0, 64.0, 64.0, 0.0, 1.0 };
            rap_xform xf;
            rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f,
                       tints[q][0], tints[q][1], tints[q][2], tints[q][3]);
            [enc setViewport:vp];
            [enc setScissorRect:sc];
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            c->draws++;
        }
        [enc setRenderPipelineState:c->p_rgbmask];
        [enc setViewport:full_vp];
        [enc setScissorRect:full_sc];
        [enc setBlendColorRed:0.5f green:0.25f blue:0.75f alpha:1.0f];
        rap_xform xf;
        rap_xf_set(&xf, 0.25f, 0.25f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f, 0.6f);
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc setFragmentBytes:&white length:sizeof white atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        break;
    }
    case RAP_SCENE_STRAIGHT: {
        rp = rap_color_pass_desc(c->rt, MTLClearColorMake(0.1, 0.1, 0.1, 1.0));
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        [enc setRenderPipelineState:c->p_straight];
        [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
        [enc setFragmentBytes:&white length:sizeof white atIndex:0];
        [enc setViewport:full_vp];
        [enc setScissorRect:full_sc];
        [enc setCullMode:MTLCullModeNone];
        rap_xform xf;
        rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 0.8f, 0.4f, 0.2f, 0.5f);
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        rap_xf_set(&xf, 0.25f, 0.25f, 0.5f, 0.5f, 0.2f, 0.6f, 0.8f, 0.25f);
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        break;
    }
    case RAP_SCENE_ADDITIVE: {
        rp = rap_color_pass_desc(c->rt, MTLClearColorMake(0.1, 0.1, 0.1, 1.0));
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        [enc setRenderPipelineState:c->p_add];
        [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
        [enc setFragmentBytes:&white length:sizeof white atIndex:0];
        [enc setViewport:full_vp];
        [enc setCullMode:MTLCullModeNone];
        rap_xform xf;
        rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 0.95f, 0.2f, 0.2f, 0.0f);
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc setScissorRect:(MTLScissorRect){ 0u, 0u, 64u, 128u }];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 0.2f, 0.95f, 0.2f, 0.0f);
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc setScissorRect:(MTLScissorRect){ 64u, 0u, 64u, 128u }];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        break;
    }
    case RAP_SCENE_MULTITEX: {
        rp = rap_color_pass_desc(c->rt, MTLClearColorMake(0.1, 0.1, 0.1, 1.0));
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        [enc setRenderPipelineState:c->p_multi];
        [enc setFragmentTexture:c->tex0 atIndex:0];
        [enc setFragmentTexture:c->tex1 atIndex:1];
        [enc setFragmentSamplerState:c->samp0 atIndex:0];
        [enc setFragmentSamplerState:c->samp1 atIndex:1];
        [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
        [enc setViewport:full_vp];
        [enc setScissorRect:full_sc];
        [enc setCullMode:MTLCullModeNone];
        rap_xform xf;
        rap_tint mix;
        rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f);
        mix.rgba[0] = 0.25f; mix.rgba[1] = 0.25f; mix.rgba[2] = 0.25f; mix.rgba[3] = 1.0f;
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc setFragmentBytes:&mix length:sizeof mix atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        rap_xf_set(&xf, 0.25f, 0.25f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f);
        mix.rgba[0] = 0.75f; mix.rgba[1] = 0.75f; mix.rgba[2] = 0.75f; mix.rgba[3] = 1.0f;
        [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
        [enc setFragmentBytes:&mix length:sizeof mix atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        c->draws++;
        break;
    }
    case RAP_SCENE_MINI3D: {
        rp = rap_color_pass_desc(c->rt, MTLClearColorMake(0.1, 0.1, 0.1, 1.0));
        rp.depthAttachment.texture = c->depth;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        [enc setRenderPipelineState:c->p_depth];
        [enc setDepthStencilState:c->ds_le];
        [enc setFragmentBytes:&white length:sizeof white atIndex:0];
        [enc setViewport:full_vp];
        [enc setScissorRect:full_sc];
        static const struct {
            float rect[4];
            float tint[4];
            float z;
            MTLCullMode cull;
            MTLWinding winding;
        } draws[4] = {
            { { 0.0f, 0.5f, 0.5f, 0.5f }, { 0.2f, 0.8f, 0.2f, 1.0f }, 0.2f, MTLCullModeBack, MTLWindingCounterClockwise },
            { { 0.0f, 0.5f, 0.5f, 0.5f }, { 0.8f, 0.2f, 0.2f, 1.0f }, 0.8f, MTLCullModeBack, MTLWindingCounterClockwise },
            { { 0.5f, 0.5f, 0.5f, 0.5f }, { 0.2f, 0.4f, 0.8f, 1.0f }, 0.4f, MTLCullModeFront, MTLWindingClockwise },
            { { 0.0f, 0.0f, 0.5f, 0.5f }, { 0.8f, 0.8f, 0.2f, 1.0f }, 0.4f, MTLCullModeBack, MTLWindingClockwise },
        };
        for (uint32_t k = 0u; k < 4u; k++) {
            rap_vertex verts[6];
            rap_make_quad_z(verts, draws[k].z);
            rap_xform xf;
            rap_xf_set(&xf, draws[k].rect[0], draws[k].rect[1], draws[k].rect[2], draws[k].rect[3],
                       draws[k].tint[0], draws[k].tint[1], draws[k].tint[2], draws[k].tint[3]);
            [enc setVertexBytes:verts length:sizeof verts atIndex:0];
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc setCullMode:draws[k].cull];
            [enc setFrontFacingWinding:draws[k].winding];
            [enc setDepthClipMode:MTLDepthClipModeClip];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            c->draws++;
        }
        break;
    }
    default:
        return 0;
    }
    [enc endEncoding];
    return 1;
}

static int rap_run_scene(rap_ctx *c, int scene_id, uint8_t *pixels)
{
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [c->queue commandBuffer];
        if (!cb) {
            fprintf(stderr, "probe: scene=%s stage=command_buffer: newCommandBuffer returned nil\n",
                    kScenes[scene_id].name);
            return 4;
        }
        if (!rap_encode_scene(c, scene_id, cb)) {
            fprintf(stderr, "probe: scene=%s stage=render_encoder: encoder creation returned nil: %s\n",
                    kScenes[scene_id].name, rap_err_desc(cb.error));
            return 4;
        }
        [cb commit];
        g_gpu_calls++;
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            fprintf(stderr, "probe: scene=%s stage=command_buffer: status=error error=%s\n",
                    kScenes[scene_id].name, rap_err_desc(cb.error));
            return 4;
        }
        [c->rt getBytes:pixels bytesPerRow:RAP_DIM * 4u
              fromRegion:MTLRegionMake2D(0, 0, RAP_DIM, RAP_DIM) mipmapLevel:0];
        return 0;
    }
}

static const uint32_t kSceneTol[RAP_FEATURE_SCENES] = { 1u, 1u, 1u, 2u, 1u };

static int run_live(uint32_t frames)
{
    @autoreleasepool {
        g_gpu_calls++;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "probe: Metal setup failed stage=device: MTLCreateSystemDefaultDevice returned nil\n");
            return 4;
        }
        rap_ctx c;
        c.dev = dev;
        c.queue = [dev newCommandQueue];
        c.rt = nil;
        c.depth = nil;
        c.tex0 = nil;
        c.tex1 = nil;
        c.rt_buf = nil;
        c.tex0_buf = nil;
        c.tex1_buf = nil;
        c.samp0 = nil;
        c.samp1 = nil;
        c.p_premul = nil;
        c.p_straight = nil;
        c.p_add = nil;
        c.p_rgbmask = nil;
        c.p_multi = nil;
        c.p_depth = nil;
        c.ds_le = nil;
        c.draws = 0u;
        if (!c.queue) {
            fprintf(stderr, "probe: Metal setup failed stage=command_queue: newCommandQueue returned nil\n");
            return 4;
        }

        /* Separate libraries so each embedded MSL string is self-contained (one struct VOut each). */
        NSError *err = nil;
        id<MTLLibrary> vlib = rap_library(dev, kSourceVertex, "vertex", &err);
        if (!vlib) { fprintf(stderr, "probe: Metal setup failed stage=library[vertex]: %s\n", rap_err_desc(err)); return 4; }
        id<MTLLibrary> flib_ui = rap_library(dev, kSourceFragment, "fragment_ui", &err);
        if (!flib_ui) { fprintf(stderr, "probe: Metal setup failed stage=library[fragment_ui]: %s\n", rap_err_desc(err)); return 4; }
        id<MTLLibrary> flib_mt = rap_library(dev, kSourceFragmentAlt, "fragment_multitex", &err);
        if (!flib_mt) { fprintf(stderr, "probe: Metal setup failed stage=library[fragment_multitex]: %s\n", rap_err_desc(err)); return 4; }
        id<MTLFunction> vs = rap_function(vlib, @"realapp_vs", "vertex");
        id<MTLFunction> fs_ui = rap_function(flib_ui, @"ui_color_fs", "fragment_ui");
        id<MTLFunction> fs_mt = rap_function(flib_mt, @"multitex_fs", "fragment_multitex");
        if (!vs || !fs_ui || !fs_mt) {
            fprintf(stderr, "probe: Metal setup failed stage=function: one or more shader entry points missing\n");
            return 4;
        }

        NSError *perr = nil;
        c.p_premul = rap_pipeline(dev, vs, fs_ui, "ui_premul_stack", MTLBlendOperationAdd,
                                  MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                  MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                  MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0, &perr);
        if (!c.p_premul) { fprintf(stderr, "probe: pipeline creation failed tag=ui_premul_stack: %s\n", rap_err_desc(perr)); return 4; }
        c.p_straight = rap_pipeline(dev, vs, fs_ui, "ui_straight_alpha", MTLBlendOperationAdd,
                                    MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
                                    MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                    MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0, &perr);
        if (!c.p_straight) { fprintf(stderr, "probe: pipeline creation failed tag=ui_straight_alpha: %s\n", rap_err_desc(perr)); return 4; }
        c.p_add = rap_pipeline(dev, vs, fs_ui, "ui_additive_glow", MTLBlendOperationAdd,
                               MTLBlendFactorOne, MTLBlendFactorOne,
                               MTLBlendFactorOne, MTLBlendFactorOne,
                               MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0, &perr);
        if (!c.p_add) { fprintf(stderr, "probe: pipeline creation failed tag=ui_additive_glow: %s\n", rap_err_desc(perr)); return 4; }
        c.p_rgbmask = rap_pipeline(dev, vs, fs_ui, "ui_blendcolor_writemask", MTLBlendOperationAdd,
                                   MTLBlendFactorBlendColor, MTLBlendFactorOneMinusSourceAlpha,
                                   MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                   MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue,
                                   MTLPixelFormatBGRA8Unorm, 0, &perr);
        if (!c.p_rgbmask) { fprintf(stderr, "probe: pipeline creation failed tag=ui_blendcolor_writemask: %s\n", rap_err_desc(perr)); return 4; }
        c.p_multi = rap_pipeline(dev, vs, fs_mt, "multitex_quad", MTLBlendOperationAdd,
                                 MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                 MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                                 MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 0, &perr);
        if (!c.p_multi) { fprintf(stderr, "probe: pipeline creation failed tag=multitex_quad: %s\n", rap_err_desc(perr)); return 4; }
        c.p_depth = rap_pipeline(dev, vs, fs_ui, "mini3d_transformed", MTLBlendOperationAdd,
                                 MTLBlendFactorOne, MTLBlendFactorZero,
                                 MTLBlendFactorOne, MTLBlendFactorZero,
                                 MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 1, &perr);
        if (!c.p_depth) { fprintf(stderr, "probe: pipeline creation failed tag=mini3d_transformed: %s\n", rap_err_desc(perr)); return 4; }

        c.rt = rap_buffer_texture(dev, &c.rt_buf, RAP_DIM, RAP_DIM, RAP_DIM * 4u, MTLPixelFormatBGRA8Unorm,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!c.rt) { fprintf(stderr, "probe: Metal setup failed stage=texture[rt]\n"); return 4; }
        c.depth = rap_depth_texture(dev, RAP_DIM, RAP_DIM);
        if (!c.depth) { fprintf(stderr, "probe: Metal setup failed stage=texture[depth]\n"); return 4; }
        c.tex0 = rap_buffer_texture(dev, &c.tex0_buf, RAP_TEX_DIM, RAP_TEX_DIM, RAP_TEX_BPR,
                                    MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead);
        if (!c.tex0) { fprintf(stderr, "probe: Metal setup failed stage=texture[tex0]\n"); return 4; }
        c.tex1 = rap_buffer_texture(dev, &c.tex1_buf, RAP_TEX_DIM, RAP_TEX_DIM, RAP_TEX_BPR,
                                    MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead);
        if (!c.tex1) { fprintf(stderr, "probe: Metal setup failed stage=texture[tex1]\n"); return 4; }
        uint8_t texbuf0[RAP_TEX_DIM * RAP_TEX_DIM * 4u];
        uint8_t texbuf1[RAP_TEX_DIM * RAP_TEX_DIM * 4u];
        uint8_t texrow0[RAP_TEX_BPR * RAP_TEX_DIM];
        uint8_t texrow1[RAP_TEX_BPR * RAP_TEX_DIM];
        rap_fill_tex0(texbuf0);
        rap_fill_tex1(texbuf1);
        memset(texrow0, 0, sizeof texrow0);
        memset(texrow1, 0, sizeof texrow1);
        for (uint32_t ty = 0u; ty < RAP_TEX_DIM; ty++) {
            memcpy(texrow0 + (size_t)ty * RAP_TEX_BPR, texbuf0 + (size_t)ty * RAP_TEX_DIM * 4u, RAP_TEX_DIM * 4u);
            memcpy(texrow1 + (size_t)ty * RAP_TEX_BPR, texbuf1 + (size_t)ty * RAP_TEX_DIM * 4u, RAP_TEX_DIM * 4u);
        }
        const MTLRegion tex_region = MTLRegionMake2D(0, 0, RAP_TEX_DIM, RAP_TEX_DIM);
        [c.tex0 replaceRegion:tex_region mipmapLevel:0 withBytes:texrow0 bytesPerRow:RAP_TEX_BPR];
        [c.tex1 replaceRegion:tex_region mipmapLevel:0 withBytes:texrow1 bytesPerRow:RAP_TEX_BPR];

        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterNearest;
        sd0.magFilter = MTLSamplerMinMagFilterNearest;
        sd0.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd0.tAddressMode = MTLSamplerAddressModeClampToEdge;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear;
        sd1.magFilter = MTLSamplerMinMagFilterLinear;
        sd1.sAddressMode = MTLSamplerAddressModeRepeat;
        sd1.tAddressMode = MTLSamplerAddressModeRepeat;
        c.samp0 = [dev newSamplerStateWithDescriptor:sd0];
        c.samp1 = [dev newSamplerStateWithDescriptor:sd1];
        if (!c.samp0 || !c.samp1) {
            fprintf(stderr, "probe: Metal setup failed stage=sampler_state\n");
            return 4;
        }

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        c.ds_le = [dev newDepthStencilStateWithDescriptor:dsd];
        if (!c.ds_le) {
            fprintf(stderr, "probe: Metal setup failed stage=depth_stencil_state\n");
            return 4;
        }

        uint8_t *expected = (uint8_t *)calloc((size_t)RAP_FEATURE_SCENES, RAP_PIXELS * 4u);
        uint8_t *pixels = (uint8_t *)calloc(1u, RAP_PIXELS * 4u);
        if (!expected || !pixels) {
            fprintf(stderr, "probe: Metal setup failed stage=host_alloc\n");
            free(expected); free(pixels);
            return 4;
        }
        for (int s = 0; s < RAP_FEATURE_SCENES; s++)
            rap_expected_scene(s, expected + (size_t)s * RAP_PIXELS * 4u);

        uint32_t passed = 0u, failed = 0u;
        uint32_t total_draws = 0u;
        uint32_t total_cbs = 0u;

        /* ---- Single-frame verification of each of the 5 feature scenes ---- */
        for (int s = 0; s < RAP_FEATURE_SCENES; s++) {
            const uint8_t *want = expected + (size_t)s * RAP_PIXELS * 4u;
            const double t0 = rap_now_ms();
            const int rc = rap_run_scene(&c, s, pixels);
            const double elapsed = rap_now_ms() - t0;
            if (rc != 0) { free(expected); free(pixels); return rc; }
            total_draws += kScenes[s].draws_per_frame;
            total_cbs++;
            rap_verify_result vr;
            rap_verify_scene(s, pixels, want, kSceneTol[s], &vr);
            const int ok = (vr.mismatched == 0u) && (vr.checks_pass == vr.checks_total);
            printf("scene=%s status=%s checks=%u/%u pixels=%u exact=%u within_tol=%u mismatched=%u tol=%u "
                   "max_delta=%u draws=%u elapsed_ms=%.3f gpu_calls=1\n",
                   kScenes[s].name, ok ? "PASS" : "FAIL", vr.checks_pass, vr.checks_total,
                   RAP_PIXELS, vr.exact, vr.within_tol, vr.mismatched, kSceneTol[s], vr.max_delta,
                   kScenes[s].draws_per_frame, elapsed);
            if (!ok) {
                failed++;
                if (vr.has_first) {
                    printf("scene=%s detail=first_mismatch x=%u y=%u got_bgra=%u,%u,%u,%u "
                           "want_bgra=%u,%u,%u,%u max_delta=%u\n",
                           kScenes[s].name, vr.first_x, vr.first_y,
                           vr.first_got[0], vr.first_got[1], vr.first_got[2], vr.first_got[3],
                           vr.first_want[0], vr.first_want[1], vr.first_want[2], vr.first_want[3],
                           vr.max_delta);
                }
                if (vr.has_spot_fail) {
                    printf("scene=%s detail=spot_check_fail x=%u y=%u\n",
                           kScenes[s].name, vr.spot_fail_x, vr.spot_fail_y);
                }
            } else {
                passed++;
            }
        }

        /* ---- Multi-frame loop: every feature scene rendered + verified on every frame ---- */
        {
            const double t0 = rap_now_ms();
            const uint32_t draws_before = total_draws;
            const uint32_t cbs_before = total_cbs;
            uint32_t agg_exact = 0u, agg_within = 0u, agg_mismatch = 0u, agg_max = 0u;
            uint32_t agg_checks_pass = 0u, agg_checks_total = 0u;
            int mf_ok = 1;
            int mf_has_first = 0;
            uint32_t mf_first_x = 0u, mf_first_y = 0u, mf_first_scene = 0u, mf_first_frame = 0u;
            uint8_t mf_got[4] = { 0, 0, 0, 0 }, mf_want[4] = { 0, 0, 0, 0 };
            for (uint32_t f = 0u; f < frames && mf_ok; f++) {
                for (int s = 0; s < RAP_FEATURE_SCENES; s++) {
                    const uint8_t *want = expected + (size_t)s * RAP_PIXELS * 4u;
                    const int rc = rap_run_scene(&c, s, pixels);
                    if (rc != 0) { free(expected); free(pixels); return rc; }
                    total_draws += kScenes[s].draws_per_frame;
                    total_cbs++;
                    rap_verify_result vr;
                    rap_verify_scene(s, pixels, want, kSceneTol[s], &vr);
                    agg_exact += vr.exact;
                    agg_within += vr.within_tol;
                    agg_mismatch += vr.mismatched;
                    if (vr.max_delta > agg_max) agg_max = vr.max_delta;
                    agg_checks_pass += vr.checks_pass;
                    agg_checks_total += vr.checks_total;
                    if (vr.mismatched != 0u || vr.checks_pass != vr.checks_total) {
                        mf_ok = 0;
                        if (!mf_has_first && vr.has_first) {
                            mf_has_first = 1;
                            mf_first_x = vr.first_x; mf_first_y = vr.first_y;
                            mf_first_scene = (uint32_t)s; mf_first_frame = f;
                            memcpy(mf_got, vr.first_got, 4u);
                            memcpy(mf_want, vr.first_want, 4u);
                        }
                        break;
                    }
                }
            }
            const double elapsed = rap_now_ms() - t0;
            const uint32_t agg_pixels = RAP_PIXELS * (uint32_t)RAP_FEATURE_SCENES * frames;
            const uint32_t mf_draws = total_draws - draws_before;
            const uint32_t mf_cbs = total_cbs - cbs_before;
            printf("scene=multiframe_present status=%s frames=%u checks=%u/%u pixels=%u exact=%u "
                   "within_tol=%u mismatched=%u tol=max_2 max_delta=%u draws=%u elapsed_ms=%.3f gpu_calls=%u\n",
                   mf_ok ? "PASS" : "FAIL", frames, agg_checks_pass, agg_checks_total, agg_pixels,
                   agg_exact, agg_within, agg_mismatch, agg_max, mf_draws, elapsed, mf_cbs);
            if (!mf_ok) {
                failed++;
                if (mf_has_first) {
                    printf("scene=multiframe_present detail=first_mismatch frame=%u sub_scene=%s x=%u y=%u "
                           "got_bgra=%u,%u,%u,%u want_bgra=%u,%u,%u,%u\n",
                           mf_first_frame, kScenes[mf_first_scene].name, mf_first_x, mf_first_y,
                           mf_got[0], mf_got[1], mf_got[2], mf_got[3],
                           mf_want[0], mf_want[1], mf_want[2], mf_want[3]);
                }
            } else {
                passed++;
            }
        }

        const int all_ok = (failed == 0u) && (passed == (uint32_t)RAP_SCENE_COUNT);
        printf("metal_native_realapp_e2e_probe: MODE=live frames=%u scenes=%zu passed=%u failed=%u "
               "draws=%u gpu_calls=%u state=%s\n",
               frames, RAP_SCENE_COUNT, passed, failed, total_draws, g_gpu_calls,
               all_ok ? "done" : "failed");
        printf("summary: scenes=%zu passed=%u failed=%u frames=%u draws=%u gpu_calls=%u\n",
               RAP_SCENE_COUNT, passed, failed, frames, total_draws, g_gpu_calls);
        printf("NVMTL_TELEMETRY_SUMMARY probe=realapp frames=%u draws=%u gpu_calls=%u\n",
               frames, total_draws, g_gpu_calls);
        free(expected);
        free(pixels);
        return all_ok ? 0 : 1;
    }
}

/* ---- Wave 16 W16-NM3 live windowed CAMetalLayer / plain private-RT path (owner-gated --live only) ------------ */

/* Minimal runtime-lookup protocols for CAMetalLayer so this probe links with Metal + Foundation only (no
 * QuartzCore link dependency); the class is resolved with NSClassFromString(@"CAMetalLayer") at live time. */
@protocol RAPMetalDrawable <MTLDrawable>
@property (readonly) id<MTLTexture> texture;
@end
@protocol RAPCAMetalLayer <NSObject>
- (void)setDevice:(id<MTLDevice>)device;
- (void)setPixelFormat:(MTLPixelFormat)format;
- (void)setDrawableSize:(CGSize)size;
- (void)setBounds:(CGRect)bounds;
- (void)setContentsScale:(CGFloat)scale;
- (void)setFramebufferOnly:(BOOL)framebufferOnly;
- (void)setMaximumDrawableCount:(NSUInteger)count;
- (id<RAPMetalDrawable>)nextDrawable;
@end

static id rap_cametal_layer_new(void)
{
    /* Wave 17B (Item 269): load AppKit before QuartzCore/CAMetalLayer is realized. On Darwin 25.6 creating
     * CAMetalLayer before AppKit dlopen leaves NSViewBackingLayer without NS_setView: (class_respondsToSelector
     * == 0), so any later NSWindow content view creation aborts with NSInvalidArgumentException. */
    { static void *ak; if (!ak) ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW | RTLD_GLOBAL); (void)ak; }
    Class cls = NSClassFromString(@"CAMetalLayer");
    if (!cls) return nil;
    return ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("layer"));
}

/* Wave 17 W17-NM1: attach the CAMetalLayer to an NSWindow content view (mirroring
 * metal_native_present_probe --windowed) so --windowed exercises real window_attached=1 native present.
 * AppKit is resolved dynamically at live time only: offline modes never load it and this probe keeps its
 * Metal + Foundation link surface (no QuartzCore/AppKit link dependency). */
static void *rap_attach_layer_to_window(id layer)
{
    if (!layer) return NULL;
    static void *appkit;
    if (!appkit)
        appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW | RTLD_GLOBAL);
    Class app_cls = objc_getClass("NSApplication");
    Class win_cls = objc_getClass("NSWindow");
    Class view_cls = objc_getClass("NSView");
    if (!app_cls || !win_cls || !view_cls) return NULL;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
    if (!app) return NULL;
    ((void (*)(id, SEL, long))objc_msgSend)(app, sel_registerName("setActivationPolicy:"), 1L);
    const NSRect rect = NSMakeRect(0.0, 0.0, (CGFloat)RAP_WINDOW_DIM, (CGFloat)RAP_WINDOW_DIM);
    id win_alloc = ((id (*)(id, SEL))objc_msgSend)((id)win_cls, sel_registerName("alloc"));
    id win = ((id (*)(id, SEL, NSRect, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
        win_alloc, sel_registerName("initWithContentRect:styleMask:backing:defer:"),
        rect, (NSUInteger)0 /* NSWindowStyleMaskBorderless (Wave 17B: 1 is NSWindowStyleMaskTitled) */,
        (NSUInteger)2 /* NSBackingStoreBuffered */, (BOOL)NO);
    if (!win) return NULL;
    ((void (*)(id, SEL, BOOL))objc_msgSend)(win, sel_registerName("setReleasedWhenClosed:"), NO);
    id view_alloc = ((id (*)(id, SEL))objc_msgSend)((id)view_cls, sel_registerName("alloc"));
    id view = ((id (*)(id, SEL, NSRect))objc_msgSend)(view_alloc, sel_registerName("initWithFrame:"), rect);
    if (!view) return NULL;
    ((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setWantsLayer:"), YES);
    ((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("setLayer:"), layer);
    ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("setContentView:"), view);
    ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("orderFront:"), nil);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), YES);
    /* Pin the window/view for the short-lived probe (released by process exit). */
    void *keep_win = (__bridge_retained void *)win;
    void *keep_view = (__bridge_retained void *)view;
    (void)keep_view;
    return keep_win;
}

static int run_live_plain_rt(uint32_t frames, int windowed)
{
    @autoreleasepool {
        g_gpu_calls++;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "probe: plain_rt Metal setup failed stage=device\n");
            return 4;
        }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) {
            fprintf(stderr, "probe: plain_rt Metal setup failed stage=command_queue\n");
            return 4;
        }
        NSError *err = nil;
        id<MTLLibrary> vlib = rap_library(dev, kSourceVertex, "vertex", &err);
        if (!vlib) return 4;
        id<MTLLibrary> flib_ui = rap_library(dev, kSourceFragment, "fragment_ui", &err);
        if (!flib_ui) return 4;
        id<MTLLibrary> flib_rt = rap_library(dev, kSourceFragmentPlainRT, "fragment_plain_rt", &err);
        if (!flib_rt) return 4;
        id<MTLFunction> vs = rap_function(vlib, @"realapp_vs", "vertex");
        id<MTLFunction> fs_ui = rap_function(flib_ui, @"ui_color_fs", "fragment_ui");
        id<MTLFunction> fs_rt = rap_function(flib_rt, @"plain_rt_fs", "fragment_plain_rt");
        if (!vs || !fs_ui || !fs_rt) return 4;

        NSError *perr = nil;
        id<MTLRenderPipelineState> p_rt = rap_pipeline(
            dev, vs, fs_ui, "plain_private_rt", MTLBlendOperationAdd,
            MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
            MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
            MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm, 1, &perr);
        if (!p_rt) { fprintf(stderr, "probe: pipeline creation failed tag=plain_private_rt: %s\n", rap_err_desc(perr)); return 4; }
        id<MTLRenderPipelineState> p_srgb = rap_pipeline(
            dev, vs, fs_rt, "cametal_srgb_drawable", MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorZero,
            MTLColorWriteMaskAll, MTLPixelFormatBGRA8Unorm_sRGB, 0, &perr);
        if (!p_srgb) { fprintf(stderr, "probe: pipeline creation failed tag=cametal_srgb_drawable: %s\n", rap_err_desc(perr)); return 4; }

        MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:RAP_WINDOW_DIM
                                                                                      height:RAP_WINDOW_DIM
                                                                                   mipmapped:NO];
        rtd.storageMode = MTLStorageModePrivate;
        rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtd.sampleCount = 1;
        if (!rap_plain_private_rt_descriptor_valid(rtd.pixelFormat, rtd.storageMode, rtd.usage,
                                                   rtd.mipmapLevelCount, rtd.sampleCount)) {
            fprintf(stderr, "probe: plain_rt descriptor failed policy validation\n");
            return 4;
        }
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
        if (!rt) { fprintf(stderr, "probe: plain_rt Metal setup failed stage=texture[rt]\n"); return 4; }
        id<MTLTexture> depth = rap_depth_texture(dev, RAP_WINDOW_DIM, RAP_WINDOW_DIM);
        if (!depth) { fprintf(stderr, "probe: plain_rt Metal setup failed stage=texture[depth]\n"); return 4; }
        const NSUInteger rb_bpr = 512u; /* 256B-aligned row for a 128 px BGRA8 RT */
        id<MTLBuffer> rb = [dev newBufferWithLength:rb_bpr * RAP_WINDOW_DIM options:MTLResourceStorageModeShared];
        if (!rb) { fprintf(stderr, "probe: plain_rt Metal setup failed stage=readback_buffer\n"); return 4; }
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dsd];
        if (!ds) { fprintf(stderr, "probe: plain_rt Metal setup failed stage=depth_stencil_state\n"); return 4; }

        id layer = nil;
        if (windowed) {
            layer = rap_cametal_layer_new();
            if (!layer) { fprintf(stderr, "probe: windowed Metal setup failed stage=cametal_layer\n"); return 4; }
            id<RAPCAMetalLayer> ml = (id<RAPCAMetalLayer>)layer;
            [ml setDevice:dev];
            [ml setPixelFormat:rap_drawable_pixel_format(1)];
            [ml setFramebufferOnly:YES];
            [ml setMaximumDrawableCount:RAP_WINDOW_DRAWABLE_POOL];
            [ml setBounds:CGRectMake(0.0, 0.0, (CGFloat)RAP_WINDOW_DIM, (CGFloat)RAP_WINDOW_DIM)];
            [ml setContentsScale:1.0];
            [ml setDrawableSize:CGSizeMake((CGFloat)RAP_WINDOW_DIM, (CGFloat)RAP_WINDOW_DIM)];
            /* Wave 17 W17-NM1: host the layer in a real NSWindow so presentDrawable: classifies as
             * window_attached=1 and executes the windowed native present contract. */
            if (!rap_attach_layer_to_window(layer)) {
                fprintf(stderr, "probe: windowed Metal setup failed stage=window_attach\n");
                return 4;
            }
        }

        uint8_t *expected = (uint8_t *)calloc(1u, RAP_PIXELS * 4u);
        uint8_t *got = (uint8_t *)calloc(1u, RAP_PIXELS * 4u);
        if (!expected || !got) { free(expected); free(got); return 4; }
        rap_expected_scene(RAP_SCENE_STRAIGHT, expected);

        /* ---- Render the straight-alpha reference scene into the plain PRIVATE color+depth RT, read back ---- */
        uint32_t draws = 0u;
        {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (!cb) { free(expected); free(got); return 4; }
            MTLRenderPassDescriptor *rp = rap_color_pass_desc(rt, MTLClearColorMake(0.1, 0.1, 0.1, 1.0));
            rp.depthAttachment.texture = depth;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.clearDepth = 1.0;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            if (!enc) { free(expected); free(got); return 4; }
            const rap_tint white = { { 1.0f, 1.0f, 1.0f, 1.0f } };
            const MTLViewport full_vp = { 0.0, 0.0, (double)RAP_WINDOW_DIM, (double)RAP_WINDOW_DIM, 0.0, 1.0 };
            const MTLScissorRect full_sc = { 0u, 0u, RAP_WINDOW_DIM, RAP_WINDOW_DIM };
            [enc setRenderPipelineState:p_rt];
            [enc setDepthStencilState:ds];
            [enc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
            [enc setFragmentBytes:&white length:sizeof white atIndex:0];
            [enc setViewport:full_vp];
            [enc setScissorRect:full_sc];
            [enc setCullMode:MTLCullModeNone];
            rap_xform xf;
            rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 0.8f, 0.4f, 0.2f, 0.5f);
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            draws++;
            rap_xf_set(&xf, 0.25f, 0.25f, 0.5f, 0.5f, 0.2f, 0.6f, 0.8f, 0.25f);
            [enc setVertexBytes:&xf length:sizeof xf atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            draws++;
            [enc endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            if (!bl) { free(expected); free(got); return 4; }
            [bl copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(RAP_WINDOW_DIM, RAP_WINDOW_DIM, 1)
                       toBuffer:rb destinationOffset:0 destinationBytesPerRow:rb_bpr
          destinationBytesPerImage:rb_bpr * RAP_WINDOW_DIM];
            [bl endEncoding];
            [cb commit];
            g_gpu_calls++;
            [cb waitUntilCompleted];
            if (cb.status == MTLCommandBufferStatusError) {
                fprintf(stderr, "probe: plain_rt command buffer error: %s\n", rap_err_desc(cb.error));
                free(expected); free(got);
                return 4;
            }
            for (uint32_t y = 0u; y < RAP_WINDOW_DIM; y++)
                memcpy(got + (size_t)y * RAP_WINDOW_DIM * 4u,
                       (const uint8_t *)rb.contents + (size_t)y * rb_bpr, RAP_WINDOW_DIM * 4u);
        }
        rap_verify_result vr;
        rap_verify_scene(RAP_SCENE_STRAIGHT, got, expected, 1u, &vr);
        const int plain_ok = (vr.mismatched == 0u) && (vr.checks_pass == vr.checks_total);
        printf("scene=plain_private_rt status=%s exact=%u within_tol=%u mismatched=%u max_delta=%u draws=%u "
               "pixel_format=BGRA8Unorm storage=Private mips=1 samples=1 gpu_calls=1\n",
               plain_ok ? "PASS" : "FAIL", vr.exact, vr.within_tol, vr.mismatched, vr.max_delta, draws);

        /* ---- Windowed CAMetalLayer sRGB drawable loop (resizes across frames, presentDrawable:) ---- */
        uint32_t presents = 0u;
        if (windowed) {
            id<RAPCAMetalLayer> ml = (id<RAPCAMetalLayer>)layer;
            for (uint32_t f = 0u; f < frames; f++) {
                const rap_window_size sz = kRapWindowResizeSequence[f % 3u];
                [ml setDrawableSize:CGSizeMake((CGFloat)sz.width, (CGFloat)sz.height)];
                id<RAPMetalDrawable> dr = [ml nextDrawable];
                if (!dr || !dr.texture ||
                    dr.texture.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB) {
                    fprintf(stderr, "probe: windowed nextDrawable/sRGB drawable failed frame=%u\n", f);
                    free(expected); free(got);
                    return 4;
                }
                id<MTLCommandBuffer> dcb = [queue commandBuffer];
                if (!dcb) { free(expected); free(got); return 4; }
                MTLRenderPassDescriptor *drp = [MTLRenderPassDescriptor renderPassDescriptor];
                drp.colorAttachments[0].texture = dr.texture;
                drp.colorAttachments[0].loadAction = MTLLoadActionClear;
                drp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
                drp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> denc = [dcb renderCommandEncoderWithDescriptor:drp];
                if (!denc) { free(expected); free(got); return 4; }
                [denc setRenderPipelineState:p_srgb];
                [denc setVertexBytes:kQuadVerts length:sizeof kQuadVerts atIndex:0];
                rap_tint tint;
                tint.rgba[0] = 0.8f; tint.rgba[1] = 0.4f; tint.rgba[2] = 0.2f; tint.rgba[3] = 1.0f;
                [denc setFragmentBytes:&tint length:sizeof tint atIndex:0];
                rap_xform xf;
                rap_xf_set(&xf, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f);
                [denc setVertexBytes:&xf length:sizeof xf atIndex:1];
                const MTLViewport dvp = { 0.0, 0.0, (double)sz.width, (double)sz.height, 0.0, 1.0 };
                const MTLScissorRect dsc = { 0u, 0u, sz.width, sz.height };
                [denc setViewport:dvp];
                [denc setScissorRect:dsc];
                [denc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                draws++;
                [denc endEncoding];
                [dcb presentDrawable:dr];
                [dcb commit];
                g_gpu_calls++;
                [dcb waitUntilCompleted];
                if (dcb.status == MTLCommandBufferStatusError) {
                    fprintf(stderr, "probe: windowed frame=%u command buffer error: %s\n", f, rap_err_desc(dcb.error));
                    free(expected); free(got);
                    return 4;
                }
                presents++;
            }
        }
        const int all_ok = plain_ok;
        printf("metal_native_realapp_e2e_probe: MODE=live-plain-rt windowed=%d frames=%u presents=%u draws=%u "
               "gpu_calls=%u state=%s\n",
               windowed, frames, presents, draws, g_gpu_calls, all_ok ? "done" : "failed");
        free(expected);
        free(got);
        return all_ok ? 0 : 1;
    }
}

/* ---- CLI -------------------------------------------------------------------------------------------------------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --dry-run | --self-test | --validate-source | --live --i-understand-live-gpu [--frames N]\n"
            "            [--windowed] [--plain-rt]\n"
            "  --dry-run           print planned scenes/feature matrix (gpu_calls=0)\n"
            "  --self-test         run CPU reference checks (gpu_calls=0)\n"
            "  --validate-source   validate embedded MSL shader sources + scene matrix (gpu_calls=0)\n"
            "  --live              run Metal scenes (requires --i-understand-live-gpu; never run offline)\n"
            "  --windowed          live/--dry-run: windowed CAMetalLayer sRGB drawable + plain private-RT mode\n"
            "  --plain-rt          live/--dry-run: plain MTLStorageModePrivate RT + private D32F depth mode\n"
            "  --frames N          multi-frame loop count for --dry-run/--live (1..%u, default %u)\n",
            argv0, RAP_MAX_FRAMES, RAP_DEFAULT_FRAMES);
}

int main(int argc, char **argv)
{
    int dry = 0, self = 0, vind = 0, live = 0, ack = 0, windowed = 0, plain_rt = 0;
    uint32_t frames = RAP_DEFAULT_FRAMES;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) vind = 1;
        else if (strcmp(argv[i], "--live") == 0) live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack = 1;
        else if (strcmp(argv[i], "--windowed") == 0) windowed = 1;
        else if (strcmp(argv[i], "--plain-rt") == 0) plain_rt = 1;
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
        if (windowed || plain_rt) return run_live_plain_rt(frames, windowed);
        return run_live(frames);
    }
    if (self) return run_self_test();
    if (vind) return run_validate_source();
    if (dry) return run_dry_run(frames, windowed, plain_rt);
    usage(argv[0]);
    return 2;
}
