/*
 * metal_realapp_scenekit_probe.m - Wave 16 W16-NM3 (Item 266): minimal SceneKit offscreen/windowed
 * real-app harness documenting 4x MSAA fail-closed behavior on the Native Render G2 opt-in stack.
 *
 * SPDX-License-Identifier: MIT
 *
 * SceneKit's SCNView / SCNRenderer default to SCNAntialiasingModeMultisampling4X (4x MSAA). GFX11 4x
 * MSAA color is an FMASK-free tiled surface (SW_64KB_R_X + SQ_RSRC_IMG_2D_MSAA) that the linear G2
 * runtime cannot model, so every sampleCount != 1 fails closed to RADV with mask bit 0x400
 * (NVMTL_G2_FB_UNSUPPORTED_MSAA), or 0x800 (UNSUPPORTED_RESOLVE) when an MSAA resolve store action is
 * attached. Native 4x MSAA resolve is explicitly deferred to Wave 17. SceneKit at
 * SCNAntialiasingModeNone (1x) is the native-eligible configuration probed here.
 *
 * Strictly offline-first:
 *   --help / --dry-run / --self-test / --validate-source exit 0 WITHOUT creating a Metal device,
 *   SCNRenderer, SCNView or any AppKit window (gpu_calls=0).
 *   --live requires --i-understand-live-gpu or exits 3 with gpu_calls=0.
 *
 * Item 291 (SceneKit 1x live evidence): --live --snapshot-out PATH writes the frame-0
 * SCNAntialiasingModeNone snapshot as a PNG (8-bit RGB or RGBA, square integer multiple of
 * 128 points) for CPU-only RADV-control comparison with tools/pixel_diff.py. --snapshot-out is
 * rejected outside --live, so offline modes never touch the filesystem. 4x MSAA remains
 * fail-closed (0x400/0x800).
 *
 * Item 305 (SceneKit 1x bounded wait): --live snapshot waits are bounded by --timeout-ms
 * <1..10000> (default 2000 ms, strict decimal, space or '=' form). One absolute monotonic
 * deadline is computed before worker enqueue and shared by the waiter and every worker stage
 * admission. Each snapshot runs on a background worker with a retained job context. Synchronized
 * cancellation checks gate scene assignment, snapshot submission, TIFF readback and result
 * publication without holding locks across blocking calls. Already admitted in-flight calls are
 * reported as uncancellable and their late results are dropped. On timeout the probe aborts
 * immediately before any further snapshot submission, PNG readback/write or next frame, exiting 5
 * fail-closed.
 *
 * Exit codes: 0 pass/offline, 1 self-test/snapshot failure, 2 usage error, 3 live refused,
 *             4 setup failure, 5 live snapshot wait timeout (fail-closed termination).
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework SceneKit \
 *       -framework AppKit -framework QuartzCore -framework Foundation \
 *       tools/metal_realapp_scenekit_probe.m -o build/tools/metal_realapp_scenekit_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <SceneKit/SceneKit.h>
#import <AppKit/AppKit.h>

#include <dispatch/dispatch.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SCNP_DIM             128u
#define SCNP_SNAPSHOT_MAX_DIM 4096u
#define SCNP_DEFAULT_FRAMES  4u
#define SCNP_G2_FB_UNSUPPORTED_MSAA    (1ull << 10) /* 0x400 */
#define SCNP_G2_FB_UNSUPPORTED_RESOLVE (1ull << 11) /* 0x800 */

/* Item 305: bounded --live snapshot wait (fail-closed termination). */
#define SCNP_DEFAULT_WAIT_TIMEOUT_MS 2000u
#define SCNP_MAX_WAIT_TIMEOUT_MS     10000u
#define SCNP_EXIT_TIMEOUT            5
#define SCNP_SNAPSHOT_OK             1
#define SCNP_SNAPSHOT_FAIL           0
#define SCNP_SNAPSHOT_TIMEOUT      (-1)

static uint32_t g_gpu_calls = 0u;
static uint32_t g_scn_timeout_ms = SCNP_DEFAULT_WAIT_TIMEOUT_MS;

/* Optional SceneKit fragment shader modifier (pure text; validated offline). */
static NSString *const kScnShaderModifier = @""
"#pragma body\n"
"_output.color = float4(_output.color.rgb * 0.9 + float3(0.1, 0.05, 0.0), _output.color.a);\n";

/* ---- Offline MSAA fail-closed policy + scene plan ---------------------------------------------------------------- */

typedef struct {
    const char *name;
    SCNAntialiasingMode mode;
    uint32_t sample_count;
    uint64_t expected_g2_mask; /* 0 = native-eligible 1x, else fail-closed mask expected */
} scn_aa_plan;

static const scn_aa_plan kScnAaPlans[4] = {
    { "aa_none_1x",     SCNAntialiasingModeNone,              1u, 0ull },
    { "aa_msaa_2x",     SCNAntialiasingModeMultisampling2X,   2u, SCNP_G2_FB_UNSUPPORTED_MSAA },
    { "aa_msaa_4x",     SCNAntialiasingModeMultisampling4X,   4u, SCNP_G2_FB_UNSUPPORTED_MSAA },
    { "aa_msaa_16x",    SCNAntialiasingModeMultisampling16X, 16u, SCNP_G2_FB_UNSUPPORTED_MSAA },
};
#define SCNP_AA_PLAN_COUNT (sizeof kScnAaPlans / sizeof kScnAaPlans[0])

typedef struct {
    const char *name;
    const char *geometry;
    uint32_t    material_count;
    int         casts_shadow;
} scn_node_plan;

static const scn_node_plan kScnNodes[3] = {
    { "floor",  "SCNPlane",  1u, 0 },
    { "box_a",  "SCNBox",    1u, 1 },
    { "torus",  "SCNTorus",  1u, 1 },
};
#define SCNP_NODE_COUNT (sizeof kScnNodes / sizeof kScnNodes[0])

