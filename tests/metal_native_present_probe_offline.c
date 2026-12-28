/*
 * metal_native_present_probe_offline.c - pure-CPU offline CLI contract for the
 * W8-N2 CAMetalLayer drawable-backed present probe (Item 451).
 *
 * SPDX-License-Identifier: MIT
 *
 * This file intentionally has NO Metal, AppKit, QuartzCore, CoreGraphics or
 * Foundation imports and is linked with no frameworks. It owns only the pure
 * CPU argument parsing, environment/telemetry printing, self-test, shader
 * token validation and the fail-closed `--live` refusal gate. The real
 * framework module remains tools/metal_native_present_probe.m and is only
 * built/static-checked by tests; it is never executed by the offline suite.
 *
 * Exit codes: 0 pass (or offline mode); 1 pixel/self-test failure; 2 usage error;
 *             3 --live refused without --i-understand-live-gpu;
 *             4 --live refused by the CPU-only offline binary (no device path).
 */

#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROBE_DIM        64u
#define PROBE_PIXELS     (PROBE_DIM * PROBE_DIM)
#define PROBE_BPP        4u
#define PROBE_ROW_PITCH  (PROBE_DIM * PROBE_BPP)
#define PROBE_BUF_BYTES  (PROBE_ROW_PITCH * PROBE_DIM)

typedef struct {
    float pos[4];
    float col[4];
} PresentVertex;

static const char *const kProbeShaderSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "\n"
    "struct PresentVertex {\n"
    "    float4 pos;\n"
    "    float4 col;\n"
    "};\n"
    "\n"
    "struct PresentOut {\n"
    "    float4 position [[position]];\n"
    "    float4 col;\n"
    "};\n"
    "\n"
    "vertex PresentOut present_vs(uint vid [[vertex_id]],\n"
    "                             device const PresentVertex *verts [[buffer(0)]]) {\n"
    "    PresentOut out;\n"
    "    out.position = verts[vid].pos;\n"
    "    out.col = verts[vid].col;\n"
    "    return out;\n"
    "}\n"
    "\n"
    "fragment float4 present_fs(PresentOut in [[stage_in]]) {\n"
    "    return in.col;\n"
    "}\n";

static const PresentVertex kFullTri[3] = {
    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } },
    { {  3.0f, -1.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } },
    { { -1.0f,  3.0f, 0.0f, 1.0f }, { 0.25f, 0.50f, 0.75f, 1.0f } }
};

static const char *env_or_unset(const char *name)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : "(unset)";
}

/* Pure gate mirror: render opt-in requires native backend, non-empty allow proc, no kill switch. */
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

