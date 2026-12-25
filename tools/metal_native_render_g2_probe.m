/*
 * metal_native_render_g2_probe.m - Item 171 offscreen Metal API 3D probe for Native Render G2.
 *
 * SPDX-License-Identifier: MIT
 *
 * Exercises eight synthetic offscreen 3D scenes through the public Metal API (Wave 7C / P10-3b adds
 * textured_quad, msaa4x_resolve and multipass_two_pass on top of the five G2 baseline scenes):
 *
 *   vbo_triangle             non-indexed VBO triangle into an RGBA8Unorm 64x64 color target
 *   indexed_quad_u16/_u32    indexed VBO + IBO two-triangle quad with MTLIndexTypeUInt16 and
 *                            MTLIndexTypeUInt32
 *   depth_d32f_overlap       D32F depth-tested overlapping quads (near occludes far + clear depth)
 *   stencil_mrt              stencil-masked 3D draw on a combined MTLPixelFormatDepth32Float_Stencil8
 *                            attachment (write + test) with 2-MRT offscreen targets
 *                            (colorAttachments[0] + colorAttachments[1])
 *   failclosed_d16_depth     unsupported MTLPixelFormatDepth16Unorm depth attachment (must fail
 *                            closed to RADV without crashing; BGRA8 target)
 *   textured_quad            fragment texture + sampler binding sampling a linear RGBA8 texture
 *   msaa4x_resolve           4x MSAA color attachment with MTLStoreActionMultisampleResolve into
 *                            a 1x linear resolve texture (Wave 14C: native G2 fails closed to RADV
 *                            because GFX11 MSAA requires tiled addrlib surface geometry)
 *   multipass_two_pass       two render encoders in one command buffer: offscreen pass 1 rendered
 *                            to texture A, pass 2 samples A and writes the final drawable view
 *   iosurface_vbo_triangle   Wave 8A / W8-N2: full-screen VBO triangle into a linear BGRA8Unorm
 *                            IOSurface-backed render target (non-zero color0 original VMID-B VA via
 *                            selector-23 import; exercises NVMTL_RENDER_SHADOW_DIFF shadow-diff[g2])
 *   iosurface_textured_load  Wave 8A / W8-N2: textured quad with MTLLoadActionLoad into a linear
 *                            BGRA8Unorm IOSurface-backed render target (shadow-diff LOAD seeding)
 *   multi_pipeline_state     Wave 11 / W11-NM3: single render pass with mid-pass pipeline switch
 *                            (opaque -> premul alpha blend) and 2 viewport+scissor state switches
 *   vertex_descriptor_stage_in Wave 11 / W11-NM3: interleaved 16B MTLVertexDescriptor (float3 pos
 *                            + uchar4 color) feeding g2_stage_in_vs [[stage_in]] + g2_premul_fs
 *
 * The probe is strictly offline-first:
 *   --help / --dry-run / --self-test / --validate-source exit 0 without calling
 *   MTLCreateSystemDefaultDevice() or any other Metal entry point (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *   --scene <name[,name...]> / --skip-scene <name[,...]> (repeatable) isolate individual scenes
 *   for --live and --dry-run; unknown or empty scene names exit 2 without touching Metal.
 *   --timeout-ms <1..10000> bounds every --live command-buffer completion wait (default 2000 ms);
 *   a wait timeout prints `error=command_buffer_timeout`, skips all remaining scenes/readbacks, and
 *   terminates the probe fail-closed with exit code 5.
 *
 * Expected native opt-in environment (all required for G2):
 *   NVMTL_RENDER_BACKEND=native
 *   NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe
 *   NVMTL_RENDER_G2=1
 *   NVMTL_AIR_GRAPHICS_COMPILER=nir
 *   NVMTL_NO_NATIVE_RENDER=1 is the kill switch and overrides everything.
 * Optional Wave 9A W9-NATIVE: NVMTL_RENDER_G2_AIR_NIR=1 routes VS/PS compilation through the direct
 * Stage 3 AIR -> NIR Graphics ABI v2 bridge (fail-closed to RADV on any refusal). With
 * NVMTL_RENDER_SHADOW_DIFF=1 the plugin emits a structured `shadow-diff[g2]: status=exact N/N` line.
 * Unset / radv environments behave as the RADV control path.
 *
 * Exit codes: 0 pass (or offline mode); 1 pixel/self-test failure; 2 usage error;
 *             3 --live refused without --i-understand-live-gpu; 4 Metal setup/runtime failure;
 *             5 --live command-buffer completion timeout (fail-closed termination).
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
 *       -framework IOSurface tools/metal_native_render_g2_probe.m -o build/tools/metal_native_render_g2_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <dispatch/dispatch.h>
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
#define PROBE_BUF_BYTES  (PROBE_ROW_PITCH * PROBE_DIM)    /* 16384 bytes per 64x64 image */
#define PROBE_DEFAULT_WAIT_TIMEOUT_MS 2000u
#define PROBE_MAX_WAIT_TIMEOUT_MS     10000u
#define PROBE_EXIT_TIMEOUT            5

static const char *const kVertexShader  = "g2_vbo_vs";
static const char *const kSolidShader   = "g2_solid_fs";
static const char *const kMrtShader     = "g2_mrt_fs";

static const char *const kSceneVboTriangle   = "vbo_triangle";
static const char *const kSceneIndexedQuad   = "indexed_quad";
static const char *const kSceneDepthD32F     = "depth_d32f_overlap";
static const char *const kSceneStencilMrt    = "stencil_mrt";
static const char *const kSceneFailClosed    = "failclosed_d16_depth";
static const char *const kSceneTexturedQuad  = "textured_quad";
static const char *const kSceneMsaaResolve   = "msaa4x_resolve";
static const char *const kSceneMultipass     = "multipass_two_pass";
static const char *const kSceneIosurfaceVbo  = "iosurface_vbo_triangle";
static const char *const kSceneIosurfaceLoad = "iosurface_textured_load";
static const char *const kSceneMultiPipeline   = "multi_pipeline_state";
static const char *const kSceneVertexDescriptor = "vertex_descriptor_stage_in";
/* Wave 14 W14-NM1 scenes. */
static const char *const kSceneDepthD16      = "depth_d16_overlap";
static const char *const kSceneIndexedU16U32 = "indexed_u16_u32_draw";
static const char *const kSceneInstanced     = "instanced_draw";
static const char *const kSceneMultipassRtt  = "multipass_rtt_same_cb";
static const char *const kSceneSrgbRgba16f   = "srgb_and_rgba16f_formats";
static const char *const kSceneR8Rg8         = "r8_rg8_mask_sample";
static const char *const kSceneFailClosedD24S8 = "failclosed_depth24s8";
static const char *const kSceneFailClosedMsaa2x = "failclosed_msaa2x";
/* Wave 15 W15-NM1 scenes. */
static const char *const kSceneMultipassThreePass = "multipass_three_pass_chain";
static const char *const kSceneFailClosedMultipassMsaa = "failclosed_multipass_msaa4x_pass2";
static const char *const kTexturedShader     = "g2_textured_fs";
static const char *const kStageInShader      = "g2_stage_in_vs";
static const char *const kPremulShader       = "g2_premul_fs";
static const char *const kInstancedShader    = "g2_instanced_vs";

enum {
    PROBE_SCENE_VBO_TRIANGLE = 0,
    PROBE_SCENE_INDEXED_QUAD_U16 = 1,
    PROBE_SCENE_INDEXED_QUAD_U32 = 2,
    PROBE_SCENE_DEPTH_D32F = 3,
    PROBE_SCENE_STENCIL_MRT_RT0 = 4,
    PROBE_SCENE_STENCIL_MRT_RT1 = 5,
    PROBE_SCENE_FAILCLOSED_D16 = 6,
    PROBE_SCENE_TEXTURED_QUAD = 7,
    PROBE_SCENE_MSAA4X_RESOLVE = 8,
    PROBE_SCENE_MULTIPASS = 9,
    PROBE_SCENE_IOSURFACE_VBO = 10,
    PROBE_SCENE_IOSURFACE_LOAD = 11,
    PROBE_SCENE_MULTI_PIPELINE = 12,
    PROBE_SCENE_VERTEX_DESCRIPTOR = 13,
    /* Wave 14 W14-NM1 */
    PROBE_SCENE_DEPTH_D16 = 14,
    PROBE_SCENE_INDEXED_U16_U32 = 15,
    PROBE_SCENE_INSTANCED = 16,
    PROBE_SCENE_MULTIPASS_RTT = 17,
    PROBE_SCENE_FAILCLOSED_D24S8 = 18,
    PROBE_SCENE_FAILCLOSED_MSAA2X = 19,
    /* Wave 15 W15-NM1 */
    PROBE_SCENE_MULTIPASS_THREE_PASS = 20,
    PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA = 21
};

/* Per-scene check/gpu-call weights for --scene/--skip-scene selection and the summary
 * line (Wave 15 default totals: scenes=22 checks=23 gpu_calls=25). */
typedef struct {
    const char *name;
    uint32_t    checks;
    uint32_t    gpu_calls;
} probe_scene_meta;

static const probe_scene_meta kProbeSceneMeta[] = {
    { kSceneVboTriangle,      1u, 1u },
    { kSceneIndexedQuad,      2u, 2u },
    { kSceneDepthD32F,        1u, 1u },
    { kSceneStencilMrt,       1u, 1u },
    { kSceneFailClosed,       1u, 1u },
    { kSceneTexturedQuad,     1u, 1u },
    { kSceneMsaaResolve,      1u, 1u },
    { kSceneMultipass,        1u, 1u },
    { kSceneIosurfaceVbo,     1u, 1u },
    { kSceneIosurfaceLoad,    1u, 1u },
    { kSceneMultiPipeline,    1u, 1u },
    { kSceneVertexDescriptor, 1u, 1u },
    { kSceneDepthD16,         1u, 1u },
    { kSceneIndexedU16U32,    1u, 1u },
    { kSceneInstanced,        1u, 1u },
    { kSceneSrgbRgba16f,      1u, 1u },
    { kSceneR8Rg8,            1u, 3u },
    { kSceneMultipassRtt,     1u, 1u },
    { kSceneFailClosedD24S8,  1u, 1u },
    { kSceneFailClosedMsaa2x, 1u, 1u },
    { kSceneMultipassThreePass, 1u, 1u },
    { kSceneFailClosedMultipassMsaa, 1u, 1u }
};
#define PROBE_SCENE_META_COUNT (sizeof(kProbeSceneMeta) / sizeof(kProbeSceneMeta[0]))

#define PROBE_SCENE_FILTER_MAX 64
#define PROBE_SCENE_NAME_BUF   40

typedef struct {
    char include[PROBE_SCENE_FILTER_MAX][PROBE_SCENE_NAME_BUF];
    int  n_include;
    char exclude[PROBE_SCENE_FILTER_MAX][PROBE_SCENE_NAME_BUF];
    int  n_exclude;
} probe_scene_filter;

static const probe_scene_meta *probe_scene_meta_find(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
        if (strcmp(kProbeSceneMeta[i].name, name) == 0) return &kProbeSceneMeta[i];
    }
    return NULL;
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
    if (f->n_include > 0 &&
        !probe_scene_filter_contains((const char (*)[PROBE_SCENE_NAME_BUF])f->include, f->n_include, name))
        return 0;
    if (probe_scene_filter_contains((const char (*)[PROBE_SCENE_NAME_BUF])f->exclude, f->n_exclude, name))
        return 0;
    return 1;
}

/* 48-byte synthetic vertex layout: clip-space position + two RGBA colors (MRT0/MRT1). */
typedef struct {
    float pos[4];
    float c0[4];
    float c1[4];
} G2Vertex;

/* 16-byte interleaved vertex layout for vertex_descriptor_stage_in (float3 pos + uchar4 color). */
typedef struct {
    float   pos[3];
    uint8_t color[4];
} G2StageInVertex;
_Static_assert(sizeof(G2StageInVertex) == 16u, "G2StageInVertex must be 16 bytes");

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct G2Vertex {\n"
     "    float4 pos;\n"
     "    float4 c0;\n"
     "    float4 c1;\n"
     "};\n"
     "\n"
     "struct G2VSOut {\n"
     "    float4 position [[position]];\n"
     "    float4 c0;\n"
     "    float4 c1;\n"
     "    float2 uv;\n"
     "};\n"
     "\n"
     "struct G2FSOut {\n"
     "    float4 c0 [[color(0)]];\n"
     "    float4 c1 [[color(1)]];\n"
     "};\n"
     "\n"
     "vertex G2VSOut g2_vbo_vs(uint vid [[vertex_id]],\n"
     "                         device const G2Vertex *verts [[buffer(0)]]) {\n"
     "    G2Vertex v = verts[vid];\n"
     "    G2VSOut out;\n"
     "    out.position = v.pos;\n"
     "    out.c0 = v.c0;\n"
     "    out.c1 = v.c1;\n"
     "    out.uv = v.pos.xy * 0.5 + 0.5;\n"
     "    return out;\n"
     "}\n"
     "\n"
     "fragment float4 g2_solid_fs(G2VSOut in [[stage_in]]) {\n"
     "    return in.c0;\n"
     "}\n"
     "\n"
     "fragment G2FSOut g2_mrt_fs(G2VSOut in [[stage_in]]) {\n"
     "    G2FSOut out;\n"
     "    out.c0 = in.c0;\n"
     "    out.c1 = in.c1;\n"
     "    return out;\n"
     "}\n"
     "\n"
     "fragment float4 g2_textured_fs(G2VSOut in [[stage_in]],\n"
     "                               texture2d<float> tex [[texture(0)]],\n"
     "                               sampler samp [[sampler(0)]]) {\n"
     "    return tex.sample(samp, in.uv);\n"
     "}\n"
     "\n"
     "struct G2StageInVertex {\n"
     "    float3 pos [[attribute(0)]];\n"
     "    uchar4 color [[attribute(1)]];\n"
     "};\n"
     "\n"
     "vertex G2VSOut g2_stage_in_vs(G2StageInVertex in [[stage_in]]) {\n"
     "    G2VSOut out;\n"
     "    out.position = float4(in.pos, 1.0);\n"
     "    out.c0 = float4(in.color) / 255.0;\n"
     "    out.c1 = out.c0;\n"
     "    out.uv = in.pos.xy * 0.5 + 0.5;\n"
     "    return out;\n"
     "}\n"
     "\n"
     "fragment float4 g2_premul_fs(G2VSOut in [[stage_in]]) {\n"
     "    return in.c0;\n"
     "}\n"
     "\n"
     "vertex G2VSOut g2_instanced_vs(uint vid [[vertex_id]],\n"
     "                               uint iid [[instance_id]],\n"
     "                               device const G2Vertex *verts [[buffer(0)]]) {\n"
     "    G2Vertex v = verts[vid];\n"
     "    float third = 1.0 / 3.0;\n"
     "    float x0 = -1.0 + 2.0 * third * float(iid);\n"
     "    float x1 = x0 + 2.0 * third;\n"
     "    float t = v.pos.x * 0.5 + 0.5;\n"
     "    G2VSOut out;\n"
     "    out.position = float4(x0 + (x1 - x0) * t, v.pos.y, v.pos.z, 1.0);\n"
     "    out.c0 = (iid == 0u) ? float4(1.0, 0.0, 0.0, 1.0)\n"
     "           : ((iid == 1u) ? float4(0.0, 1.0, 0.0, 1.0) : float4(0.0, 0.0, 1.0, 1.0));\n"
     "    out.c1 = out.c0;\n"
     "    out.uv = v.pos.xy * 0.5 + 0.5;\n"
     "    return out;\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

/* Pure gate mirror: returns 1 only when all G2 opt-in prerequisites are exact. */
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

/* Wave 9A W9-NATIVE: pure mirror of the G2 AIR -> NIR Graphics ABI v2 bridge opt-in (exact "1" only). */
static int probe_air_nir_selected(const char *v)
{
    return (v && strcmp(v, "1") == 0) ? 1 : 0;
}

/* Strict decimal parser for --timeout-ms: 1..PROBE_MAX_WAIT_TIMEOUT_MS, no sign/space suffix. */
static int probe_parse_timeout_ms(const char *s, uint32_t *out)
{
    if (!s || !s[0]) return 0;
    uint32_t v = 0u;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > PROBE_MAX_WAIT_TIMEOUT_MS) return 0;
    }
    if (v < 1u) return 0;
    if (out) *out = v;
    return 1;
}

