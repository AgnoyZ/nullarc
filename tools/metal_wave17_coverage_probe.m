/*
 * metal_wave17_coverage_probe.m - Wave 17 W17-NM2 (Item 269) 10-scene offscreen Metal G2 coverage probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Scenes (each is a self-contained offscreen 64x64 Metal render + deterministic CPU reference check):
 *   1. mrt4_clear_blend        4 RTs (RGBA8 + BGRA8_sRGB + RGBA16F + R8), per-RT LoadActionClear,
 *                              distinct blend/write masks, readback all 4
 *   2. vfmt_matrix             29 vertex-format sub-checks: Half2/3/4, Short2/3/4 (+Normalized),
 *                              UShort2/3/4 (+Normalized), UChar2/3/4 (+Normalized), Int/UInt 1..4,
 *                              with 3-component DST_SEL=(X,Y,Z,1) observed through W=1
 *   3. compare_sampler_shadow  depth2d<float> + sampler(compare less / less_equal) vs a D32F target
 *                              (requires NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 for native G2 admission)
 *   4. texture2d_array_sample  2-layer MTLTextureType2DArray sampled by slice (GFX_TEX_EXT=1)
 *   5. linestrip_prim          MTLPrimitiveTypeLineStrip with exact row coverage
 *   6. point_sprite_coord      [[point_size]] + [[point_coord]] on MTLPrimitiveTypePoint
 *   7. instanced_base_instance instanceCount=3, baseInstance=5; [[instance_id]] + [[base_instance]]
 *   8. fc_shader               MSL [[function_constant(0)]] specialized via MTLFunctionConstantValues
 *                              (clean fail-closed without NVMTL_AIR_COMPILER_FC=1, native with FC=1)
 *   9. gfx_tex_ext_formats     sample R16F, RG16F, R32F, BGR10A2Unorm, BGRA8_sRGB, Depth32Float,
 *                              Depth16Unorm (GFX_TEX_EXT=1)
 *  10. mrt3_depth_stencil      MRT3 + D32F_S8 split depth/stencil planes
 *
 * Wave 18B (Item 272) opt-in scene (NOT part of the 10 default scenes; explicit --scene fc_matrix only):
 *  11. fc_matrix              bool + int32 + float + float4 function constants with
 *                              is_function_constant_defined across VS + PS (requires NVMTL_AIR_COMPILER_FC=1)
 *
 * Offline-first contract (mirrors tools/metal_native_render_g2_probe.m):
 *   --help / --dry-run / --self-test / --validate-source exit 0 without touching Metal (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *   --scene <name|all> / --skip-scene <name[,...]> select scenes; unknown names exit 2.
 *   Compatible with NVMTL_RENDER_SHADOW_DIFF=1 (the plugin emits shadow-diff[g2] lines itself).
 *   Wave32-safe synthetic shaders; zero AppKit dependency (offscreen only).
 *
 * Expected native opt-in environment:
 *   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_wave17_coverage_probe NVMTL_RENDER_G2=1
 *   NVMTL_AIR_GRAPHICS_COMPILER=nir [NVMTL_RENDER_G2_AIR_NIR=1]
 *   NVMTL_AIR_COMPILER_FC=1 for fc_shader; NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 for scenes 3/4/9.
 *   NVMTL_RENDER_G2_LOG=1 enables additive per-attempt capture diagnostics.
 *
 * Exit codes: 0 pass/offline; 1 pixel/self-test failure; 2 usage error;
 *             3 --live refused without ack; 4 Metal setup/runtime failure.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       tools/metal_wave17_coverage_probe.m -o build/tools/metal_wave17_coverage_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define W17_DIM          64u
#define W17_PIXELS       (W17_DIM * W17_DIM)
#define W17_BPP          4u
#define W17_ROW_PITCH    (W17_DIM * W17_BPP)          /* 256-byte aligned linear row pitch */
#define W17_BUF_BYTES    (W17_ROW_PITCH * W17_DIM)    /* 16384 bytes per 64x64 RGBA8 image */

static const char *const kSceneMrt4        = "mrt4_clear_blend";
static const char *const kSceneVfmt        = "vfmt_matrix";
static const char *const kSceneCompare     = "compare_sampler_shadow";
static const char *const kSceneArray       = "texture2d_array_sample";
static const char *const kSceneLinestrip   = "linestrip_prim";
static const char *const kScenePoint       = "point_sprite_coord";
static const char *const kSceneBaseInst    = "instanced_base_instance";
static const char *const kSceneFc          = "fc_shader";
static const char *const kSceneTexExt      = "gfx_tex_ext_formats";
static const char *const kSceneMrt3Ds      = "mrt3_depth_stencil";
static const char *const kSceneFcMatrix    = "fc_matrix"; /* Wave 18B opt-in: explicit --scene only */

typedef struct {
    const char *name;
    uint32_t    checks;
    uint32_t    gpu_calls;
} probe_scene_meta;

static const probe_scene_meta kProbeSceneMeta[] = {
    { kSceneMrt4,      1u, 1u },
    { kSceneVfmt,      1u, 1u },
    { kSceneCompare,   1u, 1u },
    { kSceneArray,     1u, 1u },
    { kSceneLinestrip, 1u, 1u },
    { kScenePoint,     1u, 1u },
    { kSceneBaseInst,  1u, 1u },
    { kSceneFc,        1u, 1u },
    { kSceneTexExt,    1u, 1u },
    { kSceneMrt3Ds,    1u, 1u },
};
#define PROBE_SCENE_META_COUNT (sizeof(kProbeSceneMeta) / sizeof(kProbeSceneMeta[0]))

/* Wave 18B (Item 272): opt-in scene metadata. Never selected by default or by --scene all; must be named
 * explicitly via --scene fc_matrix so the 10 default Wave 17 scenes stay unchanged. */
static const probe_scene_meta kProbeOptInSceneMeta[] = {
    { kSceneFcMatrix,  1u, 1u },
};
#define PROBE_OPTIN_SCENE_META_COUNT (sizeof(kProbeOptInSceneMeta) / sizeof(kProbeOptInSceneMeta[0]))

#define PROBE_SCENE_FILTER_MAX 32
#define PROBE_SCENE_NAME_BUF   40

typedef struct {
    char include[PROBE_SCENE_FILTER_MAX][PROBE_SCENE_NAME_BUF];
    int  n_include;
    int  include_all;
    char exclude[PROBE_SCENE_FILTER_MAX][PROBE_SCENE_NAME_BUF];
    int  n_exclude;
} probe_scene_filter;

static const probe_scene_meta *probe_scene_meta_find(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
        if (strcmp(kProbeSceneMeta[i].name, name) == 0) return &kProbeSceneMeta[i];
    }
    for (size_t i = 0; i < PROBE_OPTIN_SCENE_META_COUNT; i++) {
        if (strcmp(kProbeOptInSceneMeta[i].name, name) == 0) return &kProbeOptInSceneMeta[i];
    }
    return NULL;
}

static int probe_scene_is_opt_in(const char *name)
{
    if (!name) return 0;
    for (size_t i = 0; i < PROBE_OPTIN_SCENE_META_COUNT; i++) {
        if (strcmp(kProbeOptInSceneMeta[i].name, name) == 0) return 1;
    }
    return 0;
}

static void probe_scene_filter_init(probe_scene_filter *f)
{
    if (f) memset(f, 0, sizeof *f);
}

static int probe_scene_filter_contains(const char names[PROBE_SCENE_FILTER_MAX][PROBE_SCENE_NAME_BUF],
                                       int count, const char *name)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], name) == 0) return 1;
    }
    return 0;
}

static int probe_scene_filter_add_name(probe_scene_filter *f, const char *name, int is_skip,
                                       char *err, size_t errlen)
{
    if (!f || !name) return -1;
    size_t n = strlen(name);
    while (n > 0 && (name[0] == ' ' || name[0] == '\t')) { name++; n--; }
    while (n > 0 && (name[n - 1u] == ' ' || name[n - 1u] == '\t')) n--;
    if (n == 0 || n >= PROBE_SCENE_NAME_BUF) {
        if (err && errlen) snprintf(err, errlen, "empty or overlong scene name");
        return -1;
    }
    char tmp[PROBE_SCENE_NAME_BUF];
    memcpy(tmp, name, n);
    tmp[n] = '\0';
    if (strcmp(tmp, "all") == 0) {
        if (is_skip) {
            if (err && errlen) snprintf(err, errlen, "'all' is not a valid --skip-scene name");
            return -1;
        }
        f->include_all = 1;
        f->n_include = 0;
        return 0;
    }
    if (!probe_scene_meta_find(tmp)) {
        if (err && errlen) snprintf(err, errlen, "unknown scene '%s'", tmp);
        return -1;
    }
    char (*arr)[PROBE_SCENE_NAME_BUF] = is_skip ? f->exclude : f->include;
    int *count = is_skip ? &f->n_exclude : &f->n_include;
    if (probe_scene_filter_contains((const char (*)[PROBE_SCENE_NAME_BUF])arr, *count, tmp)) return 0;
    if (*count >= PROBE_SCENE_FILTER_MAX) {
        if (err && errlen) snprintf(err, errlen, "too many scene filters");
        return -1;
    }
    memcpy(arr[*count], tmp, n + 1u);
    (*count)++;
    return 0;
}

static int probe_scene_filter_add_csv(probe_scene_filter *f, const char *csv, int is_skip,
                                      char *err, size_t errlen)
{
    if (!f || !csv || !csv[0]) {
        if (err && errlen) snprintf(err, errlen, "empty scene list");
        return -1;
    }
    const char *p = csv;
    for (;;) {
        const char *comma = strchr(p, ',');
        const size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == 0 || len >= PROBE_SCENE_NAME_BUF) {
            if (err && errlen) snprintf(err, errlen, "empty or overlong scene token");
            return -1;
        }
        char tok[PROBE_SCENE_NAME_BUF];
        memcpy(tok, p, len);
        tok[len] = '\0';
        if (probe_scene_filter_add_name(f, tok, is_skip, err, errlen) != 0) return -1;
        if (!comma) break;
        p = comma + 1;
    }
    return 0;
}

static int probe_scene_filter_run(const probe_scene_filter *f, const char *name)
{
    if (!f || !name) return 0;
    const int explicit_include =
        probe_scene_filter_contains((const char (*)[PROBE_SCENE_NAME_BUF])f->include, f->n_include, name);
    if (probe_scene_is_opt_in(name) && !explicit_include)
        return 0;
    if (!f->include_all && f->n_include > 0 && !explicit_include)
        return 0;
    if (probe_scene_filter_contains((const char (*)[PROBE_SCENE_NAME_BUF])f->exclude, f->n_exclude, name))
        return 0;
    return 1;
}

/* 48-byte synthetic vertex layout: clip-space position + two RGBA colors. */
typedef struct {
    float pos[4];
    float c0[4];
    float c1[4];
} W17Vertex;

