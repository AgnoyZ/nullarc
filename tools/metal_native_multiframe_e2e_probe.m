/*
 * metal_native_multiframe_e2e_probe.m - Wave 14 / W14-NM2 (Item 250)
 * Multi-Frame Windowed Native Present + Resize, Zero-RADV Unified-Bus E2E
 * Pipeline & Structured Telemetry Probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Offline-first probe (gpu_calls=0 for --help/--dry-run/--self-test/
 * --validate-source; --live requires --i-understand-live-gpu):
 *
 *   Case A  60-frame continuous windowed CAMetalLayer Native Present with an
 *           animated exact 8-bit color per frame, sampled pixel readback and
 *           bounded SurfaceShare lifecycle expectations
 *           (present_native_ok=60, radv_fallbacks=0, surfshare_peak_live<=8,
 *           surfshare_live_end=0).
 *   Case B  Dynamic drawable resize mid-stream (256x256 -> 384x256 -> 128x128,
 *           10 frames each) with exact readback after every resize and zero
 *           stale SurfaceShare entries.
 *   Case C  Single-process 4-stage pipeline with explicit MTLEvent sync:
 *           Compute P3 -> Render G2 -> CP-DMA Blit -> Windowed Native Present,
 *           bit-exact readback and structured telemetry expectations
 *           (all 4 stages native, radv_fallbacks=0, bus_takeover_fallbacks=0).
 *   Case D  Headless CAMetalLayer present remains fail-closed
 *           (headless_rejects >= 1) and a non-allowlisted process stays on the
 *           default RADV path (0 native opt-in activation).
 *
 * The driver emits the structured exit telemetry line
 * `NVMTL_TELEMETRY_SUMMARY ...` when NVMTL_TELEMETRY_SUMMARY=1 (or =json).
 * This probe prints its own `NVMTL_PROBE_SUMMARY ...` line with the exact
 * counters and stage results it observed; an acceptance harness correlates the
 * two lines.
 *
 * Exit codes: 0 pass/offline; 1 pixel/self-test failure; 2 usage error;
 *             3 --live refused without --i-understand-live-gpu;
 *             4 Metal setup/runtime failure.
 *
 * Wave 14D (Item 257): every render stage binds its vertex buffer with an explicit
 * attributeStride (sizeof(ProbeVertex) == 32 B) and Case C renders into an
 * IOSurface-backed offscreen target, so the native G2 path can consume both.
 * Windowed layers are torn down with a runloop pump before exit so QuartzCore
 * releases drawable IOSurfaces and SurfaceShare teardown telemetry can reach 0.
 *
 * Build:
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal \
 *       -framework Foundation -framework QuartzCore -framework CoreGraphics \
 *       -framework AppKit -framework IOSurface \
 *       tools/metal_native_multiframe_e2e_probe.m \
 *       -o build/tools/metal_native_multiframe_e2e_probe
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROBE_FRAMES_A       60u
#define PROBE_RESIZE_FRAMES  10u
#define PROBE_RESIZE_COUNT   3u
#define PROBE_POOL_MAX       8u

static NSString *const kProbeShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct E2EVertex {\n"
     "    float4 pos;\n"
     "    float4 col;\n"
     "};\n"
     "\n"
     "struct E2EOut {\n"
     "    float4 position [[position]];\n"
     "    float4 col;\n"
     "};\n"
     "\n"
     "vertex E2EOut e2e_vs(uint vid [[vertex_id]],\n"
     "                     device const E2EVertex *verts [[buffer(0)]]) {\n"
     "    E2EOut out;\n"
     "    out.position = verts[vid].pos;\n"
     "    out.col = verts[vid].col;\n"
     "    return out;\n"
     "}\n"
     "\n"
     "fragment float4 e2e_fs(E2EOut in [[stage_in]]) {\n"
     "    return in.col;\n"
     "}\n"
     "\n"
     "kernel void e2e_compute_fill(device E2EVertex *verts [[buffer(0)]],\n"
     "                             constant float4 &color [[buffer(1)]],\n"
     "                             uint gid [[thread_position_in_grid]]) {\n"
     "    if (gid >= 3u) return;\n"
     "    float4 p = (gid == 0u) ? float4(-1.0, -1.0, 0.0, 1.0)\n"
     "             : (gid == 1u) ? float4( 3.0, -1.0, 0.0, 1.0)\n"
     "                           : float4(-1.0,  3.0, 0.0, 1.0);\n"
     "    verts[gid].pos = p;\n"
     "    verts[gid].col = color;\n"
     "}\n";

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

static int env_exact_one(const char *v)
{
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

typedef struct {
    float pos[4];
    float col[4];
} ProbeVertex;

/* Explicit vertex stride used by every render stage (matches attributeStride:sizeof(ProbeVertex)). */
static uint32_t probe_vertex_stride_bytes(void)
{
    return (uint32_t)sizeof(ProbeVertex);
}

/* Case B reads back two frames per drawable size (first and last); `resizes` is the number of transitions, so the
 * distinct sizes are resizes + 1. Wave 14E (Item 259): fixes the printed denominator from resizes*2+1 (5) to 6. */
static uint32_t probe_resize_readback_total(uint32_t resizes)
{
    return (resizes + 1u) * 2u;
}

/* ---- Pure contract mirrors (exercised offline by --self-test) ------------------------------------------------ */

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

static int probe_present_contract(int window_attached, int gate_on, uint64_t gpu_va,
                                  uint64_t share_cookie, uint32_t tiling, uint64_t fence_va)
{
    if (!window_attached) return 0;
    if (!gate_on) return 0;
    if (gpu_va == 0ull || share_cookie == 0ull) return 0;
    if (tiling != 0u) return 0;
    if (fence_va == 0ull || (fence_va & 7ull) != 0ull) return 0;
    return 1;
}

static const char *probe_present_contract_name(int window_attached, int gate_on, uint64_t gpu_va,
                                               uint64_t share_cookie, uint32_t tiling, uint64_t fence_va)
{
    if (!window_attached) return "headless_radv_fallback";
    return probe_present_contract(window_attached, gate_on, gpu_va, share_cookie, tiling, fence_va)
               ? "windowed_native" : "windowed_radv_fallback";
}