static uint32_t g_probe_timeout_ms = PROBE_DEFAULT_WAIT_TIMEOUT_MS;
static int g_probe_timed_out = 0;

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu | --help\n", prog);
    printf("  --dry-run                  print the planned 3D scenes and active env, call no Metal API\n");
    printf("  --self-test                run CPU reference verification self-tests, call no Metal API\n");
    printf("  --validate-source          validate the embedded MSL shader source, call no Metal API\n");
    printf("  --live                     run the selected offscreen 3D scenes on the default Metal device\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --scene <name[,name...]>   run only the named scene(s); repeatable. Scenes: ");
    for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
        printf("%s%s", i ? "," : "", kProbeSceneMeta[i].name);
    }
    printf("\n");
    printf("  --skip-scene <name[,...]>  skip the named scene(s); repeatable; applied after --scene\n");
    printf("  --timeout-ms <ms>          per-command-buffer --live completion bound, 1..%u (default %u)\n",
           PROBE_MAX_WAIT_TIMEOUT_MS, PROBE_DEFAULT_WAIT_TIMEOUT_MS);
    printf("  --help                     show this help\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s NVMTL_NO_NATIVE_RENDER=%s "
           "NVMTL_RENDER_G2=%s NVMTL_RENDER_G2_ENABLE=%s NVMTL_AIR_GRAPHICS_COMPILER=%s "
           "NVMTL_RENDER_G2_AIR_NIR=%s NVMTL_RENDER_G2_LOG=%s "
           "NVMTL_RENDER_SHADOW_DIFF=%s NVMTL_RENDER_SHADOW_DIFF_TOL=%s "
           "NVMTL_RENDER_PRESENT=%s render_mode=%s\n",
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_NO_NATIVE_RENDER"), env_or_unset("NVMTL_RENDER_G2"),
           env_or_unset("NVMTL_RENDER_G2_ENABLE"), env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"),
           env_or_unset("NVMTL_RENDER_G2_AIR_NIR"), env_or_unset("NVMTL_RENDER_G2_LOG"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF"),
           env_or_unset("NVMTL_RENDER_SHADOW_DIFF_TOL"),
           env_or_unset("NVMTL_RENDER_PRESENT"),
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
    printf("metal_native_render_g2_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: timeout_ms=%u timeout_max_ms=%u timeout_fail_closed=1\n",
           g_probe_timeout_ms, PROBE_MAX_WAIT_TIMEOUT_MS);
    PROBE_PLAN_IF(kSceneVboTriangle,
        "plan: scene=%s shader_vs=%s shader_fs=%s index=none format=RGBA8Unorm target=%ux%u "
        "pixels=%u depth=none stencil=none mrt=1 expected=rgba_64_128_191_255 exact_required=1\n",
        kSceneVboTriangle, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneIndexedQuad,
        "plan: scene=%s variant=u16 shader_vs=%s shader_fs=%s index=MTLIndexTypeUInt16 "
        "format=RGBA8Unorm target=%ux%u pixels=%u depth=none stencil=none mrt=1 "
        "expected=rgba_128_64_191_255 exact_required=1\n",
        kSceneIndexedQuad, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneIndexedQuad,
        "plan: scene=%s variant=u32 shader_vs=%s shader_fs=%s index=MTLIndexTypeUInt32 "
        "format=RGBA8Unorm target=%ux%u pixels=%u depth=none stencil=none mrt=1 "
        "expected=rgba_128_64_191_255 exact_required=1\n",
        kSceneIndexedQuad, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneDepthD32F,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=RGBA8Unorm target=%ux%u pixels=%u "
        "depth=Depth32Float load=clear_depth_1.0 compare=Less write=yes expected=near_green_left_far_blue_right "
        "exact_required=1\n",
        kSceneDepthD32F, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneStencilMrt,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=RGBA8Unorm mrt=2 targets=2 "
        "target=%ux%u pixels=%u depth=Depth32Float_Stencil8 combined=1 load=clear_depth_stencil "
        "stencil_mask=replace compare=Equal expected=left_green_blue_right_black exact_required=1\n",
        kSceneStencilMrt, kVertexShader, kMrtShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneFailClosed,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm target=%ux%u pixels=%u "
        "depth=Depth16Unorm depth_format_native=1 expected=bgra_191_64_255_255 "
        "exact_required=1\n",
        kSceneFailClosed, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneTexturedQuad,
        "plan: scene=%s shader_vs=%s shader_fs=%s texture=linear format=RGBA8Unorm "
        "target=%ux%u pixels=%u mrt=1 expected=sampled_texture exact_required=1\n",
        kSceneTexturedQuad, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    /* Wave 14C fix #1: GFX11 4x MSAA requires tiled addrlib geometry; native G2 fails closed to RADV. */
    PROBE_PLAN_IF(kSceneMsaaResolve,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=RGBA8Unorm sample_count=4 msaa=4x "
        "resolve=RGBA8Unorm store=MultisampleResolve unsupported_msaa=1 fail_closed_to_radv=1 "
        "target=%ux%u pixels=%u expected=resolved_solid exact_required=1\n",
        kSceneMsaaResolve, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneMultipass,
        "plan: scene=%s shader_vs=%s shader_fs=%s passes=2 encoders=2 "
        "pass1=offscreen_A pass2=textured_sample_A->B format=RGBA8Unorm target=%ux%u pixels=%u "
        "expected=sampled_offscreen exact_required=1\n",
        kSceneMultipass, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneIosurfaceVbo,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm iosurface=BGRA linear=1 "
        "load=DontCare target=%ux%u pixels=%u shadow_diff_target=nonzero_color0_va "
        "expected=iosurface_bgra_191_128_64_255 exact_required=1\n",
        kSceneIosurfaceVbo, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneIosurfaceLoad,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm iosurface=BGRA linear=1 "
        "load=Load texture=linear_sample target=%ux%u pixels=%u shadow_diff_seed=load_action "
        "expected=iosurface_bgra_191_128_64_255 exact_required=1\n",
        kSceneIosurfaceLoad, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneMultiPipeline,
        "plan: scene=%s shader_vs=%s shader_fs=%s passes=1 pipeline_switches=1 state_switches=2 "
        "format=RGBA8Unorm target=%ux%u pixels=%u draw0=opaque draw1=premul_alpha exact_required=1\n",
        kSceneMultiPipeline, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneVertexDescriptor,
        "plan: scene=%s shader_vs=%s shader_fs=%s vertex_descriptor=1 layout=interleaved stride=16 "
        "attrs=float3_pos+uchar4_normalized_color step=per_vertex step_rate=1 format=RGBA8Unorm "
        "target=%ux%u pixels=%u expected=rgba_64_128_191_255 exact_required=1\n",
        kSceneVertexDescriptor, kStageInShader, kPremulShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneDepthD16,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=RGBA8Unorm target=%ux%u pixels=%u "
        "depth=Depth16Unorm load=clear_depth_1.0 compare=Less write=yes depth_format_native=1 "
        "expected=near_green_left_far_blue_right exact_required=1\n",
        kSceneDepthD16, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneIndexedU16U32,
        "plan: scene=%s shader_vs=%s shader_fs=%s index=MTLIndexTypeUInt16+MTLIndexTypeUInt32 "
        "base_vertex=1 scissor=left_green_right_blue format=RGBA8Unorm target=%ux%u pixels=%u "
        "expected=left_green_right_blue exact_required=1\n",
        kSceneIndexedU16U32, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneInstanced,
        "plan: scene=%s shader_vs=%s shader_fs=%s instance_count=3 base_instance=0 thirds=rgb "
        "format=RGBA8Unorm target=%ux%u pixels=%u expected=red_green_blue_thirds exact_required=1\n",
        kSceneInstanced, kInstancedShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneSrgbRgba16f,
        "plan: scene=%s shader_vs=%s shader_fs=%s formats=BGRA8Unorm_sRGB+RGBA16Float mrt=2 "
        "target=%ux%u pixels=%u expected=srgb_and_half_exact exact_required=1\n",
        kSceneSrgbRgba16f, kVertexShader, kMrtShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneR8Rg8,
        "plan: scene=%s shader_vs=%s shader_fs=%s formats=R8Unorm+RG8Unorm mrt=2 "
        "sample_srv=RGBA8Unorm target=%ux%u pixels=%u expected=r8_rg8_rt_and_srv_exact "
        "exact_required=1\n",
        kSceneR8Rg8, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneMultipassRtt,
        "plan: scene=%s shader_vs=%s shader_fs=%s passes=2 encoders=2 same_command_buffer=1 "
        "pass1=offscreen_RGBA16Float pass2=textured_sample_A->RGBA8 format=RGBA8Unorm target=%ux%u pixels=%u "
        "expected=sampled_offscreen exact_required=1\n",
        kSceneMultipassRtt, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneFailClosedD24S8,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=BGRA8Unorm target=%ux%u pixels=%u "
        "depth=Depth24Unorm_Stencil8 unsupported_depth_format=1 fail_closed_to_radv=1 "
        "expected=bgra_191_64_255_255 exact_required=1\n",
        kSceneFailClosedD24S8, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneFailClosedMsaa2x,
        "plan: scene=%s shader_vs=%s shader_fs=%s format=RGBA8Unorm sample_count=2 msaa=2x "
        "resolve=RGBA8Unorm store=MultisampleResolve unsupported_msaa=1 fail_closed_to_radv=1 "
        "target=%ux%u pixels=%u expected=resolved_solid exact_required=1\n",
        kSceneFailClosedMsaa2x, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneMultipassThreePass,
        "plan: scene=%s shader_vs=%s shader_fs=%s passes=3 encoders=3 same_command_buffer=1 "
        "pass1=depth_D32F+color_RGBA8 pass2=postprocess_RGBA16Float pass3=final_RGBA8 "
        "interpass_barriers=2 rtt_edges=2 format=RGBA8Unorm target=%ux%u pixels=%u "
        "expected=sampled_offscreen exact_required=1\n",
        kSceneMultipassThreePass, kVertexShader, kTexturedShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    PROBE_PLAN_IF(kSceneFailClosedMultipassMsaa,
        "plan: scene=%s shader_vs=%s shader_fs=%s passes=2 encoders=2 same_command_buffer=1 "
        "pass1=offscreen_RGBA8 pass2=sample_count=4 msaa=4x unsupported_msaa=1 "
        "fail_closed_to_radv=1 whole_cb_fallback=1 format=RGBA8Unorm target=%ux%u pixels=%u "
        "expected=resolved_solid exact_required=1\n",
        kSceneFailClosedMultipassMsaa, kVertexShader, kSolidShader, PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    printf("plan: control_env=unset optin_env=NVMTL_RENDER_BACKEND=native "
           "NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe NVMTL_RENDER_G2=1 "
           "NVMTL_AIR_GRAPHICS_COMPILER=nir kill_switch=NVMTL_NO_NATIVE_RENDER=1 "
           "air_nir_bridge=NVMTL_RENDER_G2_AIR_NIR=1 "
           "shadow_diff_log=shadow-diff[g2]: "
           "multipass=NVMTL_RENDER_G2_default_on multipass_kill_switch=NVMTL_RENDER_MULTIPASS=0 "
           "present=NVMTL_RENDER_PRESENT=1\n");
}

typedef struct {
    uint32_t exact;
    int      has_mismatch;
    uint32_t first_x;
    uint32_t first_y;
    uint8_t  got[4];
    uint8_t  want[4];
} verify_result;

/* Build the expected raw pixel bytes for a scene/component. Returns 1 if RGBA order, 0 for BGRA. */
static void expected_pixel(int kind, uint32_t x, uint32_t y, uint8_t want[4])
{
    switch (kind) {
    case PROBE_SCENE_VBO_TRIANGLE:
        want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u;
        break;
    case PROBE_SCENE_INDEXED_QUAD_U16:
    case PROBE_SCENE_INDEXED_QUAD_U32:
        want[0] = 128u; want[1] = 64u; want[2] = 191u; want[3] = 255u;
        break;
    case PROBE_SCENE_DEPTH_D32F:
    case PROBE_SCENE_DEPTH_D16:
        if (x < PROBE_DIM / 2u) {
            want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u;
        } else {
            want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u;
        }
        break;
    case PROBE_SCENE_INDEXED_U16_U32:
        if (x < PROBE_DIM / 2u) {
            want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u;
        } else {
            want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u;
        }
        break;
    case PROBE_SCENE_INSTANCED:
        if (x < 21u) {
            want[0] = 255u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
        } else if (x <= 42u) {
            want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u;
        } else {
            want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u;
        }
        break;
    case PROBE_SCENE_STENCIL_MRT_RT0:
        if (x < PROBE_DIM / 2u) {
            want[0] = 0u; want[1] = 255u; want[2] = 0u; want[3] = 255u;
        } else {
            want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
        }
        break;
    case PROBE_SCENE_STENCIL_MRT_RT1:
        if (x < PROBE_DIM / 2u) {
            want[0] = 0u; want[1] = 0u; want[2] = 255u; want[3] = 255u;
        } else {
            want[0] = 0u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
        }
        break;
    case PROBE_SCENE_TEXTURED_QUAD:
    case PROBE_SCENE_MULTIPASS:
    case PROBE_SCENE_MULTIPASS_RTT:
    case PROBE_SCENE_MULTIPASS_THREE_PASS:
        want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u;
        break;
    case PROBE_SCENE_MSAA4X_RESOLVE:
    case PROBE_SCENE_FAILCLOSED_MSAA2X:
    case PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA:
        want[0] = 255u; want[1] = 0u; want[2] = 0u; want[3] = 255u;
        break;
    case PROBE_SCENE_IOSURFACE_VBO:
    case PROBE_SCENE_IOSURFACE_LOAD:
        /* BGRA8 IOSurface target byte order for RGB (0.25, 0.50, 0.75). */
        want[0] = 191u; want[1] = 128u; want[2] = 64u; want[3] = 255u;
        break;
    case PROBE_SCENE_MULTI_PIPELINE:
    case PROBE_SCENE_VERTEX_DESCRIPTOR:
        want[0] = 64u; want[1] = 128u; want[2] = 191u; want[3] = 255u;
        break;
    case PROBE_SCENE_FAILCLOSED_D16:
    case PROBE_SCENE_FAILCLOSED_D24S8:
    default:
        /* BGRA8 byte order for RGB (1.0, 0.25, 0.75, 1.0). */
        want[0] = 191u; want[1] = 64u; want[2] = 255u; want[3] = 255u;
        break;
    }
    (void)y;
}

static void verify_pixels(int kind, const uint8_t *pixels, verify_result *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        const uint8_t *row = pixels + (size_t)y * PROBE_ROW_PITCH;
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            const uint8_t *p = row + (size_t)x * PROBE_BPP;
            uint8_t want[4];
            expected_pixel(kind, x, y, want);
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

static id<MTLBuffer> alloc_shared_buffer(id<MTLDevice> device, NSUInteger len)
{
    return [device newBufferWithLength:len options:MTLResourceStorageModeShared];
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

static id<MTLTexture> make_iosurface_texture(id<MTLDevice> device, IOSurfaceRef surf,
                                             MTLPixelFormat fmt, MTLTextureUsage usage)
{
    if (!device || !surf) return nil;
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                           width:PROBE_DIM
                                                          height:PROBE_DIM
                                                       mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:td iosurface:surf plane:0];
}

/* Linear BGRA8 64x64 IOSurface backing (256-byte row pitch = PROBE_ROW_PITCH). */
static IOSurfaceRef make_probe_iosurface(void)
{
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(PROBE_DIM),
        (id)kIOSurfaceHeight: @(PROBE_DIM),
        (id)kIOSurfaceBytesPerElement: @(PROBE_BPP),
        (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static id<MTLTexture> make_ds_texture(id<MTLDevice> device, MTLPixelFormat fmt,
                                      NSUInteger width, NSUInteger height)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                           width:width
                                                          height:height
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:td];
}

static id<MTLBuffer> make_vertex_buffer(id<MTLDevice> device, const G2Vertex *verts, size_t count)
{
    id<MTLBuffer> b = alloc_shared_buffer(device, (NSUInteger)(count * sizeof(G2Vertex)));
    if (!b) return nil;
    void *p = b.contents;
    if (!p) return nil;
    memcpy(p, verts, count * sizeof(G2Vertex));
    return b;
}

static id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> device,
                                                id<MTLFunction> vs, id<MTLFunction> fs,
                                                int mrt, MTLPixelFormat fmt0, MTLPixelFormat fmt1,
                                                NSString *label, NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = fmt0;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    if (mrt) {
        pd.colorAttachments[1].pixelFormat = fmt1;
        pd.colorAttachments[1].writeMask = MTLColorWriteMaskAll;
    }
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLRenderPipelineState> make_depth_pipeline(id<MTLDevice> device,
                                                      id<MTLFunction> vs, id<MTLFunction> fs,
                                                      MTLPixelFormat color_fmt,
                                                      MTLPixelFormat depth_fmt,
                                                      MTLPixelFormat stencil_fmt,
                                                      int mrt, MTLPixelFormat fmt1,
                                                      NSString *label, NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = color_fmt;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    if (mrt) {
        pd.colorAttachments[1].pixelFormat = fmt1;
        pd.colorAttachments[1].writeMask = MTLColorWriteMaskAll;
    }
    pd.depthAttachmentPixelFormat = depth_fmt;
    pd.stencilAttachmentPixelFormat = stencil_fmt;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLDepthStencilState> make_ds_state(id<MTLDevice> device,
                                              MTLCompareFunction compare, BOOL write_depth,
                                              int with_stencil,
                                              MTLCompareFunction stencil_compare,
                                              MTLStencilOperation stencil_pass_op,
                                              uint32_t read_mask, uint32_t write_mask_,
                                              NSString *label)
{
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.label = label;
    d.depthCompareFunction = compare;
    d.depthWriteEnabled = write_depth;
    if (with_stencil) {
        MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
        sd.stencilFailureOperation = MTLStencilOperationKeep;
        sd.depthFailureOperation = MTLStencilOperationKeep;
        sd.depthStencilPassOperation = stencil_pass_op;
        sd.stencilCompareFunction = stencil_compare;
        sd.readMask = read_mask;
        sd.writeMask = write_mask_;
        d.frontFaceStencil = sd;
        d.backFaceStencil = sd;
    }
    return [device newDepthStencilStateWithDescriptor:d];
}

static int verify_texture(id<MTLTexture> tex, int kind, const char *name, double elapsed)
{
    uint8_t *readback = (uint8_t *)calloc(1u, (size_t)PROBE_BUF_BYTES);
    if (!readback) {
        printf("scene %s: FAIL error=nomem elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 4;
    }
    [tex getBytes:readback
      bytesPerRow:PROBE_ROW_PITCH
       fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM)
      mipmapLevel:0];
    verify_result vr;
    verify_pixels(kind, readback, &vr);
    const int pass = (vr.exact == PROBE_PIXELS) && !vr.has_mismatch;
    printf("scene %s: %s pixels=%u exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           name, pass ? "PASS" : "FAIL", PROBE_PIXELS, vr.exact, PROBE_PIXELS, elapsed);
    if (!pass) {
        printf("scene %s: first_mismatch x=%u y=%u got=%u,%u,%u,%u want=%u,%u,%u,%u\n",
               name, vr.first_x, vr.first_y, vr.got[0], vr.got[1], vr.got[2], vr.got[3],
               vr.want[0], vr.want[1], vr.want[2], vr.want[3]);
    }
    free(readback);
    return pass ? 0 : 1;
}

static int verify_iosurface(IOSurfaceRef surf, int kind, const char *name, double elapsed)
{
    if (!surf) {
        printf("scene %s: FAIL error=no_iosurface elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 4;
    }
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
        printf("scene %s: FAIL error=iosurface_lock elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 4;
    }
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    const size_t pitch = IOSurfaceGetBytesPerRow(surf);
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    if (!base || pitch < PROBE_ROW_PITCH || alloc < (size_t)PROBE_ROW_PITCH * PROBE_DIM) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        printf("scene %s: FAIL error=iosurface_layout elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
        return 4;
    }
    verify_result vr;
    if (pitch == PROBE_ROW_PITCH) {
        verify_pixels(kind, base, &vr);
    } else {
        uint8_t *packed = (uint8_t *)calloc(1u, (size_t)PROBE_BUF_BYTES);
        if (!packed) {
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
            printf("scene %s: FAIL error=nomem elapsed_ms=%.3f gpu_calls=1\n", name, elapsed);
            return 4;
        }
        for (uint32_t y = 0; y < PROBE_DIM; y++)
            memcpy(packed + (size_t)y * PROBE_ROW_PITCH, base + (size_t)y * pitch, PROBE_ROW_PITCH);
        verify_pixels(kind, packed, &vr);
        free(packed);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    const int pass = (vr.exact == PROBE_PIXELS) && !vr.has_mismatch;
    printf("scene %s: %s pixels=%u exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           name, pass ? "PASS" : "FAIL", PROBE_PIXELS, vr.exact, PROBE_PIXELS, elapsed);
    if (!pass) {
        printf("scene %s: first_mismatch x=%u y=%u got=%u,%u,%u,%u want=%u,%u,%u,%u\n",
               name, vr.first_x, vr.first_y, vr.got[0], vr.got[1], vr.got[2], vr.got[3],
               vr.want[0], vr.want[1], vr.want[2], vr.want[3]);
    }
    return pass ? 0 : 1;
}

/* 1 when the semaphore is signaled before the bound, 0 on timeout/invalid bound (fail-closed). */
static int probe_wait_semaphore_bounded(dispatch_semaphore_t sem, uint32_t timeout_ms)
{
    if (!sem || timeout_ms < 1u || timeout_ms > PROBE_MAX_WAIT_TIMEOUT_MS) return 0;
    const dispatch_time_t deadline =
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_ms * (int64_t)NSEC_PER_MSEC);
    return dispatch_semaphore_wait(sem, deadline) == 0 ? 1 : 0;
}

static int commit_and_wait(id<MTLCommandBuffer> cb, const char *name, double *out_elapsed)
{
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", name);
        return 4;
    }
    if (g_probe_timed_out) return PROBE_EXIT_TIMEOUT;
    const double t0 = now_ms();
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    if (!sem) {
        printf("scene %s: FAIL error=no_wait_semaphore elapsed_ms=%.3f gpu_calls=0\n",
               name, now_ms() - t0);
        return 4;
    }
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        dispatch_semaphore_signal(sem);
    }];
    [cb commit];
    if (!probe_wait_semaphore_bounded(sem, g_probe_timeout_ms)) {
        const double elapsed = now_ms() - t0;
        g_probe_timed_out = 1;
        if (out_elapsed) *out_elapsed = elapsed;
        printf("scene %s: FAIL error=command_buffer_timeout timeout_ms=%u elapsed_ms=%.3f "
               "gpu_calls=1 state=timeout\n",
               name, g_probe_timeout_ms, elapsed);
        fflush(stdout);
        return PROBE_EXIT_TIMEOUT;
    }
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

static const G2Vertex kFullTriVerts[3] = {
    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    { {  3.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    { { -1.0f,  3.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } }
};

static const G2Vertex kQuadVerts[4] = {
    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.50f, 0.25f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    { {  1.0f, -1.0f, 0.0f, 1.0f }, { 0.50f, 0.25f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    { { -1.0f,  1.0f, 0.0f, 1.0f }, { 0.50f, 0.25f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    { {  1.0f,  1.0f, 0.0f, 1.0f }, { 0.50f, 0.25f, 0.75f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } }
};

static const uint16_t kQuadIndicesU16[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
static const uint32_t kQuadIndicesU32[6] = { 0u, 1u, 2u, 2u, 1u, 3u };

static G2Vertex *make_quad_verts(float x0, float x1, float z, const float c0[4], const float c1[4])
{
    G2Vertex *v = (G2Vertex *)calloc(6u, sizeof(G2Vertex));
    if (!v) return NULL;
    const float xs[6] = { x0, x1, x0, x1, x0, x1 };
    const float ys[6] = { -1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f };
    for (int i = 0; i < 6; i++) {
        v[i].pos[0] = xs[i];
        v[i].pos[1] = ys[i];
        v[i].pos[2] = z;
        v[i].pos[3] = 1.0f;
        memcpy(v[i].c0, c0, sizeof(float) * 4u);
        memcpy(v[i].c1, c1, sizeof(float) * 4u);
    }
    return v;
}

static int run_scene_vbo_triangle(id<MTLCommandQueue> queue,
                                  id<MTLRenderPipelineState> pso,
                                  id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    id<MTLBuffer> vb = make_vertex_buffer(device, kFullTriVerts, 3u);
    if (!vb) {
        printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneVboTriangle);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneVboTriangle);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    /* The full-screen triangle covers every pixel, so the color load is DontCare (native-eligible). */
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneVboTriangle);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneVboTriangle, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_VBO_TRIANGLE, kSceneVboTriangle, elapsed);
}

static int run_scene_indexed_quad(id<MTLCommandQueue> queue,
                                   id<MTLRenderPipelineState> pso,
                                   id<MTLTexture> rt_tex,
                                   int use_u32)
{
    const char *name = use_u32 ? "indexed_quad_u32" : "indexed_quad_u16";
    id<MTLDevice> device = queue.device;
    id<MTLBuffer> vb = make_vertex_buffer(device, kQuadVerts, 4u);
    id<MTLBuffer> ib = alloc_shared_buffer(device, use_u32 ? 24u : 12u);
    if (!vb || !ib || !ib.contents) {
        printf("scene %s: FAIL error=buffer_alloc\n", name);
        return 4;
    }
    if (use_u32) {
        memcpy(ib.contents, kQuadIndicesU32, sizeof kQuadIndicesU32);
    } else {
        memcpy(ib.contents, kQuadIndicesU16, sizeof kQuadIndicesU16);
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", name);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    /* The full-screen indexed quad covers every pixel, so the color load is DontCare. */
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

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
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    if (use_u32) {
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:6
                         indexType:MTLIndexTypeUInt32
                      indexBuffer:ib
                indexBufferOffset:0];
    } else {
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:6
                         indexType:MTLIndexTypeUInt16
                      indexBuffer:ib
                indexBufferOffset:0];
    }
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, name, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, use_u32 ? PROBE_SCENE_INDEXED_QUAD_U32 : PROBE_SCENE_INDEXED_QUAD_U16,
                          name, elapsed);
}

static int run_scene_depth_d32f(id<MTLCommandQueue> queue,
                                id<MTLRenderPipelineState> pso,
                                id<MTLTexture> rt_tex,
                                id<MTLTexture> depth_tex,
                                id<MTLDepthStencilState> ds_less_write)
{
    id<MTLDevice> device = queue.device;
    const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    const float red[4]   = { 1.0f, 0.0f, 0.0f, 1.0f };
    const float blue[4]  = { 0.0f, 0.0f, 1.0f, 1.0f };
    G2Vertex *near_v = make_quad_verts(-1.0f, 0.0f, 0.2f, green, green);
    G2Vertex *far_v  = make_quad_verts(-1.0f, 1.0f, 0.8f, red, red);
    G2Vertex *mid_v  = make_quad_verts(0.0f, 1.0f, 0.5f, blue, blue);
    id<MTLBuffer> near_b = near_v ? make_vertex_buffer(device, near_v, 6u) : nil;
    id<MTLBuffer> far_b  = far_v ? make_vertex_buffer(device, far_v, 6u) : nil;
    id<MTLBuffer> mid_b  = mid_v ? make_vertex_buffer(device, mid_v, 6u) : nil;
    free(near_v); free(far_v); free(mid_v);
    if (!near_b || !far_b || !mid_b) {
        printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneDepthD32F);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneDepthD32F);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    /* All pixels are covered by the near (left) and mid (right) quads, so the color attachment
     * load is genuinely DontCare here. */
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = depth_tex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneDepthD32F);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds_less_write];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];

    /* Near (z=0.2, left half) draws first; far (z=0.8, full) must be rejected by the depth
     * test on the left half; mid (z=0.5, right half) passes over far (0.5 < 0.8). */
    [enc setVertexBuffer:near_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setVertexBuffer:far_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setVertexBuffer:mid_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneDepthD32F, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_DEPTH_D32F, kSceneDepthD32F, elapsed);
}

static int run_scene_stencil_mrt(id<MTLCommandQueue> queue,
                                 id<MTLRenderPipelineState> pso_bg,
                                 id<MTLRenderPipelineState> pso,
                                 id<MTLTexture> rt0_tex,
                                 id<MTLTexture> rt1_tex,
                                 id<MTLTexture> ds_tex,
                                 id<MTLDepthStencilState> ds_bg,
                                 id<MTLDepthStencilState> ds_mask,
                                 id<MTLDepthStencilState> ds_test)
{
    id<MTLDevice> device = queue.device;
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    const float blue[4]  = { 0.0f, 0.0f, 1.0f, 1.0f };
    G2Vertex *bg_v   = make_quad_verts(-1.0f, 1.0f, 0.5f, black, black);
    G2Vertex *mask_v = make_quad_verts(-1.0f, 0.0f, 0.5f, black, black);
    G2Vertex *full_v = make_quad_verts(-1.0f, 1.0f, 0.5f, green, blue);
    id<MTLBuffer> bg_b   = bg_v ? make_vertex_buffer(device, bg_v, 6u) : nil;
    id<MTLBuffer> mask_b = mask_v ? make_vertex_buffer(device, mask_v, 6u) : nil;
    id<MTLBuffer> full_b = full_v ? make_vertex_buffer(device, full_v, 6u) : nil;
    free(bg_v); free(mask_v); free(full_v);
    if (!bg_b || !mask_b || !full_b) {
        printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneStencilMrt);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneStencilMrt);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    /* Both color targets are fully covered by the background quad, so color loads are DontCare.
     * Depth + stencil share the combined MTLPixelFormatDepth32Float_Stencil8 attachment and clear. */
    rpd.colorAttachments[0].texture = rt0_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].texture = rt1_tex;
    rpd.colorAttachments[1].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = ds_tex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;
    rpd.stencilAttachment.texture = ds_tex;
    rpd.stencilAttachment.loadAction = MTLLoadActionClear;
    rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
    rpd.stencilAttachment.clearStencil = 0;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneStencilMrt);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];

    /* Pass 0: full-screen black background into both color targets (no depth/stencil effects). */
    [enc setRenderPipelineState:pso_bg];
    [enc setDepthStencilState:ds_bg];
    [enc setVertexBuffer:bg_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    /* Pass 1: left-half quad writes stencil=1 (Replace) on the combined D32F_S8 attachment. */
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds_mask];
    [enc setStencilReferenceValue:1];
    [enc setVertexBuffer:mask_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    /* Pass 2: full-screen quad passes only where stencil == 1; writes green to RT0, blue to RT1. */
    [enc setDepthStencilState:ds_test];
    [enc setStencilFrontReferenceValue:1 backReferenceValue:1];
    [enc setVertexBuffer:full_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneStencilMrt, &elapsed);
    if (crc != 0) return crc;
    const int rc0 = verify_texture(rt0_tex, PROBE_SCENE_STENCIL_MRT_RT0, "stencil_mrt_rt0", elapsed);
    const int rc1 = verify_texture(rt1_tex, PROBE_SCENE_STENCIL_MRT_RT1, "stencil_mrt_rt1", elapsed);
    if (rc0 == 4 || rc1 == 4) return 4;
    return (rc0 == 0 && rc1 == 0) ? 0 : 1;
}

static int run_scene_failclosed_d16_depth(id<MTLCommandQueue> queue,
                                          id<MTLRenderPipelineState> pso,
                                          id<MTLTexture> rt_tex,
                                          id<MTLTexture> depth_tex,
                                          id<MTLDepthStencilState> ds_state)
{
    id<MTLDevice> device = queue.device;
    const float orange[4] = { 1.0f, 0.25f, 0.75f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.5f, orange, orange);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb) {
        printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneFailClosed);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFailClosed);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    /* Full-screen quad covers every pixel: DontCare color/depth loads. The unsupported
     * MTLPixelFormatDepth16Unorm attachment must fail closed to RADV with identical output. */
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = depth_tex;
    rpd.depthAttachment.loadAction = MTLLoadActionDontCare;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneFailClosed);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds_state];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneFailClosed, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_FAILCLOSED_D16, kSceneFailClosed, elapsed);
}