/* 32-byte vertex-descriptor layout: format payload at +0 (up to 16B) + float4 position at +16. */
typedef struct {
    uint8_t attr[16];
    float   pos[4];
} W17VdVertex;

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct W17Vertex {\n"
     "    float4 pos;\n"
     "    float4 c0;\n"
     "    float4 c1;\n"
     "};\n"
     "\n"
     "struct W17VSOut {\n"
     "    float4 position [[position]];\n"
     "    float4 c0;\n"
     "    float4 c1;\n"
     "    float2 uv;\n"
     "};\n"
     "\n"
     "struct W17Mrt4Out {\n"
     "    float4 c0 [[color(0)]];\n"
     "    float4 c1 [[color(1)]];\n"
     "    float4 c2 [[color(2)]];\n"
     "    float4 c3 [[color(3)]];\n"
     "};\n"
     "\n"
     "struct W17Mrt3Out {\n"
     "    float4 c0 [[color(0)]];\n"
     "    float4 c1 [[color(1)]];\n"
     "    float4 c2 [[color(2)]];\n"
     "};\n"
     "\n"
     "struct W17PointOut {\n"
     "    float4 position [[position]];\n"
     "    float  psize [[point_size]];\n"
     "    float4 c0 [[user(c0)]];\n"
     "};\n"
     "\n"
     "struct W17PointIn {\n"
     "    float4 c0 [[user(c0)]];\n"
     "};\n"
     "\n"
     "vertex W17VSOut w17_vs(uint vid [[vertex_id]],\n"
     "                       device const W17Vertex *verts [[buffer(0)]]) {\n"
     "    W17Vertex v = verts[vid];\n"
     "    W17VSOut o;\n"
     "    o.position = v.pos;\n"
     "    o.c0 = v.c0;\n"
     "    o.c1 = v.c1;\n"
     "    o.uv = v.pos.xy * 0.5 + 0.5;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_solid(W17VSOut in [[stage_in]]) { return in.c0; }\n"
     "\n"
     "fragment W17Mrt4Out w17_fs_mrt4(W17VSOut in [[stage_in]]) {\n"
     "    /* Wave 17B (Item 269): derive the constant colours from a per-pixel varying (in.c0.w == 1.0) so the\n"
     "     * Metal compiler emits an insertvalue chain instead of folding the struct return into a constant\n"
     "     * aggregate literal, which the unchanged AIR parser rejects (inline struct constant). */\n"
     "    float k = (in.c0.w > 0.5) ? 1.0 : 0.0;\n"
     "    W17Mrt4Out o;\n"
     "    o.c0 = float4(0.5, 0.5, 0.5, 0.5) * k;\n"
     "    o.c1 = float4(0.25, 0.5, 0.75, 1.0) * k;\n"
     "    o.c2 = float4(0.25, 0.5, 0.75, 1.0) * k;\n"
     "    o.c3 = float4(0.25, 0.5, 0.5, 1.0) * k;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "fragment W17Mrt3Out w17_fs_mrt3(W17VSOut in [[stage_in]]) {\n"
     "    float k = (in.c0.w > 0.5) ? 1.0 : 0.0;\n"
     "    W17Mrt3Out o;\n"
     "    o.c0 = float4(0.0, 1.0, 0.0, 1.0) * k;\n"
     "    o.c1 = float4(0.0, 0.0, 1.0, 1.0) * k;\n"
     "    o.c2 = float4(1.0, 0.0, 0.0, 1.0) * k;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "vertex W17PointOut w17_vs_point(uint vid [[vertex_id]],\n"
     "                                device const W17Vertex *verts [[buffer(0)]]) {\n"
     "    W17Vertex v = verts[vid];\n"
     "    W17PointOut o;\n"
     "    o.position = v.pos;\n"
     "    o.psize = 16.0;\n"
     "    o.c0 = v.c0;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_point(W17PointIn in [[stage_in]], float2 pc [[point_coord]]) {\n"
     "    float r = (pc.x < 0.5) ? 0.0 : 1.0;\n"
     "    return float4(r, 0.5, 0.25, 1.0);\n"
     "}\n"
     "\n"
     "vertex W17VSOut w17_vs_base_inst(uint vid [[vertex_id]],\n"
     "                                 uint iid [[instance_id]],\n"
     "                                 uint bid [[base_instance]],\n"
     "                                 device const W17Vertex *verts [[buffer(0)]]) {\n"
     "    W17Vertex v = verts[vid];\n"
     "    uint slot = (iid >= bid) ? (iid - bid) : iid;\n"
     "    float third = 1.0 / 3.0;\n"
     "    float x0 = -1.0 + 2.0 * third * float(slot);\n"
     "    float x1 = x0 + 2.0 * third;\n"
     "    float t = v.pos.x * 0.5 + 0.5;\n"
     "    W17VSOut o;\n"
     "    o.position = float4(x0 + (x1 - x0) * t, v.pos.y, v.pos.z, 1.0);\n"
     "    if (bid == 5u && slot < 3u) {\n"
     "        o.c0 = (slot == 0u) ? float4(1.0, 0.0, 0.0, 1.0)\n"
     "             : ((slot == 1u) ? float4(0.0, 1.0, 0.0, 1.0) : float4(0.0, 0.0, 1.0, 1.0));\n"
     "    } else {\n"
     "        o.c0 = float4(1.0, 0.0, 1.0, 1.0);\n"
     "    }\n"
     "    o.c1 = o.c0;\n"
     "    o.uv = v.pos.xy * 0.5 + 0.5;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "constant bool kFcUseAlt [[function_constant(0)]];\n"
     "fragment float4 w17_fs_fc(W17VSOut in [[stage_in]]) {\n"
     "    return kFcUseAlt ? float4(0.25, 0.5, 0.75, 1.0) : float4(0.75, 0.5, 0.25, 1.0);\n"
     "}\n"
     "\n"
     "/* Wave 18B (Item 272) fc_matrix: bool + int32 (VS) and float + float4 (PS) function constants with\n"
     " * is_function_constant_defined() predicates across both stages. Indices 4..7 stay disjoint from the\n"
     " * fc_shader kFcUseAlt index 0 declared above (all scenes share one MSL library). */\n"
     "constant bool kFcMatrixVsEnable [[function_constant(4)]];\n"
     "constant int kFcMatrixVsScale [[function_constant(5)]];\n"
     "constant float kFcMatrixPsGain [[function_constant(6)]];\n"
     "constant float4 kFcMatrixPsTint [[function_constant(7)]];\n"
     "vertex W17VSOut w17_vs_fc_matrix(uint vid [[vertex_id]],\n"
     "                                 device const W17Vertex *verts [[buffer(0)]]) {\n"
     "    W17Vertex v = verts[vid];\n"
     "    bool en = is_function_constant_defined(kFcMatrixVsEnable) ? kFcMatrixVsEnable : false;\n"
     "    int sc = is_function_constant_defined(kFcMatrixVsScale) ? kFcMatrixVsScale : 1;\n"
     "    W17VSOut o;\n"
     "    o.position = v.pos;\n"
     "    o.c0 = float4(float(sc) / 8.0, en ? 1.0 : 0.0, 0.5, 1.0);\n"
     "    o.c1 = o.c0;\n"
     "    o.uv = v.pos.xy * 0.5 + 0.5;\n"
     "    return o;\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_fc_matrix(W17VSOut in [[stage_in]]) {\n"
     "    float g = is_function_constant_defined(kFcMatrixPsGain) ? kFcMatrixPsGain : 0.0;\n"
     "    float4 tint = is_function_constant_defined(kFcMatrixPsTint) ? kFcMatrixPsTint : float4(1.0, 1.0, 1.0, 1.0);\n"
     "    return float4(in.c0.rgb * tint.rgb + float3(g), 1.0);\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_tex2d(W17VSOut in [[stage_in]],\n"
     "                             texture2d<float> tex [[texture(0)]],\n"
     "                             sampler samp [[sampler(0)]]) {\n"
     "    return tex.sample(samp, in.uv);\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_tex2d_array(W17VSOut in [[stage_in]],\n"
     "                                   texture2d_array<float> tex [[texture(0)]],\n"
     "                                   sampler samp [[sampler(0)]]) {\n"
     "    uint layer = (in.uv.x < 0.5) ? 0u : 1u;\n"
     "    return tex.sample(samp, in.uv, layer);\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_compare(W17VSOut in [[stage_in]],\n"
     "                               depth2d<float> dtex [[texture(0)]],\n"
     "                               sampler samp [[sampler(0)]]) {\n"
     "    float c = dtex.sample_compare(samp, in.uv, 0.5);\n"
     "    return float4(c, c, c, 1.0);\n"
     "}\n"
     "\n"
     "fragment float4 w17_fs_depth(W17VSOut in [[stage_in]],\n"
     "                             depth2d<float> dtex [[texture(0)]],\n"
     "                             sampler samp [[sampler(0)]]) {\n"
     "    float d = dtex.sample(samp, in.uv);\n"
     "    return float4(d, 0.0, 0.0, 1.0);\n"
     "}\n"
     "\n"
     "struct W17VfmtIn_w17_vs_h2 { half2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_h2(W17VfmtIn_w17_vs_h2 in [[stage_in]]) {\n"
     "    half2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_h3 { half4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_h3(W17VfmtIn_w17_vs_h3 in [[stage_in]]) {\n"
     "    half4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_s2 { short2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_s2(W17VfmtIn_w17_vs_s2 in [[stage_in]]) {\n"
     "    short2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_s3 { short4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_s3(W17VfmtIn_w17_vs_s3 in [[stage_in]]) {\n"
     "    short4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, float(a.z) / 255.0, float(a.w)); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_s4 { short4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_s4(W17VfmtIn_w17_vs_s4 in [[stage_in]]) {\n"
     "    short4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), float(a.z), float(a.w)) / 255.0; o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_sn2 { float2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_sn2(W17VfmtIn_w17_vs_sn2 in [[stage_in]]) {\n"
     "    float2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a.x, a.y, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_sn3 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_sn3(W17VfmtIn_w17_vs_sn3 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_sn4 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_sn4(W17VfmtIn_w17_vs_sn4 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_us2 { ushort2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_us2(W17VfmtIn_w17_vs_us2 in [[stage_in]]) {\n"
     "    ushort2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_us3 { ushort4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_us3(W17VfmtIn_w17_vs_us3 in [[stage_in]]) {\n"
     "    ushort4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, float(a.z) / 255.0, float(a.w)); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_us4 { ushort4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_us4(W17VfmtIn_w17_vs_us4 in [[stage_in]]) {\n"
     "    ushort4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), float(a.z), float(a.w)) / 255.0; o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_usn2 { float2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_usn2(W17VfmtIn_w17_vs_usn2 in [[stage_in]]) {\n"
     "    float2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a.x, a.y, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_usn3 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_usn3(W17VfmtIn_w17_vs_usn3 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_usn4 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_usn4(W17VfmtIn_w17_vs_usn4 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_uc2 { uchar2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_uc2(W17VfmtIn_w17_vs_uc2 in [[stage_in]]) {\n"
     "    uchar2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_uc3 { uchar4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_uc3(W17VfmtIn_w17_vs_uc3 in [[stage_in]]) {\n"
     "    uchar4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, float(a.z) / 255.0, float(a.w)); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_uc4 { uchar4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_uc4(W17VfmtIn_w17_vs_uc4 in [[stage_in]]) {\n"
     "    uchar4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), float(a.z), float(a.w)) / 255.0; o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_ucn2 { float2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_ucn2(W17VfmtIn_w17_vs_ucn2 in [[stage_in]]) {\n"
     "    float2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a.x, a.y, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_ucn3 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_ucn3(W17VfmtIn_w17_vs_ucn3 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_ucn4 { float4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_ucn4(W17VfmtIn_w17_vs_ucn4 in [[stage_in]]) {\n"
     "    float4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(a); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_i1 { int a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_i1(W17VfmtIn_w17_vs_i1 in [[stage_in]]) {\n"
     "    int a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a) / 255.0, 0.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_i2 { int2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_i2(W17VfmtIn_w17_vs_i2 in [[stage_in]]) {\n"
     "    int2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_i3 { int4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_i3(W17VfmtIn_w17_vs_i3 in [[stage_in]]) {\n"
     "    int4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, float(a.z) / 255.0, float(a.w)); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_i4 { int4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_i4(W17VfmtIn_w17_vs_i4 in [[stage_in]]) {\n"
     "    int4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), float(a.z), float(a.w)) / 255.0; o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_u1 { uint a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_u1(W17VfmtIn_w17_vs_u1 in [[stage_in]]) {\n"
     "    uint a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a) / 255.0, 0.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_u2 { uint2 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_u2(W17VfmtIn_w17_vs_u2 in [[stage_in]]) {\n"
     "    uint2 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, 0.0, 1.0); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_u3 { uint4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_u3(W17VfmtIn_w17_vs_u3 in [[stage_in]]) {\n"
     "    uint4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x) / 255.0, float(a.y) / 255.0, float(a.z) / 255.0, float(a.w)); o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "struct W17VfmtIn_w17_vs_u4 { uint4 a [[attribute(0)]]; float4 pos [[attribute(1)]]; };\n"
     "vertex W17VSOut w17_vs_u4(W17VfmtIn_w17_vs_u4 in [[stage_in]]) {\n"
     "    uint4 a = in.a; float4 pos = in.pos;\n"
     "    W17VSOut o; o.position = pos; o.c0 = float4(float(a.x), float(a.y), float(a.z), float(a.w)) / 255.0; o.c1 = o.c0; o.uv = pos.xy * 0.5 + 0.5; return o;\n"
     "}\n"
     "fragment float4 w17_fs_passthrough(W17VSOut in [[stage_in]]) { return in.c0; }\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int probe_optin_selected(const char *backend, const char *allow,
                                const char *kill, const char *g2, const char *g2_enable)
{
    if (kill && strcmp(kill, "1") == 0) return 0;
    if (!backend || strcmp(backend, "native") != 0) return 0;
    if (!allow || !allow[0]) return 0;
    if (!((g2 && strcmp(g2, "1") == 0) || (g2_enable && strcmp(g2_enable, "1") == 0))) return 0;
    return 1;
}

static int env_optin_selected(void)
{
    return probe_optin_selected(getenv("NVMTL_RENDER_BACKEND"),
                                getenv("NVMTL_RENDER_ALLOW_PROC"),
                                getenv("NVMTL_NO_NATIVE_RENDER"),
                                getenv("NVMTL_RENDER_G2"),
                                getenv("NVMTL_RENDER_G2_ENABLE"));
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print the planned 10 coverage scenes and active env, call no Metal API\n");
    printf("  --self-test                run CPU reference pixel verification self-tests, call no Metal API\n");
    printf("  --validate-source          validate the embedded MSL shader source, call no Metal API\n");
    printf("  --live                     run the selected offscreen coverage scenes on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --scene <name|all>         run only the named scene(s) or all; repeatable. Scenes: ");
    for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
        printf("%s%s", i ? "," : "", kProbeSceneMeta[i].name);
    }
    printf(" (opt-in, explicit --scene only: ");
    for (size_t i = 0; i < PROBE_OPTIN_SCENE_META_COUNT; i++) {
        printf("%s%s", i ? "," : "", kProbeOptInSceneMeta[i].name);
    }
    printf(")\n");
    printf("  --skip-scene <name[,...]>  skip the named scene(s); repeatable; applied after --scene\n");
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s NVMTL_NO_NATIVE_RENDER=%s "
           "NVMTL_RENDER_G2=%s NVMTL_RENDER_G2_ENABLE=%s NVMTL_AIR_GRAPHICS_COMPILER=%s "
           "NVMTL_RENDER_G2_AIR_NIR=%s NVMTL_RENDER_G2_LOG=%s NVMTL_AIR_COMPILER_FC=%s "
           "NVMTL_AIR_COMPILER_GFX_TEX_EXT=%s NVMTL_RENDER_SHADOW_DIFF=%s render_mode=%s\n",
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_NO_NATIVE_RENDER"), env_or_unset("NVMTL_RENDER_G2"),
           env_or_unset("NVMTL_RENDER_G2_ENABLE"), env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"),
           env_or_unset("NVMTL_RENDER_G2_AIR_NIR"), env_or_unset("NVMTL_RENDER_G2_LOG"),
           env_or_unset("NVMTL_AIR_COMPILER_FC"), env_or_unset("NVMTL_AIR_COMPILER_GFX_TEX_EXT"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF"),
           env_optin_selected() ? "optin" : "control");
}

#define PROBE_PLAN_IF(scene_name, ...)                          \
    do {                                                        \
        if (probe_scene_filter_run(filter, (scene_name))) {     \
            printf(__VA_ARGS__);                                \
        }                                                       \
    } while (0)

static void print_dry_run(const probe_scene_filter *filter)
{
    printf("metal_wave17_coverage_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    PROBE_PLAN_IF(kSceneMrt4,
        "plan: scene=%s rts=4 formats=RGBA8Unorm+BGRA8Unorm_sRGB+RGBA16Float+R8Unorm "
        "load=clear_per_rt blend=rt0_srcalpha write_masks=all/rgb/all/r target=%ux%u pixels=%u "
        "expected=blend_and_srgb_and_f16_and_r8 exact_required=1\n",
        kSceneMrt4, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneVfmt,
        "plan: scene=%s subchecks=29 formats=Half2/3/4+Short2/3/4+ShortNorm2/3/4+UShort2/3/4+"
        "UShortNorm2/3/4+UChar2/3/4+UCharNorm2/3/4+Int1/2/3/4+UInt1/2/3/4 dst_sel_3c=XYZ1 "
        "target=%ux%u bands=29x2 exact_required=1\n",
        kSceneVfmt, W17_DIM, W17_DIM);
    PROBE_PLAN_IF(kSceneCompare,
        "plan: scene=%s shader_fs=w17_fs_compare depth2d=Depth32Float compare_funcs=less+less_equal "
        "ref=0.5 expected=less_black+lequal_left_white requires=NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 "
        "target=%ux%u pixels=%u exact_required=1\n",
        kSceneCompare, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneArray,
        "plan: scene=%s texture=MTLTextureType2DArray layers=2 sample_by_slice=1 "
        "requires=NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 target=%ux%u pixels=%u "
        "expected=left_layer0_right_layer1 exact_required=1\n",
        kSceneArray, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneLinestrip,
        "plan: scene=%s primitive=MTLPrimitiveTypeLineStrip vertices=2 row=32 color=64_128_191_255 "
        "target=%ux%u pixels=%u expected=single_row_exact exact_required=1\n",
        kSceneLinestrip, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kScenePoint,
        "plan: scene=%s primitive=MTLPrimitiveTypePoint point_size=16 point_coord=1 square=24..40 "
        "target=%ux%u pixels=%u expected=point_sprite_split exact_required=1\n",
        kScenePoint, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneBaseInst,
        "plan: scene=%s shader_vs=w17_vs_base_inst instanceCount=3 baseInstance=5 "
        "sysvals=instance_id+base_instance thirds=rgb target=%ux%u pixels=%u exact_required=1\n",
        kSceneBaseInst, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneFc,
        "plan: scene=%s function_constant=0 MTLFunctionConstantValues bool toggle=false/true "
        "requires=NVMTL_AIR_COMPILER_FC=1 without_fc=fail_closed_to_radv target=%ux%u pixels=%u "
        "expected=two_specialized_colors exact_required=1\n",
        kSceneFc, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneTexExt,
        "plan: scene=%s subchecks=7 formats=R16Float+RG16Float+R32Float+BGR10A2Unorm+"
        "BGRA8Unorm_sRGB+Depth32Float+Depth16Unorm requires=NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 "
        "target=%ux%u bands=7x8 exact_required=1\n",
        kSceneTexExt, W17_DIM, W17_DIM);
    PROBE_PLAN_IF(kSceneMrt3Ds,
        "plan: scene=%s rts=3 depth=Depth32Float_Stencil8 split_planes=Z+S8 stencil=mask_then_equal "
        "target=%ux%u pixels=%u expected=left_green_blue_red_right_black exact_required=1\n",
        kSceneMrt3Ds, W17_DIM, W17_DIM, W17_PIXELS);
    PROBE_PLAN_IF(kSceneFcMatrix,
        "plan: scene=%s opt_in=1 function_constants=bool+int32+float+float4 "
        "is_function_constant_defined=VS+PS variants=2 defined_plus_omitted "
        "requires=NVMTL_AIR_COMPILER_FC=1 target=%ux%u pixels=%u exact_required=1\n",
        kSceneFcMatrix, W17_DIM, W17_DIM, W17_PIXELS);
    printf("plan: control_env=unset optin_env=NVMTL_RENDER_BACKEND=native "
           "NVMTL_RENDER_ALLOW_PROC=metal_wave17_coverage_probe NVMTL_RENDER_G2=1 "
           "NVMTL_AIR_GRAPHICS_COMPILER=nir kill_switch=NVMTL_NO_NATIVE_RENDER=1 "
           "fc=NVMTL_AIR_COMPILER_FC=1 gfx_tex_ext=NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 "
           "shadow_diff_log=shadow-diff[g2]: capture_diag=NVMTL_RENDER_G2_LOG=1\n");
}

/* ---- Deterministic CPU Reference Expectations -------------------------------------------------------------------- */

typedef void (*w17_expect_fn)(int ctx, uint32_t x, uint32_t y, uint8_t want[4]);

typedef struct {
    uint32_t exact;
    int      has_mismatch;
    uint32_t first_x;
    uint32_t first_y;
    uint8_t  got[4];
    uint8_t  want[4];
} verify_result;

/* Vertex-format matrix sub-checks: 29 formats, each rendered to a 2-pixel band. */
typedef struct {
    const char *name;
    const char *vs;
    MTLVertexFormat fmt;
    uint8_t attr[16];
    uint8_t expect[4];
} w17_vfmt_case;

static const w17_vfmt_case kVfmtCases[] = {
    { "Half2",          "w17_vs_h2",   MTLVertexFormatHalf2,
      { 0x00, 0x34, 0x00, 0x38 }, { 64, 128, 0, 255 } },
    { "Half3",          "w17_vs_h3",   MTLVertexFormatHalf3,
      { 0x00, 0x34, 0x00, 0x38, 0x00, 0x3A }, { 64, 128, 191, 255 } },
    { "Half4",          "w17_vs_h3",   MTLVertexFormatHalf4,
      { 0x00, 0x34, 0x00, 0x38, 0x00, 0x3A, 0x00, 0x3C }, { 64, 128, 191, 255 } },
    { "Short2",         "w17_vs_s2",   MTLVertexFormatShort2,
      { 0x10, 0x00, 0x20, 0x00 }, { 16, 32, 0, 255 } },
    { "Short3",         "w17_vs_s3",   MTLVertexFormatShort3,
      { 0x10, 0x00, 0x20, 0x00, 0x30, 0x00 }, { 16, 32, 48, 255 } },
    { "Short4",         "w17_vs_s4",   MTLVertexFormatShort4,
      { 0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00 }, { 16, 32, 48, 64 } },
    { "Short2Norm",     "w17_vs_sn2",  MTLVertexFormatShort2Normalized,
      { 0x00, 0x20, 0x00, 0x40 }, { 64, 128, 0, 255 } },
    { "Short3Norm",     "w17_vs_sn3",  MTLVertexFormatShort3Normalized,
      { 0x00, 0x20, 0x00, 0x40, 0xFF, 0x5F }, { 64, 128, 191, 255 } },
    { "Short4Norm",     "w17_vs_sn4",  MTLVertexFormatShort4Normalized,
      { 0x00, 0x20, 0x00, 0x40, 0xFF, 0x5F, 0xFF, 0x7F }, { 64, 128, 191, 255 } },
    { "UShort2",        "w17_vs_us2",  MTLVertexFormatUShort2,
      { 0x10, 0x00, 0x20, 0x00 }, { 16, 32, 0, 255 } },
    { "UShort3",        "w17_vs_us3",  MTLVertexFormatUShort3,
      { 0x10, 0x00, 0x20, 0x00, 0x30, 0x00 }, { 16, 32, 48, 255 } },
    { "UShort4",        "w17_vs_us4",  MTLVertexFormatUShort4,
      { 0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00 }, { 16, 32, 48, 64 } },
    { "UShort2Norm",    "w17_vs_usn2", MTLVertexFormatUShort2Normalized,
      { 0x00, 0x40, 0x00, 0x80 }, { 64, 128, 0, 255 } },
    { "UShort3Norm",    "w17_vs_usn3", MTLVertexFormatUShort3Normalized,
      { 0x00, 0x40, 0x00, 0x80, 0xFF, 0xBF }, { 64, 128, 191, 255 } },
    { "UShort4Norm",    "w17_vs_usn4", MTLVertexFormatUShort4Normalized,
      { 0x00, 0x40, 0x00, 0x80, 0xFF, 0xBF, 0xFF, 0xFF }, { 64, 128, 191, 255 } },
    { "UChar2",         "w17_vs_uc2",  MTLVertexFormatUChar2,
      { 0x10, 0x20 }, { 16, 32, 0, 255 } },
    { "UChar3",         "w17_vs_uc3",  MTLVertexFormatUChar3,
      { 0x10, 0x20, 0x30 }, { 16, 32, 48, 255 } },
    { "UChar4",         "w17_vs_uc4",  MTLVertexFormatUChar4,
      { 0x10, 0x20, 0x30, 0x40 }, { 16, 32, 48, 64 } },
    { "UChar2Norm",     "w17_vs_ucn2", MTLVertexFormatUChar2Normalized,
      { 0x40, 0x80 }, { 64, 128, 0, 255 } },
    { "UChar3Norm",     "w17_vs_ucn3", MTLVertexFormatUChar3Normalized,
      { 0x40, 0x80, 0xBF }, { 64, 128, 191, 255 } },
    { "UChar4Norm",     "w17_vs_ucn4", MTLVertexFormatUChar4Normalized,
      { 0x40, 0x80, 0xBF, 0xFF }, { 64, 128, 191, 255 } },
    { "Int",            "w17_vs_i1",   MTLVertexFormatInt,
      { 0x40, 0x00, 0x00, 0x00 }, { 64, 0, 0, 255 } },
    { "Int2",           "w17_vs_i2",   MTLVertexFormatInt2,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00 }, { 64, 128, 0, 255 } },
    { "Int3",           "w17_vs_i3",   MTLVertexFormatInt3,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xBF, 0x00, 0x00, 0x00 }, { 64, 128, 191, 255 } },
    { "Int4",           "w17_vs_i4",   MTLVertexFormatInt4,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xBF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00 },
      { 64, 128, 191, 255 } },
    { "UInt",           "w17_vs_u1",   MTLVertexFormatUInt,
      { 0x40, 0x00, 0x00, 0x00 }, { 64, 0, 0, 255 } },
    { "UInt2",          "w17_vs_u2",   MTLVertexFormatUInt2,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00 }, { 64, 128, 0, 255 } },
    { "UInt3",          "w17_vs_u3",   MTLVertexFormatUInt3,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xBF, 0x00, 0x00, 0x00 }, { 64, 128, 191, 255 } },
    { "UInt4",          "w17_vs_u4",   MTLVertexFormatUInt4,
      { 0x40, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xBF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00 },
      { 64, 128, 191, 255 } },
};
#define W17_VFMT_COUNT (sizeof(kVfmtCases) / sizeof(kVfmtCases[0]))
_Static_assert(sizeof(kVfmtCases) / sizeof(kVfmtCases[0]) == 29u, "vfmt matrix must have 29 sub-checks");