static int present_gate_exact_one(const char *v)
{
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

/* Pure mirror of the Wave 9A W9-NATIVE headless vs windowed CAMetalLayer present contract.
 * A headless drawable is never eligible for native present, even with a valid-looking descriptor. */
static int probe_present_contract(int window_attached, int gate_on, uint64_t gpu_va,
                                  uint64_t share_cookie, uint32_t tiling, uint64_t fence_va)
{
    if (!window_attached) return 0; /* headless: RADV present only */
    if (!gate_on) return 0;
    if (gpu_va == 0ull || share_cookie == 0ull) return 0;
    if (tiling != 0u) return 0; /* NVMTL_PRESENT_TILING_LINEAR only */
    if (fence_va == 0ull || (fence_va & 7ull) != 0ull) return 0;
    return 1;
}

/* Pure contract name for the W10-NM2 --windowed mode (windowed_native vs RADV fallbacks). */
static const char *probe_present_contract_name(int window_attached, int gate_on, uint64_t gpu_va,
                                               uint64_t share_cookie, uint32_t tiling, uint64_t fence_va)
{
    if (!window_attached) return "headless_radv_fallback";
    return probe_present_contract(window_attached, gate_on, gpu_va, share_cookie, tiling, fence_va)
               ? "windowed_native" : "windowed_radv_fallback";
}

static void print_usage(const char *prog)
{
    printf("usage: %s --dry-run | --self-test | --validate-source | "
           "--live --i-understand-live-gpu [--windowed] | --help\n", prog);
    printf("  --dry-run                  print the planned drawable present probe and env, call no Metal API\n");
    printf("  --self-test                run CPU reference verification self-tests, call no Metal API\n");
    printf("  --validate-source          validate the embedded MSL shader source, call no Metal API\n");
    printf("  --live                     run one CAMetalLayer drawable present on the default Metal device\n");
    printf("  --windowed                 attach the CAMetalLayer to a real borderless NSWindow (with --live);\n");
    printf("                             offline --dry-run/--self-test verify the windowed contract CPU-only\n");
    printf("  --i-understand-live-gpu    explicit acknowledgement required by --live\n");
    printf("  --help                     show this help\n");
    printf("  --load-record              print runtime dyld image load records (CPU-only, no device)\n");
}

static void print_env_summary(void)
{
    printf("env: NVMTL_RENDER_BACKEND=%s NVMTL_RENDER_ALLOW_PROC=%s NVMTL_NO_NATIVE_RENDER=%s "
           "NVMTL_RENDER_G2=%s NVMTL_RENDER_G2_AIR_NIR=%s NVMTL_AIR_GRAPHICS_COMPILER=%s "
           "NVMTL_RENDER_PRESENT=%s render_mode=%s present_gate=%s\n",
           env_or_unset("NVMTL_RENDER_BACKEND"), env_or_unset("NVMTL_RENDER_ALLOW_PROC"),
           env_or_unset("NVMTL_NO_NATIVE_RENDER"), env_or_unset("NVMTL_RENDER_G2"),
           env_or_unset("NVMTL_RENDER_G2_AIR_NIR"),
           env_or_unset("NVMTL_AIR_GRAPHICS_COMPILER"), env_or_unset("NVMTL_RENDER_PRESENT"),
           env_optin_selected() ? "optin" : "control",
           present_gate_exact_one(getenv("NVMTL_RENDER_PRESENT")) ? "on" : "off");
}

static void print_dry_run(int windowed)
{
    printf("metal_native_present_probe: MODE=dry-run gpu_calls=0 state=skipped windowed=%d\n", windowed ? 1 : 0);
    print_env_summary();
    printf("plan: scene=drawable_present layer=CAMetalLayer pixel_format=BGRA8Unorm "
           "target=%ux%u pixels=%u present=presentDrawable: present_requests=1 "
           "expected=bgra_191_128_64_255 exact_required=1\n",
           PROBE_DIM, PROBE_DIM, PROBE_PIXELS);
    printf("plan: drawable=nextDrawable texture=drawable.texture framebufferOnly=NO "
           "shader_vs=present_vs shader_fs=present_fs\n");
    printf("plan: present_contract headless_contract=CAMetalLayer_no_window native_eligible=0 "
           "reject=HEADLESS_DRAWABLE radv_fallback=1\n");
    printf("plan: present_contract windowed_contract=CAMetalLayer_attached linear_iosurface=1 "
           "native_eligible=1 fence_sync=1\n");
    printf("plan: windowed_mode=%d windowed_contract_expected=%s window_size=%ux%u "
           "framebufferOnly=NO pixel_format=BGRA8Unorm runloop_pump_ms=100\n",
           windowed ? 1 : 0,
           probe_present_contract_name(windowed, present_gate_exact_one(getenv("NVMTL_RENDER_PRESENT")),
                                       0x1000ull, 0x5aull, 0u, 0x1000ull), PROBE_DIM, PROBE_DIM);
    printf("plan: control_env=unset optin_env=NVMTL_RENDER_BACKEND=native "
           "NVMTL_RENDER_ALLOW_PROC=metal_native_present_probe NVMTL_RENDER_G2=1 "
           "NVMTL_AIR_GRAPHICS_COMPILER=nir NVMTL_RENDER_G2_AIR_NIR=1 NVMTL_RENDER_PRESENT=1 "
           "kill_switch=NVMTL_NO_NATIVE_RENDER=1 present=NVMTL_RENDER_PRESENT=1\n");
}

static int verify_pixels(const uint8_t *pixels)
{
    uint32_t exact = 0u;
    int first = 1;
    for (uint32_t y = 0; y < PROBE_DIM; y++) {
        const uint8_t *row = pixels + (size_t)y * PROBE_ROW_PITCH;
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            const uint8_t *p = row + (size_t)x * PROBE_BPP;
            /* BGRA8 byte order for RGB (0.25, 0.50, 0.75): B=191, G=128, R=64, A=255. */
            if (p[0] == 191u && p[1] == 128u && p[2] == 64u && p[3] == 255u) {
                exact++;
            } else if (first) {
                first = 0;
                printf("scene drawable_present: first_mismatch x=%u y=%u got=%u,%u,%u,%u "
                       "want=191,128,64,255\n",
                       x, y, p[0], p[1], p[2], p[3]);
            }
        }
    }
    return exact == PROBE_PIXELS;
}