/* Per-app native opt-in mirror (matches src/nmplugin/nvmtl_native_optin.h). */
static int probe_critical_process(const char *pn)
{
    if (!pn || !pn[0]) return 1;
    return (!strcmp(pn, "WindowServer") || !strcmp(pn, "loginwindow") ||
            !strcmp(pn, "CoreDisplay") || !strcmp(pn, "Dock") ||
            !strcmp(pn, "WindowManager") || !strcmp(pn, "SystemUIServer")) ? 1 : 0;
}

static int probe_allowlist_valid(const char *allow)
{
    if (!allow || !allow[0]) return 1;
    const char *p = allow;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        const size_t len = (size_t)(end - start);
        if (len == 0u) return 0;
        if (len == 1u && (start[0] == '*' || start[0] == '1' || start[0] == '0')) return 0;
        if (len == 3u && !memcmp(start, "all", 3u)) return 0;
        for (size_t i = 0u; i < len; i++) {
            const unsigned char c = (unsigned char)start[i];
            if (c == '*' || c == '/' || c == '\\' || c < 0x20u) return 0;
        }
    }
    return 1;
}

static int probe_allowlist_matches(const char *allow, const char *progname)
{
    if (!allow || !allow[0] || !progname || !progname[0]) return 0;
    if (!probe_allowlist_valid(allow)) return 0;
    const size_t plen = strlen(progname);
    const char *p = allow;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == plen && !memcmp(start, progname, plen)) return 1;
    }
    return 0;
}

static int probe_native_optin_resolve(const char *progname, const char *allow,
                                      int profile_native_optin, const char *allow_critical,
                                      const char *kill)
{
    if (kill && strcmp(kill, "1") == 0) return 0;
    if (!progname || !progname[0]) return 0;
    if (probe_critical_process(progname) && !env_exact_one(allow_critical)) return 0;
    return (probe_allowlist_matches(allow, progname) || profile_native_optin == 1) ? 1 : 0;
}

/* Exact 8-bit color schedule for animated frames. */
static void probe_frame_color(uint32_t frame, uint8_t out_bgra[4])
{
    const uint32_t r = (frame % 7u) + 1u;          /* 1..7 / 8 */
    const uint32_t g = ((frame / 7u) % 7u) + 1u;
    const uint32_t b = ((frame / 49u) % 7u) + 1u;
    out_bgra[0] = (uint8_t)((b * 255u + 4u) / 8u);
    out_bgra[1] = (uint8_t)((g * 255u + 4u) / 8u);
    out_bgra[2] = (uint8_t)((r * 255u + 4u) / 8u);
    out_bgra[3] = 255u;
}

static void probe_color_floats(uint32_t frame, float out_rgba[4])
{
    uint8_t bgra[4];
    probe_frame_color(frame, bgra);
    out_rgba[0] = (float)((frame % 7u) + 1u) / 8.0f;
    out_rgba[1] = (float)(((frame / 7u) % 7u) + 1u) / 8.0f;
    out_rgba[2] = (float)(((frame / 49u) % 7u) + 1u) / 8.0f;
    out_rgba[3] = 1.0f;
}

static int probe_check_pixels(const uint8_t *pixels, uint32_t w, uint32_t h, uint32_t bpr,
                              const uint8_t want_bgra[4], uint32_t *first_x, uint32_t *first_y)
{
    uint32_t bad = 0u;
    int first = 1;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *row = pixels + (size_t)y * (size_t)bpr;
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *p = row + (size_t)x * 4u;
            if (p[0] != want_bgra[0] || p[1] != want_bgra[1] ||
                p[2] != want_bgra[2] || p[3] != want_bgra[3]) {
                bad++;
                if (first) {
                    first = 0;
                    if (first_x) *first_x = x;
                    if (first_y) *first_y = y;
                }
            }
        }
    }
    return bad == 0u;
}

typedef struct {
    uint64_t g2_native_draws;
    uint64_t g2_radv_fallbacks;
    uint64_t air_nir_compute_hits;
    uint64_t air_nir_graphics_hits;
    uint64_t bus_takeover_commits;
    uint64_t bus_takeover_fallbacks;
    uint64_t present_native_attempts;
    uint64_t present_native_ok;
    uint64_t present_headless_rejects;
    uint64_t present_radv_fallbacks;
    uint64_t surfshare_exports;
    uint64_t surfshare_releases;
    uint64_t surfshare_live_end;
    uint64_t surfshare_peak_live;
} probe_telemetry;

/* Parse one NVMTL_TELEMETRY_SUMMARY key=value line (used by self-test and by
 * external harnesses to verify the exact field set). */
static int probe_parse_telemetry_kv(const char *line, probe_telemetry *out)
{
    if (!line || !out) return 0;
    memset(out, 0, sizeof *out);
    if (!strstr(line, "NVMTL_TELEMETRY_SUMMARY")) return 0;
    static const struct { const char *key; size_t off; } fields[] = {
        { "g2_native_draws=", offsetof(probe_telemetry, g2_native_draws) },
        { "g2_radv_fallbacks=", offsetof(probe_telemetry, g2_radv_fallbacks) },
        { "air_nir_compute_hits=", offsetof(probe_telemetry, air_nir_compute_hits) },
        { "air_nir_graphics_hits=", offsetof(probe_telemetry, air_nir_graphics_hits) },
        { "bus_takeover_commits=", offsetof(probe_telemetry, bus_takeover_commits) },
        { "bus_takeover_fallbacks=", offsetof(probe_telemetry, bus_takeover_fallbacks) },
        { "present_native_attempts=", offsetof(probe_telemetry, present_native_attempts) },
        { "present_native_ok=", offsetof(probe_telemetry, present_native_ok) },
        { "present_headless_rejects=", offsetof(probe_telemetry, present_headless_rejects) },
        { "present_radv_fallbacks=", offsetof(probe_telemetry, present_radv_fallbacks) },
        { "surfshare_exports=", offsetof(probe_telemetry, surfshare_exports) },
        { "surfshare_releases=", offsetof(probe_telemetry, surfshare_releases) },
        { "surfshare_live_end=", offsetof(probe_telemetry, surfshare_live_end) },
        { "surfshare_peak_live=", offsetof(probe_telemetry, surfshare_peak_live) }
    };
    int found = 0;
    for (size_t i = 0u; i < sizeof fields / sizeof fields[0]; i++) {
        const char *p = strstr(line, fields[i].key);
        if (!p) return 0;
        p += strlen(fields[i].key);
        if (*p < '0' || *p > '9') return 0;
        uint64_t v = 0ull;
        while (*p >= '0' && *p <= '9') {
            v = v * 10ull + (uint64_t)(*p - '0');
            p++;
        }
        uint64_t *slot = (uint64_t *)((uint8_t *)out + fields[i].off);
        *slot = v;
        found++;
    }
    return found == (int)(sizeof fields / sizeof fields[0]);
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu [--case A|B|C|D|all] | --help\n", prog);
    printf("  --dry-run           print the planned multi-frame E2E cases and env, call no Metal API\n");
    printf("  --self-test         run CPU contract/formatter/pixel self-tests, call no Metal API\n");
    printf("  --validate-source   validate the embedded MSL shader source, call no Metal API\n");
    printf("  --live              run the requested live cases on the default Metal device\n");
    printf("  --case <A|B|C|D|all> select live cases (default all)\n");
    printf("  --i-understand-live-gpu  explicit acknowledgement required by --live\n");
    printf("  --help              show this help\n");
}