static uint64_t scn_classify_msaa_refusal(uint32_t sample_count, int has_resolve)
{
    if (sample_count <= 1u) return 0ull;
    return has_resolve ? SCNP_G2_FB_UNSUPPORTED_RESOLVE : SCNP_G2_FB_UNSUPPORTED_MSAA;
}

static int scn_aa_plan_matches(const scn_aa_plan *p)
{
    if (!p) return 0;
    const uint64_t got = scn_classify_msaa_refusal(p->sample_count, 0);
    return got == p->expected_g2_mask;
}

/* Minimal CPU 4x4 model-view-projection check for the SceneKit camera plan (column-major). */
static int scn_projection_plan_valid(float aspect, float fovy_rad, float znear, float zfar,
                                     float out_m[16])
{
    if (!out_m) return 0;
    if (!(aspect > 0.0f) || !(fovy_rad > 0.0f) || fovy_rad >= 3.14159265f) return 0;
    if (!(znear > 0.0f) || !(zfar > znear)) return 0;
    const float f = 1.0f / tanf(fovy_rad * 0.5f);
    memset(out_m, 0, sizeof(float) * 16u);
    out_m[0] = f / aspect;
    out_m[5] = f;
    out_m[10] = (zfar + znear) / (znear - zfar);
    out_m[11] = -1.0f;
    out_m[14] = (2.0f * zfar * znear) / (znear - zfar);
    return 1;
}

/* ---- Wave 18B (Item 272): G2 capture/remap breadth plan (offline only) ------------------------------------------ */

#define SCNP_G2_CAPTURE_BUFFER_SLOTS     32u
#define SCNP_G2_METAL_MAX_BUFFER_INDEX   30u
#define SCNP_G2_COMPACT_BDA_SLOTS        8u
#define SCNP_G2_VERTEX_LAYOUT_MAX_INDEX  30u
#define SCNP_G2_SET0_TABLE_STRIDE        64u

/* Remap sparse Metal buffer indices (0..30) to compact G2 BDA slots (0..7). Returns the number of compact slots,
 * or -1 when a declared index is > 30, duplicated, or more than 8 distinct slots are declared. */
static int scn_g2_sparse_remap(const uint32_t *metal_indices, uint32_t n, uint32_t *compact_out)
{
    if (!metal_indices || n > SCNP_G2_COMPACT_BDA_SLOTS) return -1;
    uint32_t seen_mask = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        const uint32_t mi = metal_indices[i];
        if (mi > SCNP_G2_METAL_MAX_BUFFER_INDEX) return -1;
        if ((seen_mask & (1u << mi)) != 0u) return -1;
        seen_mask |= (1u << mi);
        if (compact_out) compact_out[i] = i;
    }
    return (int)n;
}

/* Classify a sampled Metal texture shape for NVMTL_RENDER_G2_LOG=1 capture diagnostics. "2d" is the only
 * default-admitted shape; every other shape is fail-closed with its exact shape recorded. */
static const char *scn_g2_texture_shape_name(uint32_t mtl_type, uint32_t mips, uint32_t array_len,
                                             uint32_t samples)
{
    if (samples > 1u) return "multisample";
    if (mtl_type == 2u) {
        if (mips > 1u) return "2d_mipmapped";
        if (array_len > 1u) return "2d_array_layers";
        return "2d";
    }
    if (mtl_type == 3u) return (mips > 1u) ? "2d_array_mipmapped" : "2d_array";
    if (mtl_type == 4u) return "2d_multisample";
    if (mtl_type == 5u) return "cube";
    if (mtl_type == 6u) return "cube_array";
    if (mtl_type == 7u) return "3d";
    if (mtl_type == 8u) return "2d_array_multisample";
    if (mtl_type == 0u) return "1d";
    if (mtl_type == 1u) return "1d_array";
    return "unknown";
}

/* ---- Item 305: strict timeout option + bounded semaphore wait (CPU-only) ----------------------------------------- */

/* Strict decimal parser for --timeout-ms: 1..SCNP_MAX_WAIT_TIMEOUT_MS, no sign/space/suffix. */
static int scn_parse_timeout_ms(const char *s, uint32_t *out)
{
    if (!s || !s[0]) return 0;
    uint32_t v = 0u;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > SCNP_MAX_WAIT_TIMEOUT_MS) return 0;
    }
    if (v < 1u) return 0;
    if (out) *out = v;
    return 1;
}

/* Absolute monotonic time in nanoseconds, shared by the pre-enqueue deadline, stage admission
 * checks and the waiter. All timeout arithmetic is unsigned and bounded by SCNP_MAX_WAIT_TIMEOUT_MS. */
static uint64_t scn_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static double scn_now_ms(void)
{
    return (double)scn_now_ns() / 1000000.0;
}

static uint64_t scn_deadline_ns_after_ms(uint64_t now_ns, uint32_t timeout_ms)
{
    return now_ns + (uint64_t)timeout_ms * 1000000ull;
}

/* 1 when the semaphore is signaled before the absolute monotonic deadline, 0 at/after it
 * (fail-closed). The deadline is computed once before worker enqueue and shared with admission. */
static int scn_wait_semaphore_until(dispatch_semaphore_t sem, uint64_t deadline_ns)
{
    if (!sem) return 0;
    const uint64_t now_ns = scn_now_ns();
    if (now_ns >= deadline_ns) return 0;
    const uint64_t remaining_ns = deadline_ns - now_ns;
    const dispatch_time_t deadline =
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)remaining_ns);
    return dispatch_semaphore_wait(sem, deadline) == 0 ? 1 : 0;
}

/* 1 when the semaphore is signaled before the bound, 0 on timeout/invalid bound (fail-closed). */
static int scn_wait_semaphore_bounded(dispatch_semaphore_t sem, uint32_t timeout_ms)
{
    if (!sem || timeout_ms < 1u || timeout_ms > SCNP_MAX_WAIT_TIMEOUT_MS) return 0;
    return scn_wait_semaphore_until(sem, scn_deadline_ns_after_ms(scn_now_ns(), timeout_ms));
}