static id<MTLRenderPipelineState> make_msaa_pipeline(id<MTLDevice> device,
                                                     id<MTLFunction> vs, id<MTLFunction> fs,
                                                     NSUInteger samples, MTLPixelFormat fmt0,
                                                     NSString *label, NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = samples;
    pd.colorAttachments[0].pixelFormat = fmt0;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLRenderPipelineState> make_premul_pipeline(id<MTLDevice> device,
                                                       id<MTLFunction> vs, id<MTLFunction> fs,
                                                       MTLPixelFormat fmt0,
                                                       NSString *label, NSError **err)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = nil;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = fmt0;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLRenderPipelineState> make_stage_in_pipeline(id<MTLDevice> device,
                                                         id<MTLFunction> vs, id<MTLFunction> fs,
                                                         MTLPixelFormat fmt0,
                                                         NSString *label, NSError **err)
{
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3;
    vd.attributes[0].offset = 0u;
    vd.attributes[0].bufferIndex = 0u;
    vd.attributes[1].format = MTLVertexFormatUChar4;
    vd.attributes[1].offset = 12u;
    vd.attributes[1].bufferIndex = 0u;
    vd.layouts[0].stride = sizeof(G2StageInVertex);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1u;

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = label;
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = vd;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = fmt0;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLSamplerState> make_probe_sampler(id<MTLDevice> device)
{
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    return [device newSamplerStateWithDescriptor:sd];
}

static int run_scene_textured_quad(id<MTLCommandQueue> queue,
                                   id<MTLRenderPipelineState> pso,
                                   id<MTLSamplerState> sampler,
                                   id<MTLTexture> src_tex,
                                   id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f,
                                   (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f },
                                   (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f });
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb || !sampler || !src_tex) {
        printf("scene %s: FAIL error=textured_setup\n", kSceneTexturedQuad);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneTexturedQuad);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneTexturedQuad);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc setFragmentTexture:src_tex atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneTexturedQuad, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_TEXTURED_QUAD, kSceneTexturedQuad, elapsed);
}