/* gfx_tex_ext_formats bands: 7 formats, 8-pixel bands. */
static const char *const kTexExtNames[7] = {
    "R16Float", "RG16Float", "R32Float", "BGR10A2Unorm", "BGRA8Unorm_sRGB", "Depth32Float", "Depth16Unorm"
};
static const uint8_t kTexExtExpect[7][4] = {
    { 128, 0, 0, 255 },
    { 64, 128, 0, 255 },
    { 191, 0, 0, 255 },
    { 255, 0, 0, 255 },
    { 0, 255, 0, 255 },
    { 128, 0, 0, 255 },
    { 128, 0, 0, 255 },
};
_Static_assert(sizeof(kTexExtExpect) / sizeof(kTexExtExpect[0]) == 7u, "tex_ext matrix must have 7 sub-checks");

static void exp_mrt4(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)x; (void)y;
    if (ctx == 0) { want[0] = 64u; want[1] = 128u; want[2] = 64u; want[3] = 255u; }
    else if (ctx == 1) { want[0] = 225u; want[1] = 188u; want[2] = 137u; want[3] = 255u; } /* BGRA sRGB */
    else { want[0] = 64u; want[1] = 0u; want[2] = 0u; want[3] = 255u; } /* R8 (R channel only) */
}

static void exp_vfmt(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx; (void)x;
    const uint32_t band = y / 2u;
    if (band < W17_VFMT_COUNT) memcpy(want, kVfmtCases[band].expect, 4u);
    else { want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
}

static void exp_compare(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)y;
    /* Compare-sampler convention (Metal/Vulkan): the reference value is the first operand, compare(ref, depth).
     * Depth is 0.5 on the left half and 0.75 on the right half; ref = 0.5.
     *   Less:      0.5 < 0.5 false (left black), 0.5 < 0.75 true (right white).
     *   LessEqual: 0.5 <= 0.5 true (left white), 0.5 <= 0.75 true (right white). */
    if (ctx == 0) {
        if (x < W17_DIM / 2u) { want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
        else { want[0] = 255u; want[1] = 255u; want[2] = 255u; want[3] = 255u; }
    } else {
        want[0] = 255u; want[1] = 255u; want[2] = 255u; want[3] = 255u;
    }
}

static void exp_array(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx; (void)y;
    if (x < W17_DIM / 2u) { want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u; }
    else { want[0] = 191u; want[1] = 128u; want[2] = 64u; want[3] = 255u; }
}

static void exp_linestrip(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx; (void)x;
    if (y == 32u) { want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u; }
    else { want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
}

static void exp_point(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx;
    if (x >= 24u && x < 40u && y >= 24u && y < 40u) {
        if (x < 32u) { want[0] = 0u; want[1] = 128u; want[2] = 64u; want[3] = 255u; }
        else { want[0] = 255u; want[1] = 128u; want[2] = 64u; want[3] = 255u; }
    } else {
        want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
    }
}

static void exp_base_inst(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx; (void)y;
    if (x < 21u) { want[0] = 255u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
    else if (x <= 42u) { want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u; }
    else { want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u; }
}

static void exp_fc(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)x; (void)y;
    if (ctx == 0) { want[0] = 191u; want[1] = 128u; want[2] = 64u; want[3] = 255u; }
    else { want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u; }
}

/* Wave 18B fc_matrix CPU reference:
 *   variant 0 (all four FCs defined): bool=true, int32=2, float=0.0, float4=(1.0,0.5,0.0,1.0)
 *     VS c0 = (2/8, 1, 0.5, 1) = (0.25, 1.0, 0.5, 1.0)
 *     PS rgb = (0.25, 1.0, 0.5) * (1.0, 0.5, 0.0) + 0.0 = (0.25, 0.5, 0.0) -> (64, 128, 0)
 *   variant 1 (float4 tint omitted -> is_function_constant_defined false -> (1,1,1)):
 *     bool=false, int32=5, float=0.25
 *     VS c0 = (5/8, 0, 0.5, 1) = (0.625, 0.0, 0.5, 1.0)
 *     PS rgb = (0.625, 0.0, 0.5) * (1,1,1) + 0.25 = (0.875, 0.25, 0.75) -> (223, 64, 191) */
static void exp_fc_matrix(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)x; (void)y;
    if (ctx == 0) { want[0] = 64u; want[1] = 128u; want[2] = 0u; want[3] = 255u; }
    else { want[0] = 223u; want[1] = 64u; want[2] = 191u; want[3] = 255u; }
}

static void exp_tex_ext(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)ctx; (void)x;
    const uint32_t band = y / 8u;
    if (band < 7u) memcpy(want, kTexExtExpect[band], 4u);
    else { want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
}

static void exp_mrt3(int ctx, uint32_t x, uint32_t y, uint8_t want[4])
{
    (void)y;
    if (x < W17_DIM / 2u) {
        if (ctx == 0) { want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u; }
        else if (ctx == 1) { want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u; }
        else { want[0] = 255u; want[1] = 0u; want[2] = 0u; want[3] = 255u; }
    } else {
        want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
    }
}

/* mrt4 RT2 RGBA16Float expected bytes: (0.25, 0.5, 0.75, 1.0) in little-endian half. */
static const uint8_t kMrt4F16Expect[8] = { 0x00, 0x34, 0x00, 0x38, 0x00, 0x3A, 0x00, 0x3C };

static void verify_pixels_fn(const uint8_t *pixels, size_t pitch, uint32_t w, uint32_t h,
                             w17_expect_fn fn, int ctx, verify_result *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = pixels + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = row + (size_t)x * W17_BPP;
            uint8_t want[4];
            fn(ctx, x, y, want);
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

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

/* ---- CPU Self-Test & Source Validation (zero Metal calls) --------------------------------------------------------- */

static int run_self_test(void)
{
    int checks = 0, passed = 0;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!buf) {
        printf("metal_wave17_coverage_probe: MODE=self-test gpu_calls=0 state=fail error=nomem\n");
        return 1;
    }
    const struct { const char *name; w17_expect_fn fn; int ctx; } cases[] = {
        { "mrt4_rt0", exp_mrt4, 0 }, { "mrt4_rt1_srgb", exp_mrt4, 1 }, { "mrt4_rt3_r8", exp_mrt4, 2 },
        { "vfmt_matrix", exp_vfmt, 0 },
        { "compare_less", exp_compare, 0 }, { "compare_lequal", exp_compare, 1 },
        { "array", exp_array, 0 }, { "linestrip", exp_linestrip, 0 }, { "point", exp_point, 0 },
        { "base_instance", exp_base_inst, 0 },
        { "fc_false", exp_fc, 0 }, { "fc_true", exp_fc, 1 },
        { "fc_matrix_variant0", exp_fc_matrix, 0 }, { "fc_matrix_variant1", exp_fc_matrix, 1 },
        { "tex_ext", exp_tex_ext, 0 },
        { "mrt3_rt0", exp_mrt3, 0 }, { "mrt3_rt1", exp_mrt3, 1 }, { "mrt3_rt2", exp_mrt3, 2 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (uint32_t y = 0; y < W17_DIM; y++) {
            for (uint32_t x = 0; x < W17_DIM; x++) {
                uint8_t want[4];
                cases[c].fn(cases[c].ctx, x, y, want);
                memcpy(buf + (size_t)y * W17_ROW_PITCH + (size_t)x * W17_BPP, want, 4u);
            }
        }
        verify_result vr;
        verify_pixels_fn(buf, W17_ROW_PITCH, W17_DIM, W17_DIM, cases[c].fn, cases[c].ctx, &vr);
        checks++;
        if (vr.exact == W17_PIXELS && !vr.has_mismatch) passed++;
        /* Single-pixel corruption must be detected on every reference. */
        buf[0] ^= 0xFFu;
        verify_pixels_fn(buf, W17_ROW_PITCH, W17_DIM, W17_DIM, cases[c].fn, cases[c].ctx, &vr);
        checks++;
        if (vr.exact == W17_PIXELS - 1u && vr.has_mismatch) passed++;
    }
    free(buf);

    /* Sub-check count and representative expected values. */
    checks++;
    if (W17_VFMT_COUNT == 29u &&
        kVfmtCases[0].expect[0] == 64u && kVfmtCases[0].expect[1] == 128u &&
        kVfmtCases[6].expect[0] == 64u && kVfmtCases[6].expect[1] == 128u &&
        kVfmtCases[24].expect[0] == 64u && kVfmtCases[24].expect[2] == 191u &&
        kVfmtCases[28].expect[3] == 255u &&
        strcmp(kVfmtCases[3].vs, "w17_vs_s2") == 0 &&
        kVfmtCases[3].fmt == MTLVertexFormatShort2)
        passed++;
    checks++;
    if (kTexExtExpect[0][0] == 128u && kTexExtExpect[3][0] == 255u &&
        kTexExtExpect[4][1] == 255u && kTexExtExpect[6][0] == 128u &&
        kMrt4F16Expect[1] == 0x34u && kMrt4F16Expect[7] == 0x3Cu)
        passed++;

    /* Gate mirror checks (pure strings, zero environment or Metal access). */
    const struct {
        const char *backend, *allow, *kill, *g2, *g2e;
        int want;
    } gate_cases[] = {
        { NULL, NULL, NULL, NULL, NULL, 0 },
        { "radv", "probe", NULL, "1", NULL, 0 },
        { "native", "probe", NULL, NULL, NULL, 0 },
        { "native", "probe", "1", "1", NULL, 0 },
        { "native", "", NULL, "1", NULL, 0 },
        { "native", "probe", "0", "1", NULL, 1 },
        { "native", "probe", NULL, NULL, "1", 1 },
        { "native", "probe", "0", "0", "1", 1 },
        { "native", "probe", "0", "yes", "no", 0 },
        { "native", "probe", "0", "yes", "1", 1 },
    };
    for (size_t i = 0; i < sizeof gate_cases / sizeof gate_cases[0]; i++) {
        checks++;
        if (probe_optin_selected(gate_cases[i].backend, gate_cases[i].allow,
                                 gate_cases[i].kill, gate_cases[i].g2, gate_cases[i].g2e) ==
            gate_cases[i].want)
            passed++;
    }

    /* Scene filter metadata / selection semantics. */
    {
        uint32_t sum_checks = 0u, sum_gpu = 0u;
        int all_named = 1;
        for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
            sum_checks += kProbeSceneMeta[i].checks;
            sum_gpu += kProbeSceneMeta[i].gpu_calls;
            if (!probe_scene_meta_find(kProbeSceneMeta[i].name)) all_named = 0;
        }
        checks++;
        if (PROBE_SCENE_META_COUNT == 10u && sum_checks == 10u && sum_gpu == 10u && all_named)
            passed++;

        probe_scene_filter f;
        probe_scene_filter_init(&f);
        int sel_all = 1;
        for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
            if (!probe_scene_filter_run(&f, kProbeSceneMeta[i].name)) sel_all = 0;
        }
        checks++;
        if (sel_all) passed++;

        char err[160];
        err[0] = '\0';
        checks++;
        if (probe_scene_filter_add_csv(&f, "mrt4_clear_blend, fc_shader", 0, err, sizeof err) == 0 &&
            probe_scene_filter_run(&f, kSceneMrt4) &&
            probe_scene_filter_run(&f, kSceneFc) &&
            !probe_scene_filter_run(&f, kSceneVfmt))
            passed++;

        probe_scene_filter fall;
        probe_scene_filter_init(&fall);
        err[0] = '\0';
        checks++;
        if (probe_scene_filter_add_csv(&fall, "all", 0, err, sizeof err) == 0 &&
            probe_scene_filter_run(&fall, kSceneMrt4) &&
            probe_scene_filter_run(&fall, kSceneMrt3Ds))
            passed++;

        probe_scene_filter fskip;
        probe_scene_filter_init(&fskip);
        err[0] = '\0';
        const int skip_ok = probe_scene_filter_add_csv(&fskip, "vfmt_matrix", 1, err, sizeof err) == 0;
        int skip_count = 0;
        if (skip_ok) {
            for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
                skip_count += probe_scene_filter_run(&fskip, kProbeSceneMeta[i].name);
            }
        }
        checks++;
        if (skip_ok && skip_count == 9 && !probe_scene_filter_run(&fskip, kSceneVfmt))
            passed++;

        probe_scene_filter fbad;
        probe_scene_filter_init(&fbad);
        err[0] = '\0';
        const int bad_unknown = probe_scene_filter_add_csv(&fbad, "no_such_scene", 0, err, sizeof err) != 0;
        err[0] = '\0';
        const int bad_empty = probe_scene_filter_add_csv(&fbad, "vfmt_matrix,", 0, err, sizeof err) != 0;
        checks++;
        if (bad_unknown && bad_empty) passed++;

        /* Wave 18B (Item 272): fc_matrix is a valid opt-in scene name, never selected by default or
         * --scene all, and selectable explicitly without changing the 10 default scenes. */
        const probe_scene_meta *fcm_meta = probe_scene_meta_find(kSceneFcMatrix);
        probe_scene_filter fdefault;
        probe_scene_filter_init(&fdefault);
        int default_runs_fc_matrix = 0, default_runs_10 = 0;
        for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
            default_runs_10 += probe_scene_filter_run(&fdefault, kProbeSceneMeta[i].name);
            default_runs_fc_matrix += probe_scene_filter_run(&fdefault, kProbeSceneMeta[i].name) &&
                                      strcmp(kProbeSceneMeta[i].name, kSceneFcMatrix) == 0;
        }
        const int default_fcm = probe_scene_filter_run(&fdefault, kSceneFcMatrix);
        checks++;
        if (fcm_meta && probe_scene_is_opt_in(kSceneFcMatrix) && default_runs_10 == 10 &&
            default_fcm == 0 && default_runs_fc_matrix == 0)
            passed++;

        probe_scene_filter fall_fcm;
        probe_scene_filter_init(&fall_fcm);
        err[0] = '\0';
        int all_default = 0, all_fcm = 0;
        if (probe_scene_filter_add_csv(&fall_fcm, "all", 0, err, sizeof err) == 0) {
            for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++)
                all_default += probe_scene_filter_run(&fall_fcm, kProbeSceneMeta[i].name);
            all_fcm = probe_scene_filter_run(&fall_fcm, kSceneFcMatrix);
        }
        checks++;
        if (all_default == 10 && all_fcm == 0) passed++;

        probe_scene_filter fexplicit;
        probe_scene_filter_init(&fexplicit);
        err[0] = '\0';
        int explicit_fcm = 0, explicit_defaults = 0;
        if (probe_scene_filter_add_csv(&fexplicit, kSceneFcMatrix, 0, err, sizeof err) == 0) {
            explicit_fcm = probe_scene_filter_run(&fexplicit, kSceneFcMatrix);
            for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++)
                explicit_defaults += probe_scene_filter_run(&fexplicit, kProbeSceneMeta[i].name);
        }
        checks++;
        if (explicit_fcm == 1 && explicit_defaults == 0) passed++;
    }

    printf("metal_wave17_coverage_probe: MODE=self-test gpu_calls=0 state=%s checks=%d passed=%d\n",
           passed == checks ? "ok" : "fail", checks, passed);
    return passed == checks ? 0 : 1;
}