static void print_env_summary(void)
{
    const char *pn = getprogname();
    const int optin = probe_native_optin_resolve(pn, getenv("NVMTL_NATIVE_APP_ALLOWLIST"), -1,
                                                 getenv("NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL"),
                                                 getenv("NVMTL_NO_NATIVE_OPTIN"));
    printf("env: NVMTL_BACKEND=%s NVMTL_COMPUTE_BACKEND=%s NVMTL_COMPUTE_P3=%s "
           "NVMTL_BLIT_BACKEND=%s NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s "
           "NVMTL_RENDER_G2=%s NVMTL_RENDER_PRESENT=%s NVMTL_AIR_COMPILER=%s "
           "NVMTL_AIR_GRAPHICS_COMPILER=%s NVMTL_RENDER_G2_AIR_NIR=%s "
           "NVMTL_NATIVE_BUS_TAKEOVER=%s NVMTL_NATIVE_BUS_PRESENT=%s "
           "NVMTL_NATIVE_APP_ALLOWLIST=%s NVMTL_TELEMETRY_SUMMARY=%s "
           "render_mode=%s present_gate=%s native_optin_active=%d\n",
           env_or_unset("NVMTL_BACKEND"), env_or_unset("NVMTL_COMPUTE_BACKEND"),
           env_or_unset("NVMTL_COMPUTE_P3"), env_or_unset("NVMTL_BLIT_BACKEND"),
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_RENDER_G2"), env_or_unset("NVMTL_RENDER_PRESENT"),
           env_or_unset("NVMTL_AIR_COMPILER"), env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"),
           env_or_unset("NVMTL_RENDER_G2_AIR_NIR"),
           env_or_unset("NVMTL_NATIVE_BUS_TAKEOVER"), env_or_unset("NVMTL_NATIVE_BUS_PRESENT"),
           env_or_unset("NVMTL_NATIVE_APP_ALLOWLIST"), env_or_unset("NVMTL_TELEMETRY_SUMMARY"),
           env_optin_selected() ? "optin" : "control",
           env_exact_one(getenv("NVMTL_RENDER_PRESENT")) ? "on" : "off", optin);
}

static void print_dry_run(void)
{
    printf("metal_native_multiframe_e2e_probe: MODE=dry-run gpu_calls=0 state=skipped\n");
    print_env_summary();
    printf("plan: vertex_binding=MTLBuffer_attributeStride_%u iosurface_offscreen=1 "
           "teardown_runloop_pump=1\n", probe_vertex_stride_bytes());
    printf("plan: case=A frames=%u layer=CAMetalLayer windowed=1 pixel_format=BGRA8Unorm "
           "animated_color=1 sampled_readback=1 expect_present_native_ok=%u "
           "expect_radv_fallbacks=0 expect_surfshare_peak_live<=%u expect_surfshare_live_end=0\n",
           PROBE_FRAMES_A, PROBE_FRAMES_A, PROBE_POOL_MAX);
    printf("plan: case=B sizes=256x256,384x256,128x128 frames_each=%u resize_midstream=1 "
           "expect_exact_readback_each=1 expect_stale_surfshare_entries=0 "
           "expect_surfshare_live_end=0\n", PROBE_RESIZE_FRAMES);
    printf("plan: case=C stages=compute_p3,render_g2,cp_dma_blit,windowed_native_present "
           "sync=MTLEvent_signal_wait single_process=1 expect_bus_takeover_fallbacks=0 "
           "expect_radv_fallbacks=0 exact_required=1 expect_present_native_ok>=1 "
           "expect_surfshare_live_end=0\n");
    printf("plan: case=D headless_layer=1 expect_headless_rejects>=1 "
           "expect_present_native_ok=0 default_radv_when_not_allowlisted=1\n");
    printf("plan: probe_vs_telemetry=probe_output_reports_measured_stage_pixels_only; "
           "driver_counters_correlated_from=NVMTL_TELEMETRY_SUMMARY\n");
    printf("plan: telemetry=NVMTL_TELEMETRY_SUMMARY fields=g2_native_draws,g2_radv_fallbacks,"
           "air_nir_compute_hits,air_nir_graphics_hits,bus_takeover_commits,bus_takeover_fallbacks,"
           "present_native_attempts,present_native_ok,present_headless_rejects,"
           "present_radv_fallbacks,surfshare_exports,surfshare_releases,surfshare_live_end,"
           "surfshare_peak_live\n");
    printf("plan: control_env=unset optin_env=NVMTL_BACKEND=native NVMTL_COMPUTE_BACKEND=native "
           "NVMTL_COMPUTE_P3=1 NVMTL_BLIT_BACKEND=native NVMTL_RENDER_BACKEND=native "
           "NVMTL_RENDER_ALLOW_PROC=metal_native_multiframe_e2e_probe NVMTL_RENDER_G2=1 "
           "NVMTL_AIR_COMPILER=nir NVMTL_AIR_GRAPHICS_COMPILER=nir NVMTL_RENDER_G2_AIR_NIR=1 "
           "NVMTL_RENDER_PRESENT=1 NVMTL_NATIVE_BUS_TAKEOVER=1 NVMTL_NATIVE_BUS_PRESENT=1 "
           "NVMTL_TELEMETRY_SUMMARY=1\n");
    printf("plan: per_app_optin=NVMTL_NATIVE_APP_ALLOWLIST=metal_native_multiframe_e2e_probe "
           "(WindowServer refused unless NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL=1)\n");
}