static int run_scene_msaa4x_resolve(id<MTLCommandQueue> queue,
                                    id<MTLRenderPipelineState> pso_msaa,
                                    id<MTLTexture> msaa_tex,
                                    id<MTLTexture> resolve_tex)
{
    id<MTLDevice> device = queue.device;
    const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    const float red1[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f, red, red1);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb || !msaa_tex || !resolve_tex) {
        printf("scene %s: FAIL error=msaa_setup\n", kSceneMsaaResolve);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMsaaResolve);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = msaa_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    rpd.colorAttachments[0].resolveTexture = resolve_tex;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneMsaaResolve);
        return 4;
    }
    [enc setRenderPipelineState:pso_msaa];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneMsaaResolve, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(resolve_tex, PROBE_SCENE_MSAA4X_RESOLVE, kSceneMsaaResolve, elapsed);
}

static int run_scene_multipass_two_pass(id<MTLCommandQueue> queue,
                                        id<MTLRenderPipelineState> pso_solid,
                                        id<MTLRenderPipelineState> pso_tex,
                                        id<MTLSamplerState> sampler,
                                        id<MTLTexture> offscreen_tex,
                                        id<MTLTexture> final_tex)
{
    id<MTLDevice> device = queue.device;
    /* Pass 1: solid full-screen quad writes (0.25, 0.50, 0.75, 1.0) into offscreen_tex. */
    const float mid[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    G2Vertex *tv1 = make_quad_verts(-1.0f, 1.0f, 0.0f, mid, mid);
    id<MTLBuffer> vb1 = tv1 ? make_vertex_buffer(device, tv1, 6u) : nil;
    free(tv1);
    /* Pass 2: samples offscreen_tex and writes the same pixels into final_tex. */
    G2Vertex *tv2 = make_quad_verts(-1.0f, 1.0f, 0.0f,
                                    (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f },
                                    (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f });
    id<MTLBuffer> vb2 = tv2 ? make_vertex_buffer(device, tv2, 6u) : nil;
    free(tv2);
    if (!vb1 || !vb2 || !sampler || !offscreen_tex || !final_tex) {
        printf("scene %s: FAIL error=multipass_setup\n", kSceneMultipass);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMultipass);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };

    /* Encoder 1 -> offscreen A. */
    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = offscreen_tex;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    if (!enc1) {
        printf("scene %s: FAIL error=no_render_encoder_pass1 gpu_calls=0\n", kSceneMultipass);
        return 4;
    }
    [enc1 setRenderPipelineState:pso_solid];
    [enc1 setViewport:vp];
    [enc1 setScissorRect:sc];
    [enc1 setCullMode:MTLCullModeNone];
    [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc1 setVertexBuffer:vb1 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];

    /* Encoder 2 -> final B, sampling A. */
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = final_tex;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpd2];
    if (!enc2) {
        printf("scene %s: FAIL error=no_render_encoder_pass2 gpu_calls=0\n", kSceneMultipass);
        return 4;
    }
    [enc2 setRenderPipelineState:pso_tex];
    [enc2 setViewport:vp];
    [enc2 setScissorRect:sc];
    [enc2 setCullMode:MTLCullModeNone];
    [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc2 setVertexBuffer:vb2 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc2 setFragmentTexture:offscreen_tex atIndex:0];
    [enc2 setFragmentSamplerState:sampler atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc2 endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneMultipass, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(final_tex, PROBE_SCENE_MULTIPASS, kSceneMultipass, elapsed);
}

/* Wave 8A / W8-N2: full-screen VBO triangle into a linear IOSurface-backed BGRA8 render target.
 * The IOSurface provides a real selector-23 VMID-B color0 mapping (non-zero original VA), so
 * NVMTL_RENDER_SHADOW_DIFF=1 deterministically exercises the shadow-diff[g2] path. */
static int run_scene_iosurface_vbo(id<MTLCommandQueue> queue,
                                   id<MTLRenderPipelineState> pso,
                                   id<MTLTexture> rt_tex,
                                   IOSurfaceRef surf)
{
    id<MTLDevice> device = queue.device;
    id<MTLBuffer> vb = make_vertex_buffer(device, kFullTriVerts, 3u);
    if (!vb || !rt_tex || !surf) {
        printf("scene %s: FAIL error=iosurface_setup\n", kSceneIosurfaceVbo);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneIosurfaceVbo);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneIosurfaceVbo);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneIosurfaceVbo, &elapsed);
    if (crc != 0) return crc;
    return verify_iosurface(surf, PROBE_SCENE_IOSURFACE_VBO, kSceneIosurfaceVbo, elapsed);
}

/* Wave 8A / W8-N2: textured quad with MTLLoadActionLoad into a linear IOSurface-backed BGRA8
 * target. Pre-fills the surface with a deterministic sentinel so shadow-diff LOAD seeding exercises
 * the IOSurface snapshot/readback path, then overwrites every pixel with the sampled source. */
static int run_scene_iosurface_load(id<MTLCommandQueue> queue,
                                    id<MTLRenderPipelineState> pso_textured,
                                    id<MTLSamplerState> sampler,
                                    id<MTLTexture> src_tex,
                                    id<MTLTexture> rt_tex,
                                    IOSurfaceRef surf)
{
    id<MTLDevice> device = queue.device;
    const float quad_c0[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex *sv = make_quad_verts(-1.0f, 1.0f, 0.0f, quad_c0, quad_c0);
    id<MTLBuffer> vb = sv ? make_vertex_buffer(device, sv, 6u) : nil;
    free(sv);
    if (!vb || !sampler || !src_tex || !rt_tex || !surf) {
        printf("scene %s: FAIL error=iosurface_load_setup\n", kSceneIosurfaceLoad);
        return 4;
    }
    if (IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess) {
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(surf);
        const size_t pitch = IOSurfaceGetBytesPerRow(surf);
        const size_t alloc = IOSurfaceGetAllocSize(surf);
        if (base && pitch >= PROBE_ROW_PITCH && alloc >= (size_t)pitch * PROBE_DIM)
            memset(base, 0xAB, (size_t)pitch * PROBE_DIM);
        IOSurfaceUnlock(surf, 0, NULL);
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneIosurfaceLoad);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneIosurfaceLoad);
        return 4;
    }
    [enc setRenderPipelineState:pso_textured];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc setFragmentTexture:src_tex atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneIosurfaceLoad, &elapsed);
    if (crc != 0) return crc;
    return verify_iosurface(surf, PROBE_SCENE_IOSURFACE_LOAD, kSceneIosurfaceLoad, elapsed);
}

/* Wave 11 / W11-NM3: single render pass exercising a mid-pass pipeline switch (opaque ->
 * premultiplied src-over) plus two viewport + scissor state switches (left half, right half).
 * Draw 0 writes exact (0, 128, 191, 255) everywhere; draws 1 and 2 blend (64/255, 0, 0, 0)
 * over the left and right halves respectively, yielding exact (64, 128, 191, 255) everywhere. */
static int run_scene_multi_pipeline_state(id<MTLCommandQueue> queue,
                                          id<MTLRenderPipelineState> pso_opaque,
                                          id<MTLRenderPipelineState> pso_premul,
                                          id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    const G2Vertex base_tri[3] = {
        { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.0f, 128.0f / 255.0f, 191.0f / 255.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
        { {  3.0f, -1.0f, 0.0f, 1.0f }, { 0.0f, 128.0f / 255.0f, 191.0f / 255.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } },
        { { -1.0f,  3.0f, 0.0f, 1.0f }, { 0.0f, 128.0f / 255.0f, 191.0f / 255.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } }
    };
    const G2Vertex premul_tri[3] = {
        { { -1.0f, -1.0f, 0.0f, 1.0f }, { 64.0f / 255.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } },
        { {  3.0f, -1.0f, 0.0f, 1.0f }, { 64.0f / 255.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } },
        { { -1.0f,  3.0f, 0.0f, 1.0f }, { 64.0f / 255.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } }
    };
    id<MTLBuffer> vb_base = make_vertex_buffer(device, base_tri, 3u);
    id<MTLBuffer> vb_premul = make_vertex_buffer(device, premul_tri, 3u);
    if (!vb_base || !vb_premul || !pso_opaque || !pso_premul || !rt_tex) {
        printf("scene %s: FAIL error=multi_pipeline_setup\n", kSceneMultiPipeline);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMultiPipeline);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneMultiPipeline);
        return 4;
    }
    const MTLViewport vp_full  = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc_full = { 0, 0, PROBE_DIM, PROBE_DIM };
    const MTLViewport vp_left  = { 0.0, 0.0, (double)(PROBE_DIM / 2u), (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc_left = { 0, 0, PROBE_DIM / 2u, PROBE_DIM };
    const MTLViewport vp_right = { (double)(PROBE_DIM / 2u), 0.0, (double)(PROBE_DIM / 2u), (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc_right = { PROBE_DIM / 2u, 0, PROBE_DIM / 2u, PROBE_DIM };

    /* Draw 0: opaque full-screen base pass. */
    [enc setRenderPipelineState:pso_opaque];
    [enc setViewport:vp_full];
    [enc setScissorRect:sc_full];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setVertexBuffer:vb_base offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

    /* Draw 1: pipeline switch #1 (premul alpha) + state switch #1 (left viewport/scissor). */
    [enc setRenderPipelineState:pso_premul];
    [enc setViewport:vp_left];
    [enc setScissorRect:sc_left];
    [enc setVertexBuffer:vb_premul offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

    /* Draw 2: state switch #2 (right viewport/scissor) using premul pipeline. */
    [enc setViewport:vp_right];
    [enc setScissorRect:sc_right];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneMultiPipeline, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_MULTI_PIPELINE, kSceneMultiPipeline, elapsed);
}

/* Wave 11 / W11-NM3: interleaved 16-byte MTLVertexDescriptor (float3 pos + uchar4 color)
 * feeding g2_stage_in_vs [[stage_in]] + g2_premul_fs. */
static int run_scene_vertex_descriptor_stage_in(id<MTLCommandQueue> queue,
                                                id<MTLRenderPipelineState> pso_stage_in,
                                                id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    const G2StageInVertex verts[3] = {
        { { -1.0f, -1.0f, 0.0f }, { 64u, 128u, 191u, 255u } },
        { {  3.0f, -1.0f, 0.0f }, { 64u, 128u, 191u, 255u } },
        { { -1.0f,  3.0f, 0.0f }, { 64u, 128u, 191u, 255u } }
    };
    id<MTLBuffer> vb = alloc_shared_buffer(device, (NSUInteger)sizeof(verts));
    if (!vb || !vb.contents || !pso_stage_in || !rt_tex) {
        printf("scene %s: FAIL error=stage_in_setup\n", kSceneVertexDescriptor);
        return 4;
    }
    memcpy(vb.contents, verts, sizeof(verts));

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneVertexDescriptor);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneVertexDescriptor);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setRenderPipelineState:pso_stage_in];
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2StageInVertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneVertexDescriptor, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_VERTEX_DESCRIPTOR, kSceneVertexDescriptor, elapsed);
}