static int run_validate_source(void)
{
    NSString *src = kProbeShaderSource;
    const char *required[] = {
        "struct W17Vertex", "struct W17VSOut", "struct W17Mrt4Out", "struct W17Mrt3Out", "struct W17PointOut",
        "vertex W17VSOut w17_vs(", "fragment float4 w17_fs_solid",
        "fragment W17Mrt4Out w17_fs_mrt4", "fragment W17Mrt3Out w17_fs_mrt3",
        "vertex W17PointOut w17_vs_point", "[[point_size]]", "[[point_coord]]", "w17_fs_point",
        "vertex W17VSOut w17_vs_base_inst", "[[instance_id]]", "[[base_instance]]",
        "[[function_constant(0)]]", "w17_fs_fc",
        "w17_vs_fc_matrix", "w17_fs_fc_matrix",
        "kFcMatrixVsEnable [[function_constant(4)]]", "kFcMatrixVsScale [[function_constant(5)]]",
        "kFcMatrixPsGain [[function_constant(6)]]", "kFcMatrixPsTint [[function_constant(7)]]",
        "is_function_constant_defined(kFcMatrixVsEnable)",
        "is_function_constant_defined(kFcMatrixVsScale)",
        "is_function_constant_defined(kFcMatrixPsGain)",
        "is_function_constant_defined(kFcMatrixPsTint)",
        "texture2d<float> tex [[texture(0)]]", "sampler samp [[sampler(0)]]", "w17_fs_tex2d",
        "texture2d_array<float> tex [[texture(0)]]", "w17_fs_tex2d_array",
        "tex.sample(samp, in.uv, layer)",
        "depth2d<float> dtex [[texture(0)]]", "w17_fs_compare", "sample_compare(samp, in.uv, 0.5)",
        "w17_fs_depth",
        "w17_vs_h2", "w17_vs_h3", "w17_vs_s2", "w17_vs_s3", "w17_vs_s4",
        "w17_vs_sn2", "w17_vs_sn3", "w17_vs_sn4",
        "w17_vs_us2", "w17_vs_us3", "w17_vs_us4", "w17_vs_usn2", "w17_vs_usn3", "w17_vs_usn4",
        "w17_vs_uc2", "w17_vs_uc3", "w17_vs_uc4", "w17_vs_ucn2", "w17_vs_ucn3", "w17_vs_ucn4",
        "w17_vs_i1", "w17_vs_i2", "w17_vs_i3", "w17_vs_i4",
        "w17_vs_u1", "w17_vs_u2", "w17_vs_u3", "w17_vs_u4",
        "w17_fs_passthrough", "[[attribute(0)]]", "[[attribute(1)]]",
    };
    int missing = 0;
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if ([src rangeOfString:[NSString stringWithUTF8String:required[i]]].location == NSNotFound) {
            printf("metal_wave17_coverage_probe: MODE=validate-source gpu_calls=0 state=fail missing=%s\n",
                   required[i]);
            missing++;
        }
    }
    /* Structural balance check: braces, parens and string literals must balance. */
    const NSUInteger len = src.length;
    int brace = 0, paren = 0, bracket = 0, angle = 0;
    for (NSUInteger i = 0; i < len; i++) {
        unichar c = [src characterAtIndex:i];
        if (c == '{') brace++; else if (c == '}') brace--;
        else if (c == '(') paren++; else if (c == ')') paren--;
        else if (c == '[') bracket++; else if (c == ']') bracket--;
        else if (c == '<') angle++; else if (c == '>') angle--;
        if (brace < 0 || paren < 0 || bracket < 0) break;
    }
    if (brace != 0 || paren != 0 || bracket != 0) {
        printf("metal_wave17_coverage_probe: MODE=validate-source gpu_calls=0 state=fail unbalanced "
               "brace=%d paren=%d bracket=%d angle=%d\n", brace, paren, bracket, angle);
        missing++;
    }
    int n_vertex = 0, n_fragment = 0;
    NSArray<NSString *> *lines = [src componentsSeparatedByString:@"\n"];
    for (NSString *line in lines) {
        if ([line hasPrefix:@"vertex "]) n_vertex++;
        if ([line hasPrefix:@"fragment "]) n_fragment++;
    }
    if (n_vertex < 10 || n_fragment < 10) {
        printf("metal_wave17_coverage_probe: MODE=validate-source gpu_calls=0 state=fail "
               "vertex_fns=%d fragment_fns=%d\n", n_vertex, n_fragment);
        missing++;
    }
    if (missing != 0) return 1;
    printf("metal_wave17_coverage_probe: MODE=validate-source gpu_calls=0 state=ok "
           "shaders=10 vertex_fns=%d fragment_fns=%d tokens=%zu\n",
           n_vertex, n_fragment, sizeof required / sizeof required[0]);
    return 0;
}