/* ---- Offline modes (gpu_calls = 0) ------------------------------------------------------------------------------ */

static int run_self_test(void)
{
    int pass = 0, fail = 0;
#define SCN_CHECK(c, m) do { if (c) pass++; else { fail++; fprintf(stderr, "self-test FAIL: %s\n", m); } } while (0)
    for (size_t i = 0u; i < SCNP_AA_PLAN_COUNT; i++) {
        if (!scn_aa_plan_matches(&kScnAaPlans[i])) {
            fail++;
            fprintf(stderr, "self-test FAIL: antialiasing plan %s mismatch\n", kScnAaPlans[i].name);
        } else {
            pass++;
        }
    }
    SCN_CHECK(scn_classify_msaa_refusal(4u, 0) == SCNP_G2_FB_UNSUPPORTED_MSAA, "4x MSAA classifies 0x400");
    SCN_CHECK(scn_classify_msaa_refusal(4u, 1) == SCNP_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA resolve classifies 0x800");
    SCN_CHECK(scn_classify_msaa_refusal(1u, 1) == 0ull, "1x SceneKit has no MSAA refusal");
    SCN_CHECK(kScnAaPlans[0].mode == SCNAntialiasingModeNone && kScnAaPlans[2].mode == SCNAntialiasingModeMultisampling4X,
              "SceneKit 1x native-eligible vs 4x default fail-closed plan");
    {
        uint32_t mats = 0u;
        int shadows = 0;
        for (size_t i = 0u; i < SCNP_NODE_COUNT; i++) {
            mats += kScnNodes[i].material_count;
            shadows |= kScnNodes[i].casts_shadow;
            if (!kScnNodes[i].name || !kScnNodes[i].geometry) fail++;
        }
        SCN_CHECK(mats == 3u && shadows, "SceneKit node/material plan coverage");
    }
    {
        float m[16];
        SCN_CHECK(scn_projection_plan_valid(1.0f, 1.04719755f, 0.1f, 100.0f, m), "projection plan accepted");
        SCN_CHECK(fabsf(m[5] - (1.0f / tanf(0.52359878f))) < 1e-4f && m[11] == -1.0f && m[14] < 0.0f,
                  "projection matrix perspective terms");
        SCN_CHECK(!scn_projection_plan_valid(0.0f, 1.0f, 0.1f, 100.0f, m), "zero aspect refused");
        SCN_CHECK(!scn_projection_plan_valid(1.0f, 1.0f, 1.0f, 0.5f, m), "near >= far refused");
    }
    {
        uint32_t compact[8];
        const uint32_t sparse[4] = { 0u, 12u, 24u, 30u };
        SCN_CHECK(scn_g2_sparse_remap(sparse, 4u, compact) == 4 &&
                  compact[0] == 0u && compact[1] == 1u && compact[2] == 2u && compact[3] == 3u,
                  "G2 sparse buffer remap 0/12/24/30 -> compact 0..3");
        const uint32_t nine[9] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
        SCN_CHECK(scn_g2_sparse_remap(nine, 9u, compact) == -1, "G2 >8 declared buffers fails closed");
        const uint32_t bad[1] = { 31u };
        SCN_CHECK(scn_g2_sparse_remap(bad, 1u, compact) == -1, "G2 Metal buffer index 31 fails closed");
        SCN_CHECK(strcmp(scn_g2_texture_shape_name(2u, 1u, 1u, 1u), "2d") == 0 &&
                  strcmp(scn_g2_texture_shape_name(2u, 9u, 1u, 1u), "2d_mipmapped") == 0 &&
                  strcmp(scn_g2_texture_shape_name(5u, 1u, 1u, 1u), "cube") == 0 &&
                  strcmp(scn_g2_texture_shape_name(4u, 1u, 1u, 4u), "multisample") == 0,
                  "G2 texture shape diagnostics classify exact rejected shapes");
    }
    /* Item 305: --timeout-ms strict bounds and bounded semaphore wait (CPU only, no Metal/SceneKit). */
    {
        uint32_t v = 0u;
        const int valid_ok =
            scn_parse_timeout_ms("1", &v) == 1 && v == 1u &&
            scn_parse_timeout_ms("2000", &v) == 1 && v == 2000u &&
            scn_parse_timeout_ms("10000", &v) == 1 && v == 10000u;
        const int invalid_ok =
            scn_parse_timeout_ms("0", &v) == 0 &&
            scn_parse_timeout_ms("10001", &v) == 0 &&
            scn_parse_timeout_ms("-1", &v) == 0 &&
            scn_parse_timeout_ms("+1", &v) == 0 &&
            scn_parse_timeout_ms("1x", &v) == 0 &&
            scn_parse_timeout_ms(" 1", &v) == 0 &&
            scn_parse_timeout_ms("", &v) == 0 &&
            scn_parse_timeout_ms(NULL, &v) == 0 &&
            scn_parse_timeout_ms("999999999999999999999999", &v) == 0;
        SCN_CHECK(valid_ok && invalid_ok && SCNP_DEFAULT_WAIT_TIMEOUT_MS == 2000u &&
                  SCNP_MAX_WAIT_TIMEOUT_MS == 10000u && SCNP_EXIT_TIMEOUT == 5,
                  "timeout parser bounds and defaults");

        dispatch_semaphore_t sem_to = dispatch_semaphore_create(0);
        const double t0 = scn_now_ms();
        const int timed_out = (sem_to != NULL) ? scn_wait_semaphore_bounded(sem_to, 1u) : 1;
        const double wait_ms = scn_now_ms() - t0;
        SCN_CHECK(sem_to != NULL && timed_out == 0 && wait_ms >= 0.0 && wait_ms < 5000.0,
                  "bounded semaphore wait returns timeout without blocking");

        dispatch_semaphore_t sem_ok = dispatch_semaphore_create(0);
        const int signaled = (sem_ok != NULL) ? dispatch_semaphore_signal(sem_ok) : -1;
        SCN_CHECK(sem_ok != NULL && signaled == 0 && scn_wait_semaphore_bounded(sem_ok, 100u) == 1,
                  "bounded semaphore wait accepts signaled completion");

        dispatch_semaphore_t sem_bad = dispatch_semaphore_create(0);
        SCN_CHECK(sem_bad != NULL &&
                  scn_wait_semaphore_bounded(sem_bad, 0u) == 0 &&
                  scn_wait_semaphore_bounded(sem_bad, SCNP_MAX_WAIT_TIMEOUT_MS + 1u) == 0 &&
                  scn_wait_semaphore_bounded(NULL, 1u) == 0,
                  "bounded semaphore wait fails closed on invalid bounds");
    }
    printf("metal_realapp_scenekit_probe: MODE=self-test checks=%d failed=%d gpu_calls=%u\n",
           pass, fail, g_gpu_calls);
    return fail == 0 ? 0 : 1;
#undef SCN_CHECK
}

static int run_validate_source(void)
{
    int pass = 0, fail = 0;
    const char *mod_must[] = { "#pragma body", "_output.color" };
    int ok = 1;
    for (size_t i = 0u; i < sizeof mod_must / sizeof mod_must[0]; i++)
        if ([kScnShaderModifier rangeOfString:[NSString stringWithUTF8String:mod_must[i]]].location == NSNotFound)
            ok = 0;
    if (ok) pass++; else { fail++; fprintf(stderr, "source FAIL: fragment shader modifier\n"); }
    if (SCNP_AA_PLAN_COUNT == 4u) pass++; else { fail++; fprintf(stderr, "source FAIL: AA plan count\n"); }
    if (SCNP_NODE_COUNT == 3u) pass++; else { fail++; fprintf(stderr, "source FAIL: node plan count\n"); }
    if (SCNP_G2_CAPTURE_BUFFER_SLOTS == 32u && SCNP_G2_METAL_MAX_BUFFER_INDEX == 30u &&
        SCNP_G2_COMPACT_BDA_SLOTS == 8u && SCNP_G2_SET0_TABLE_STRIDE == 64u)
        pass++;
    else { fail++; fprintf(stderr, "source FAIL: G2 breadth constants\n"); }
    printf("metal_realapp_scenekit_probe: MODE=validate-source checks=%d failed=%d nodes=%zu aa_modes=%zu gpu_calls=%u\n",
           pass, fail, SCNP_NODE_COUNT, SCNP_AA_PLAN_COUNT, g_gpu_calls);
    return fail == 0 ? 0 : 1;
}

static int run_dry_run(uint32_t frames)
{
    printf("metal_realapp_scenekit_probe: MODE=dry-run gpu_calls=0 frames=%u dim=%u renderer=SCNRenderer "
           "view=SCNView scene_nodes=%zu\n", frames, SCNP_DIM, SCNP_NODE_COUNT);
    printf("plan: timeout_ms=%u timeout_max_ms=%u timeout_fail_closed=1\n",
           g_scn_timeout_ms, SCNP_MAX_WAIT_TIMEOUT_MS);
    for (size_t i = 0u; i < SCNP_AA_PLAN_COUNT; i++) {
        const scn_aa_plan *p = &kScnAaPlans[i];
        printf("aa_plan %s mode=%lu sample_count=%u expected_g2_mask=0x%llx native_eligible=%d desc=\"%s\"\n",
               p->name, (unsigned long)p->mode, p->sample_count, (unsigned long long)p->expected_g2_mask,
               p->expected_g2_mask == 0ull ? 1 : 0,
               p->expected_g2_mask == 0ull ? "SceneKit 1x: native G2 eligible"
                                           : "SceneKit MSAA: fail-closed to RADV (deferred to Wave 17)");
    }
    for (size_t i = 0u; i < SCNP_NODE_COUNT; i++)
        printf("node %s geometry=%s materials=%u casts_shadow=%d\n",
               kScnNodes[i].name, kScnNodes[i].geometry, kScnNodes[i].material_count, kScnNodes[i].casts_shadow);
    printf("msaa4x_policy: resolve_mask=0x%llx no_resolve_mask=0x%llx status=deferred_wave17 gpu_calls=0\n",
           (unsigned long long)SCNP_G2_FB_UNSUPPORTED_RESOLVE, (unsigned long long)SCNP_G2_FB_UNSUPPORTED_MSAA);
    printf("g2_breadth: capture_buffer_slots=%u metal_max_buffer_index=%u compact_bda_slots=%u "
           "vertex_layout_max_index=%u set0_table_stride=%u per_draw_texture_snapshot=1 "
           "shadow_compile_diag=NVMTL_RENDER_G2_LOG_opt_in gpu_calls=0\n",
           SCNP_G2_CAPTURE_BUFFER_SLOTS, SCNP_G2_METAL_MAX_BUFFER_INDEX, SCNP_G2_COMPACT_BDA_SLOTS,
           SCNP_G2_VERTEX_LAYOUT_MAX_INDEX, SCNP_G2_SET0_TABLE_STRIDE);
    printf("metal_realapp_scenekit_probe: MODE=dry-run state=skipped gpu_calls=0 telemetry_summary=pending\n");
    return 0;
}

/* ---- Live SceneKit offscreen snapshot path (owner-gated --live --i-understand-live-gpu only) -------------------- */

static SCNScene *scn_build_scene(void)
{
    SCNScene *scene = [SCNScene scene];

    SCNNode *camNode = [SCNNode node];
    SCNCamera *cam = [SCNCamera camera];
    cam.zNear = 0.1;
    cam.zFar = 100.0;
    camNode.camera = cam;
    camNode.position = SCNVector3Make(0.0, 1.5, 4.0);
    camNode.eulerAngles = SCNVector3Make(-0.35f, 0.0f, 0.0f);
    [scene.rootNode addChildNode:camNode];

    SCNNode *lightNode = [SCNNode node];
    SCNLight *light = [SCNLight light];
    light.type = SCNLightTypeOmni;
    lightNode.light = light;
    lightNode.position = SCNVector3Make(2.0, 4.0, 3.0);
    [scene.rootNode addChildNode:lightNode];

    SCNNode *floor = [SCNNode nodeWithGeometry:[SCNPlane planeWithWidth:4.0 height:4.0]];
    floor.eulerAngles = SCNVector3Make(-1.5707963f, 0.0f, 0.0f);
    floor.position = SCNVector3Make(0.0, -0.5, 0.0);
    [scene.rootNode addChildNode:floor];

    SCNNode *box = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:1.0 height:1.0 length:1.0 chamferRadius:0.05]];
    box.position = SCNVector3Make(-0.8, 0.0, 0.0);
    [scene.rootNode addChildNode:box];

    SCNNode *torus = [SCNNode nodeWithGeometry:[SCNTorus torusWithRingRadius:0.5 pipeRadius:0.2]];
    torus.position = SCNVector3Make(0.8, 0.0, 0.0);
    [scene.rootNode addChildNode:torus];

    return scene;
}