static int run_self_test(void)
{
    int checks = 0, passed = 0;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)PROBE_BUF_BYTES);
    if (!buf) {
        printf("metal_native_render_g2_probe: MODE=self-test gpu_calls=0 state=fail error=nomem\n");
        return 1;
    }
    for (int kind = PROBE_SCENE_VBO_TRIANGLE; kind <= PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA; kind++) {
        for (uint32_t y = 0; y < PROBE_DIM; y++) {
            for (uint32_t x = 0; x < PROBE_DIM; x++) {
                uint8_t want[4];
                expected_pixel(kind, x, y, want);
                memcpy(buf + (size_t)y * PROBE_ROW_PITCH + (size_t)x * PROBE_BPP, want, 4u);
            }
        }
        verify_result vr;
        verify_pixels(kind, buf, &vr);
        checks++;
        if (vr.exact == PROBE_PIXELS && !vr.has_mismatch) passed++;
        /* Single-pixel corruption must be detected on every scene reference. */
        buf[0] ^= 0xFFu;
        verify_pixels(kind, buf, &vr);
        checks++;
        if (vr.exact == PROBE_PIXELS - 1u && vr.has_mismatch) passed++;
    }
    free(buf);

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
        { "native", "probe", "0", "yes", "1", 1 }
    };
    for (size_t i = 0; i < sizeof gate_cases / sizeof gate_cases[0]; i++) {
        checks++;
        if (probe_optin_selected(gate_cases[i].backend, gate_cases[i].allow,
                                 gate_cases[i].kill, gate_cases[i].g2, gate_cases[i].g2e) ==
            gate_cases[i].want) {
            passed++;
        }
    }

    /* Wave 9A W9-NATIVE: AIR -> NIR bridge selector accepts exact "1" only. */
    checks++;
    if (probe_air_nir_selected("1") == 1 && probe_air_nir_selected("0") == 0 &&
        probe_air_nir_selected("yes") == 0 && probe_air_nir_selected(" 1") == 0 &&
        probe_air_nir_selected("10") == 0 && probe_air_nir_selected(NULL) == 0)
        passed++;

    /* Item 297: --timeout-ms strict bounds and bounded semaphore wait (CPU only, no Metal). */
    {
        uint32_t v = 0u;
        const int valid_ok =
            probe_parse_timeout_ms("1", &v) == 1 && v == 1u &&
            probe_parse_timeout_ms("2000", &v) == 1 && v == 2000u &&
            probe_parse_timeout_ms("10000", &v) == 1 && v == 10000u;
        const int invalid_ok =
            probe_parse_timeout_ms("0", &v) == 0 &&
            probe_parse_timeout_ms("10001", &v) == 0 &&
            probe_parse_timeout_ms("-1", &v) == 0 &&
            probe_parse_timeout_ms("+1", &v) == 0 &&
            probe_parse_timeout_ms("1x", &v) == 0 &&
            probe_parse_timeout_ms(" 1", &v) == 0 &&
            probe_parse_timeout_ms("", &v) == 0 &&
            probe_parse_timeout_ms(NULL, &v) == 0 &&
            probe_parse_timeout_ms("999999999999999999999999", &v) == 0;
        checks++;
        if (valid_ok && invalid_ok && PROBE_DEFAULT_WAIT_TIMEOUT_MS == 2000u &&
            PROBE_MAX_WAIT_TIMEOUT_MS == 10000u && PROBE_EXIT_TIMEOUT == 5)
            passed++;

        dispatch_semaphore_t sem_to = dispatch_semaphore_create(0);
        const double t0 = now_ms();
        const int timed_out = (sem_to != NULL) ? probe_wait_semaphore_bounded(sem_to, 1u) : 1;
        const double wait_ms = now_ms() - t0;
        checks++;
        if (sem_to != NULL && timed_out == 0 && wait_ms >= 0.0 && wait_ms < 5000.0) passed++;

        dispatch_semaphore_t sem_ok = dispatch_semaphore_create(0);
        const int signaled = (sem_ok != NULL) ? dispatch_semaphore_signal(sem_ok) : -1;
        checks++;
        if (sem_ok != NULL && signaled == 0 && probe_wait_semaphore_bounded(sem_ok, 100u) == 1)
            passed++;

        dispatch_semaphore_t sem_bad = dispatch_semaphore_create(0);
        checks++;
        if (sem_bad != NULL &&
            probe_wait_semaphore_bounded(sem_bad, 0u) == 0 &&
            probe_wait_semaphore_bounded(sem_bad, PROBE_MAX_WAIT_TIMEOUT_MS + 1u) == 0 &&
            probe_wait_semaphore_bounded(NULL, 1u) == 0)
            passed++;
    }

    /* Wave 14C: --scene / --skip-scene filter metadata and selection semantics. */
    {
        uint32_t sum_checks = 0u, sum_gpu = 0u;
        int all_named = 1;
        for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
            sum_checks += kProbeSceneMeta[i].checks;
            sum_gpu += kProbeSceneMeta[i].gpu_calls;
            if (!probe_scene_meta_find(kProbeSceneMeta[i].name)) all_named = 0;
        }
        checks++;
        if (PROBE_SCENE_META_COUNT == 22u && sum_checks == 23u && sum_gpu == 25u && all_named)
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
        if (probe_scene_filter_add_csv(&f, "vbo_triangle, instanced_draw", 0, err, sizeof err) == 0 &&
            probe_scene_filter_run(&f, kSceneVboTriangle) &&
            probe_scene_filter_run(&f, kSceneInstanced) &&
            !probe_scene_filter_run(&f, kSceneMsaaResolve) &&
            !probe_scene_filter_run(&f, kSceneR8Rg8))
            passed++;

        probe_scene_filter fskip;
        probe_scene_filter_init(&fskip);
        err[0] = '\0';
        const int skip_ok = probe_scene_filter_add_csv(&fskip, "msaa4x_resolve", 1, err, sizeof err) == 0;
        int skip_count = 0;
        if (skip_ok) {
            for (size_t i = 0; i < PROBE_SCENE_META_COUNT; i++) {
                skip_count += probe_scene_filter_run(&fskip, kProbeSceneMeta[i].name);
            }
        }
        checks++;
        if (skip_ok && skip_count == 21 && !probe_scene_filter_run(&fskip, kSceneMsaaResolve))
            passed++;

        /* --scene include + --skip-scene exclude: skip wins over include. */
        err[0] = '\0';
        const int combo_ok = probe_scene_filter_add_csv(&f, "instanced_draw", 1, err, sizeof err) == 0;
        checks++;
        if (combo_ok && probe_scene_filter_run(&f, kSceneVboTriangle) &&
            !probe_scene_filter_run(&f, kSceneInstanced))
            passed++;

        probe_scene_filter fbad;
        probe_scene_filter_init(&fbad);
        err[0] = '\0';
        const int bad_unknown = probe_scene_filter_add_csv(&fbad, "no_such_scene", 0, err, sizeof err) != 0;
        err[0] = '\0';
        const int bad_empty = probe_scene_filter_add_csv(&fbad, "vbo_triangle,", 0, err, sizeof err) != 0;
        err[0] = '\0';
        const int bad_csv_empty = probe_scene_filter_add_csv(&fbad, "", 0, err, sizeof err) != 0;
        checks++;
        if (bad_unknown && bad_empty && bad_csv_empty) passed++;
    }

    /* Shader source contract self-check. */
    NSString *src = kProbeShaderSource;
    const char *required[] = {
        "vertex G2VSOut g2_vbo_vs", "fragment float4 g2_solid_fs",
        "fragment G2FSOut g2_mrt_fs", "fragment float4 g2_textured_fs",
        "texture2d<float> tex [[texture(0)]]", "sampler samp [[sampler(0)]]",
        "tex.sample(samp, in.uv)", "float2 uv;",
        "[[vertex_id]]", "[[stage_in]]",
        "[[buffer(0)]]", "[[color(0)]]", "[[color(1)]]",
        "struct G2StageInVertex", "float3 pos [[attribute(0)]]",
        "uchar4 color [[attribute(1)]]", "g2_stage_in_vs", "g2_premul_fs",
        "g2_instanced_vs", "[[instance_id]]"
    };
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        checks++;
        if ([src rangeOfString:[NSString stringWithUTF8String:required[i]]].location != NSNotFound)
            passed++;
    }

    printf("metal_native_render_g2_probe: MODE=self-test gpu_calls=0 state=%s checks=%d passed=%d\n",
           passed == checks ? "ok" : "fail", checks, passed);
    return passed == checks ? 0 : 1;
}

static int run_validate_source(void)
{
    NSString *src = kProbeShaderSource;
    const char *required[] = {
        "g2_vbo_vs", "g2_solid_fs", "g2_mrt_fs", "g2_textured_fs", "struct G2Vertex",
        "struct G2VSOut", "struct G2FSOut", "[[vertex_id]]", "[[stage_in]]",
        "[[buffer(0)]]", "[[color(0)]]", "[[color(1)]]", "float4 pos",
        "float4 c0", "float4 c1", "texture2d<float>", "sampler", "float2 uv",
        "tex.sample(samp, in.uv)", "struct G2StageInVertex", "g2_stage_in_vs", "g2_premul_fs",
        "uchar4 color [[attribute(1)]]", "g2_instanced_vs", "[[instance_id]]"
    };
    int missing = 0;
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if ([src rangeOfString:[NSString stringWithUTF8String:required[i]]].location == NSNotFound) {
            printf("metal_native_render_g2_probe: MODE=validate-source gpu_calls=0 state=fail missing=%s\n",
                   required[i]);
            missing++;
        }
    }
    if (missing != 0) return 1;
    printf("metal_native_render_g2_probe: MODE=validate-source gpu_calls=0 state=ok shaders=7 tokens=%zu\n",
           sizeof required / sizeof required[0]);
    return 0;
}

/* ---- Wave 14 W14-NM1 scenes ------------------------------------------------------------------------------------ */

static int run_scene_depth_d16_overlap(id<MTLCommandQueue> queue,
                                       id<MTLRenderPipelineState> pso,
                                       id<MTLTexture> rt_tex,
                                       id<MTLTexture> depth_tex,
                                       id<MTLDepthStencilState> ds_less_write)
{
    id<MTLDevice> device = queue.device;
    const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    const float red[4]   = { 1.0f, 0.0f, 0.0f, 1.0f };
    const float blue[4]  = { 0.0f, 0.0f, 1.0f, 1.0f };
    G2Vertex *near_v = make_quad_verts(-1.0f, 0.0f, 0.2f, green, green);
    G2Vertex *far_v  = make_quad_verts(-1.0f, 1.0f, 0.8f, red, red);
    G2Vertex *mid_v  = make_quad_verts(0.0f, 1.0f, 0.5f, blue, blue);
    id<MTLBuffer> near_b = near_v ? make_vertex_buffer(device, near_v, 6u) : nil;
    id<MTLBuffer> far_b  = far_v ? make_vertex_buffer(device, far_v, 6u) : nil;
    id<MTLBuffer> mid_b  = mid_v ? make_vertex_buffer(device, mid_v, 6u) : nil;
    free(near_v); free(far_v); free(mid_v);
    if (!near_b || !far_b || !mid_b) {
        printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneDepthD16);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneDepthD16);
        return 4;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = depth_tex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneDepthD16);
        return 4;
    }
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds_less_write];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:near_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setVertexBuffer:far_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setVertexBuffer:mid_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneDepthD16, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_DEPTH_D16, kSceneDepthD16, elapsed);
}

static int run_scene_indexed_u16_u32_draw(id<MTLCommandQueue> queue,
                                          id<MTLRenderPipelineState> pso,
                                          id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    const float blue[4]  = { 0.0f, 0.0f, 1.0f, 1.0f };
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex gv[5], bv[5];
    for (int i = 0; i < 5; i++) {
        const G2Vertex *src = (i == 0) ? NULL : &kQuadVerts[i - 1];
        const float *col = (i == 0) ? black : green;
        memset(&gv[i], 0, sizeof gv[i]);
        memset(&bv[i], 0, sizeof bv[i]);
        if (src) { memcpy(gv[i].pos, src->pos, sizeof gv[i].pos); memcpy(bv[i].pos, src->pos, sizeof bv[i].pos); }
        memcpy(gv[i].c0, col, sizeof gv[i].c0); memcpy(gv[i].c1, col, sizeof gv[i].c1);
        memcpy(bv[i].c0, blue, sizeof bv[i].c0); memcpy(bv[i].c1, blue, sizeof bv[i].c1);
    }
    id<MTLBuffer> vb_g = alloc_shared_buffer(device, sizeof gv);
    id<MTLBuffer> vb_b = alloc_shared_buffer(device, sizeof bv);
    id<MTLBuffer> ib16 = alloc_shared_buffer(device, 12u);
    id<MTLBuffer> ib32 = alloc_shared_buffer(device, 24u);
    if (!vb_g || !vb_b || !ib16 || !ib32 || !vb_g.contents || !vb_b.contents || !ib16.contents || !ib32.contents) {
        printf("scene %s: FAIL error=buffer_alloc\n", kSceneIndexedU16U32);
        return 4;
    }
    memcpy(vb_g.contents, gv, sizeof gv);
    memcpy(vb_b.contents, bv, sizeof bv);
    const uint16_t idx16[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
    const uint32_t idx32[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
    memcpy(ib16.contents, idx16, sizeof idx16);
    memcpy(ib32.contents, idx32, sizeof idx32);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneIndexedU16U32); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneIndexedU16U32); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    [enc setViewport:vp];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    /* Draw 0: UInt16 IBO + baseVertex 1 on the left half. */
    MTLScissorRect sc_l = { 0, 0, PROBE_DIM / 2u, PROBE_DIM };
    [enc setScissorRect:sc_l];
    [enc setVertexBuffer:vb_g offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                  indexBuffer:ib16 indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
    /* Draw 1: UInt32 IBO + baseVertex 1 on the right half. */
    MTLScissorRect sc_r = { PROBE_DIM / 2u, 0, PROBE_DIM / 2u, PROBE_DIM };
    [enc setScissorRect:sc_r];
    [enc setVertexBuffer:vb_b offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                  indexBuffer:ib32 indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneIndexedU16U32, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_INDEXED_U16_U32, kSceneIndexedU16U32, elapsed);
}

static int run_scene_instanced_draw(id<MTLCommandQueue> queue,
                                    id<MTLRenderPipelineState> pso,
                                    id<MTLTexture> rt_tex)
{
    id<MTLDevice> device = queue.device;
    const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f, white, white);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb) { printf("scene %s: FAIL error=vertex_buffer_alloc\n", kSceneInstanced); return 4; }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneInstanced); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneInstanced); return 4; }
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
           instanceCount:3 baseInstance:0];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneInstanced, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_INSTANCED, kSceneInstanced, elapsed);
}