/* ---- Live Metal Helpers ------------------------------------------------------------------------------------------ */

static id<MTLBuffer> w17_shared_buffer(id<MTLDevice> device, NSUInteger len)
{
    return [device newBufferWithLength:len options:MTLResourceStorageModeShared];
}

static id<MTLTexture> w17_buffer_texture(id<MTLBuffer> buffer, MTLPixelFormat fmt,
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

static id<MTLTexture> w17_private_texture(id<MTLDevice> device, MTLPixelFormat fmt,
                                          NSUInteger width, NSUInteger height, MTLTextureUsage usage)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                           width:width
                                                          height:height
                                                       mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:td];
}

static id<MTLSamplerState> w17_make_sampler(id<MTLDevice> device, BOOL compare,
                                            MTLCompareFunction cmp)
{
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    if (compare) sd.compareFunction = cmp;
    return [device newSamplerStateWithDescriptor:sd];
}

static id<MTLRenderPipelineState> w17_make_pipeline(id<MTLDevice> device,
                                                    id<MTLFunction> vs, id<MTLFunction> fs,
                                                    NSArray<NSNumber *> *rt_fmts,
                                                    MTLPixelFormat depth_fmt,
                                                    MTLPixelFormat stencil_fmt,
                                                    NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = 1;
    for (NSUInteger i = 0; i < rt_fmts.count && i < 4u; i++) {
        pd.colorAttachments[i].pixelFormat = (MTLPixelFormat)rt_fmts[i].unsignedIntegerValue;
        pd.colorAttachments[i].writeMask = MTLColorWriteMaskAll;
    }
    pd.depthAttachmentPixelFormat = depth_fmt;
    pd.stencilAttachmentPixelFormat = stencil_fmt;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLRenderPipelineState> w17_make_vfmt_pipeline(id<MTLDevice> device,
                                                         id<MTLFunction> vs, id<MTLFunction> fs,
                                                         MTLVertexFormat fmt,
                                                         MTLPixelFormat rt_fmt,
                                                         NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = fmt;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 32;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;
    pd.vertexDescriptor = vd;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = rt_fmt;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLDepthStencilState> w17_make_ds(id<MTLDevice> device, MTLCompareFunction depth_cmp,
                                            BOOL depth_write, BOOL stencil,
                                            MTLCompareFunction stencil_cmp,
                                            MTLStencilOperation stencil_pass,
                                            uint32_t read_mask, uint32_t write_mask)
{
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = depth_cmp;
    d.depthWriteEnabled = depth_write;
    if (stencil) {
        MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
        sd.stencilFailureOperation = MTLStencilOperationKeep;
        sd.depthFailureOperation = MTLStencilOperationKeep;
        sd.depthStencilPassOperation = stencil_pass;
        sd.stencilCompareFunction = stencil_cmp;
        sd.readMask = read_mask;
        sd.writeMask = write_mask;
        d.frontFaceStencil = sd;
        d.backFaceStencil = sd;
    }
    return [device newDepthStencilStateWithDescriptor:d];
}

static int w17_commit_and_wait(id<MTLCommandBuffer> cb, const char *name, double *out_elapsed)
{
    const double t0 = now_ms();
    [cb commit];
    [cb waitUntilCompleted];
    const double elapsed = now_ms() - t0;
    if (out_elapsed) *out_elapsed = elapsed;
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSError *err = cb.error;
        printf("scene %s: FAIL error=command_buffer_status_%ld detail=%s elapsed_ms=%.3f gpu_calls=1\n",
               name, (long)cb.status, err ? err.localizedDescription.UTF8String : "none", elapsed);
        return 4;
    }
    return 0;
}

static int w17_verify_texture_fn(id<MTLTexture> tex, const char *name, w17_expect_fn fn, int ctx,
                                 double elapsed, uint32_t *exact_out)
{
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!readback) {
        printf("scene %s: FAIL error=nomem elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 4;
    }
    [tex getBytes:readback
      bytesPerRow:W17_ROW_PITCH
       fromRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM)
      mipmapLevel:0];
    verify_result vr;
    verify_pixels_fn(readback, W17_ROW_PITCH, W17_DIM, W17_DIM, fn, ctx, &vr);
    const int pass = (vr.exact == W17_PIXELS) && !vr.has_mismatch;
    if (exact_out) *exact_out = vr.exact;
    if (!pass) {
        printf("scene %s: mismatch ctx=%d x=%u y=%u got=%u,%u,%u,%u want=%u,%u,%u,%u exact=%u/%u\n",
               name, ctx, vr.first_x, vr.first_y, vr.got[0], vr.got[1], vr.got[2], vr.got[3],
               vr.want[0], vr.want[1], vr.want[2], vr.want[3], vr.exact, W17_PIXELS);
    }
    free(readback);
    return pass ? 0 : 1;
}

static int w17_verify_r8_texture(id<MTLTexture> tex, const char *name, uint8_t want_r,
                                 double elapsed, uint32_t *exact_out)
{
    (void)elapsed;
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!readback) return 4;
    [tex getBytes:readback
      bytesPerRow:256u
       fromRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM)
      mipmapLevel:0];
    uint32_t exact = 0u;
    for (uint32_t y = 0; y < W17_DIM; y++) {
        for (uint32_t x = 0; x < W17_DIM; x++) {
            if (readback[(size_t)y * 256u + x] == want_r) exact++;
        }
    }
    if (exact_out) *exact_out = exact;
    const int pass = (exact == W17_PIXELS);
    if (!pass) {
        printf("scene %s: mismatch r8 got=%u want=%u exact=%u/%u\n",
               name, readback[0], want_r, exact, W17_PIXELS);
    }
    free(readback);
    return pass ? 0 : 1;
}

static int w17_verify_rgba16f_uniform(id<MTLTexture> tex, const char *name,
                                      double elapsed, uint32_t *exact_out)
{
    (void)elapsed;
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES * 2u);
    if (!readback) return 4;
    [tex getBytes:readback
      bytesPerRow:W17_ROW_PITCH * 2u
       fromRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM)
      mipmapLevel:0];
    uint32_t exact = 0u;
    for (uint32_t y = 0; y < W17_DIM; y++) {
        const uint8_t *row = readback + (size_t)y * W17_ROW_PITCH * 2u;
        for (uint32_t x = 0; x < W17_DIM; x++) {
            if (memcmp(row + (size_t)x * 8u, kMrt4F16Expect, 8u) == 0) exact++;
        }
    }
    if (exact_out) *exact_out = exact;
    const int pass = (exact == W17_PIXELS);
    if (!pass) {
        printf("scene %s: mismatch rgba16f got=%02x%02x,%02x%02x,%02x%02x,%02x%02x exact=%u/%u\n",
               name, readback[1], readback[0], readback[3], readback[2], readback[5], readback[4],
               readback[7], readback[6], exact, W17_PIXELS);
    }
    free(readback);
    return pass ? 0 : 1;
}

static id<MTLBuffer> w17_make_vertex_buffer(id<MTLDevice> device, const W17Vertex *verts, size_t count)
{
    id<MTLBuffer> b = w17_shared_buffer(device, (NSUInteger)(count * sizeof(W17Vertex)));
    if (!b || !b.contents) return nil;
    memcpy(b.contents, verts, count * sizeof(W17Vertex));
    return b;
}

static const W17Vertex kW17FullTri[3] = {
    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } },
    { {  3.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } },
    { { -1.0f,  3.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } },
};