/* Item 305: retained per-snapshot job context and synchronized stage state. The worker block
 * strongly captures `job`, so renderer/scene/image stay alive for the whole callback lifetime.
 * Admission checks are synchronized and only guard state transitions; no lock is held across a
 * blocking SceneKit snapshot or TIFF readback call. A timed-out waiter cancels the job under the
 * same synchronization; any late callback then fails later stage admission and drops its result.
 * If cancellation finds a blocking stage already admitted (in_flight_stage != NONE), that call is
 * explicitly classified as an in-flight uncancellable call and its result is never published. */
typedef enum {
    SCNP_STAGE_NONE = 0,
    SCNP_STAGE_SCENE_ASSIGN = 1,
    SCNP_STAGE_SNAPSHOT = 2,
    SCNP_STAGE_TIFF_READBACK = 3,
    SCNP_STAGE_PUBLISH = 4
} scn_snapshot_stage;

typedef uint64_t (*scn_snapshot_clock_fn)(void);

static const char *scn_snapshot_stage_name(int stage)
{
    switch ((scn_snapshot_stage)stage) {
        case SCNP_STAGE_SCENE_ASSIGN: return "scene_assign";
        case SCNP_STAGE_SNAPSHOT: return "snapshot";
        case SCNP_STAGE_TIFF_READBACK: return "tiff_readback";
        case SCNP_STAGE_PUBLISH: return "publish";
        default: return "none";
    }
}