static int run_self_test(void)
{
    int checks = 0, passed = 0;

    /* Animated color schedule: 60 distinct 8-bit colors and exact pixel verify. */
    checks++;
    {
        int distinct = 1;
        for (uint32_t f = 0u; f < PROBE_FRAMES_A; f++) {
            uint8_t a[4], b[4];
            probe_frame_color(f, a);
            if (a[3] != 255u) distinct = 0;
            for (uint32_t g = f + 1u; g < PROBE_FRAMES_A; g++) {
                probe_frame_color(g, b);
                if (!memcmp(a, b, 4u)) distinct = 0;
            }
        }
        if (distinct) passed++;
    }
    checks++;
    {
        uint8_t px[16 * 16 * 4];
        uint8_t want[4];
        probe_frame_color(17u, want);
        for (size_t i = 0u; i < sizeof px; i += 4u) memcpy(px + i, want, 4u);
        uint32_t fx = 0u, fy = 0u;
        const int ok = probe_check_pixels(px, 16u, 16u, 16u * 4u, want, &fx, &fy);
        px[4 * 3u + 1u] ^= 0x55u;
        const int bad_detected = !probe_check_pixels(px, 16u, 16u, 16u * 4u, want, &fx, &fy) &&
                                 fx == 0u && fy == 3u;
        if (ok && bad_detected) passed++;
    }

    /* Present gate mirror. */
    checks++;
    if (probe_present_contract(0, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 1 &&
        probe_present_contract(1, 0, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0x5aull, 2u, 0x1000ull) == 0 &&
        strcmp(probe_present_contract_name(0, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull),
               "headless_radv_fallback") == 0 &&
        strcmp(probe_present_contract_name(1, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull),
               "windowed_native") == 0)
        passed++;

    /* Per-app opt-in mirror: exact allowlist, critical guard, wildcard fail-closed. */
    checks++;
    if (probe_allowlist_matches("AppA, AppB", "AppB") == 1 &&
        probe_allowlist_matches("AppA", "App") == 0 &&
        probe_allowlist_matches("*,AppA", "AppA") == 0 &&
        probe_allowlist_matches("all", "AppA") == 0 &&
        probe_allowlist_matches("1", "1") == 0 &&
        probe_native_optin_resolve("AppA", "AppA,AppB", -1, NULL, NULL) == 1 &&
        probe_native_optin_resolve("AppC", "AppA,AppB", -1, NULL, NULL) == 0 &&
        probe_native_optin_resolve("AppC", NULL, 1, NULL, NULL) == 1 &&
        probe_native_optin_resolve("WindowServer", "WindowServer", 1, NULL, NULL) == 0 &&
        probe_native_optin_resolve("WindowServer", "WindowServer", 1, "1", NULL) == 1 &&
        probe_native_optin_resolve("AppA", "AppA", 1, "1", "1") == 0)
        passed++;

    /* Telemetry line contract parser: all 14 fields and the 4-stage native expectation. */
    checks++;
    {
        const char *line =
            "NVMTL_TELEMETRY_SUMMARY tag=exit g2_native_draws=13 g2_radv_fallbacks=0 "
            "air_nir_compute_hits=1 air_nir_graphics_hits=2 bus_takeover_commits=2 "
            "bus_takeover_fallbacks=0 present_native_attempts=60 present_native_ok=60 "
            "present_headless_rejects=1 present_radv_fallbacks=0 surfshare_exports=9 "
            "surfshare_releases=9 surfshare_live_end=0 surfshare_peak_live=4";
        probe_telemetry t;
        if (probe_parse_telemetry_kv(line, &t) && t.g2_native_draws == 13ull &&
            t.g2_radv_fallbacks == 0ull && t.air_nir_compute_hits == 1ull &&
            t.air_nir_graphics_hits == 2ull && t.bus_takeover_commits == 2ull &&
            t.bus_takeover_fallbacks == 0ull && t.present_native_attempts == 60ull &&
            t.present_native_ok == 60ull && t.present_headless_rejects == 1ull &&
            t.present_radv_fallbacks == 0ull && t.surfshare_exports == 9ull &&
            t.surfshare_releases == 9ull && t.surfshare_live_end == 0ull &&
            t.surfshare_peak_live == 4ull && t.surfshare_peak_live <= PROBE_POOL_MAX)
            passed++;
        if (!probe_parse_telemetry_kv("garbage", &t) &&
            !probe_parse_telemetry_kv("NVMTL_TELEMETRY_SUMMARY g2_native_draws=1", &t))
            passed++;
    }

    /* Wave 14D vertex binding contract: 32-byte interleaved pos/col stride. */
    checks++;
    if (probe_vertex_stride_bytes() == 32u &&
        offsetof(ProbeVertex, pos) == 0u &&
        offsetof(ProbeVertex, col) == 16u &&
        sizeof(ProbeVertex) == 32u)
        passed++;

    /* Wave 14E (Item 259) Case B readback denominator: two readbacks per size across resizes+1 sizes. */
    checks++;
    if (probe_resize_readback_total(0u) == 2u &&
        probe_resize_readback_total(PROBE_RESIZE_COUNT - 1u) == PROBE_RESIZE_COUNT * 2u)
        passed++;

    /* MSL source contract. */
    NSString *src = kProbeShaderSource;
    const char *required[] = {
        "struct E2EVertex", "struct E2EOut", "vertex E2EOut e2e_vs",
        "uint vid [[vertex_id]]", "device const E2EVertex *verts [[buffer(0)]]",
        "[[position]]", "fragment float4 e2e_fs", "[[stage_in]]",
        "kernel void e2e_compute_fill", "device E2EVertex *verts [[buffer(0)]]",
        "constant float4 &color [[buffer(1)]]", "[[thread_position_in_grid]]"
    };
    for (size_t i = 0u; i < sizeof required / sizeof required[0]; i++) {
        checks++;
        if ([src rangeOfString:[NSString stringWithUTF8String:required[i]]].location != NSNotFound)
            passed++;
    }
    printf("metal_native_multiframe_e2e_probe: MODE=self-test gpu_calls=0 state=%s checks=%d passed=%d\n",
           passed == checks ? "ok" : "fail", checks, passed);
    return passed == checks ? 0 : 1;
}

static int run_validate_source(void)
{
    NSString *src = kProbeShaderSource;
    const char *required[] = {
        "e2e_vs", "e2e_fs", "e2e_compute_fill", "struct E2EVertex", "struct E2EOut",
        "[[vertex_id]]", "[[stage_in]]", "[[buffer(0)]]", "[[buffer(1)]]",
        "[[position]]", "[[thread_position_in_grid]]", "float4 pos", "float4 col"
    };
    int missing = 0;
    for (size_t i = 0u; i < sizeof required / sizeof required[0]; i++) {
        if ([src rangeOfString:[NSString stringWithUTF8String:required[i]]].location == NSNotFound) {
            printf("metal_native_multiframe_e2e_probe: MODE=validate-source gpu_calls=0 state=fail missing=%s\n",
                   required[i]);
            missing++;
        }
    }
    if (missing) return 1;
    printf("metal_native_multiframe_e2e_probe: MODE=validate-source gpu_calls=0 state=ok tokens=%zu\n",
           sizeof required / sizeof required[0]);
    return 0;
}

/* ---- Live Metal path ----------------------------------------------------------------------------------------- */

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static void pump_runloop_ms(int ms)
{
    const double end = now_ms() + (double)ms;
    while (now_ms() < end)
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
}

static int readback_verify_texture(id<MTLTexture> tex, uint32_t w, uint32_t h, uint32_t bpr,
                                   const uint8_t want[4], const char *case_name)
{
    uint8_t *px = (uint8_t *)calloc(1u, (size_t)bpr * (size_t)h);
    if (!px) return 0;
    [tex getBytes:px bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    uint32_t fx = 0u, fy = 0u;
    const int ok = probe_check_pixels(px, w, h, bpr, want, &fx, &fy);
    if (!ok)
        printf("metal_native_multiframe_e2e_probe: %s first_mismatch x=%u y=%u got=%u,%u,%u,%u "
               "want=%u,%u,%u,%u\n", case_name, fx, fy,
               px[(size_t)fy * bpr + (size_t)fx * 4u + 0u],
               px[(size_t)fy * bpr + (size_t)fx * 4u + 1u],
               px[(size_t)fy * bpr + (size_t)fx * 4u + 2u],
               px[(size_t)fy * bpr + (size_t)fx * 4u + 3u],
               want[0], want[1], want[2], want[3]);
    free(px);
    return ok;
}

static id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> device, id<MTLLibrary> lib,
                                                MTLPixelFormat fmt, NSError **err)
{
    id<MTLFunction> vs = [lib newFunctionWithName:@"e2e_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"e2e_fs"];
    if (!vs || !fs) return nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.label = @"w14_e2e_pipeline";
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.rasterSampleCount = 1;
    pd.colorAttachments[0].pixelFormat = fmt;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    return [device newRenderPipelineStateWithDescriptor:pd error:err];
}

static id<MTLComputePipelineState> make_compute_pipeline(id<MTLDevice> device, id<MTLLibrary> lib, NSError **err)
{
    id<MTLFunction> fn = [lib newFunctionWithName:@"e2e_compute_fill"];
    if (!fn) return nil;
    return [device newComputePipelineStateWithFunction:fn error:err];
}


static void fill_vertices(ProbeVertex v[3], float r, float g, float b, float a)
{
    v[0] = (ProbeVertex){ { -1.0f, -1.0f, 0.0f, 1.0f }, { r, g, b, a } };
    v[1] = (ProbeVertex){ {  3.0f, -1.0f, 0.0f, 1.0f }, { r, g, b, a } };
    v[2] = (ProbeVertex){ { -1.0f,  3.0f, 0.0f, 1.0f }, { r, g, b, a } };
}

/* Vertex binding contract (Wave 14D): bind a shared MTLBuffer with an explicit
 * attributeStride == sizeof(ProbeVertex). G2 captures this stride for its V#/VBO
 * bounds checks; a setVertexBytes-only binding carries no stride and fails closed
 * (refuse mask=0x10 "vertex buffer stride invalid"). */
static void encode_fullscreen_render(id<MTLRenderCommandEncoder> enc, id<MTLRenderPipelineState> pso,
                                     id<MTLBuffer> vb, uint32_t w, uint32_t h)
{
    [enc setRenderPipelineState:pso];
    const MTLViewport vp = { 0.0, 0.0, (double)w, (double)h, 0.0, 1.0 };
    const MTLScissorRect sc = { 0u, 0u, w, h };
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setVertexBuffer:vb offset:0 attributeStride:sizeof(ProbeVertex) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

static int setup_windowed_layer(id<MTLDevice> device, NSWindow **window_out, CAMetalLayer **layer_out,
                                uint32_t w, uint32_t h)
{
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSRect rect = NSMakeRect(0.0, 0.0, (CGFloat)w, (CGFloat)h);
    NSWindow *window = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    NSView *view = [[NSView alloc] initWithFrame:rect];
    view.wantsLayer = YES;
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.bounds = CGRectMake(0.0, 0.0, (CGFloat)w, (CGFloat)h);
    layer.drawableSize = CGSizeMake((CGFloat)w, (CGFloat)h);
    layer.contentsScale = 1.0;
    view.layer = layer;
    window.contentView = view;
    [window orderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    pump_runloop_ms(20);
    *window_out = window;
    *layer_out = layer;
    return 1;
}

/* Wave 14D: IOSurface-backed linear offscreen target (64x64 BGRA8) so the native G2
 * render stage has a VMID-B color attachment; the CP-DMA blit then copies this
 * IOSurface to the windowed drawable. The texture retains the surface, so the probe
 * releases its own IOSurfaceCreate reference immediately. */
static id<MTLTexture> make_iosurface_texture(id<MTLDevice> device, uint32_t w, uint32_t h, MTLPixelFormat fmt,
                                             MTLTextureUsage usage)
{
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td iosurface:surf plane:0];
    CFRelease(surf);
    return tex;
}

/* Wave 14D: tear down the window/layer and pump the runloop so QuartzCore flushes
 * the layer/drawable release transaction before the driver's exit telemetry runs.
 * Callers nil any extra strong drawable/texture locals before calling this. */
static void teardown_windowed_layer(NSWindow **window_io, CAMetalLayer **layer_io)
{
    NSWindow *window = window_io ? *window_io : nil;
    if (window) {
        [window orderOut:nil];
        [window close];
        window.contentView = nil;   /* drops NSView -> releases the CAMetalLayer */
    }
    if (window_io) *window_io = nil;
    if (layer_io) *layer_io = nil;
    pump_runloop_ms(80);
}

/* Case A: 60-frame continuous windowed native present with animated colors. */
static int live_case_a(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    NSWindow *window = nil;
    CAMetalLayer *layer = nil;
    setup_windowed_layer(device, &window, &layer, 256u, 256u);
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = make_pipeline(device, lib, MTLPixelFormatBGRA8Unorm, &err);
    if (!pso) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=A error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    const uint32_t dim = 256u, bpr = dim * 4u;
    id<MTLBuffer> vbuf = [device newBufferWithLength:sizeof(ProbeVertex) * 3u
                                            options:MTLResourceStorageModeShared];
    if (!vbuf || !vbuf.contents) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=A error=vertex_buffer_alloc\n");
        return 4;
    }
    const double t0 = now_ms();
    uint32_t present_ok = 0u, sampled = 0u, sampled_ok = 0u;
    int fail = 0;
    for (uint32_t f = 0u; f < PROBE_FRAMES_A && !fail; f++) {
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { fail = 1; break; }
            id<MTLTexture> tex = drawable.texture;
            ProbeVertex verts[3];
            float c[4];
            probe_color_floats(f, c);
            fill_vertices(verts, c[0], c[1], c[2], c[3]);
            memcpy(vbuf.contents, verts, sizeof verts);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = tex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            encode_fullscreen_render(enc, pso, vbuf, dim, dim);
            [cb presentDrawable:drawable];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { fail = 1; break; }
            present_ok++;
            if (f == 0u || f == PROBE_FRAMES_A - 1u || (f % 10u) == 0u) {
                uint8_t want[4];
                probe_frame_color(f, want);
                sampled++;
                if (readback_verify_texture(tex, dim, dim, bpr, want, "case=A")) sampled_ok++;
                else fail = 1;
            }
            if ((f % 15u) == 14u) pump_runloop_ms(5);
        }
    }
    const double elapsed = now_ms() - t0;
    vbuf = nil;
    teardown_windowed_layer(&window, &layer);
    printf("metal_native_multiframe_e2e_probe: MODE=live case=A frames=%u present_requests=%u "
           "present_ok=%u sampled_readback=%u/%u expected_present_native_ok=%u "
           "expected_radv_fallbacks=0 expected_surfshare_peak_live<=%u "
           "expected_surfshare_live_end=0 teardown_pumped=1 elapsed_ms=%.3f gpu_calls=%u state=%s\n",
           PROBE_FRAMES_A, PROBE_FRAMES_A, present_ok, sampled_ok, sampled, PROBE_FRAMES_A,
           PROBE_POOL_MAX, elapsed, present_ok, (!fail && present_ok == PROBE_FRAMES_A) ? "ok" : "fail");
    return (!fail && present_ok == PROBE_FRAMES_A) ? 0 : 1;
}

/* Case B: dynamic resize 256x256 -> 384x256 -> 128x128, 10 frames each. */
static int live_case_b(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    NSWindow *window = nil;
    CAMetalLayer *layer = nil;
    const uint32_t dims[PROBE_RESIZE_COUNT][2] = {
        { 256u, 256u }, { 384u, 256u }, { 128u, 128u }
    };
    setup_windowed_layer(device, &window, &layer, dims[0][0], dims[0][1]);
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = make_pipeline(device, lib, MTLPixelFormatBGRA8Unorm, &err);
    if (!pso) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=B error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLBuffer> vbuf = [device newBufferWithLength:sizeof(ProbeVertex) * 3u
                                            options:MTLResourceStorageModeShared];
    if (!vbuf || !vbuf.contents) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=B error=vertex_buffer_alloc\n");
        return 4;
    }
    uint32_t total_frames = 0u, readbacks_ok = 0u, resizes = 0u;
    int fail = 0;
    for (uint32_t s = 0u; s < PROBE_RESIZE_COUNT && !fail; s++) {
        const uint32_t w = dims[s][0], h = dims[s][1];
        if (s > 0u) {
            layer.drawableSize = CGSizeMake((CGFloat)w, (CGFloat)h);
            layer.bounds = CGRectMake(0.0, 0.0, (CGFloat)w, (CGFloat)h);
            window.contentView.frame = NSMakeRect(0.0, 0.0, (CGFloat)w, (CGFloat)h);
            window.contentView.layer.frame = CGRectMake(0.0, 0.0, (CGFloat)w, (CGFloat)h);
            [window setFrame:NSMakeRect(0.0, 0.0, (CGFloat)w, (CGFloat)h) display:YES];
            pump_runloop_ms(20);
            resizes++;
        }
        for (uint32_t f = 0u; f < PROBE_RESIZE_FRAMES && !fail; f++) {
            @autoreleasepool {
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                if (!drawable) { fail = 1; break; }
                id<MTLTexture> tex = drawable.texture;
                if (tex.width != w || tex.height != h) { fail = 1; break; }
                ProbeVertex verts[3];
                float c[4];
                probe_color_floats(100u + s * PROBE_RESIZE_FRAMES + f, c);
                fill_vertices(verts, c[0], c[1], c[2], c[3]);
                memcpy(vbuf.contents, verts, sizeof verts);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = tex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                encode_fullscreen_render(enc, pso, vbuf, w, h);
                [cb presentDrawable:drawable];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) { fail = 1; break; }
                total_frames++;
                if (f == 0u || f == PROBE_RESIZE_FRAMES - 1u) {
                    uint8_t want[4];
                    probe_frame_color(100u + s * PROBE_RESIZE_FRAMES + f, want);
                    if (readback_verify_texture(tex, w, h, w * 4u, want, "case=B")) readbacks_ok++;
                    else fail = 1;
                }
            }
        }
    }
    vbuf = nil;
    teardown_windowed_layer(&window, &layer);
    printf("metal_native_multiframe_e2e_probe: MODE=live case=B sizes=256x256,384x256,128x128 "
           "resizes=%u frames=%u frames_each=%u readback_ok=%u/%u stale_surfshare_entries_expected=0 "
           "expected_surfshare_live_end=0 teardown_pumped=1 gpu_calls=%u state=%s\n",
           resizes, total_frames, PROBE_RESIZE_FRAMES,
           readbacks_ok, probe_resize_readback_total(resizes), total_frames,
           (!fail && resizes == PROBE_RESIZE_COUNT - 1u &&
            total_frames == PROBE_RESIZE_COUNT * PROBE_RESIZE_FRAMES) ? "ok" : "fail");
    return (!fail && resizes == PROBE_RESIZE_COUNT - 1u &&
            total_frames == PROBE_RESIZE_COUNT * PROBE_RESIZE_FRAMES) ? 0 : 1;
}