static const W17Vertex kW17Quad[6] = {
    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
    { {  1.0f, -1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
    { { -1.0f,  1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
    { { -1.0f,  1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
    { {  1.0f, -1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
    { {  1.0f,  1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } },
};

static void w17_fill_quad_verts(W17Vertex *v, float x0, float x1, float z)
{
    const float xs[6] = { x0, x1, x0, x0, x1, x1 };
    const float ys[6] = { -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f };
    for (int i = 0; i < 6; i++) {
        v[i].pos[0] = xs[i];
        v[i].pos[1] = ys[i];
        v[i].pos[2] = z;
        v[i].pos[3] = 1.0f;
        v[i].c0[0] = 1.0f; v[i].c0[1] = 1.0f; v[i].c0[2] = 1.0f; v[i].c0[3] = 1.0f;
        memcpy(v[i].c1, v[i].c0, sizeof v[i].c1);
    }
}

/* ---- Live Scenes ------------------------------------------------------------------------------------------------- */

static int run_scene_mrt4(id<MTLDevice> device, id<MTLCommandQueue> queue,
                          id<MTLFunction> vs, id<MTLFunction> fs_mrt4)
{
    id<MTLBuffer> b0 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b1 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b2 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES * 2u);
    id<MTLBuffer> b3 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt0 = w17_buffer_texture(b0, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt1 = w17_buffer_texture(b1, MTLPixelFormatBGRA8Unorm_sRGB, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt2 = w17_buffer_texture(b2, MTLPixelFormatRGBA16Float, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH * 2u, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt3 = w17_buffer_texture(b3, MTLPixelFormatR8Unorm, W17_DIM, W17_DIM,
                                            256u, MTLTextureUsageRenderTarget);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!b0 || !b1 || !b2 || !b3 || !rt0 || !rt1 || !rt2 || !rt3 || !vb) {
        printf("scene %s: FAIL error=setup\n", kSceneMrt4);
        return 4;
    }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs_mrt4;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    pd.colorAttachments[1].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
    pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
    pd.colorAttachments[2].writeMask = MTLColorWriteMaskAll;
    pd.colorAttachments[3].pixelFormat = MTLPixelFormatR8Unorm;
    pd.colorAttachments[3].writeMask = MTLColorWriteMaskRed;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneMrt4,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMrt4); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt0;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.5, 0.0, 1.0);
    rpd.colorAttachments[1].texture = rt1;
    rpd.colorAttachments[1].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[2].texture = rt2;
    rpd.colorAttachments[2].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[2].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5, 0.25, 0.75, 1.0);
    rpd.colorAttachments[3].texture = rt3;
    rpd.colorAttachments[3].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[3].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[3].clearColor = MTLClearColorMake(0.5, 0.0, 0.0, 0.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneMrt4); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneMrt4, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex0 = 0u, ex1 = 0u, ex2 = 0u, ex3 = 0u;
    const int r0 = w17_verify_texture_fn(rt0, kSceneMrt4, exp_mrt4, 0, elapsed, &ex0);
    const int r1 = w17_verify_texture_fn(rt1, kSceneMrt4, exp_mrt4, 1, elapsed, &ex1);
    const int r2 = w17_verify_rgba16f_uniform(rt2, kSceneMrt4, elapsed, &ex2);
    const int r3 = w17_verify_r8_texture(rt3, kSceneMrt4, 64u, elapsed, &ex3);
    const int pass = (r0 == 0 && r1 == 0 && r2 == 0 && r3 == 0);
    printf("scene %s: %s rt0_exact=%u/%u rt1_srgb_exact=%u/%u rt2_f16_exact=%u/%u rt3_r8_exact=%u/%u "
           "elapsed_ms=%.3f gpu_calls=1\n",
           kSceneMrt4, pass ? "PASS" : "FAIL", ex0, W17_PIXELS, ex1, W17_PIXELS,
           ex2, W17_PIXELS, ex3, W17_PIXELS, elapsed);
    return pass ? 0 : 1;
}

static int run_scene_vfmt(id<MTLDevice> device, id<MTLCommandQueue> queue,
                          id<MTLLibrary> library, id<MTLFunction> fs_passthrough)
{
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    if (!rtb || !rt) { printf("scene %s: FAIL error=setup\n", kSceneVfmt); return 4; }
    id<MTLRenderPipelineState> psos[W17_VFMT_COUNT];
    memset(psos, 0, sizeof psos);
    for (size_t i = 0; i < W17_VFMT_COUNT; i++) {
        id<MTLFunction> vs = [library newFunctionWithName:[NSString stringWithUTF8String:kVfmtCases[i].vs]];
        if (!vs) {
            printf("scene %s: FAIL error=missing_vs name=%s\n", kSceneVfmt, kVfmtCases[i].vs);
            return 4;
        }
        NSError *err = nil;
        psos[i] = w17_make_vfmt_pipeline(device, vs, fs_passthrough, kVfmtCases[i].fmt,
                                         MTLPixelFormatRGBA8Unorm, &err);
        if (!psos[i]) {
            printf("scene %s: FAIL error=pipeline sub=%s detail=%s\n", kSceneVfmt, kVfmtCases[i].name,
                   err ? err.localizedDescription.UTF8String : "unknown");
            return 4;
        }
    }
    const float pos[3][4] = {
        { -1.0f, -1.0f, 0.0f, 1.0f }, { 3.0f, -1.0f, 0.0f, 1.0f }, { -1.0f, 3.0f, 0.0f, 1.0f },
    };
    id<MTLBuffer> vb = w17_shared_buffer(device, (NSUInteger)(sizeof(W17VdVertex) * 3u * W17_VFMT_COUNT));
    if (!vb || !vb.contents) { printf("scene %s: FAIL error=vb\n", kSceneVfmt); return 4; }
    W17VdVertex *verts = (W17VdVertex *)vb.contents;
    for (size_t i = 0; i < W17_VFMT_COUNT; i++) {
        for (int v = 0; v < 3; v++) {
            W17VdVertex *dv = &verts[i * 3u + (size_t)v];
            memset(dv, 0, sizeof *dv);
            memcpy(dv->attr, kVfmtCases[i].attr, 16u);
            memcpy(dv->pos, pos[v], sizeof dv->pos);
        }
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneVfmt); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneVfmt); return 4; }
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    [enc setViewport:vp];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    for (size_t i = 0; i < W17_VFMT_COUNT; i++) {
        [enc setRenderPipelineState:psos[i]];
        const MTLScissorRect sc = { 0, (uint32_t)(i * 2u), W17_DIM, 2u };
        [enc setScissorRect:sc];
        [enc setVertexBuffer:vb offset:(NSUInteger)(i * 3u * sizeof(W17VdVertex))
                attributeStride:sizeof(W17VdVertex) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneVfmt, &elapsed);
    if (crc != 0) return crc;
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!readback) return 4;
    [rt getBytes:readback bytesPerRow:W17_ROW_PITCH
      fromRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM) mipmapLevel:0];
    uint32_t exact_subs = 0u;
    uint32_t total_exact = 0u;
    for (size_t i = 0; i < W17_VFMT_COUNT; i++) {
        uint32_t band_exact = 0u;
        for (uint32_t dy = 0; dy < 2u; dy++) {
            const uint8_t *row = readback + (size_t)(i * 2u + dy) * W17_ROW_PITCH;
            for (uint32_t x = 0; x < W17_DIM; x++) {
                if (memcmp(row + (size_t)x * W17_BPP, kVfmtCases[i].expect, 4u) == 0) band_exact++;
            }
        }
        total_exact += band_exact;
        if (band_exact == W17_DIM * 2u) exact_subs++;
        else if (exact_subs == i) {
            const uint8_t *p = readback + (size_t)(i * 2u) * W17_ROW_PITCH;
            printf("scene %s: mismatch sub=%s got=%u,%u,%u,%u want=%u,%u,%u,%u\n",
                   kSceneVfmt, kVfmtCases[i].name, p[0], p[1], p[2], p[3],
                   kVfmtCases[i].expect[0], kVfmtCases[i].expect[1],
                   kVfmtCases[i].expect[2], kVfmtCases[i].expect[3]);
        }
    }
    free(readback);
    const int pass = (exact_subs == W17_VFMT_COUNT);
    printf("scene %s: %s subchecks=%zu exact_subs=%u/%zu pixels_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneVfmt, pass ? "PASS" : "FAIL", W17_VFMT_COUNT, exact_subs, W17_VFMT_COUNT,
           total_exact, (uint32_t)W17_VFMT_COUNT * W17_DIM * 2u, elapsed);
    return pass ? 0 : 1;
}

static int run_scene_compare(id<MTLDevice> device, id<MTLCommandQueue> queue,
                             id<MTLFunction> vs, id<MTLFunction> fs_solid, id<MTLFunction> fs_compare)
{
    id<MTLTexture> depth = w17_private_texture(device, MTLPixelFormatDepth32Float, W17_DIM, W17_DIM,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLBuffer> dbuf = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> dummy = w17_buffer_texture(dbuf, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLBuffer> lbuf = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> qbuf = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt_less = w17_buffer_texture(lbuf, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                                W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_lequal = w17_buffer_texture(qbuf, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                                  W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> samp_less = w17_make_sampler(device, YES, MTLCompareFunctionLess);
    id<MTLSamplerState> samp_lequal = w17_make_sampler(device, YES, MTLCompareFunctionLessEqual);
    W17Vertex quads[12];
    w17_fill_quad_verts(quads, -1.0f, 0.0f, 0.5f);
    w17_fill_quad_verts(quads + 6, 0.0f, 1.0f, 0.75f);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, quads, 12u);
    id<MTLBuffer> vb_full = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!depth || !dbuf || !dummy || !rt_less || !rt_lequal || !samp_less || !samp_lequal || !vb ||
        !vb_full) {
        printf("scene %s: FAIL error=setup\n", kSceneCompare);
        return 4;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso_depth = w17_make_pipeline(device, vs, fs_solid, @[@(MTLPixelFormatRGBA8Unorm)],
                                                             MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso_cmp = w17_make_pipeline(device, vs, fs_compare, @[@(MTLPixelFormatRGBA8Unorm)],
                                                           MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    id<MTLDepthStencilState> ds_write = w17_make_ds(device, MTLCompareFunctionAlways, YES, NO,
                                                    MTLCompareFunctionAlways, MTLStencilOperationKeep, 0u, 0u);
    if (!pso_depth || !pso_cmp || !ds_write) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneCompare,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneCompare); return 4; }
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    /* Pass 1: write depth 0.5 on the left half and 0.75 on the right half. */
    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = dummy;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    rpd1.depthAttachment.texture = depth;
    rpd1.depthAttachment.loadAction = MTLLoadActionClear;
    rpd1.depthAttachment.clearDepth = 1.0;
    rpd1.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    if (!enc1) { printf("scene %s: FAIL error=no_render_encoder_pass1 gpu_calls=0\n", kSceneCompare); return 4; }
    [enc1 setRenderPipelineState:pso_depth];
    [enc1 setDepthStencilState:ds_write];
    [enc1 setViewport:vp];
    [enc1 setCullMode:MTLCullModeNone]; [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
    const MTLScissorRect sc_l = { 0, 0, W17_DIM / 2u, W17_DIM };
    const MTLScissorRect sc_r = { W17_DIM / 2u, 0, W17_DIM / 2u, W17_DIM };
    [enc1 setScissorRect:sc_l];
    [enc1 setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 setScissorRect:sc_r];
    [enc1 setVertexBuffer:vb offset:(NSUInteger)(6u * sizeof(W17Vertex))
            attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];
    /* Pass 2/3: sample_compare with Less and LessEqual into two targets. */
    for (int which = 0; which < 2; which++) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = (which == 0) ? rt_less : rt_lequal;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (!enc) { printf("scene %s: FAIL error=no_render_encoder_cmp gpu_calls=0\n", kSceneCompare); return 4; }
        [enc setRenderPipelineState:pso_cmp];
        [enc setViewport:vp];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:vb_full offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
        [enc setFragmentTexture:depth atIndex:0];
        [enc setFragmentSamplerState:(which == 0) ? samp_less : samp_lequal atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneCompare, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex0 = 0u, ex1 = 0u;
    const int r0 = w17_verify_texture_fn(rt_less, kSceneCompare, exp_compare, 0, elapsed, &ex0);
    const int r1 = w17_verify_texture_fn(rt_lequal, kSceneCompare, exp_compare, 1, elapsed, &ex1);
    const int pass = (r0 == 0 && r1 == 0);
    printf("scene %s: %s less_exact=%u/%u lequal_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneCompare, pass ? "PASS" : "FAIL", ex0, W17_PIXELS, ex1, W17_PIXELS, elapsed);
    return pass ? 0 : 1;
}

static int run_scene_array(id<MTLDevice> device, id<MTLCommandQueue> queue,
                           id<MTLFunction> vs, id<MTLFunction> fs_array)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:W17_DIM height:W17_DIM mipmapped:NO];
    td.textureType = MTLTextureType2DArray;
    td.arrayLength = 2u;
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> arr = [device newTextureWithDescriptor:td];
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> samp = w17_make_sampler(device, NO, MTLCompareFunctionNever);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!arr || !rt || !samp || !vb) {
        printf("scene %s: FAIL error=setup arr=%d rt=%d samp=%d vb=%d\n", kSceneArray,
               arr ? 1 : 0, rt ? 1 : 0, samp ? 1 : 0, vb ? 1 : 0);
        return 4;
    }
    uint8_t *layer = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!layer) return 4;
    for (int l = 0; l < 2; l++) {
        for (uint32_t y = 0; y < W17_DIM; y++) {
            for (uint32_t x = 0; x < W17_DIM; x++) {
                uint8_t *p = layer + (size_t)y * W17_ROW_PITCH + (size_t)x * W17_BPP;
                if (l == 0) { p[0] = 64u; p[1] = 128u; p[2] = 191u; p[3] = 255u; }
                else { p[0] = 191u; p[1] = 128u; p[2] = 64u; p[3] = 255u; }
            }
        }
        [arr replaceRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM)
               mipmapLevel:0 slice:(NSUInteger)l
                 withBytes:layer bytesPerRow:W17_ROW_PITCH bytesPerImage:W17_BUF_BYTES];
    }
    free(layer);
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = w17_make_pipeline(device, vs, fs_array, @[@(MTLPixelFormatRGBA8Unorm)],
                                                       MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneArray,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneArray); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneArray); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc setFragmentTexture:arr atIndex:0];
    [enc setFragmentSamplerState:samp atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneArray, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex = 0u;
    const int rc = w17_verify_texture_fn(rt, kSceneArray, exp_array, 0, elapsed, &ex);
    printf("scene %s: %s exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneArray, rc == 0 ? "PASS" : "FAIL", ex, W17_PIXELS, elapsed);
    return rc;
}

static int run_scene_linestrip(id<MTLDevice> device, id<MTLCommandQueue> queue,
                               id<MTLFunction> vs, id<MTLFunction> fs_solid)
{
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    const float yc = 1.0f - 2.0f * (32.5f / (float)W17_DIM);
    W17Vertex line[2];
    memset(line, 0, sizeof line);
    line[0].pos[0] = -1.0f; line[0].pos[1] = yc; line[0].pos[2] = 0.0f; line[0].pos[3] = 1.0f;
    line[1].pos[0] =  1.0f; line[1].pos[1] = yc; line[1].pos[2] = 0.0f; line[1].pos[3] = 1.0f;
    for (int i = 0; i < 2; i++) {
        line[i].c0[0] = 0.25f; line[i].c0[1] = 0.50f; line[i].c0[2] = 0.75f; line[i].c0[3] = 1.0f;
        memcpy(line[i].c1, line[i].c0, sizeof line[i].c1);
    }
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, line, 2u);
    if (!rt || !vb) { printf("scene %s: FAIL error=setup\n", kSceneLinestrip); return 4; }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = w17_make_pipeline(device, vs, fs_solid, @[@(MTLPixelFormatRGBA8Unorm)],
                                                       MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneLinestrip,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneLinestrip); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneLinestrip); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:2];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneLinestrip, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex = 0u;
    const int rc = w17_verify_texture_fn(rt, kSceneLinestrip, exp_linestrip, 0, elapsed, &ex);
    printf("scene %s: %s exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneLinestrip, rc == 0 ? "PASS" : "FAIL", ex, W17_PIXELS, elapsed);
    return rc;
}

static int run_scene_point(id<MTLDevice> device, id<MTLCommandQueue> queue,
                           id<MTLFunction> vs_point, id<MTLFunction> fs_point)
{
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    W17Vertex pt;
    memset(&pt, 0, sizeof pt);
    pt.pos[3] = 1.0f;
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, &pt, 1u);
    if (!rt || !vb) { printf("scene %s: FAIL error=setup\n", kScenePoint); return 4; }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = w17_make_pipeline(device, vs_point, fs_point,
                                                       @[@(MTLPixelFormatRGBA8Unorm)],
                                                       MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kScenePoint,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kScenePoint); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kScenePoint); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kScenePoint, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex = 0u;
    const int rc = w17_verify_texture_fn(rt, kScenePoint, exp_point, 0, elapsed, &ex);
    printf("scene %s: %s exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kScenePoint, rc == 0 ? "PASS" : "FAIL", ex, W17_PIXELS, elapsed);
    return rc;
}

static int run_scene_base_inst(id<MTLDevice> device, id<MTLCommandQueue> queue,
                               id<MTLFunction> vs_inst, id<MTLFunction> fs_solid)
{
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17Quad, 6u);
    if (!rt || !vb) { printf("scene %s: FAIL error=setup\n", kSceneBaseInst); return 4; }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = w17_make_pipeline(device, vs_inst, fs_solid,
                                                       @[@(MTLPixelFormatRGBA8Unorm)],
                                                       MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneBaseInst,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneBaseInst); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneBaseInst); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
           instanceCount:3 baseInstance:5];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneBaseInst, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex = 0u;
    const int rc = w17_verify_texture_fn(rt, kSceneBaseInst, exp_base_inst, 0, elapsed, &ex);
    printf("scene %s: %s exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneBaseInst, rc == 0 ? "PASS" : "FAIL", ex, W17_PIXELS, elapsed);
    return rc;
}