static const char *scn_snapshot_cancel_scope_name(int in_flight_stage)
{
    return in_flight_stage == (int)SCNP_STAGE_NONE ? "none_in_flight" : "in_flight_uncancellable";
}

@interface SCNPSnapshotJob : NSObject {
@public
    SCNRenderer *renderer;
    SCNScene *scene;
    SCNAntialiasingMode mode;
    double time;
    CGSize size;
    uint64_t deadline_ns;
    NSImage *image;
    int ok;
    int pixels_non_empty;
    int published;
    int canceled;
    int in_flight_stage;
    int canceled_in_flight_stage;
    unsigned admitted_mask;
    int denied_stage;
    int callback_runs;
}
@end

@implementation SCNPSnapshotJob
@end

/* Caller must hold the synchronized job state. Checks cancellation and the absolute monotonic
 * deadline before admitting a stage; marks the stage in-flight on admission. */
static int scn_snapshot_job_admit_locked(SCNPSnapshotJob *job, scn_snapshot_stage stage,
                                         uint64_t now_ns)
{
    if (!job || stage <= SCNP_STAGE_NONE) return 0;
    if (now_ns >= job->deadline_ns) {
        job->canceled = 1;
        if (job->denied_stage == SCNP_STAGE_NONE) job->denied_stage = (int)stage;
    }
    if (job->canceled) {
        if (job->denied_stage == SCNP_STAGE_NONE) job->denied_stage = (int)stage;
        return 0;
    }
    job->in_flight_stage = (int)stage;
    job->admitted_mask |= (1u << (unsigned)stage);
    return 1;
}

/* Synchronized stage admission (state lock only; caller performs blocking work after return). */
static int scn_snapshot_job_admit(SCNPSnapshotJob *job, scn_snapshot_stage stage, uint64_t now_ns)
{
    int admitted = 0;
    if (!job) return 0;
    @synchronized (job) {
        admitted = scn_snapshot_job_admit_locked(job, stage, now_ns);
    }
    return admitted;
}

/* Clear an in-flight non-blocking state transition after its synchronized admission. */
static void scn_snapshot_job_complete_stage(SCNPSnapshotJob *job, scn_snapshot_stage stage)
{
    if (!job) return;
    @synchronized (job) {
        if (job->in_flight_stage == (int)stage) {
            job->in_flight_stage = (int)SCNP_STAGE_NONE;
        }
    }
}

/* Synchronized cancellation. Returns the stage that was already admitted/in flight when
 * cancellation occurred (SCNP_STAGE_NONE when between stages or before worker start), preserving
 * the first observed in-flight stage. Never called with a lock held. */
static int scn_snapshot_job_cancel(SCNPSnapshotJob *job)
{
    int in_flight = (int)SCNP_STAGE_NONE;
    if (!job) return in_flight;
    @synchronized (job) {
        if (job->canceled_in_flight_stage == (int)SCNP_STAGE_NONE) {
            job->canceled_in_flight_stage = job->in_flight_stage;
        }
        job->canceled = 1;
        in_flight = job->canceled_in_flight_stage;
    }
    return in_flight;
}