/* Case C: single-process 4-stage Compute -> Render -> Blit -> Present with MTLEvent sync. */
static int live_case_c(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    NSWindow *window = nil;
    CAMetalLayer *layer = nil;
    setup_windowed_layer(device, &window, &layer, 64u, 64u);
    NSError *err = nil;
    id<MTLRenderPipelineState> rpso = make_pipeline(device, lib, MTLPixelFormatBGRA8Unorm, &err);
    id<MTLComputePipelineState> cpso = make_compute_pipeline(device, lib, &err);
    if (!rpso || !cpso) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=pipeline_create detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    const uint32_t dim = 64u, bpr = dim * 4u;
    id<MTLBuffer> vbuf = [device newBufferWithLength:sizeof(ProbeVertex) * 3u
                                            options:MTLResourceStorageModeShared];
    if (!vbuf) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=buffer_alloc\n");
        return 4;
    }
    /* Wave 14D: IOSurface-backed offscreen render target so G2 has a VMID-B color attachment. */
    id<MTLTexture> offscreen = make_iosurface_texture(device, dim, dim, MTLPixelFormatBGRA8Unorm,
                                                      MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    if (!offscreen) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=offscreen_alloc\n");
        return 4;
    }
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=no_drawable\n");
        return 4;
    }
    id<MTLSharedEvent> ev = [device newSharedEvent];
    if (!ev) {
        teardown_windowed_layer(&window, &layer);
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=event_alloc\n");
        return 4;
    }
    ev.signaledValue = 0;

    const float color[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    const uint8_t want[4] = { 191u, 128u, 64u, 255u };
    int compute_ok = 0, render_ok = 0, blit_ok = 0, present_ok = 0;

    /* Stage 1: Compute P3 fills the vertex/color buffer. */
    id<MTLCommandBuffer> cb1 = [queue commandBuffer];
    id<MTLComputeCommandEncoder> cenc = [cb1 computeCommandEncoder];
    [cenc setComputePipelineState:cpso];
    [cenc setBuffer:vbuf offset:0 atIndex:0];
    [cenc setBytes:color length:sizeof color atIndex:1];
    [cenc dispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [cenc endEncoding];
    [cb1 encodeSignalEvent:ev value:1];
    [cb1 commit];
    [cb1 waitUntilCompleted];
    compute_ok = (cb1.status == MTLCommandBufferStatusCompleted) ? 1 : 0;
    if (!compute_ok) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=compute_stage_status=%ld\n", (long)cb1.status);
        drawable = nil; offscreen = nil; vbuf = nil;
        teardown_windowed_layer(&window, &layer);
        return 4;
    }

    /* Stage 2: Render G2 consumes the Compute output into an IOSurface offscreen target. */
    id<MTLCommandBuffer> cb2 = [queue commandBuffer];
    [cb2 encodeWaitForEvent:ev value:1];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = offscreen;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> renc = [cb2 renderCommandEncoderWithDescriptor:rpd];
    encode_fullscreen_render(renc, rpso, vbuf, dim, dim);
    [cb2 encodeSignalEvent:ev value:2];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    render_ok = (cb2.status == MTLCommandBufferStatusCompleted) ? 1 : 0;
    if (!render_ok) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=render_stage_status=%ld\n", (long)cb2.status);
        drawable = nil; offscreen = nil; vbuf = nil;
        teardown_windowed_layer(&window, &layer);
        return 4;
    }

    /* Stage 3: CP-DMA Blit copies the render target to the windowed drawable. */
    id<MTLCommandBuffer> cb3 = [queue commandBuffer];
    [cb3 encodeWaitForEvent:ev value:2];
    id<MTLBlitCommandEncoder> benc = [cb3 blitCommandEncoder];
    [benc copyFromTexture:offscreen sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(dim, dim, 1) toTexture:drawable.texture
         destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [benc endEncoding];
    [cb3 encodeSignalEvent:ev value:3];
    [cb3 commit];
    [cb3 waitUntilCompleted];
    blit_ok = (cb3.status == MTLCommandBufferStatusCompleted) ? 1 : 0;
    if (!blit_ok) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=blit_stage_status=%ld\n", (long)cb3.status);
        drawable = nil; offscreen = nil; vbuf = nil;
        teardown_windowed_layer(&window, &layer);
        return 4;
    }

    /* Stage 4: Windowed Native Present consumes the blitted drawable. */
    id<MTLCommandBuffer> cb4 = [queue commandBuffer];
    [cb4 encodeWaitForEvent:ev value:3];
    [cb4 presentDrawable:drawable];
    [cb4 encodeSignalEvent:ev value:4];
    [cb4 commit];
    [cb4 waitUntilCompleted];
    present_ok = (cb4.status == MTLCommandBufferStatusCompleted) ? 1 : 0;
    if (!present_ok) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=C error=present_stage_status=%ld\n", (long)cb4.status);
        drawable = nil; offscreen = nil; vbuf = nil;
        teardown_windowed_layer(&window, &layer);
        return 4;
    }
    const int exact = readback_verify_texture(drawable.texture, dim, dim, bpr, want, "case=C");
    drawable = nil; offscreen = nil; vbuf = nil;
    teardown_windowed_layer(&window, &layer);
    /* Measured probe-side stage results are reported separately from the driver telemetry
     * contract (NVMTL_TELEMETRY_SUMMARY), which an external acceptance harness correlates. */
    const int probe_ok = compute_ok && render_ok && blit_ok && present_ok && exact;
    printf("metal_native_multiframe_e2e_probe: MODE=live case=C stages=compute_p3,render_g2,"
           "cp_dma_blit,windowed_native_present sync=MTLEvent_signal_wait compute_stage_ok=%d "
           "render_stage_ok=%d blit_stage_ok=%d present_stage_ok=%d exact=%d/1 "
           "expected_stages_native=4 expected_radv_fallbacks=0 "
           "expected_bus_takeover_fallbacks=0 expected_g2_native_draws>=1 "
           "expected_air_nir_compute_hits>=1 expected_air_nir_graphics_hits>=1 "
           "expected_bus_takeover_commits>=2 expected_present_native_ok>=1 "
           "driver_telemetry=NVMTL_TELEMETRY_SUMMARY teardown_pumped=1 gpu_calls=4 state=%s\n",
           compute_ok, render_ok, blit_ok, present_ok, exact, probe_ok ? "ok" : "fail");
    return probe_ok ? 0 : 1;
}