static int run_self_test(int windowed)
{
    int checks = 0, passed = 0;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)PROBE_BUF_BYTES);
    if (!buf) {
        printf("metal_native_present_probe: MODE=self-test gpu_calls=0 state=fail error=nomem\n");
        return 1;
    }
    for (uint32_t y = 0; y < PROBE_DIM; y++)
        for (uint32_t x = 0; x < PROBE_DIM; x++) {
            uint8_t *p = buf + (size_t)y * PROBE_ROW_PITCH + (size_t)x * PROBE_BPP;
            p[0] = 191u; p[1] = 128u; p[2] = 64u; p[3] = 255u;
        }
    checks++;
    if (verify_pixels(buf)) passed++;
    buf[0] ^= 0xFFu;
    checks++;
    if (!verify_pixels(buf)) passed++;
    free(buf);

    const struct {
        const char *backend, *allow, *kill, *g2, *g2e;
        int want;
    } gate_cases[] = {
        { NULL, NULL, NULL, NULL, NULL, 0 },
        { "radv", "metal_native_present_probe", NULL, "1", NULL, 0 },
        { "native", "metal_native_present_probe", NULL, NULL, NULL, 0 },
        { "native", "metal_native_present_probe", "1", "1", NULL, 0 },
        { "native", "", NULL, "1", NULL, 0 },
        { "native", "metal_native_present_probe", "0", "1", NULL, 1 },
        { "native", "metal_native_present_probe", NULL, NULL, "1", 1 },
        { "native", "metal_native_present_probe", "0", "yes", "no", 0 },
        { "native", "metal_native_present_probe", "0", "yes", "1", 1 }
    };
    for (size_t i = 0; i < sizeof gate_cases / sizeof gate_cases[0]; i++) {
        checks++;
        if (probe_optin_selected(gate_cases[i].backend, gate_cases[i].allow,
                                 gate_cases[i].kill, gate_cases[i].g2,
                                 gate_cases[i].g2e) == gate_cases[i].want)
            passed++;
    }
    checks++;
    if (present_gate_exact_one("1") == 1 && present_gate_exact_one("0") == 0 &&
        present_gate_exact_one("yes") == 0 && present_gate_exact_one("") == 0 &&
        present_gate_exact_one(NULL) == 0)
        passed++;

    /* Wave 9A / W10-NM2: headless vs windowed CAMetalLayer present contract (pure mirror). */
    checks++;
    if (probe_present_contract(0, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 1 &&
        probe_present_contract(1, 0, 0x1000ull, 0x5aull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0ull, 0x5aull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0ull, 0u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0x5aull, 2u, 0x1000ull) == 0 &&
        probe_present_contract(1, 1, 0x1000ull, 0x5aull, 0u, 0x1004ull) == 0)
        passed++;

    checks++;
    if (strcmp(probe_present_contract_name(0, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull), "headless_radv_fallback") == 0 &&
        strcmp(probe_present_contract_name(1, 1, 0x1000ull, 0x5aull, 0u, 0x1000ull), "windowed_native") == 0 &&
        strcmp(probe_present_contract_name(1, 0, 0x1000ull, 0x5aull, 0u, 0x1000ull), "windowed_radv_fallback") == 0 &&
        (windowed == 0 || windowed == 1))
        passed++;

    const char *src = kProbeShaderSource;
    const char *required[] = {
        "struct PresentVertex", "struct PresentOut", "vertex PresentOut present_vs",
        "uint vid [[vertex_id]]", "device const PresentVertex *verts [[buffer(0)]]",
        "[[position]]", "fragment float4 present_fs", "[[stage_in]]"
    };
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        checks++;
        if (strstr(src, required[i]) != NULL)
            passed++;
    }
    printf("metal_native_present_probe: MODE=self-test gpu_calls=0 state=%s checks=%d passed=%d windowed=%d\n",
           passed == checks ? "ok" : "fail", checks, passed, windowed ? 1 : 0);
    return passed == checks ? 0 : 1;
}