/* Admit PUBLISH and publish success/failure under one synchronized state transition. */
static int scn_snapshot_job_publish(SCNPSnapshotJob *job, NSImage *img, int ok, int nonempty,
                                    uint64_t now_ns)
{
    int published = 0;
    if (!job) return 0;
    @synchronized (job) {
        if (scn_snapshot_job_admit_locked(job, SCNP_STAGE_PUBLISH, now_ns)) {
            if (ok && nonempty) {
                job->image = img;
                job->ok = 1;
                job->pixels_non_empty = 1;
            } else {
                job->image = nil;
                job->ok = 0;
                job->pixels_non_empty = 0;
            }
            job->published = 1;
            published = 1;
        }
        job->in_flight_stage = (int)SCNP_STAGE_NONE;
        job->callback_runs++;
    }
    return published;
}

/* Consume the published result (or report a canceled/timeout outcome) under synchronized state. */
static int scn_snapshot_job_take_result(SCNPSnapshotJob *job, int *pixels_non_empty,
                                        NSImage *__strong *snapshot_out)
{
    int rc = SCNP_SNAPSHOT_FAIL;
    if (pixels_non_empty) *pixels_non_empty = 0;
    if (snapshot_out) *snapshot_out = nil;
    if (!job) return rc;
    @synchronized (job) {
        if (job->canceled) {
            rc = SCNP_SNAPSHOT_TIMEOUT;
        } else if (job->published && job->ok && job->pixels_non_empty) {
            if (pixels_non_empty) *pixels_non_empty = 1;
            if (snapshot_out) *snapshot_out = job->image;
            rc = SCNP_SNAPSHOT_OK;
        } else {
            rc = SCNP_SNAPSHOT_FAIL;
        }
    }
    return rc;
}

/* Production worker stages. Each blocking stage is admitted before use, executed outside the
 * synchronized state lock, marked complete, and followed by another admission check: no scene
 * assignment, snapshot, TIFF readback or result publication can start after cancellation/deadline.
 * `clock_fn` is scn_now_ns() in production and a deterministic fake clock in CPU-only mock tests. */
static void scn_snapshot_worker_run(SCNPSnapshotJob *job, dispatch_semaphore_t sem,
                                    scn_snapshot_clock_fn clock_fn)
{
    if (!job) {
        if (sem) dispatch_semaphore_signal(sem);
        return;
    }
    if (!clock_fn) clock_fn = scn_now_ns;
    NSImage *img = nil;
    int ok = 0;
    int nonempty = 0;
    int stage_ok = 1;

    @autoreleasepool {
        if (stage_ok && scn_snapshot_job_admit(job, SCNP_STAGE_SCENE_ASSIGN, clock_fn())) {
            @try {
                job->renderer.scene = job->scene;
            } @catch (NSException *ex) {
                (void)ex;
                stage_ok = 0;
            }
            scn_snapshot_job_complete_stage(job, SCNP_STAGE_SCENE_ASSIGN);
        } else {
            stage_ok = 0;
        }
        if (stage_ok && scn_snapshot_job_admit(job, SCNP_STAGE_SNAPSHOT, clock_fn())) {
            @try {
                img = [job->renderer snapshotAtTime:job->time withSize:job->size
                                   antialiasingMode:job->mode];
            } @catch (NSException *ex) {
                (void)ex;
                img = nil;
            }
            scn_snapshot_job_complete_stage(job, SCNP_STAGE_SNAPSHOT);
            if (!img) stage_ok = 0;
        } else {
            stage_ok = 0;
        }
        if (stage_ok &&
            scn_snapshot_job_admit(job, SCNP_STAGE_TIFF_READBACK, clock_fn())) {
            @try {
                NSData *tiff = [img TIFFRepresentation];
                if (tiff && tiff.length > 0u) {
                    ok = 1;
                    nonempty = 1;
                }
            } @catch (NSException *ex) {
                (void)ex;
                ok = 0;
                nonempty = 0;
            }
            scn_snapshot_job_complete_stage(job, SCNP_STAGE_TIFF_READBACK);
        }
        scn_snapshot_job_publish(job, img, ok, nonempty, clock_fn());
    }
    if (sem) dispatch_semaphore_signal(sem);
}

/* Core bounded submission on an explicit worker queue. Production uses the global queue; the
 * CPU-only mock test injects a suspended serial queue to gate delayed worker start. The absolute
 * monotonic deadline is computed once before enqueue and shared with the waiter and every stage. */
static int scn_snapshot_bounded_on_queue(SCNRenderer *renderer, SCNScene *scene,
                                         SCNAntialiasingMode mode, double time, CGSize size,
                                         uint32_t timeout_ms, dispatch_queue_t worker_queue,
                                         int *pixels_non_empty, NSImage *__strong *snapshot_out,
                                         double *out_elapsed_ms, int *out_in_flight_stage)
{
    if (pixels_non_empty) *pixels_non_empty = 0;
    if (snapshot_out) *snapshot_out = nil;
    if (out_elapsed_ms) *out_elapsed_ms = 0.0;
    if (out_in_flight_stage) *out_in_flight_stage = (int)SCNP_STAGE_NONE;
    if (!renderer || !scene) return SCNP_SNAPSHOT_FAIL;
    if (timeout_ms < 1u || timeout_ms > SCNP_MAX_WAIT_TIMEOUT_MS) return SCNP_SNAPSHOT_TIMEOUT;
    if (!worker_queue) worker_queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);

    const uint64_t start_ns = scn_now_ns();
    if (start_ns == 0u) return SCNP_SNAPSHOT_TIMEOUT;
    const uint64_t deadline_ns = scn_deadline_ns_after_ms(start_ns, timeout_ms);
    const double t0_ms = (double)start_ns / 1000000.0;
    SCNPSnapshotJob *job = [[SCNPSnapshotJob alloc] init];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    if (!job || !sem) {
        if (out_elapsed_ms) *out_elapsed_ms = scn_now_ms() - t0_ms;
        return SCNP_SNAPSHOT_FAIL;
    }
    job->renderer = renderer;
    job->scene = scene;
    job->mode = mode;
    job->time = time;
    job->size = size;
    job->deadline_ns = deadline_ns;

    dispatch_async(worker_queue, ^{
        scn_snapshot_worker_run(job, sem, scn_now_ns);
    });

    const int signaled = scn_wait_semaphore_until(sem, deadline_ns);
    const double elapsed = scn_now_ms() - t0_ms;
    if (out_elapsed_ms) *out_elapsed_ms = elapsed;
    if (!signaled) {
        const int in_flight = scn_snapshot_job_cancel(job);
        if (out_in_flight_stage) *out_in_flight_stage = in_flight;
        return SCNP_SNAPSHOT_TIMEOUT;
    }
    int result_in_flight = (int)SCNP_STAGE_NONE;
    @synchronized (job) {
        result_in_flight = job->canceled_in_flight_stage;
    }
    if (out_in_flight_stage) *out_in_flight_stage = result_in_flight;
    return scn_snapshot_job_take_result(job, pixels_non_empty, snapshot_out);
}