static int run_scene_fc(id<MTLDevice> device, id<MTLCommandQueue> queue,
                        id<MTLLibrary> library, id<MTLFunction> vs)
{
    NSError *err = nil;
    MTLFunctionConstantValues *fc_false = [MTLFunctionConstantValues new];
    bool flag_false = false;
    [fc_false setConstantValue:&flag_false type:MTLDataTypeBool atIndex:0];
    id<MTLFunction> fs_false = [library newFunctionWithName:@"w17_fs_fc"
                                            constantValues:fc_false error:&err];
    MTLFunctionConstantValues *fc_true = [MTLFunctionConstantValues new];
    bool flag_true = true;
    [fc_true setConstantValue:&flag_true type:MTLDataTypeBool atIndex:0];
    id<MTLFunction> fs_true = [library newFunctionWithName:@"w17_fs_fc"
                                           constantValues:fc_true error:&err];
    id<MTLBuffer> b0 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b1 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt_false = w17_buffer_texture(b0, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                                 W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_true = w17_buffer_texture(b1, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                                W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!fs_false || !fs_true || !rt_false || !rt_true || !vb) {
        printf("scene %s: FAIL error=setup detail=%s\n", kSceneFc,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLRenderPipelineState> pso_false = w17_make_pipeline(device, vs, fs_false,
                                                             @[@(MTLPixelFormatRGBA8Unorm)],
                                                             MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso_true = w17_make_pipeline(device, vs, fs_true,
                                                            @[@(MTLPixelFormatRGBA8Unorm)],
                                                            MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso_false || !pso_true) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneFc,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    /* Wave 17B (Item 269): fc_false and fc_true are independent renders; give each its own command buffer so
     * each single-pass G2 certificate (and its FC-specialized PS) commits natively instead of being classified
     * as a 2-encoder-per-CB multipass candidate. */
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    for (int which = 0; which < 2; which++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFc); return 4; }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = (which == 0) ? rt_false : rt_true;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneFc); return 4; }
        [enc setRenderPipelineState:(which == 0) ? pso_false : pso_true];
        [enc setViewport:vp]; [enc setScissorRect:sc];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        double elapsed = 0.0;
        const int crc = w17_commit_and_wait(cb, kSceneFc, &elapsed);
        if (crc != 0) return crc;
    }
    double elapsed = 0.0;
    uint32_t ex0 = 0u, ex1 = 0u;
    const int r0 = w17_verify_texture_fn(rt_false, kSceneFc, exp_fc, 0, elapsed, &ex0);
    const int r1 = w17_verify_texture_fn(rt_true, kSceneFc, exp_fc, 1, elapsed, &ex1);
    const int pass = (r0 == 0 && r1 == 0);
    printf("scene %s: %s fc_false_exact=%u/%u fc_true_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneFc, pass ? "PASS" : "FAIL", ex0, W17_PIXELS, ex1, W17_PIXELS, elapsed);
    return pass ? 0 : 1;
}

/* Wave 18B (Item 272) opt-in fc_matrix scene: bool + int32 (VS) and float + float4 (PS) function constants
 * with is_function_constant_defined() predicates across both stages. The four constants use indices 4..7 so
 * they stay disjoint from fc_shader's kFcUseAlt (index 0) in the shared MSL library source. Variant 0 defines
 * all four constants; variant 1 omits the float4 tint so is_function_constant_defined(kFcMatrixPsTint) takes
 * the false path. Each variant renders in its own single-pass command buffer (mirrors fc_shader) for a native
 * G2 certificate. */
static int run_scene_fc_matrix(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> library)
{
    NSError *err = nil;
    MTLFunctionConstantValues *vs_fc0 = [MTLFunctionConstantValues new];
    bool vs_en0 = true;
    int32_t vs_sc0 = 2;
    [vs_fc0 setConstantValue:&vs_en0 type:MTLDataTypeBool atIndex:4];
    [vs_fc0 setConstantValue:&vs_sc0 type:MTLDataTypeInt atIndex:5];
    MTLFunctionConstantValues *ps_fc0 = [MTLFunctionConstantValues new];
    float ps_gain0 = 0.0f;
    float ps_tint0[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    [ps_fc0 setConstantValue:&ps_gain0 type:MTLDataTypeFloat atIndex:6];
    [ps_fc0 setConstantValue:ps_tint0 type:MTLDataTypeFloat4 atIndex:7];

    MTLFunctionConstantValues *vs_fc1 = [MTLFunctionConstantValues new];
    bool vs_en1 = false;
    int32_t vs_sc1 = 5;
    [vs_fc1 setConstantValue:&vs_en1 type:MTLDataTypeBool atIndex:4];
    [vs_fc1 setConstantValue:&vs_sc1 type:MTLDataTypeInt atIndex:5];
    MTLFunctionConstantValues *ps_fc1 = [MTLFunctionConstantValues new];
    float ps_gain1 = 0.25f;
    [ps_fc1 setConstantValue:&ps_gain1 type:MTLDataTypeFloat atIndex:6];

    id<MTLFunction> vs0 = [library newFunctionWithName:@"w17_vs_fc_matrix" constantValues:vs_fc0 error:&err];
    id<MTLFunction> fs0 = [library newFunctionWithName:@"w17_fs_fc_matrix" constantValues:ps_fc0 error:&err];
    id<MTLFunction> vs1 = [library newFunctionWithName:@"w17_vs_fc_matrix" constantValues:vs_fc1 error:&err];
    id<MTLFunction> fs1 = [library newFunctionWithName:@"w17_fs_fc_matrix" constantValues:ps_fc1 error:&err];
    id<MTLBuffer> b0 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b1 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt0 = w17_buffer_texture(b0, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt1 = w17_buffer_texture(b1, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!vs0 || !fs0 || !vs1 || !fs1 || !rt0 || !rt1 || !vb) {
        printf("scene %s: FAIL error=setup detail=%s\n", kSceneFcMatrix,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLRenderPipelineState> pso0 = w17_make_pipeline(device, vs0, fs0,
                                                        @[@(MTLPixelFormatRGBA8Unorm)],
                                                        MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso1 = w17_make_pipeline(device, vs1, fs1,
                                                        @[@(MTLPixelFormatRGBA8Unorm)],
                                                        MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    if (!pso0 || !pso1) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneFcMatrix,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    for (int which = 0; which < 2; which++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFcMatrix); return 4; }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = (which == 0) ? rt0 : rt1;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneFcMatrix); return 4; }
        [enc setRenderPipelineState:(which == 0) ? pso0 : pso1];
        [enc setViewport:vp]; [enc setScissorRect:sc];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        double elapsed = 0.0;
        const int crc = w17_commit_and_wait(cb, kSceneFcMatrix, &elapsed);
        if (crc != 0) return crc;
    }
    double elapsed = 0.0;
    uint32_t ex0 = 0u, ex1 = 0u;
    const int r0 = w17_verify_texture_fn(rt0, kSceneFcMatrix, exp_fc_matrix, 0, elapsed, &ex0);
    const int r1 = w17_verify_texture_fn(rt1, kSceneFcMatrix, exp_fc_matrix, 1, elapsed, &ex1);
    const int pass = (r0 == 0 && r1 == 0);
    printf("scene %s: %s variant0_exact=%u/%u variant1_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneFcMatrix, pass ? "PASS" : "FAIL", ex0, W17_PIXELS, ex1, W17_PIXELS, elapsed);
    return pass ? 0 : 1;
}

static int run_scene_tex_ext(id<MTLDevice> device, id<MTLCommandQueue> queue,
                             id<MTLFunction> vs, id<MTLFunction> fs_solid,
                             id<MTLFunction> fs_tex2d, id<MTLFunction> fs_depth)
{
    id<MTLBuffer> rb16 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> rbg16 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> rb32 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> bb10 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> bsrg = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    if (!rb16 || !rbg16 || !rb32 || !bb10 || !bsrg) {
        printf("scene %s: FAIL error=setup\n", kSceneTexExt);
        return 4;
    }
    for (uint32_t y = 0; y < W17_DIM; y++) {
        uint8_t *p16 = (uint8_t *)rb16.contents + (size_t)y * W17_ROW_PITCH;
        uint8_t *pg16 = (uint8_t *)rbg16.contents + (size_t)y * W17_ROW_PITCH;
        uint8_t *p32 = (uint8_t *)rb32.contents + (size_t)y * W17_ROW_PITCH;
        uint8_t *pb10 = (uint8_t *)bb10.contents + (size_t)y * W17_ROW_PITCH;
        uint8_t *psrg = (uint8_t *)bsrg.contents + (size_t)y * W17_ROW_PITCH;
        for (uint32_t x = 0; x < W17_DIM; x++) {
            p16[x * 2u + 0u] = 0x00u; p16[x * 2u + 1u] = 0x38u;               /* half 0.5 */
            pg16[x * 4u + 0u] = 0x00u; pg16[x * 4u + 1u] = 0x34u;             /* half 0.25 */
            pg16[x * 4u + 2u] = 0x00u; pg16[x * 4u + 3u] = 0x38u;             /* half 0.5 */
            p32[x * 4u + 0u] = 0x00u; p32[x * 4u + 1u] = 0x00u;               /* float 0.75 */
            p32[x * 4u + 2u] = 0x40u; p32[x * 4u + 3u] = 0x3Fu;
            pb10[x * 4u + 0u] = 0x00u; pb10[x * 4u + 1u] = 0x00u;             /* BGR10A2 R=1 A=1 */
            pb10[x * 4u + 2u] = 0xF0u; pb10[x * 4u + 3u] = 0xFFu;
            psrg[x * 4u + 0u] = 0u; psrg[x * 4u + 1u] = 255u;                 /* BGRA sRGB B=0 G=1 */
            psrg[x * 4u + 2u] = 0u; psrg[x * 4u + 3u] = 255u;
        }
    }
    id<MTLTexture> t_r16 = w17_buffer_texture(rb16, MTLPixelFormatR16Float, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> t_rg16 = w17_buffer_texture(rbg16, MTLPixelFormatRG16Float, W17_DIM, W17_DIM,
                                               W17_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> t_r32 = w17_buffer_texture(rb32, MTLPixelFormatR32Float, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> t_b10 = w17_buffer_texture(bb10, MTLPixelFormatBGR10A2Unorm, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> t_srg = w17_buffer_texture(bsrg, MTLPixelFormatBGRA8Unorm_sRGB, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> t_d32 = w17_private_texture(device, MTLPixelFormatDepth32Float, W17_DIM, W17_DIM,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> t_d16 = w17_private_texture(device, MTLPixelFormatDepth16Unorm, W17_DIM, W17_DIM,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLBuffer> rtb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt = w17_buffer_texture(rtb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                           W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLBuffer> dummyb = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> dummy = w17_buffer_texture(dummyb, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                              W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> samp = w17_make_sampler(device, NO, MTLCompareFunctionNever);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    W17Vertex ztri[3];
    memcpy(ztri, kW17FullTri, sizeof ztri);
    for (int v = 0; v < 3; v++) ztri[v].pos[2] = 0.5f;
    id<MTLBuffer> zvb = w17_make_vertex_buffer(device, ztri, 3u);
    if (!t_r16 || !t_rg16 || !t_r32 || !t_b10 || !t_srg || !t_d32 || !t_d16 || !rt || !dummy ||
        !samp || !vb || !zvb) {
        printf("scene %s: FAIL error=setup tex=%d,%d,%d,%d,%d,%d,%d\n", kSceneTexExt,
               t_r16 ? 1 : 0, t_rg16 ? 1 : 0, t_r32 ? 1 : 0, t_b10 ? 1 : 0, t_srg ? 1 : 0,
               t_d32 ? 1 : 0, t_d16 ? 1 : 0);
        return 4;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso_d32 = w17_make_pipeline(device, vs, fs_solid,
                                                           @[@(MTLPixelFormatRGBA8Unorm)],
                                                           MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso_d16 = w17_make_pipeline(device, vs, fs_solid,
                                                           @[@(MTLPixelFormatRGBA8Unorm)],
                                                           MTLPixelFormatDepth16Unorm, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso_tex = w17_make_pipeline(device, vs, fs_tex2d,
                                                           @[@(MTLPixelFormatRGBA8Unorm)],
                                                           MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    id<MTLRenderPipelineState> pso_depth = w17_make_pipeline(device, vs, fs_depth,
                                                             @[@(MTLPixelFormatRGBA8Unorm)],
                                                             MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
    id<MTLDepthStencilState> ds_write = w17_make_ds(device, MTLCompareFunctionAlways, YES, NO,
                                                    MTLCompareFunctionAlways, MTLStencilOperationKeep, 0u, 0u);
    if (!pso_d32 || !pso_d16 || !pso_tex || !pso_depth || !ds_write) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneTexExt,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneTexExt); return 4; }
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, W17_DIM, W17_DIM };
    /* Encoders A/B: initialise Depth32Float and Depth16Unorm to 0.5 via clear + z=0.5 draw. */
    for (int which = 0; which < 2; which++) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = dummy;
        rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rpd.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        rpd.depthAttachment.texture = (which == 0) ? t_d32 : t_d16;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 0.5;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (!enc) { printf("scene %s: FAIL error=no_render_encoder_depth gpu_calls=0\n", kSceneTexExt); return 4; }
        [enc setRenderPipelineState:(which == 0) ? pso_d32 : pso_d16];
        [enc setDepthStencilState:ds_write];
        [enc setViewport:vp]; [enc setScissorRect:sc];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:zvb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    /* Encoder C: sample all 7 formats into 7 bands of 8 rows. */
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder_sample gpu_calls=0\n", kSceneTexExt); return 4; }
    id<MTLTexture> texs[7] = { t_r16, t_rg16, t_r32, t_b10, t_srg, t_d32, t_d16 };
    [enc setViewport:vp];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc setFragmentSamplerState:samp atIndex:0];
    for (int i = 0; i < 7; i++) {
        [enc setRenderPipelineState:(i >= 5) ? pso_depth : pso_tex];
        const MTLScissorRect band = { 0, (uint32_t)(i * 8), W17_DIM, 8u };
        [enc setScissorRect:band];
        [enc setFragmentTexture:texs[i] atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneTexExt, &elapsed);
    if (crc != 0) return crc;
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)W17_BUF_BYTES);
    if (!readback) return 4;
    [rt getBytes:readback bytesPerRow:W17_ROW_PITCH
      fromRegion:MTLRegionMake2D(0, 0, W17_DIM, W17_DIM) mipmapLevel:0];
    uint32_t exact_subs = 0u, total_exact = 0u;
    for (int i = 0; i < 7; i++) {
        uint32_t band_exact = 0u;
        for (uint32_t dy = 0; dy < 8u; dy++) {
            const uint8_t *row = readback + (size_t)(i * 8 + (int)dy) * W17_ROW_PITCH;
            for (uint32_t x = 0; x < W17_DIM; x++) {
                if (memcmp(row + (size_t)x * W17_BPP, kTexExtExpect[i], 4u) == 0) band_exact++;
            }
        }
        total_exact += band_exact;
        if (band_exact == W17_DIM * 8u) exact_subs++;
        else if (exact_subs == (uint32_t)i) {
            const uint8_t *p = readback + (size_t)(i * 8) * W17_ROW_PITCH;
            printf("scene %s: mismatch sub=%s got=%u,%u,%u,%u want=%u,%u,%u,%u\n",
                   kSceneTexExt, kTexExtNames[i], p[0], p[1], p[2], p[3],
                   kTexExtExpect[i][0], kTexExtExpect[i][1], kTexExtExpect[i][2], kTexExtExpect[i][3]);
        }
    }
    free(readback);
    const int pass = (exact_subs == 7u);
    printf("scene %s: %s subchecks=7 exact_subs=%u/7 pixels_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneTexExt, pass ? "PASS" : "FAIL", exact_subs, total_exact, 7u * W17_DIM * 8u, elapsed);
    return pass ? 0 : 1;
}

static int run_scene_mrt3_ds(id<MTLDevice> device, id<MTLCommandQueue> queue,
                             id<MTLFunction> vs, id<MTLFunction> fs_mrt3)
{
    id<MTLBuffer> b0 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b1 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLBuffer> b2 = w17_shared_buffer(device, (NSUInteger)W17_BUF_BYTES);
    id<MTLTexture> rt0 = w17_buffer_texture(b0, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt1 = w17_buffer_texture(b1, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt2 = w17_buffer_texture(b2, MTLPixelFormatRGBA8Unorm, W17_DIM, W17_DIM,
                                            W17_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> depth = w17_private_texture(device, MTLPixelFormatDepth32Float_Stencil8,
                                               W17_DIM, W17_DIM, MTLTextureUsageRenderTarget);
    id<MTLBuffer> vb = w17_make_vertex_buffer(device, kW17FullTri, 3u);
    if (!b0 || !b1 || !b2 || !rt0 || !rt1 || !rt2 || !depth || !vb) {
        printf("scene %s: FAIL error=setup\n", kSceneMrt3Ds);
        return 4;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = w17_make_pipeline(device, vs, fs_mrt3,
                                                       @[@(MTLPixelFormatRGBA8Unorm),
                                                         @(MTLPixelFormatRGBA8Unorm),
                                                         @(MTLPixelFormatRGBA8Unorm)],
                                                       MTLPixelFormatDepth32Float_Stencil8,
                                                       MTLPixelFormatDepth32Float_Stencil8, &err);
    if (!pso) {
        printf("scene %s: FAIL error=pipeline detail=%s\n", kSceneMrt3Ds,
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLDepthStencilState> ds_mask = w17_make_ds(device, MTLCompareFunctionAlways, NO, YES,
                                                   MTLCompareFunctionAlways, MTLStencilOperationReplace,
                                                   0xFFu, 0xFFu);
    id<MTLDepthStencilState> ds_test = w17_make_ds(device, MTLCompareFunctionLess, YES, YES,
                                                   MTLCompareFunctionEqual, MTLStencilOperationKeep,
                                                   0xFFu, 0xFFu);
    if (!ds_mask || !ds_test) {
        printf("scene %s: FAIL error=ds_state\n", kSceneMrt3Ds);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMrt3Ds); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt0;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[1].texture = rt1;
    rpd.colorAttachments[1].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[2].texture = rt2;
    rpd.colorAttachments[2].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[2].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.depthAttachment.texture = depth;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionStore;
    rpd.depthAttachment.clearDepth = 1.0;
    rpd.stencilAttachment.texture = depth;
    rpd.stencilAttachment.loadAction = MTLLoadActionClear;
    rpd.stencilAttachment.storeAction = MTLStoreActionStore;
    rpd.stencilAttachment.clearStencil = 0u;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneMrt3Ds); return 4; }
    const MTLViewport vp = { 0.0, 0.0, (double)W17_DIM, (double)W17_DIM, 0.0, 1.0 };
    [enc setRenderPipelineState:pso];
    [enc setViewport:vp];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    /* Draw A: write stencil=1 on the left half (depth test Always, no depth write). */
    const MTLScissorRect sc_l = { 0, 0, W17_DIM / 2u, W17_DIM };
    const MTLScissorRect sc_full = { 0, 0, W17_DIM, W17_DIM };
    [enc setDepthStencilState:ds_mask];
    [enc setStencilReferenceValue:1u];
    [enc setScissorRect:sc_l];
    W17Vertex z05[3];
    memcpy(z05, kW17FullTri, sizeof z05);
    for (int v = 0; v < 3; v++) z05[v].pos[2] = 0.5f;
    id<MTLBuffer> vb05 = w17_make_vertex_buffer(device, z05, 3u);
    [enc setVertexBuffer:vb05 offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* Draw B: depth Less (0.5 < 1.0) + stencil Equal(1) on full screen: only the left half passes. */
    [enc setDepthStencilState:ds_test];
    [enc setStencilReferenceValue:1u];
    [enc setScissorRect:sc_full];
    [enc setVertexBuffer:vb05 offset:0 attributeStride:sizeof(W17Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = w17_commit_and_wait(cb, kSceneMrt3Ds, &elapsed);
    if (crc != 0) return crc;
    uint32_t ex0 = 0u, ex1 = 0u, ex2 = 0u;
    const int r0 = w17_verify_texture_fn(rt0, kSceneMrt3Ds, exp_mrt3, 0, elapsed, &ex0);
    const int r1 = w17_verify_texture_fn(rt1, kSceneMrt3Ds, exp_mrt3, 1, elapsed, &ex1);
    const int r2 = w17_verify_texture_fn(rt2, kSceneMrt3Ds, exp_mrt3, 2, elapsed, &ex2);
    const int pass = (r0 == 0 && r1 == 0 && r2 == 0);
    printf("scene %s: %s rt0_exact=%u/%u rt1_exact=%u/%u rt2_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneMrt3Ds, pass ? "PASS" : "FAIL", ex0, W17_PIXELS, ex1, W17_PIXELS,
           ex2, W17_PIXELS, elapsed);
    return pass ? 0 : 1;
}

static int live_main(const probe_scene_filter *filter)
{
    printf("metal_wave17_coverage_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();
    const double total_t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_wave17_coverage_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");
    NSError *err = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!library) {
        printf("metal_wave17_coverage_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLFunction> vs = [library newFunctionWithName:@"w17_vs"];
    id<MTLFunction> fs_solid = [library newFunctionWithName:@"w17_fs_solid"];
    id<MTLFunction> fs_mrt4 = [library newFunctionWithName:@"w17_fs_mrt4"];
    id<MTLFunction> fs_mrt3 = [library newFunctionWithName:@"w17_fs_mrt3"];
    id<MTLFunction> vs_point = [library newFunctionWithName:@"w17_vs_point"];
    id<MTLFunction> fs_point = [library newFunctionWithName:@"w17_fs_point"];
    id<MTLFunction> vs_inst = [library newFunctionWithName:@"w17_vs_base_inst"];
    id<MTLFunction> fs_tex2d = [library newFunctionWithName:@"w17_fs_tex2d"];
    id<MTLFunction> fs_array = [library newFunctionWithName:@"w17_fs_tex2d_array"];
    id<MTLFunction> fs_compare = [library newFunctionWithName:@"w17_fs_compare"];
    id<MTLFunction> fs_depth = [library newFunctionWithName:@"w17_fs_depth"];
    id<MTLFunction> fs_pass = [library newFunctionWithName:@"w17_fs_passthrough"];
    if (!vs || !fs_solid || !fs_mrt4 || !fs_mrt3 || !vs_point || !fs_point || !vs_inst ||
        !fs_tex2d || !fs_array || !fs_compare || !fs_depth || !fs_pass) {
        printf("metal_wave17_coverage_probe: FAIL error=missing_shader_function "
               "vs=%d solid=%d mrt4=%d mrt3=%d vp=%d fp=%d inst=%d t2d=%d arr=%d cmp=%d dep=%d pass=%d\n",
               vs ? 1 : 0, fs_solid ? 1 : 0, fs_mrt4 ? 1 : 0, fs_mrt3 ? 1 : 0,
               vs_point ? 1 : 0, fs_point ? 1 : 0, vs_inst ? 1 : 0, fs_tex2d ? 1 : 0,
               fs_array ? 1 : 0, fs_compare ? 1 : 0, fs_depth ? 1 : 0, fs_pass ? 1 : 0);
        return 4;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_wave17_coverage_probe: FAIL error=no_command_queue gpu_calls=0\n");
        return 4;
    }
    int scenes_run = 0, checks_run = 0, gpu_calls_run = 0, passed = 0, setup_failed = 0;
#define W17_RUN_SCENE(scene_name, call_expr)                                       \
    do {                                                                           \
        if (probe_scene_filter_run(filter, (scene_name))) {                        \
            const probe_scene_meta *m_ = probe_scene_meta_find(scene_name);        \
            scenes_run++;                                                          \
            checks_run += m_ ? (int)m_->checks : 1;                                \
            gpu_calls_run += m_ ? (int)m_->gpu_calls : 1;                          \
            const int rc_ = (call_expr);                                           \
            if (rc_ == 0) passed++;                                                \
            else if (rc_ == 4) setup_failed = 1;                                   \
        }                                                                          \
    } while (0)
    W17_RUN_SCENE(kSceneMrt4,      run_scene_mrt4(device, queue, vs, fs_mrt4));
    W17_RUN_SCENE(kSceneVfmt,      run_scene_vfmt(device, queue, library, fs_pass));
    W17_RUN_SCENE(kSceneCompare,   run_scene_compare(device, queue, vs, fs_solid, fs_compare));
    W17_RUN_SCENE(kSceneArray,     run_scene_array(device, queue, vs, fs_array));
    W17_RUN_SCENE(kSceneLinestrip, run_scene_linestrip(device, queue, vs, fs_solid));
    W17_RUN_SCENE(kScenePoint,     run_scene_point(device, queue, vs_point, fs_point));
    W17_RUN_SCENE(kSceneBaseInst,  run_scene_base_inst(device, queue, vs_inst, fs_solid));
    W17_RUN_SCENE(kSceneFc,        run_scene_fc(device, queue, library, vs));
    W17_RUN_SCENE(kSceneTexExt,    run_scene_tex_ext(device, queue, vs, fs_solid, fs_tex2d, fs_depth));
    W17_RUN_SCENE(kSceneMrt3Ds,    run_scene_mrt3_ds(device, queue, vs, fs_mrt3));
    W17_RUN_SCENE(kSceneFcMatrix,  run_scene_fc_matrix(device, queue, library));
#undef W17_RUN_SCENE
    const double total_ms = now_ms() - total_t0;
    const int failed_checks = checks_run - passed;
    printf("summary: scenes=%d checks=%d passed=%d failed=%d pixels_each=%u target=%ux%u "
           "elapsed_ms=%.3f gpu_calls=%d\n",
           scenes_run, checks_run, passed, failed_checks, W17_PIXELS, W17_DIM, W17_DIM,
           total_ms, gpu_calls_run);
    if (setup_failed) return 4;
    return failed_checks ? 1 : 0;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0;
    probe_scene_filter filter;
    probe_scene_filter_init(&filter);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            want_help = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            want_dry = 1;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            want_self = 1;
        } else if (strcmp(argv[i], "--validate-source") == 0) {
            want_validate = 1;
        } else if (strcmp(argv[i], "--live") == 0) {
            want_live = 1;
        } else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) {
            ack_live = 1;
        } else if (strcmp(argv[i], "--scene") == 0 || strncmp(argv[i], "--scene=", 8) == 0) {
            const char *val = NULL;
            if (strncmp(argv[i], "--scene=", 8) == 0) val = argv[i] + 8;
            else if (i + 1 < argc) val = argv[++i];
            if (!val) {
                fprintf(stderr, "--scene requires a scene name\n");
                print_usage(argv[0]);
                return 2;
            }
            char ferr[160];
            ferr[0] = '\0';
            if (probe_scene_filter_add_csv(&filter, val, 0, ferr, sizeof ferr) != 0) {
                fprintf(stderr, "invalid --scene: %s\n", ferr[0] ? ferr : val);
                print_usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--skip-scene") == 0 || strncmp(argv[i], "--skip-scene=", 13) == 0) {
            const char *val = NULL;
            if (strncmp(argv[i], "--skip-scene=", 13) == 0) val = argv[i] + 13;
            else if (i + 1 < argc) val = argv[++i];
            if (!val) {
                fprintf(stderr, "--skip-scene requires a scene name\n");
                print_usage(argv[0]);
                return 2;
            }
            char ferr[160];
            ferr[0] = '\0';
            if (probe_scene_filter_add_csv(&filter, val, 1, ferr, sizeof ferr) != 0) {
                fprintf(stderr, "invalid --skip-scene: %s\n", ferr[0] ? ferr : val);
                print_usage(argv[0]);
                return 2;
            }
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
    const int mode_count = want_dry + want_self + want_validate + want_live;
    if (mode_count != 1) {
        print_usage(argv[0]);
        return 2;
    }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_dry) {
        print_dry_run(&filter);
        return 0;
    }
    if (want_self) return run_self_test();
    if (want_validate) return run_validate_source();
    if (!ack_live) {
        printf("metal_wave17_coverage_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }
    @autoreleasepool {
        return live_main(&filter);
    }
}