static int run_scene_srgb_rgba16f(id<MTLCommandQueue> queue,
                                  id<MTLRenderPipelineState> pso_mrt,
                                  id<MTLTexture> srgb_tex,
                                  id<MTLTexture> f16_tex)
{
    id<MTLDevice> device = queue.device;
    const float c0[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    const float c1[4] = { 0.50f, 0.25f, 0.75f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f, c0, c1);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb || !srgb_tex || !f16_tex) { printf("scene %s: FAIL error=setup\n", kSceneSrgbRgba16f); return 4; }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneSrgbRgba16f); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = srgb_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].texture = f16_tex;
    rpd.colorAttachments[1].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneSrgbRgba16f); return 4; }
    [enc setRenderPipelineState:pso_mrt];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneSrgbRgba16f, &elapsed);
    if (crc != 0) return crc;
    uint8_t *bgra = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *f16 = (uint8_t *)calloc(1u, PROBE_BUF_BYTES * 2u);
    if (!bgra || !f16) { free(bgra); free(f16); return 4; }
    [srgb_tex getBytes:bgra bytesPerRow:PROBE_ROW_PITCH
            fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    [f16_tex getBytes:f16 bytesPerRow:PROBE_ROW_PITCH * 2u
           fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    const uint8_t want_bgra[4] = { 225u, 188u, 137u, 255u }; /* sRGB(B=0.75,G=0.50,R=0.25), A */
    const uint8_t want_f16[8]  = { 0x00u, 0x38u, 0x00u, 0x34u, 0x00u, 0x3Au, 0x00u, 0x3Cu }; /* 0.5,0.25,0.75,1.0 */
    uint32_t ex_srgb = 0u, ex_f16 = 0u;
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        const uint8_t *pr = bgra + (size_t)y * PROBE_ROW_PITCH;
        const uint8_t *pf = f16 + (size_t)y * PROBE_ROW_PITCH * 2u;
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            if (memcmp(pr + (size_t)x * 4u, want_bgra, 4u) == 0) ex_srgb++;
            if (memcmp(pf + (size_t)x * 8u, want_f16, 8u) == 0) ex_f16++;
        }
    }
    const int pass = (ex_srgb == PROBE_PIXELS && ex_f16 == PROBE_PIXELS);
    printf("scene %s: %s pixels=%u exact=%u/%u srgb_exact=%u/%u rgba16f_exact=%u/%u elapsed_ms=%.3f gpu_calls=1\n",
           kSceneSrgbRgba16f, pass ? "PASS" : "FAIL", PROBE_PIXELS,
           ex_srgb < ex_f16 ? ex_srgb : ex_f16, PROBE_PIXELS,
           ex_srgb, PROBE_PIXELS, ex_f16, PROBE_PIXELS, elapsed);
    if (!pass) {
        printf("scene %s: first_mismatch srgb_got=%u,%u,%u,%u want=%u,%u,%u,%u f16_got=%02x%02x,%02x%02x,%02x%02x,%02x%02x\n",
               kSceneSrgbRgba16f, bgra[0], bgra[1], bgra[2], bgra[3],
               want_bgra[0], want_bgra[1], want_bgra[2], want_bgra[3],
               f16[1], f16[0], f16[3], f16[2], f16[5], f16[4], f16[7], f16[6]);
    }
    free(bgra); free(f16);
    return pass ? 0 : 1;
}

static int run_scene_r8_rg8_mask_sample(id<MTLCommandQueue> queue,
                                        id<MTLRenderPipelineState> pso_mrt,
                                        id<MTLRenderPipelineState> pso_tex,
                                        id<MTLSamplerState> sampler)
{
    id<MTLDevice> device = queue.device;
    id<MTLBuffer> r8_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rg8_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> out1_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> out2_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLTexture> r8_tex = make_buffer_texture(r8_buf, MTLPixelFormatR8Unorm, PROBE_DIM, PROBE_DIM,
                                                PROBE_ROW_PITCH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> rg8_tex = make_buffer_texture(rg8_buf, MTLPixelFormatRG8Unorm, PROBE_DIM, PROBE_DIM,
                                                 PROBE_ROW_PITCH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> out1 = make_buffer_texture(out1_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> out2 = make_buffer_texture(out2_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    const float c0[4] = { 0.50f, 0.25f, 0.75f, 1.0f };
    const float c1[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f, c0, c1);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!r8_buf || !rg8_buf || !out1_buf || !out2_buf || !r8_tex || !rg8_tex || !out1 || !out2 || !vb || !sampler) {
        printf("scene %s: FAIL error=setup\n", kSceneR8Rg8);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    double elapsed = 0.0;
    /* CB1: render R8 + RG8 MRT masks. */
    id<MTLCommandBuffer> cb1 = [queue commandBuffer];
    if (!cb1) return 4;
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = r8_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].texture = rg8_tex;
    rpd.colorAttachments[1].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb1 renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return 4;
    [enc setRenderPipelineState:pso_mrt];
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    const int crc1 = commit_and_wait(cb1, kSceneR8Rg8, &elapsed);
    if (crc1 != 0) return crc1;
    /* CB2/CB3: sample R8 then RG8 masks through the G2 SRV path into RGBA8. */
    for (int which = 0; which < 2; which++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) return 4;
        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = (which == 0) ? out1 : out2;
        rpd2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        if (!e2) return 4;
        [e2 setRenderPipelineState:pso_tex];
        [e2 setViewport:vp]; [e2 setScissorRect:sc];
        [e2 setCullMode:MTLCullModeNone]; [e2 setFrontFacingWinding:MTLWindingCounterClockwise];
        [e2 setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
        [e2 setFragmentTexture:(which == 0) ? r8_tex : rg8_tex atIndex:0];
        [e2 setFragmentSamplerState:sampler atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        const int crc = commit_and_wait(cb, kSceneR8Rg8, &elapsed);
        if (crc != 0) return crc;
    }
    uint8_t *r8p = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *rg8p = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *o1 = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    uint8_t *o2 = (uint8_t *)calloc(1u, PROBE_BUF_BYTES);
    if (!r8p || !rg8p || !o1 || !o2) { free(r8p); free(rg8p); free(o1); free(o2); return 4; }
    [r8_tex getBytes:r8p bytesPerRow:PROBE_ROW_PITCH fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    [rg8_tex getBytes:rg8p bytesPerRow:PROBE_ROW_PITCH fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    [out1 getBytes:o1 bytesPerRow:PROBE_ROW_PITCH fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    [out2 getBytes:o2 bytesPerRow:PROBE_ROW_PITCH fromRegion:MTLRegionMake2D(0, 0, PROBE_DIM, PROBE_DIM) mipmapLevel:0];
    uint32_t ex[4] = { 0u, 0u, 0u, 0u };
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            if (r8p[(size_t)y * PROBE_ROW_PITCH + x] == 128u) ex[0]++;
            const uint8_t *p2 = rg8p + (size_t)y * PROBE_ROW_PITCH + (size_t)x * 2u;
            if (p2[0] == 64u && p2[1] == 191u) ex[1]++;
            const uint8_t *p3 = o1 + (size_t)y * PROBE_ROW_PITCH + (size_t)x * 4u;
            if (p3[0] == 128u && p3[1] == 0u && p3[2] == 0u && p3[3] == 255u) ex[2]++;
            const uint8_t *p4 = o2 + (size_t)y * PROBE_ROW_PITCH + (size_t)x * 4u;
            if (p4[0] == 64u && p4[1] == 191u && p4[2] == 0u && p4[3] == 255u) ex[3]++;
        }
    }
    const uint32_t min_ex = ex[0] < ex[1] ? (ex[0] < ex[2] ? (ex[0] < ex[3] ? ex[0] : ex[3]) : (ex[2] < ex[3] ? ex[2] : ex[3]))
                                          : (ex[1] < ex[2] ? (ex[1] < ex[3] ? ex[1] : ex[3]) : (ex[2] < ex[3] ? ex[2] : ex[3]));
    const int pass = (ex[0] == PROBE_PIXELS && ex[1] == PROBE_PIXELS &&
                      ex[2] == PROBE_PIXELS && ex[3] == PROBE_PIXELS);
    printf("scene %s: %s pixels=%u exact=%u/%u r8_rt=%u rg8_rt=%u r8_srv=%u rg8_srv=%u elapsed_ms=%.3f gpu_calls=3\n",
           kSceneR8Rg8, pass ? "PASS" : "FAIL", PROBE_PIXELS, min_ex, PROBE_PIXELS,
           ex[0], ex[1], ex[2], ex[3], elapsed);
    if (!pass) {
        printf("scene %s: first_mismatch r8=%u rg8=%u,%u srv_r8=%u,%u,%u,%u srv_rg8=%u,%u,%u,%u\n",
               kSceneR8Rg8, r8p[0], rg8p[0], rg8p[1], o1[0], o1[1], o1[2], o1[3], o2[0], o2[1], o2[2], o2[3]);
    }
    free(r8p); free(rg8p); free(o1); free(o2);
    return pass ? 0 : 1;
}

static int run_scene_multipass_rtt_same_cb(id<MTLCommandQueue> queue,
                                           id<MTLRenderPipelineState> pso_solid_f16,
                                           id<MTLRenderPipelineState> pso_tex,
                                           id<MTLSamplerState> sampler,
                                           id<MTLTexture> f16_tex,
                                           id<MTLTexture> final_tex)
{
    id<MTLDevice> device = queue.device;
    const float mid[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    G2Vertex *tv1 = make_quad_verts(-1.0f, 1.0f, 0.0f, mid, mid);
    id<MTLBuffer> vb1 = tv1 ? make_vertex_buffer(device, tv1, 6u) : nil;
    free(tv1);
    G2Vertex *tv2 = make_quad_verts(-1.0f, 1.0f, 0.0f,
                                    (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f },
                                    (const float[4]){ 0.0f, 0.0f, 0.0f, 1.0f });
    id<MTLBuffer> vb2 = tv2 ? make_vertex_buffer(device, tv2, 6u) : nil;
    free(tv2);
    if (!vb1 || !vb2 || !sampler || !f16_tex || !final_tex) {
        printf("scene %s: FAIL error=multipass_rtt_setup\n", kSceneMultipassRtt);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMultipassRtt); return 4; }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = f16_tex;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    if (!enc1) { printf("scene %s: FAIL error=no_render_encoder_pass1 gpu_calls=0\n", kSceneMultipassRtt); return 4; }
    [enc1 setRenderPipelineState:pso_solid_f16];
    [enc1 setViewport:vp]; [enc1 setScissorRect:sc];
    [enc1 setCullMode:MTLCullModeNone]; [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc1 setVertexBuffer:vb1 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = final_tex;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpd2];
    if (!enc2) { printf("scene %s: FAIL error=no_render_encoder_pass2 gpu_calls=0\n", kSceneMultipassRtt); return 4; }
    [enc2 setRenderPipelineState:pso_tex];
    [enc2 setViewport:vp]; [enc2 setScissorRect:sc];
    [enc2 setCullMode:MTLCullModeNone]; [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc2 setVertexBuffer:vb2 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc2 setFragmentTexture:f16_tex atIndex:0];
    [enc2 setFragmentSamplerState:sampler atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc2 endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneMultipassRtt, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(final_tex, PROBE_SCENE_MULTIPASS_RTT, kSceneMultipassRtt, elapsed);
}

/* Wave 15 W15-NM1: 3-pass same-CommandBuffer RTT chain:
 *   Pass 1: depth-tested D32F + RGBA8 color (offscreen A)
 *   Pass 2: postprocess sampling A -> RGBA16Float (offscreen B)
 *   Pass 3: final composite sampling B -> RGBA8 (final C)
 * Validated natively by the unified multi-pass G2 coordinator (2 inter-pass barriers, 2 RTT edges). */
static int run_scene_multipass_three_pass_chain(id<MTLCommandQueue> queue,
                                                id<MTLRenderPipelineState> pso_solid_depth,
                                                id<MTLRenderPipelineState> pso_tex_f16,
                                                id<MTLRenderPipelineState> pso_tex_rgba,
                                                id<MTLSamplerState> sampler,
                                                id<MTLTexture> offscreen_rgba,
                                                id<MTLTexture> mid_f16,
                                                id<MTLTexture> final_tex,
                                                id<MTLTexture> depth_tex,
                                                id<MTLDepthStencilState> ds_less_write)
{
    id<MTLDevice> device = queue.device;
    const float mid[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex *tv1 = make_quad_verts(-1.0f, 1.0f, 0.5f, mid, mid);
    id<MTLBuffer> vb1 = tv1 ? make_vertex_buffer(device, tv1, 6u) : nil;
    free(tv1);
    G2Vertex *tv2 = make_quad_verts(-1.0f, 1.0f, 0.0f, black, black);
    id<MTLBuffer> vb2 = tv2 ? make_vertex_buffer(device, tv2, 6u) : nil;
    free(tv2);
    G2Vertex *tv3 = make_quad_verts(-1.0f, 1.0f, 0.0f, black, black);
    id<MTLBuffer> vb3 = tv3 ? make_vertex_buffer(device, tv3, 6u) : nil;
    free(tv3);
    if (!vb1 || !vb2 || !vb3 || !sampler || !offscreen_rgba || !mid_f16 || !final_tex ||
        !depth_tex || !ds_less_write) {
        printf("scene %s: FAIL error=multipass3_setup\n", kSceneMultipassThreePass);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneMultipassThreePass);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };

    /* Encoder 1: depth D32F clear 1.0 + solid RGBA8 into offscreen A. */
    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = offscreen_rgba;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd1.depthAttachment.texture = depth_tex;
    rpd1.depthAttachment.loadAction = MTLLoadActionClear;
    rpd1.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd1.depthAttachment.clearDepth = 1.0;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    if (!enc1) {
        printf("scene %s: FAIL error=no_render_encoder_pass1 gpu_calls=0\n", kSceneMultipassThreePass);
        return 4;
    }
    [enc1 setRenderPipelineState:pso_solid_depth];
    [enc1 setDepthStencilState:ds_less_write];
    [enc1 setViewport:vp]; [enc1 setScissorRect:sc];
    [enc1 setCullMode:MTLCullModeNone]; [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc1 setVertexBuffer:vb1 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];

    /* Encoder 2: postprocess sampling offscreen A -> RGBA16Float offscreen B. */
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = mid_f16;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpd2];
    if (!enc2) {
        printf("scene %s: FAIL error=no_render_encoder_pass2 gpu_calls=0\n", kSceneMultipassThreePass);
        return 4;
    }
    [enc2 setRenderPipelineState:pso_tex_f16];
    [enc2 setViewport:vp]; [enc2 setScissorRect:sc];
    [enc2 setCullMode:MTLCullModeNone]; [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc2 setVertexBuffer:vb2 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc2 setFragmentTexture:offscreen_rgba atIndex:0];
    [enc2 setFragmentSamplerState:sampler atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc2 endEncoding];

    /* Encoder 3: final composite sampling offscreen B -> RGBA8 final C. */
    MTLRenderPassDescriptor *rpd3 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd3.colorAttachments[0].texture = final_tex;
    rpd3.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd3.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc3 = [cb renderCommandEncoderWithDescriptor:rpd3];
    if (!enc3) {
        printf("scene %s: FAIL error=no_render_encoder_pass3 gpu_calls=0\n", kSceneMultipassThreePass);
        return 4;
    }
    [enc3 setRenderPipelineState:pso_tex_rgba];
    [enc3 setViewport:vp]; [enc3 setScissorRect:sc];
    [enc3 setCullMode:MTLCullModeNone]; [enc3 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc3 setVertexBuffer:vb3 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc3 setFragmentTexture:mid_f16 atIndex:0];
    [enc3 setFragmentSamplerState:sampler atIndex:0];
    [enc3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc3 endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneMultipassThreePass, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(final_tex, PROBE_SCENE_MULTIPASS_THREE_PASS, kSceneMultipassThreePass, elapsed);
}

/* Wave 15 W15-NM1: fail-closed multi-pass scene. Pass 1 is a valid 1x offscreen pass; pass 2 uses an
 * unsupported 4x MSAA attachment + resolve. The ENTIRE command buffer must fail closed to RADV with
 * zero partial native submission (the resolve target still holds the grounded RADV result). */
static int run_scene_failclosed_multipass_msaa4x(id<MTLCommandQueue> queue,
                                                 id<MTLRenderPipelineState> pso_solid,
                                                 id<MTLRenderPipelineState> pso_msaa4,
                                                 id<MTLTexture> offscreen_tex,
                                                 id<MTLTexture> msaa_tex,
                                                 id<MTLTexture> resolve_tex)
{
    id<MTLDevice> device = queue.device;
    const float mid[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex *tv1 = make_quad_verts(-1.0f, 1.0f, 0.0f, mid, mid);
    id<MTLBuffer> vb1 = tv1 ? make_vertex_buffer(device, tv1, 6u) : nil;
    free(tv1);
    G2Vertex *tv2 = make_quad_verts(-1.0f, 1.0f, 0.0f, red, red);
    id<MTLBuffer> vb2 = tv2 ? make_vertex_buffer(device, tv2, 6u) : nil;
    free(tv2);
    if (!vb1 || !vb2 || !offscreen_tex || !msaa_tex || !resolve_tex) {
        printf("scene %s: FAIL error=multipass_failclosed_setup\n", kSceneFailClosedMultipassMsaa);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFailClosedMultipassMsaa);
        return 4;
    }
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };

    /* Encoder 1: eligible 1x offscreen pass (must NOT be submitted partially). */
    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = offscreen_tex;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    if (!enc1) {
        printf("scene %s: FAIL error=no_render_encoder_pass1 gpu_calls=0\n", kSceneFailClosedMultipassMsaa);
        return 4;
    }
    [enc1 setRenderPipelineState:pso_solid];
    [enc1 setViewport:vp]; [enc1 setScissorRect:sc];
    [enc1 setCullMode:MTLCullModeNone]; [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc1 setVertexBuffer:vb1 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];

    /* Encoder 2: unsupported 4x MSAA resolve pass. */
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = msaa_tex;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    rpd2.colorAttachments[0].resolveTexture = resolve_tex;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpd2];
    if (!enc2) {
        printf("scene %s: FAIL error=no_render_encoder_pass2 gpu_calls=0\n", kSceneFailClosedMultipassMsaa);
        return 4;
    }
    [enc2 setRenderPipelineState:pso_msaa4];
    [enc2 setViewport:vp]; [enc2 setScissorRect:sc];
    [enc2 setCullMode:MTLCullModeNone]; [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc2 setVertexBuffer:vb2 offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc2 endEncoding];

    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneFailClosedMultipassMsaa, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(resolve_tex, PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA,
                          kSceneFailClosedMultipassMsaa, elapsed);
}

static int run_scene_failclosed_depth24s8(id<MTLCommandQueue> queue,
                                          id<MTLRenderPipelineState> pso,
                                          id<MTLTexture> rt_tex,
                                          id<MTLTexture> depth_tex,
                                          id<MTLDepthStencilState> ds_state)
{
    id<MTLDevice> device = queue.device;
    const float orange[4] = { 1.0f, 0.25f, 0.75f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.5f, orange, orange);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb || !depth_tex) { printf("scene %s: FAIL error=setup\n", kSceneFailClosedD24S8); return 4; }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFailClosedD24S8); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = depth_tex;
    rpd.depthAttachment.loadAction = MTLLoadActionDontCare;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.stencilAttachment.texture = depth_tex;
    rpd.stencilAttachment.loadAction = MTLLoadActionDontCare;
    rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneFailClosedD24S8); return 4; }
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds_state];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneFailClosedD24S8, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(rt_tex, PROBE_SCENE_FAILCLOSED_D24S8, kSceneFailClosedD24S8, elapsed);
}