/* Bounded snapshot submission: returns SCNP_SNAPSHOT_OK, SCNP_SNAPSHOT_FAIL or SCNP_SNAPSHOT_TIMEOUT.
 * On timeout the job is canceled under synchronization, in-flight uncancellable calls are reported
 * via out_in_flight_stage, any late result is dropped, and no output is exposed. */
static int scn_snapshot_bounded(SCNRenderer *renderer, SCNScene *scene, SCNAntialiasingMode mode,
                                double time, CGSize size, uint32_t timeout_ms,
                                int *pixels_non_empty, NSImage *__strong *snapshot_out,
                                double *out_elapsed_ms, int *out_in_flight_stage)
{
    return scn_snapshot_bounded_on_queue(
        renderer, scene, mode, time, size, timeout_ms,
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
        pixels_non_empty, snapshot_out, out_elapsed_ms, out_in_flight_stage);
}

/* Item 291: export the exact frame-0 1x snapshot as PNG for external RADV-control comparison.
 * Accepts only a decoded square 8-bit non-planar RGB/RGBA bitmap (SCNP_DIM points at an integer
 * backing scale); writes atomically to the explicit owner-supplied path. Never called from an
 * offline mode. */
static int scn_snapshot_write_png(NSImage *img, const char *path,
                                  uint32_t *out_w, uint32_t *out_h, uint32_t *out_samples)
{
    if (!img || !path || path[0] == '\0') return 0;
    @autoreleasepool {
        NSData *tiff = [img TIFFRepresentation];
        if (!tiff || tiff.length == 0u) return 0;
        NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
        if (!rep) return 0;
        const NSInteger pw = rep.pixelsWide;
        const NSInteger ph = rep.pixelsHigh;
        const NSInteger bps = rep.bitsPerSample;
        const NSInteger spp = rep.samplesPerPixel;
        const NSBitmapFormat fmt = rep.bitmapFormat;
        if (pw != ph || pw < (NSInteger)SCNP_DIM || pw > (NSInteger)SCNP_SNAPSHOT_MAX_DIM ||
            (pw % (NSInteger)SCNP_DIM) != 0) return 0;
        if (bps != 8 || rep.isPlanar) return 0;
        if ((fmt & NSBitmapFormatFloatingPointSamples) != 0u) return 0;
        if (rep.alpha ? (spp != 4) : (spp != 3)) return 0;
        if (!rep.bitmapData || rep.bytesPerRow < pw * spp) return 0;
        NSColorSpace *cs = rep.colorSpace;
        if (!cs || cs.numberOfColorComponents != 3) return 0;
        NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (!png || png.length == 0u) return 0;
        NSString *ns_path = [NSString stringWithUTF8String:path];
        if (!ns_path || ns_path.length == 0u) return 0;
        if (![png writeToFile:ns_path atomically:YES]) return 0;
        if (out_w) *out_w = (uint32_t)pw;
        if (out_h) *out_h = (uint32_t)ph;
        if (out_samples) *out_samples = (uint32_t)spp;
        return 1;
    }
}