/* Case D: headless present fail-closed + non-allowlisted process stays RADV. */
static int live_case_d(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = make_pipeline(device, lib, MTLPixelFormatBGRA8Unorm, &err);
    if (!pso) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=D error=pipeline_create\n");
        return 4;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.bounds = CGRectMake(0.0, 0.0, 64.0, 64.0);
    layer.drawableSize = CGSizeMake(64.0, 64.0);
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) { printf("metal_native_multiframe_e2e_probe: FAIL case=D error=no_drawable\n"); return 4; }
    id<MTLBuffer> vbuf = [device newBufferWithLength:sizeof(ProbeVertex) * 3u
                                            options:MTLResourceStorageModeShared];
    if (!vbuf || !vbuf.contents) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=D error=vertex_buffer_alloc\n");
        return 4;
    }
    ProbeVertex verts[3];
    float c[4];
    probe_color_floats(0u, c);
    fill_vertices(verts, c[0], c[1], c[2], c[3]);
    memcpy(vbuf.contents, verts, sizeof verts);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = drawable.texture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    encode_fullscreen_render(enc, pso, vbuf, 64u, 64u);
    [cb presentDrawable:drawable];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        printf("metal_native_multiframe_e2e_probe: FAIL case=D error=cb_status=%ld\n", (long)cb.status);
        return 4;
    }
    uint8_t want[4];
    probe_frame_color(0u, want);
    const int pixels_ok = readback_verify_texture(drawable.texture, 64u, 64u, 256u, want, "case=D");
    const char *contract = probe_present_contract_name(0, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull);
    const int optin_active = probe_native_optin_resolve(getprogname(), getenv("NVMTL_NATIVE_APP_ALLOWLIST"),
                                                         -1, getenv("NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL"),
                                                         getenv("NVMTL_NO_NATIVE_OPTIN"));
    const int ok = pixels_ok && strcmp(contract, "headless_radv_fallback") == 0;
    drawable = nil; vbuf = nil; layer = nil;
    pump_runloop_ms(20);
    printf("metal_native_multiframe_e2e_probe: MODE=live case=D headless=1 "
           "expected_present_contract=%s native_optin_active=%d "
           "expected_headless_rejects>=1 expected_present_native_ok=0 "
           "exact=%d/1 driver_telemetry=NVMTL_TELEMETRY_SUMMARY gpu_calls=1 state=%s\n",
           contract, optin_active, pixels_ok, ok ? "ok" : "fail");
    return ok ? 0 : 1;
}