static int run_validate_source(void)
{
    const char *src = kProbeShaderSource;
    const char *required[] = {
        "present_vs", "present_fs", "struct PresentVertex", "struct PresentOut",
        "[[vertex_id]]", "[[stage_in]]", "[[buffer(0)]]", "[[position]]", "float4 pos", "float4 col"
    };
    int missing = 0;
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if (strstr(src, required[i]) == NULL) {
            printf("metal_native_present_probe: MODE=validate-source gpu_calls=0 state=fail missing=%s\n",
                   required[i]);
            missing++;
        }
    }
    if (missing != 0) return 1;
    printf("metal_native_present_probe: MODE=validate-source gpu_calls=0 state=ok tokens=%zu\n",
           sizeof required / sizeof required[0]);
    return 0;
}

static int run_load_record(void)
{
    /* Runtime dyld image list: proves the offline process itself loaded no
     * Metal/AppKit/QuartzCore/CoreGraphics/Foundation frameworks. */
    uint32_t count = _dyld_image_count();
    printf("metal_native_present_probe: MODE=load-record gpu_calls=0 state=%s images=%u\n",
           count ? "ok" : "fail", count);
    for (uint32_t i = 0; i < count; i++) {
        const char *name = _dyld_get_image_name(i);
        printf("load_record[%u]=%s\n", i, name ? name : "(null)");
    }
    return count ? 0 : 1;
}

int main(int argc, char **argv)
{
    (void)kFullTri;
    int want_help = 0, want_dry = 0, want_self = 0, want_validate = 0;
    int want_live = 0, ack_live = 0, want_windowed = 0, want_load_record = 0;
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
        } else if (strcmp(argv[i], "--windowed") == 0) {
            want_windowed = 1;
        } else if (strcmp(argv[i], "--load-record") == 0) {
            want_load_record = 1;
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
    const int mode_count = want_dry + want_self + want_validate + want_live + want_load_record;
    if (mode_count != 1) {
        print_usage(argv[0]);
        return 2;
    }
    if (!want_live && ack_live) {
        fprintf(stderr, "--i-understand-live-gpu is only valid with --live\n");
        return 2;
    }
    if (want_load_record) {
        return run_load_record();
    }
    if (want_dry) {
        print_dry_run(want_windowed);
        return 0;
    }
    if (want_self) {
        return run_self_test(want_windowed);
    }
    if (want_validate) {
        return run_validate_source();
    }
    if (!ack_live) {
        printf("metal_native_present_probe: MODE=live gpu_calls=0 state=refused "
               "reason=missing_i_understand_live_gpu\n");
        print_env_summary();
        return 3;
    }
    /* The offline pure-CPU binary never owns a Metal/AppKit device path. Even
     * with the explicit acknowledgement token, fail closed: the real framework
     * module is build/static-check only and is never executed by offline tests. */
    printf("metal_native_present_probe: MODE=live gpu_calls=0 state=refused "
           "reason=offline_cpu_probe_only\n");
    print_env_summary();
    return 4;
}