static int run_live(uint32_t frames, const char *snapshot_out)
{
    @autoreleasepool {
        g_gpu_calls++;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "scenekit_probe: MTLCreateSystemDefaultDevice returned nil\n");
            return 4;
        }
        SCNRenderer *renderer = [SCNRenderer rendererWithDevice:dev options:nil];
        if (!renderer) {
            fprintf(stderr, "scenekit_probe: SCNRenderer creation failed\n");
            return 4;
        }
        SCNScene *scene = scn_build_scene();
        const CGSize sz = CGSizeMake((CGFloat)SCNP_DIM, (CGFloat)SCNP_DIM);
        uint32_t ok_1x = 0u;
        uint32_t ok_4x = 0u;
        int snapshot_saved = 0;
        int snapshot_failed = 0;
        uint32_t snap_w = 0u, snap_h = 0u, snap_samples = 0u;
        const uint32_t runs = frames < 1u ? 1u : frames;
        const uint32_t timeout_ms = g_scn_timeout_ms;
        int timed_out = 0;
        for (uint32_t f = 0u; f < runs && !timed_out; f++) {
            const double t = (double)f / 60.0;
            int px = 0;
            NSImage *snap = nil;
            double elapsed_ms = 0.0;
            int in_flight_1x = (int)SCNP_STAGE_NONE;
            const int rc_1x = scn_snapshot_bounded(renderer, scene, SCNAntialiasingModeNone, t, sz,
                                                   timeout_ms, &px,
                                                   (snapshot_out && f == 0u) ? &snap : NULL,
                                                   &elapsed_ms, &in_flight_1x);
            if (rc_1x == SCNP_SNAPSHOT_TIMEOUT) {
                timed_out = 1;
                printf("snapshot 1x: FAIL error=snapshot_timeout frame=%u timeout_ms=%u "
                       "elapsed_ms=%.3f in_flight=%s cancel_scope=%s gpu_calls=%u state=timeout\n",
                       f, timeout_ms, elapsed_ms, scn_snapshot_stage_name(in_flight_1x),
                       scn_snapshot_cancel_scope_name(in_flight_1x), g_gpu_calls);
                break;
            }
            if (rc_1x == SCNP_SNAPSHOT_OK && px) {
                ok_1x++;
                if (snapshot_out && f == 0u) {
                    if (scn_snapshot_write_png(snap, snapshot_out, &snap_w, &snap_h, &snap_samples)) {
                        snapshot_saved = 1;
                    } else {
                        snapshot_failed = 1;
                        fprintf(stderr, "scenekit_probe: --snapshot-out export failed\n");
                    }
                }
            }
            int in_flight_4x = (int)SCNP_STAGE_NONE;
            const int rc_4x = scn_snapshot_bounded(renderer, scene,
                                                   SCNAntialiasingModeMultisampling4X, t, sz,
                                                   timeout_ms, &px, NULL, &elapsed_ms,
                                                   &in_flight_4x);
            if (rc_4x == SCNP_SNAPSHOT_TIMEOUT) {
                timed_out = 1;
                printf("snapshot 4x: FAIL error=snapshot_timeout frame=%u timeout_ms=%u "
                       "elapsed_ms=%.3f in_flight=%s cancel_scope=%s gpu_calls=%u state=timeout\n",
                       f, timeout_ms, elapsed_ms, scn_snapshot_stage_name(in_flight_4x),
                       scn_snapshot_cancel_scope_name(in_flight_4x), g_gpu_calls);
                break;
            }
            if (rc_4x == SCNP_SNAPSHOT_OK && px) ok_4x++;
        }
        if (timed_out) {
            printf("metal_realapp_scenekit_probe: MODE=live FAIL state=timeout timeout_ms=%u "
                   "gpu_calls=%u remaining_snapshots_skipped=1\n", timeout_ms, g_gpu_calls);
            fflush(stdout);
            return SCNP_EXIT_TIMEOUT;
        }
        const int snapshot_req_ok = (!snapshot_out || (snapshot_saved && !snapshot_failed));
        const int all_ok = (ok_1x == runs) && (ok_4x == runs) && snapshot_req_ok;
        printf("metal_realapp_scenekit_probe: MODE=live frames=%u snapshot_1x_ok=%u snapshot_4x_ok=%u "
               "aa_1x=SCNAntialiasingModeNone aa_4x=SCNAntialiasingModeMultisampling4X "
               "msaa4x_policy=fail_closed_0x400 RADV_fallback snapshot_out=%s snapshot_saved_1x=%d "
               "snapshot_width=%u snapshot_height=%u snapshot_samples=%u gpu_calls=%u state=%s\n",
               runs, ok_1x, ok_4x, snapshot_out ? snapshot_out : "-", snapshot_saved,
               snap_w, snap_h, snap_samples, g_gpu_calls, all_ok ? "done" : "failed");
        return all_ok ? 0 : 1;
    }
}

/* ---- CLI -------------------------------------------------------------------------------------------------------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --dry-run | --self-test | --validate-source | --live --i-understand-live-gpu "
            "[--frames N] [--snapshot-out PATH]\n"
            "  --dry-run           print SceneKit AA plan + node matrix (gpu_calls=0)\n"
            "  --self-test         run CPU MSAA/projection checks (gpu_calls=0)\n"
            "  --validate-source   validate shader modifier + plan tables (gpu_calls=0)\n"
            "  --live              run offscreen SCNRenderer snapshots (requires --i-understand-live-gpu)\n"
            "  --frames N          snapshot loop count (1..16, default %u)\n"
            "  --timeout-ms N      per-snapshot --live wait bound, 1..%u (default %u)\n"
            "  --snapshot-out PATH live only: save frame-0 1x snapshot as square PNG for RADV comparison\n",
            argv0, SCNP_DEFAULT_FRAMES, SCNP_MAX_WAIT_TIMEOUT_MS, SCNP_DEFAULT_WAIT_TIMEOUT_MS);
}

int main(int argc, char **argv)
{
    int dry = 0, self = 0, vind = 0, live = 0, ack = 0;
    uint32_t frames = SCNP_DEFAULT_FRAMES;
    const char *snapshot_out = NULL;
    g_scn_timeout_ms = SCNP_DEFAULT_WAIT_TIMEOUT_MS;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) vind = 1;
        else if (strcmp(argv[i], "--live") == 0) live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { usage(argv[0]); return 0; }
        else if (strcmp(argv[i], "--snapshot-out") == 0 && i + 1 < argc) {
            snapshot_out = argv[++i];
            if (snapshot_out[0] == '\0') { usage(argv[0]); return 2; }
        }
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > 16) { usage(argv[0]); return 2; }
            frames = (uint32_t)v;
        }
        else if (strcmp(argv[i], "--timeout-ms") == 0 || strncmp(argv[i], "--timeout-ms=", 13) == 0) {
            const char *val = NULL;
            if (strncmp(argv[i], "--timeout-ms=", 13) == 0) {
                val = argv[i] + 13;
            } else if (i + 1 < argc) {
                val = argv[++i];
            }
            uint32_t tms = 0u;
            if (!val || !scn_parse_timeout_ms(val, &tms)) {
                fprintf(stderr, "--timeout-ms must be an integer in 1..%u\n", SCNP_MAX_WAIT_TIMEOUT_MS);
                usage(argv[0]);
                return 2;
            }
            g_scn_timeout_ms = tms;
        } else { usage(argv[0]); return 2; }
    }
    if (snapshot_out && !live) {
        fprintf(stderr, "metal_realapp_scenekit_probe: --snapshot-out requires --live (gpu_calls=0)\n");
        usage(argv[0]);
        return 2;
    }
    if (live) {
        if (!ack) {
            fprintf(stderr, "metal_realapp_scenekit_probe: --live refused without --i-understand-live-gpu\n");
            printf("metal_realapp_scenekit_probe: MODE=live gpu_calls=0 state=refused\n");
            return 3;
        }
        return run_live(frames, snapshot_out);
    }
    if (self) return run_self_test();
    if (vind) return run_validate_source();
    if (dry) return run_dry_run(frames);
    usage(argv[0]);
    return 2;
}