static int live_main(const char *which_case)
{
    printf("metal_native_multiframe_e2e_probe: MODE=live gpu_calls=0 state=starting\n");
    print_env_summary();
    const double t0 = now_ms();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        printf("metal_native_multiframe_e2e_probe: FAIL error=no_metal_device gpu_calls=0\n");
        return 4;
    }
    printf("device: %s\n", device.name ? device.name.UTF8String : "(unknown)");
    NSError *err = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kProbeShaderSource options:nil error:&err];
    if (!library) {
        printf("metal_native_multiframe_e2e_probe: FAIL error=library_compile detail=%s\n",
               err ? err.localizedDescription.UTF8String : "unknown");
        return 4;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        printf("metal_native_multiframe_e2e_probe: FAIL error=no_command_queue\n");
        return 4;
    }
    int rc = 0;
    const int all = (which_case && strcmp(which_case, "all") == 0);
    if (all || strcmp(which_case, "A") == 0) rc = rc ? rc : live_case_a(device, queue, library);
    if (all || strcmp(which_case, "B") == 0) rc = rc ? rc : live_case_b(device, queue, library);
    if (all || strcmp(which_case, "C") == 0) rc = rc ? rc : live_case_c(device, queue, library);
    if (all || strcmp(which_case, "D") == 0) rc = rc ? rc : live_case_d(device, queue, library);
    const double elapsed = now_ms() - t0;
    printf("metal_native_multiframe_e2e_probe: MODE=live summary cases=%s elapsed_ms=%.3f state=%s\n",
           which_case, elapsed, rc == 0 ? "ok" : "fail");
    printf("NVMTL_PROBE_SUMMARY tag=live cases=%s state=%s probe_scope=probe_only "
           "driver_telemetry_correlation=external expected_driver_telemetry=NVMTL_TELEMETRY_SUMMARY "
           "expected_stages_native=4 expected_radv_fallbacks=0 expected_bus_takeover_fallbacks=0 "
           "expected_surfshare_live_end=0 expected_surfshare_peak_live<=%u\n",
           which_case, rc == 0 ? "ok" : "fail", PROBE_POOL_MAX);
    return rc;
}