static int run_scene_failclosed_msaa2x(id<MTLCommandQueue> queue,
                                       id<MTLRenderPipelineState> pso_msaa2,
                                       id<MTLTexture> msaa2_tex,
                                       id<MTLTexture> resolve_tex)
{
    id<MTLDevice> device = queue.device;
    const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    G2Vertex *tv = make_quad_verts(-1.0f, 1.0f, 0.0f, red, red);
    id<MTLBuffer> vb = tv ? make_vertex_buffer(device, tv, 6u) : nil;
    free(tv);
    if (!vb || !msaa2_tex || !resolve_tex) {
        printf("scene %s: FAIL error=msaa2_setup\n", kSceneFailClosedMsaa2x);
        return 4;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { printf("scene %s: FAIL error=no_command_buffer gpu_calls=0\n", kSceneFailClosedMsaa2x); return 4; }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = msaa2_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    rpd.colorAttachments[0].resolveTexture = resolve_tex;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { printf("scene %s: FAIL error=no_render_encoder gpu_calls=0\n", kSceneFailClosedMsaa2x); return 4; }
    [enc setRenderPipelineState:pso_msaa2];
    const MTLViewport vp = { 0.0, 0.0, (double)PROBE_DIM, (double)PROBE_DIM, 0.0, 1.0 };
    const MTLScissorRect sc = { 0, 0, PROBE_DIM, PROBE_DIM };
    [enc setViewport:vp]; [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    double elapsed = 0.0;
    const int crc = commit_and_wait(cb, kSceneFailClosedMsaa2x, &elapsed);
    if (crc != 0) return crc;
    return verify_texture(resolve_tex, PROBE_SCENE_FAILCLOSED_MSAA2X, kSceneFailClosedMsaa2x, elapsed);
}

static int live_main(const probe_scene_filter *filter)
{
    printf("metal_native_render_g2_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();

    const double total_t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_render_g2_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");

    NSError *err = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!library) {
        printf("metal_native_render_g2_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLFunction> vs_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kVertexShader]];
    id<MTLFunction> solid_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kSolidShader]];
    id<MTLFunction> mrt_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kMrtShader]];
    id<MTLFunction> tex_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kTexturedShader]];
    id<MTLFunction> stage_in_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kStageInShader]];
    id<MTLFunction> premul_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kPremulShader]];
    id<MTLFunction> inst_fn = [library newFunctionWithName:[NSString stringWithUTF8String:kInstancedShader]];
    if (!vs_fn || !solid_fn || !mrt_fn || !tex_fn || !stage_in_fn || !premul_fn || !inst_fn) {
        printf("metal_native_render_g2_probe: FAIL error=missing_shader_function vs=%d solid=%d mrt=%d tex=%d stage_in=%d premul=%d inst=%d\n",
               vs_fn ? 1 : 0, solid_fn ? 1 : 0, mrt_fn ? 1 : 0, tex_fn ? 1 : 0,
               stage_in_fn ? 1 : 0, premul_fn ? 1 : 0, inst_fn ? 1 : 0);
        return 4;
    }

    id<MTLRenderPipelineState> pso_solid_rgba =
        make_pipeline(device, vs_fn, solid_fn, 0, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                      @"g2_solid_rgba8", &err);
    id<MTLRenderPipelineState> pso_solid_bgra =
        make_pipeline(device, vs_fn, solid_fn, 0, MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid,
                      @"g2_solid_bgra8", &err);
    id<MTLRenderPipelineState> pso_solid_depth =
        make_depth_pipeline(device, vs_fn, solid_fn, MTLPixelFormatRGBA8Unorm,
                            MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, 0, MTLPixelFormatInvalid,
                            @"g2_solid_d32f", &err);
    id<MTLRenderPipelineState> pso_mrt_bg =
        make_depth_pipeline(device, vs_fn, mrt_fn, MTLPixelFormatRGBA8Unorm,
                            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
                            1, MTLPixelFormatRGBA8Unorm, @"g2_mrt_bg_plain", &err);
    id<MTLRenderPipelineState> pso_mrt_depth =
        make_depth_pipeline(device, vs_fn, mrt_fn, MTLPixelFormatRGBA8Unorm,
                            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
                            1, MTLPixelFormatRGBA8Unorm, @"g2_mrt_depth_stencil", &err);
    id<MTLRenderPipelineState> pso_solid_d16 =
        make_depth_pipeline(device, vs_fn, solid_fn, MTLPixelFormatBGRA8Unorm,
                            MTLPixelFormatDepth16Unorm, MTLPixelFormatInvalid,
                            0, MTLPixelFormatInvalid, @"g2_solid_d16", &err);
    id<MTLRenderPipelineState> pso_textured =
        make_pipeline(device, vs_fn, tex_fn, 0, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                      @"g2_textured_rgba8", &err);
    id<MTLRenderPipelineState> pso_textured_bgra =
        make_pipeline(device, vs_fn, tex_fn, 0, MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid,
                      @"g2_textured_bgra8", &err);
    id<MTLRenderPipelineState> pso_msaa4 =
        make_msaa_pipeline(device, vs_fn, solid_fn, 4u, MTLPixelFormatRGBA8Unorm,
                           @"g2_msaa4_rgba8", &err);
    id<MTLRenderPipelineState> pso_premul_rgba =
        make_premul_pipeline(device, vs_fn, premul_fn, MTLPixelFormatRGBA8Unorm,
                             @"g2_premul_rgba8", &err);
    id<MTLRenderPipelineState> pso_stage_in =
        make_stage_in_pipeline(device, stage_in_fn, premul_fn, MTLPixelFormatRGBA8Unorm,
                               @"g2_stage_in_rgba8", &err);
    /* Wave 14 W14-NM1 pipelines. */
    id<MTLRenderPipelineState> pso_solid_d16_overlap =
        make_depth_pipeline(device, vs_fn, solid_fn, MTLPixelFormatRGBA8Unorm,
                            MTLPixelFormatDepth16Unorm, MTLPixelFormatInvalid,
                            0, MTLPixelFormatInvalid, @"g2_solid_d16_overlap", &err);
    id<MTLRenderPipelineState> pso_mrt_srgb_f16 =
        make_pipeline(device, vs_fn, mrt_fn, 1, MTLPixelFormatBGRA8Unorm_sRGB,
                      MTLPixelFormatRGBA16Float, @"g2_mrt_srgb_f16", &err);
    id<MTLRenderPipelineState> pso_mrt_r8_rg8 =
        make_pipeline(device, vs_fn, mrt_fn, 1, MTLPixelFormatR8Unorm,
                      MTLPixelFormatRG8Unorm, @"g2_mrt_r8_rg8", &err);
    id<MTLRenderPipelineState> pso_solid_f16 =
        make_pipeline(device, vs_fn, solid_fn, 0, MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid,
                      @"g2_solid_rgba16f", &err);
    id<MTLRenderPipelineState> pso_instanced =
        make_pipeline(device, inst_fn, solid_fn, 0, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                      @"g2_instanced_rgba8", &err);
    id<MTLRenderPipelineState> pso_solid_d24s8 =
        make_depth_pipeline(device, vs_fn, solid_fn, MTLPixelFormatBGRA8Unorm,
                            MTLPixelFormatDepth24Unorm_Stencil8, MTLPixelFormatDepth24Unorm_Stencil8,
                            0, MTLPixelFormatInvalid, @"g2_solid_d24s8", &err);
    id<MTLRenderPipelineState> pso_msaa2 =
        make_msaa_pipeline(device, vs_fn, solid_fn, 2u, MTLPixelFormatRGBA8Unorm,
                           @"g2_msaa2_rgba8", &err);
    /* Wave 15 W15-NM1 pipeline: textured PS writing an RGBA16Float intermediate RTT. */
    id<MTLRenderPipelineState> pso_textured_f16 =
        make_pipeline(device, vs_fn, tex_fn, 0, MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid,
                      @"g2_textured_rgba16f", &err);
    if (!pso_solid_rgba || !pso_solid_bgra || !pso_solid_depth || !pso_mrt_bg ||
        !pso_mrt_depth || !pso_solid_d16 || !pso_textured || !pso_textured_bgra ||
        !pso_msaa4 || !pso_premul_rgba || !pso_stage_in ||
        !pso_solid_d16_overlap || !pso_mrt_srgb_f16 || !pso_mrt_r8_rg8 || !pso_solid_f16 ||
        !pso_instanced || !pso_solid_d24s8 || !pso_msaa2 || !pso_textured_f16) {
        printf("metal_native_render_g2_probe: FAIL error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_render_g2_probe: FAIL error=no_command_queue\n");
        return 4;
    }

    /* Color targets: buffer-backed linear RGBA8/BGRA8 surfaces (256B-aligned row pitch). */
    id<MTLBuffer> rt_a_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_b_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_c_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_d_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_e_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_f_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_g_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_h_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_i_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_j_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_k_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_l_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> rt_m_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> srgb_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> f16_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES * 2u);
    id<MTLBuffer> mp_f16_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES * 2u);
    id<MTLTexture> rt_a = make_buffer_texture(rt_a_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_b = make_buffer_texture(rt_b_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_c = make_buffer_texture(rt_c_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_d = make_buffer_texture(rt_d_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_e = make_buffer_texture(rt_e_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_f = make_buffer_texture(rt_f_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_g = make_buffer_texture(rt_g_buf, MTLPixelFormatBGRA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_h = make_buffer_texture(rt_h_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_i = make_buffer_texture(rt_i_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_j = make_buffer_texture(rt_j_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_k = make_buffer_texture(rt_k_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_l = make_buffer_texture(rt_l_buf, MTLPixelFormatBGRA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> rt_m = make_buffer_texture(rt_m_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> srgb_tex = make_buffer_texture(srgb_buf, MTLPixelFormatBGRA8Unorm_sRGB, PROBE_DIM, PROBE_DIM,
                                                  PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    id<MTLTexture> f16_tex = make_buffer_texture(f16_buf, MTLPixelFormatRGBA16Float, PROBE_DIM, PROBE_DIM,
                                                 PROBE_ROW_PITCH * 2u, MTLTextureUsageRenderTarget);
    id<MTLTexture> mp_f16_tex = make_buffer_texture(mp_f16_buf, MTLPixelFormatRGBA16Float, PROBE_DIM, PROBE_DIM,
                                                    PROBE_ROW_PITCH * 2u,
                                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> depth_a = make_ds_texture(device, MTLPixelFormatDepth32Float, PROBE_DIM, PROBE_DIM);
    id<MTLTexture> combo_a = make_ds_texture(device, MTLPixelFormatDepth32Float_Stencil8, PROBE_DIM, PROBE_DIM);
    id<MTLTexture> depth16_a = make_ds_texture(device, MTLPixelFormatDepth16Unorm, PROBE_DIM, PROBE_DIM);
    id<MTLTexture> depth16_b = make_ds_texture(device, MTLPixelFormatDepth16Unorm, PROBE_DIM, PROBE_DIM);
    id<MTLTexture> depth24s8_a = make_ds_texture(device, MTLPixelFormatDepth24Unorm_Stencil8, PROBE_DIM, PROBE_DIM);
    /* Wave 7C / P10-3b: source texture for textured_quad / multipass, 4x MSAA + resolve targets. */
    id<MTLBuffer> src_tx_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> mp_a_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    id<MTLBuffer> mp_b_buf = alloc_shared_buffer(device, (NSUInteger)PROBE_BUF_BYTES);
    if (src_tx_buf) {
        uint8_t *sp = (uint8_t *)src_tx_buf.contents;
        if (sp) {
            for (uint32_t y = 0; y < PROBE_DIM; y++)
                for (uint32_t x = 0; x < PROBE_DIM; x++) {
                    uint8_t *p = sp + (size_t)y * PROBE_ROW_PITCH + (size_t)x * PROBE_BPP;
                    p[0] = 64u; p[1] = 128u; p[2] = 191u; p[3] = 255u;
                }
        }
    }
    id<MTLTexture> src_tex = make_buffer_texture(src_tx_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                                 PROBE_ROW_PITCH, MTLTextureUsageShaderRead);
    id<MTLTexture> mp_a = make_buffer_texture(mp_a_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> mp_b = make_buffer_texture(mp_b_buf, MTLPixelFormatRGBA8Unorm, PROBE_DIM, PROBE_DIM,
                                              PROBE_ROW_PITCH, MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:PROBE_DIM
                                                                                  height:PROBE_DIM
                                                                               mipmapped:NO];
    msd.textureType = MTLTextureType2DMultisample;
    msd.sampleCount = 4u;
    msd.usage = MTLTextureUsageRenderTarget;
    msd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> msaa_tex = [device newTextureWithDescriptor:msd];
    MTLTextureDescriptor *msd2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:PROBE_DIM
                                                                                   height:PROBE_DIM
                                                                                mipmapped:NO];
    msd2.textureType = MTLTextureType2DMultisample;
    msd2.sampleCount = 2u;
    msd2.usage = MTLTextureUsageRenderTarget;
    msd2.storageMode = MTLStorageModePrivate;
    id<MTLTexture> msaa2_tex = [device newTextureWithDescriptor:msd2];
    id<MTLSamplerState> probe_sampler = make_probe_sampler(device);
    /* Wave 8A / W8-N2: linear IOSurface-backed BGRA8 render target for shadow-diff[g2]. */
    IOSurfaceRef ios_surf = make_probe_iosurface();
    id<MTLTexture> ios_tex = make_iosurface_texture(device, ios_surf, MTLPixelFormatBGRA8Unorm,
                                                    MTLTextureUsageRenderTarget);
    if (!rt_a_buf || !rt_b_buf || !rt_c_buf || !rt_d_buf || !rt_e_buf || !rt_f_buf || !rt_g_buf ||
        !rt_h_buf || !rt_i_buf || !rt_j_buf || !rt_k_buf || !rt_l_buf || !rt_m_buf ||
        !srgb_buf || !f16_buf || !mp_f16_buf ||
        !rt_a || !rt_b || !rt_c || !rt_d || !rt_e || !rt_f || !rt_g ||
        !rt_h || !rt_i || !rt_j || !rt_k || !rt_l || !rt_m || !srgb_tex || !f16_tex || !mp_f16_tex ||
        !depth_a || !combo_a || !depth16_a || !depth16_b || !depth24s8_a ||
        !src_tx_buf || !mp_a_buf || !mp_b_buf ||
        !src_tex || !mp_a || !mp_b || !msaa_tex || !msaa2_tex || !probe_sampler || !ios_surf || !ios_tex) {
        if (ios_surf) CFRelease(ios_surf);
        printf("metal_native_render_g2_probe: FAIL error=texture_or_buffer_alloc\n");
        return 4;
    }

    id<MTLDepthStencilState> ds_less_write =
        make_ds_state(device, MTLCompareFunctionLess, YES, 0, MTLCompareFunctionAlways,
                      MTLStencilOperationKeep, 0u, 0u, @"g2_ds_less_write");
    id<MTLDepthStencilState> ds_bg =
        make_ds_state(device, MTLCompareFunctionAlways, NO, 0, MTLCompareFunctionAlways,
                      MTLStencilOperationKeep, 0u, 0u, @"g2_ds_bg");
    id<MTLDepthStencilState> ds_stencil_mask =
        make_ds_state(device, MTLCompareFunctionAlways, NO, 1, MTLCompareFunctionAlways,
                      MTLStencilOperationReplace, 0xFFu, 0xFFu, @"g2_ds_stencil_mask");
    id<MTLDepthStencilState> ds_stencil_test =
        make_ds_state(device, MTLCompareFunctionAlways, NO, 1, MTLCompareFunctionEqual,
                      MTLStencilOperationKeep, 0xFFu, 0x00u, @"g2_ds_stencil_test");
    id<MTLDepthStencilState> ds_d16_passthrough =
        make_ds_state(device, MTLCompareFunctionAlways, NO, 0, MTLCompareFunctionAlways,
                      MTLStencilOperationKeep, 0u, 0u, @"g2_ds_d16_passthrough");
    if (!ds_less_write || !ds_bg || !ds_stencil_mask || !ds_stencil_test || !ds_d16_passthrough) {
        printf("metal_native_render_g2_probe: FAIL error=depth_stencil_state_create\n");
        return 4;
    }

    int scenes_run = 0, checks_run = 0, gpu_calls_run = 0, passed = 0, setup_failed = 0;
#define PROBE_RUN_SCENE(scene_name, call_expr)                                     \
    do {                                                                           \
        if (!g_probe_timed_out && probe_scene_filter_run(filter, (scene_name))) {  \
            const probe_scene_meta *m_ = probe_scene_meta_find(scene_name);        \
            scenes_run++;                                                          \
            checks_run += m_ ? (int)m_->checks : 1;                                \
            gpu_calls_run += m_ ? (int)m_->gpu_calls : 1;                          \
            const int rc_ = (call_expr);                                           \
            if (rc_ == 0) passed++;                                                \
            else if (rc_ == 4) setup_failed = 1;                                   \
        }                                                                          \
    } while (0)

    PROBE_RUN_SCENE(kSceneVboTriangle, run_scene_vbo_triangle(queue, pso_solid_rgba, rt_a));
    if (!g_probe_timed_out && probe_scene_filter_run(filter, kSceneIndexedQuad)) {
        const probe_scene_meta *m_ = probe_scene_meta_find(kSceneIndexedQuad);
        scenes_run++;
        checks_run += m_ ? (int)m_->checks : 2;
        gpu_calls_run += m_ ? (int)m_->gpu_calls : 2;
        const int rc2a = run_scene_indexed_quad(queue, pso_solid_rgba, rt_b, 0);
        if (rc2a == 0) passed++; else if (rc2a == 4) setup_failed = 1;
        if (!g_probe_timed_out) {
            const int rc2b = run_scene_indexed_quad(queue, pso_solid_rgba, rt_c, 1);
            if (rc2b == 0) passed++; else if (rc2b == 4) setup_failed = 1;
        }
    }
    PROBE_RUN_SCENE(kSceneDepthD32F, run_scene_depth_d32f(queue, pso_solid_depth, rt_d, depth_a, ds_less_write));
    PROBE_RUN_SCENE(kSceneStencilMrt, run_scene_stencil_mrt(queue, pso_mrt_bg, pso_mrt_depth, rt_e, rt_f, combo_a,
                                                            ds_bg, ds_stencil_mask, ds_stencil_test));
    PROBE_RUN_SCENE(kSceneFailClosed, run_scene_failclosed_d16_depth(queue, pso_solid_d16, rt_g, depth16_a, ds_d16_passthrough));
    PROBE_RUN_SCENE(kSceneTexturedQuad, run_scene_textured_quad(queue, pso_textured, probe_sampler, src_tex, rt_b));
    PROBE_RUN_SCENE(kSceneMsaaResolve, run_scene_msaa4x_resolve(queue, pso_msaa4, msaa_tex, rt_c));
    PROBE_RUN_SCENE(kSceneMultipass, run_scene_multipass_two_pass(queue, pso_solid_rgba, pso_textured, probe_sampler, mp_a, mp_b));
    PROBE_RUN_SCENE(kSceneIosurfaceVbo, run_scene_iosurface_vbo(queue, pso_solid_bgra, ios_tex, ios_surf));
    PROBE_RUN_SCENE(kSceneIosurfaceLoad, run_scene_iosurface_load(queue, pso_textured_bgra, probe_sampler, src_tex,
                                                                  ios_tex, ios_surf));
    PROBE_RUN_SCENE(kSceneMultiPipeline, run_scene_multi_pipeline_state(queue, pso_solid_rgba, pso_premul_rgba, rt_a));
    PROBE_RUN_SCENE(kSceneVertexDescriptor, run_scene_vertex_descriptor_stage_in(queue, pso_stage_in, rt_d));
    /* Wave 14 W14-NM1 scenes. */
    PROBE_RUN_SCENE(kSceneDepthD16, run_scene_depth_d16_overlap(queue, pso_solid_d16_overlap, rt_m, depth16_b, ds_less_write));
    PROBE_RUN_SCENE(kSceneIndexedU16U32, run_scene_indexed_u16_u32_draw(queue, pso_solid_rgba, rt_h));
    PROBE_RUN_SCENE(kSceneInstanced, run_scene_instanced_draw(queue, pso_instanced, rt_i));
    PROBE_RUN_SCENE(kSceneSrgbRgba16f, run_scene_srgb_rgba16f(queue, pso_mrt_srgb_f16, srgb_tex, f16_tex));
    PROBE_RUN_SCENE(kSceneR8Rg8, run_scene_r8_rg8_mask_sample(queue, pso_mrt_r8_rg8, pso_textured, probe_sampler));
    PROBE_RUN_SCENE(kSceneMultipassRtt, run_scene_multipass_rtt_same_cb(queue, pso_solid_f16, pso_textured, probe_sampler,
                                                                        mp_f16_tex, rt_j));
    PROBE_RUN_SCENE(kSceneFailClosedD24S8, run_scene_failclosed_depth24s8(queue, pso_solid_d24s8, rt_l, depth24s8_a,
                                                                          ds_d16_passthrough));
    PROBE_RUN_SCENE(kSceneFailClosedMsaa2x, run_scene_failclosed_msaa2x(queue, pso_msaa2, msaa2_tex, rt_k));
    /* Wave 15 W15-NM1 scenes. */
    PROBE_RUN_SCENE(kSceneMultipassThreePass,
                    run_scene_multipass_three_pass_chain(queue, pso_solid_depth, pso_textured_f16,
                                                         pso_textured, probe_sampler, mp_a, mp_f16_tex,
                                                         rt_j, depth_a, ds_less_write));
    PROBE_RUN_SCENE(kSceneFailClosedMultipassMsaa,
                    run_scene_failclosed_multipass_msaa4x(queue, pso_solid_rgba, pso_msaa4,
                                                          mp_b, msaa_tex, rt_k));
#undef PROBE_RUN_SCENE

    const double total_ms = now_ms() - total_t0;
    CFRelease(ios_surf);
    if (g_probe_timed_out) {
        printf("metal_native_render_g2_probe: FAIL state=timeout timeout_ms=%u elapsed_ms=%.3f "
               "gpu_calls=%d remaining_scenes_skipped=1\n",
               g_probe_timeout_ms, total_ms, gpu_calls_run);
        fflush(stdout);
        return PROBE_EXIT_TIMEOUT;
    }
    const int failed_checks = checks_run - passed;
    printf("summary: scenes=%d checks=%d passed=%d failed=%d pixels_each=%u target=%ux%u "
           "elapsed_ms=%.3f gpu_calls=%d\n",
           scenes_run, checks_run, passed, failed_checks, PROBE_PIXELS, PROBE_DIM, PROBE_DIM,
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
    g_probe_timeout_ms = PROBE_DEFAULT_WAIT_TIMEOUT_MS;
    g_probe_timed_out = 0;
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
            if (strncmp(argv[i], "--scene=", 8) == 0) {
                val = argv[i] + 8;
            } else if (i + 1 < argc) {
                val = argv[++i];
            }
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
        } else if (strcmp(argv[i], "--timeout-ms") == 0 || strncmp(argv[i], "--timeout-ms=", 13) == 0) {
            const char *val = NULL;
            if (strncmp(argv[i], "--timeout-ms=", 13) == 0) {
                val = argv[i] + 13;
            } else if (i + 1 < argc) {
                val = argv[++i];
            }
            uint32_t tms = 0u;
            if (!val || !probe_parse_timeout_ms(val, &tms)) {
                fprintf(stderr, "--timeout-ms must be an integer in 1..%u\n", PROBE_MAX_WAIT_TIMEOUT_MS);
                print_usage(argv[0]);
                return 2;
            }
            g_probe_timeout_ms = tms;
        } else if (strcmp(argv[i], "--skip-scene") == 0 || strncmp(argv[i], "--skip-scene=", 13) == 0) {
            const char *val = NULL;
            if (strncmp(argv[i], "--skip-scene=", 13) == 0) {
                val = argv[i] + 13;
            } else if (i + 1 < argc) {
                val = argv[++i];
            }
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
    if (want_self) {
        return run_self_test();
    }
    if (want_validate) {
        return run_validate_source();
    }
    if (!ack_live) {
        printf("metal_native_render_g2_probe: MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }

    @autoreleasepool {
        return live_main(&filter);
    }
}