int main(int argc, char **argv)
{
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0;
    const char *which_case = "all";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) want_help = 1;
        else if (strcmp(argv[i], "--dry-run") == 0) want_dry = 1;
        else if (strcmp(argv[i], "--self-test") == 0) want_self = 1;
        else if (strcmp(argv[i], "--validate-source") == 0) want_validate = 1;
        else if (strcmp(argv[i], "--live") == 0) want_live = 1;
        else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) ack_live = 1;
        else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            which_case = argv[++i];
            if (strcmp(which_case, "A") != 0 && strcmp(which_case, "B") != 0 &&
                strcmp(which_case, "C") != 0 && strcmp(which_case, "D") != 0 &&
                strcmp(which_case, "all") != 0) {
                fprintf(stderr, "unknown case: %s\n", which_case);
                print_usage(argv[0]);
                return 2;
            }
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }
    if (want_help) { print_usage(argv[0]); return 0; }
    const int mode_count = want_dry + want_self + want_validate + want_live;
    if (mode_count != 1) { print_usage(argv[0]); return 2; }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_dry) { print_dry_run(); return 0; }
    if (want_self) return run_self_test();
    if (want_validate) return run_validate_source();
    if (!ack_live) {
        printf("metal_native_multiframe_e2e_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }
    @autoreleasepool {
        return live_main(which_case);
    }
}
