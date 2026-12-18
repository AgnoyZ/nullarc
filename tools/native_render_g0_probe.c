/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * native_render_g0_probe.c - Standalone GFX11 IP_GFX Offscreen PM4 Render Probe (Items 116 / 118).
 *
 * Default mode (--dry-run or no flags):
 *   - ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions, ZERO WindowServer touches.
 *   - Constructs a complete SW_LINEAR fullscreen-triangle solid-color GFX11 IP_GFX render IB
 *     using the checked-in Wave32 ACO NGG-VS + PS blobs, validates it via
 *     nvmtl_pm4_gfx11_render_validate_ib(), prints expected pixel bytes & IB diagnostics,
 *     and exits 0.
 *
 * Stage G0B --live mode (strictly gated behind BOTH --live AND --i-understand-live-gpu):
 *   - Pre-flight live safety snapshot: reads WindowServer PID via CTL_KERN/KERN_PROC and all 5
 *     Phx/PhxAMDFB fault sysctls (debug.phx_pm_errors, debug.phx_hang_kills,
 *     debug.phx_soft_resets, debug.phx_uma_vram_faults, debug.phxfb_zc_faults); refuses
 *     immediately (0 GPU submissions) if WindowServer is missing or any fault counter != 0.
 *   - Opens unprivileged PhxBringup user client via nvmtl_phxn_c_open(), verifies
 *     PHXN_SEL_QUERYINFO kext_build == 36 (refuses otherwise with 0 GPU submissions).
 *   - Allocates 3 low-window VMID B GTT CPU-mappable BOs (4 KiB aligned, verifying
 *     gpu_va % 256 == 0): ISA BO (4 KiB), Color Target BO (pitch * height rounded to 4 KiB),
 *     and IB BO (4 KiB).
 *   - Pre-fills Color Target BO with deterministic background/sentinel bytes (0xDEADBEEF for
 *     opaque or packed --bg R,G,B,A for blend tests; row padding always filled with sentinel
 *     bytes 0xA5 to detect OOB pitch corruption).
 *   - Encodes & validates the GFX11 IP_GFX render IB strictly via
 *     nvmtl_pm4_gfx11_render_validate_ib() BEFORE copying to the IB BO.
 *   - Submits on NVMTL_PM4_IP_GFX (PHX_AMDGPU_HW_IP_GFX = 0) via selector 7 and waits via
 *     selector 8 (global seqno across GFX + Compute rings) with bounded --timeout-ms.
 *   - Post-flight health check (WindowServer PID + all 5 fault sysctls unchanged) and full
 *     pixel-by-pixel + row-padding readback verification.
 *   - Guaranteed teardown: frees all BOs, asserts nvmtl_phxn_c_bo_live_count() == 0, closes
 *     the PhxBringup connection on every exit path.
 *
 * Pure-C readback helpers can be included directly into unit tests via:
 *   #define NVMTL_G0_PROBE_TEST_HELPERS_ONLY
 *   #include "../tools/native_render_g0_probe.c"
 * without pulling in IOKit or main().
 */
#include "nvmtl_pm4_gfx11_render.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================================================================== *
 * Pure-C Pixel Expectation, Blend Math, Packing & Readback Verification Helpers (testable offline under ASan+UBSan)  *
 * ================================================================================================================== */

#define NVMTL_G0_OPAQUE_SENTINEL_U32 0xDEADBEEFu
#define NVMTL_G0_PAD_SENTINEL_BYTE   0xA5u

static inline float nvmtl_g0_clamp01(float x)
{
    if (isnan(x) || x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return x;
}

/* Quantize normalized float [0..1] to 8-bit UNORM with exact round-half-up: floor(x * 255.0 + 0.5). */
static inline uint8_t nvmtl_g0_unorm8(float x)
{
    const double c = (double)nvmtl_g0_clamp01(x);
    const double scaled = floor(c * 255.0 + 0.5);
    if (scaled <= 0.0) return 0u;
    if (scaled >= 255.0) return 255u;
    return (uint8_t)scaled;
}

/* Pack 8-bit logical RGBA channels into a 32-bit little-endian pixel word in memory order:
 *   RGBA8_UNORM: byte0=R, byte1=G, byte2=B, byte3=A
 *   BGRA8_UNORM: byte0=B, byte1=G, byte2=R, byte3=A
 */
static inline uint32_t nvmtl_g0_pack_pixel(nvmtl_gfx11_rt_format fmt,
                                           uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) {
        return ((uint32_t)b) | ((uint32_t)g << 8) | ((uint32_t)r << 16) | ((uint32_t)a << 24);
    }
    return ((uint32_t)r) | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

/* Unpack a 32-bit little-endian memory pixel word into logical RGBA8 channels. */
static inline void nvmtl_g0_unpack_pixel(nvmtl_gfx11_rt_format fmt, uint32_t px,
                                         uint8_t rgba_out[4])
{
    const uint8_t c0 = (uint8_t)(px & 0xFFu);
    const uint8_t c1 = (uint8_t)((px >> 8) & 0xFFu);
    const uint8_t c2 = (uint8_t)((px >> 16) & 0xFFu);
    const uint8_t c3 = (uint8_t)((px >> 24) & 0xFFu);
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) {
        rgba_out[0] = c2; /* R */
        rgba_out[1] = c1; /* G */
        rgba_out[2] = c0; /* B */
        rgba_out[3] = c3; /* A */
    } else {
        rgba_out[0] = c0; /* R */
        rgba_out[1] = c1; /* G */
        rgba_out[2] = c2; /* B */
        rgba_out[3] = c3; /* A */
    }
}

/* Compute the expected packed 32-bit pixel word for (fmt, blend, bg_rgba, fg_rgba).
 * Matches GFX11 CB_BLEND0_CONTROL presets (NVMTL_S_028C70_BLEND_CLAMP=1, UNORM8):
 *   - OPAQUE:          out = clamp(src)
 *   - PREMUL_SRCOVER:  out_rgb = clamp(src_rgb + dst_rgb * (1 - src_a))
 *                      out_a   = clamp(src_a   + dst_a   * (1 - src_a))
 *   - SRC_ALPHA_OVER:  out_rgb = clamp(src_rgb * src_a + dst_rgb * (1 - src_a))
 *                      out_a   = clamp(src_a   + dst_a   * (1 - src_a))
 * Note: background dst is quantized to UNORM8 first because the GPU reads the pre-filled
 * 8-bit UNORM render target buffer before blending.
 */
static inline uint32_t nvmtl_g0_expected_pixel(nvmtl_gfx11_rt_format fmt,
                                               nvmtl_gfx11_blend_mode blend,
                                               const float bg_rgba[4],
                                               const float fg_rgba[4],
                                               uint8_t expected_rgba_out[4])
{
    const float sr = nvmtl_g0_clamp01(fg_rgba[0]);
    const float sg = nvmtl_g0_clamp01(fg_rgba[1]);
    const float sb = nvmtl_g0_clamp01(fg_rgba[2]);
    const float sa = nvmtl_g0_clamp01(fg_rgba[3]);

    float dr = 0.0f, dg = 0.0f, db = 0.0f, da = 0.0f;
    if (bg_rgba) {
        dr = (float)nvmtl_g0_unorm8(bg_rgba[0]) / 255.0f;
        dg = (float)nvmtl_g0_unorm8(bg_rgba[1]) / 255.0f;
        db = (float)nvmtl_g0_unorm8(bg_rgba[2]) / 255.0f;
        da = (float)nvmtl_g0_unorm8(bg_rgba[3]) / 255.0f;
    }

    float or_f = sr, og_f = sg, ob_f = sb, oa_f = sa;
    if (blend == NVMTL_GFX11_BLEND_PREMUL_SRCOVER) {
        const float inv_sa = 1.0f - sa;
        or_f = nvmtl_g0_clamp01(sr + dr * inv_sa);
        og_f = nvmtl_g0_clamp01(sg + dg * inv_sa);
        ob_f = nvmtl_g0_clamp01(sb + db * inv_sa);
        oa_f = nvmtl_g0_clamp01(sa + da * inv_sa);
    } else if (blend == NVMTL_GFX11_BLEND_SRC_ALPHA_OVER) {
        const float inv_sa = 1.0f - sa;
        or_f = nvmtl_g0_clamp01(sr * sa + dr * inv_sa);
        og_f = nvmtl_g0_clamp01(sg * sa + dg * inv_sa);
        ob_f = nvmtl_g0_clamp01(sb * sa + db * inv_sa);
        oa_f = nvmtl_g0_clamp01(sa + da * inv_sa);
    }

    const uint8_t r8 = nvmtl_g0_unorm8(or_f);
    const uint8_t g8 = nvmtl_g0_unorm8(og_f);
    const uint8_t b8 = nvmtl_g0_unorm8(ob_f);
    const uint8_t a8 = nvmtl_g0_unorm8(oa_f);
    if (expected_rgba_out) {
        expected_rgba_out[0] = r8;
        expected_rgba_out[1] = g8;
        expected_rgba_out[2] = b8;
        expected_rgba_out[3] = a8;
    }
    return nvmtl_g0_pack_pixel(fmt, r8, g8, b8, a8);
}

/* Pre-fill a SW_LINEAR color target surface:
 *   - Active pixels [0..width) x [0..height) receive `active_pixel` (either 0xDEADBEEF sentinel
 *     for opaque overwrite proof or packed background color for blend tests).
 *   - Row padding bytes [width*4..pitch_bytes) on every row receive `pad_byte` (0xA5) so
 *     readback can prove zero OOB pitch corruption.
 */
static inline void nvmtl_g0_prefill_surface(uint8_t *buf, uint32_t width, uint32_t height,
                                            uint32_t pitch_bytes, uint32_t active_pixel,
                                            uint8_t pad_byte)
{
    if (!buf || width == 0u || height == 0u || pitch_bytes < width * 4u) return;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;
    for (uint32_t y = 0u; y < height; y++) {
        uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        uint32_t *px = (uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++) {
            px[x] = active_pixel;
        }
        if (pad_bytes > 0u) {
            memset(row + row_bytes, (int)pad_byte, (size_t)pad_bytes);
        }
    }
}

typedef struct {
    uint64_t total_pixels;
    uint64_t exact_matches;
    uint64_t within_tol_matches;
    uint64_t mismatches;
    uint32_t max_channel_delta;
    int      has_mismatch;
    uint32_t first_bad_x;
    uint32_t first_bad_y;
    uint32_t first_bad_got;
    uint32_t first_bad_want;

    uint64_t pad_bytes_checked;
    uint64_t pad_corruptions;
    int      has_pad_corruption;
    uint32_t first_pad_y;
    uint32_t first_pad_off;
    uint8_t  first_pad_got;
    uint8_t  first_pad_want;
} nvmtl_g0_readback_report;

/* Verify every pixel in [0..width) x [0..height) against `expected_pixel` within per-channel
 * `tol_lsb`, and optionally check every row-padding byte in [width*4..pitch_bytes) against
 * `pad_byte`. Returns 1 when 0 pixel mismatches AND 0 padding corruptions occurred, else 0. */
static inline int nvmtl_g0_verify_surface(const uint8_t *buf, uint32_t width, uint32_t height,
                                          uint32_t pitch_bytes, nvmtl_gfx11_rt_format fmt,
                                          uint32_t expected_pixel, uint32_t tol_lsb,
                                          int check_padding, uint8_t pad_byte,
                                          nvmtl_g0_readback_report *out)
{
    nvmtl_g0_readback_report rep;
    memset(&rep, 0, sizeof rep);
    if (!buf || width == 0u || height == 0u || pitch_bytes < width * 4u) {
        if (out) *out = rep;
        return 0;
    }

    uint8_t want_rgba[4];
    nvmtl_g0_unpack_pixel(fmt, expected_pixel, want_rgba);

    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;

    for (uint32_t y = 0u; y < height; y++) {
        const uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        const uint32_t *px = (const uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++) {
            const uint32_t got = px[x];
            rep.total_pixels++;
            if (got == expected_pixel) {
                rep.exact_matches++;
                rep.within_tol_matches++;
            } else {
                uint8_t got_rgba[4];
                nvmtl_g0_unpack_pixel(fmt, got, got_rgba);
                uint32_t max_d = 0u;
                for (int c = 0; c < 4; c++) {
                    const uint32_t d = (got_rgba[c] >= want_rgba[c])
                                           ? (uint32_t)(got_rgba[c] - want_rgba[c])
                                           : (uint32_t)(want_rgba[c] - got_rgba[c]);
                    if (d > max_d) max_d = d;
                }
                if (max_d > rep.max_channel_delta) rep.max_channel_delta = max_d;
                if (max_d <= tol_lsb) {
                    rep.within_tol_matches++;
                } else {
                    rep.mismatches++;
                    if (!rep.has_mismatch) {
                        rep.has_mismatch = 1;
                        rep.first_bad_x = x;
                        rep.first_bad_y = y;
                        rep.first_bad_got = got;
                        rep.first_bad_want = expected_pixel;
                    }
                }
            }
        }
        if (check_padding && pad_bytes > 0u) {
            const uint8_t *pad = row + row_bytes;
            for (uint32_t p = 0u; p < pad_bytes; p++) {
                rep.pad_bytes_checked++;
                if (pad[p] != pad_byte) {
                    rep.pad_corruptions++;
                    if (!rep.has_pad_corruption) {
                        rep.has_pad_corruption = 1;
                        rep.first_pad_y = y;
                        rep.first_pad_off = row_bytes + p;
                        rep.first_pad_got = pad[p];
                        rep.first_pad_want = pad_byte;
                    }
                }
            }
        }
    }

    if (out) *out = rep;
    return (rep.mismatches == 0u && rep.pad_corruptions == 0u) ? 1 : 0;
}

static inline uint32_t nvmtl_g0_align_up_u32(uint32_t v, uint32_t a)
{
    if (!a) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint64_t nvmtl_g0_align_up_u64(uint64_t v, uint64_t a)
{
    if (!a) return v;
    return (v + a - 1u) & ~(a - 1u);
}

/* ================================================================================================================== *
 * Standalone Probe Binary (omitted when included with NVMTL_G0_PROBE_TEST_HELPERS_ONLY for offline unit tests)       *
 * ================================================================================================================== */
#ifndef NVMTL_G0_PROBE_TEST_HELPERS_ONLY

#include "nvmtl_pm4_phxn_c.h"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Exit codes for Stage G0B probe:
 *   0  PASS
 *   1  IB encode / validation failure
 *   2  CLI argument error
 *   3  Refused --live without --i-understand-live-gpu (0 IOKit calls)
 *   4  Pre-flight build / ABI / euid safety refusal (0 GPU submissions)
 *   5  PhxBringup open / BO allocation / mapping / teardown failure
 *   7  IP_GFX submission or WAITSEQ timeout/failure
 *   8  Pixel readback mismatch or row-padding corruption
 *   9  Pre-flight or post-flight fault counter / WindowServer PID drift
 */
#define PROBE_EXIT_OK              0
#define PROBE_EXIT_ENCODE          1
#define PROBE_EXIT_ARGS            2
#define PROBE_EXIT_LIVE_NO_ACK     3
#define PROBE_EXIT_PREFLIGHT_BUILD 4
#define PROBE_EXIT_TRANSPORT_BO    5
#define PROBE_EXIT_SUBMIT_WAIT     7
#define PROBE_EXIT_READBACK        8
#define PROBE_EXIT_HEALTH_DRIFT    9

#define PROBE_EXPECTED_KEXT_BUILD  36u
#define PROBE_ISA_BO_BYTES         4096ull
#define PROBE_IB_BO_BYTES          4096ull
#define PROBE_VS_ISA_OFFSET        0x000u
#define PROBE_PS_ISA_OFFSET        0x100u
#define PROBE_DEFAULT_TIMEOUT_MS   2000u
#define PROBE_GTT_DOMAIN           2u /* PHX_AMDGPU_GEM_DOMAIN_GTT */

/* Live PhxBringup v2 build 36 + PhxAMDFB fault counters (identical to air_nir_live_probe.c / native_compute_probe.cpp). */
static const char *const k_fault_sysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
#define PROBE_FAULT_COUNT ((int)(sizeof(k_fault_sysctls) / sizeof(k_fault_sysctls[0])))

typedef struct {
    pid_t    ws_pid;
    uint64_t fault[PROBE_FAULT_COUNT];
    int      ok;
} probe_health_snapshot;

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0u;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, NULL, 0) != 0) return 0;
    *out = v;
    return 1;
}

static pid_t find_windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0u;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0u) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, NULL, 0) != 0) {
        free(procs);
        return 0;
    }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(procs[i].kp_proc.p_comm, "WindowServer") == 0) {
            found = procs[i].kp_proc.p_pid;
            break;
        }
    }
    free(procs);
    return found;
}

static probe_health_snapshot take_health_snapshot(void)
{
    probe_health_snapshot s;
    memset(&s, 0, sizeof s);
    s.ws_pid = find_windowserver_pid();
    s.ok = (s.ws_pid != 0);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        s.ok = s.ok && read_sysctl_u64(k_fault_sysctls[i], &s.fault[i]);
    }
    return s;
}

static void print_health_snapshot(const char *tag, const probe_health_snapshot *s)
{
    printf("  %s: euid=%u WindowServer=%d", tag, (unsigned)geteuid(), (int)s->ws_pid);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        printf(" %s=%llu", k_fault_sysctls[i] + 6, (unsigned long long)s->fault[i]);
    }
    printf("\n");
}

static int health_faults_zero(const probe_health_snapshot *s)
{
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (s->fault[i] != 0u) return 0;
    }
    return 1;
}

static int health_drifted(const probe_health_snapshot *base, const probe_health_snapshot *now, const char *when)
{
    if (!now->ok) {
        fprintf(stderr, "native_render_g0_probe: %s: failed to read health counters -- aborting\n", when);
        return 1;
    }
    int moved = 0;
    if (now->ws_pid != base->ws_pid) {
        fprintf(stderr, "native_render_g0_probe: %s: WindowServer PID changed %d -> %d -- aborting\n",
                when, (int)base->ws_pid, (int)now->ws_pid);
        moved = 1;
    }
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (now->fault[i] != base->fault[i]) {
            fprintf(stderr, "native_render_g0_probe: %s: fault counter %s moved %llu -> %llu -- aborting\n",
                    when, k_fault_sysctls[i],
                    (unsigned long long)base->fault[i],
                    (unsigned long long)now->fault[i]);
            moved = 1;
        }
    }
    return moved;
}

static uint64_t mono_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *fmt_name(nvmtl_gfx11_rt_format fmt)
{
    return (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) ? "BGRA8_UNORM" : "RGBA8_UNORM";
}

static const char *blend_name(nvmtl_gfx11_blend_mode blend)
{
    switch (blend) {
    case NVMTL_GFX11_BLEND_OPAQUE:         return "opaque";
    case NVMTL_GFX11_BLEND_PREMUL_SRCOVER: return "premul";
    case NVMTL_GFX11_BLEND_SRC_ALPHA_OVER: return "srcalpha";
    default:                               return "unknown";
    }
}

static const char *pkt3_op_name(uint32_t op)
{
    switch (op) {
    case NVMTL_GFX11_PKT3_NOP:                    return "NOP";
    case NVMTL_GFX11_PKT3_CONTEXT_CONTROL:        return "CONTEXT_CONTROL";
    case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:        return "DRAW_INDEX_AUTO";
    case NVMTL_GFX11_PKT3_NUM_INSTANCES:          return "NUM_INSTANCES";
    case NVMTL_GFX11_PKT3_EVENT_WRITE:            return "EVENT_WRITE";
    case NVMTL_GFX11_PKT3_RELEASE_MEM:            return "RELEASE_MEM";
    case NVMTL_GFX11_PKT3_ACQUIRE_MEM:            return "ACQUIRE_MEM";
    case NVMTL_GFX11_PKT3_SET_CONTEXT_REG:        return "SET_CONTEXT_REG";
    case NVMTL_GFX11_PKT3_SET_SH_REG:             return "SET_SH_REG";
    case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:        return "SET_UCONFIG_REG";
    case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX:  return "SET_UCONFIG_REG_INDEX";
    default:                                      return "UNKNOWN";
    }
}

static void dump_ib(const uint32_t *ib, size_t ndw, int verbose)
{
    size_t pos = 0u;
    uint32_t pkt_idx = 0u;

    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && count == 0x3FFFu) ? 0u : (count + 1u);

        if (verbose) {
            printf("  [%03u] dw=%03zu %-22s hdr=0x%08X payload=%u",
                   pkt_idx, pos, pkt3_op_name(op), hdr, payload);
            if ((op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG ||
                 op == NVMTL_GFX11_PKT3_SET_SH_REG ||
                 op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
                 op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) && payload >= 2u) {
                const uint32_t raw_idx = ib[pos + 1u];
                const uint32_t reg_off = raw_idx & 0xFFFFu;
                const uint32_t base = (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) ? NVMTL_GFX11_CONTEXT_REG_BASE
                                    : (op == NVMTL_GFX11_PKT3_SET_SH_REG)      ? NVMTL_GFX11_SH_REG_BASE
                                                                               : NVMTL_GFX11_UCONFIG_REG_BASE;
                const uint32_t reg_addr = base + (reg_off << 2);
                const uint32_t idx_sel = raw_idx >> 28;
                printf(" reg=0x%06X", reg_addr);
                if (idx_sel) printf("(idx=%u)", idx_sel);
                printf(" vals=[");
                for (uint32_t i = 0u; i < payload - 1u; i++) {
                    printf("%s0x%08X", i ? "," : "", ib[pos + 2u + i]);
                }
                printf("]");
            } else {
                for (uint32_t i = 0u; i < payload; i++) {
                    printf(" w%u=0x%08X", i + 1u, ib[pos + 1u + i]);
                }
            }
            printf("\n");
        }

        pos += 1u + (size_t)payload;
        pkt_idx++;
    }
}

typedef struct {
    const char            *name;
    uint32_t               width;
    uint32_t               height;
    uint32_t               pitch_bytes; /* 0 -> auto 256B aligned */
    nvmtl_gfx11_rt_format  fmt;
    nvmtl_gfx11_blend_mode blend;
    float                  fg_rgba[4];
    float                  bg_rgba[4];
    int                    tol_override; /* -1 -> default (0 opaque, 1 blend) */
} live_render_case;

static int run_single_live_case(nvmtl_phxn_c *conn, uint32_t ctx_id,
                                const probe_health_snapshot *base_health,
                                const live_render_case *tc,
                                uint32_t timeout_ms, int check_padding, int verbose)
{
    int rc = PROBE_EXIT_TRANSPORT_BO;
    uint32_t isa_handle = 0u, rt_handle = 0u, ib_handle = 0u;
    uint64_t isa_va = 0ull, rt_va = 0ull, ib_va = 0ull;
    uint64_t isa_sz = 0ull, rt_sz = 0ull, ib_sz = 0ull;

    const uint32_t row_bytes = tc->width * 4u;
    const uint32_t pitch_bytes = tc->pitch_bytes
                                     ? tc->pitch_bytes
                                     : nvmtl_g0_align_up_u32(row_bytes, NVMTL_GFX11_RT_PITCH_ALIGN);
    const uint64_t rt_bytes = (uint64_t)pitch_bytes * (uint64_t)tc->height;
    const uint64_t rt_alloc_bytes = nvmtl_g0_align_up_u64(rt_bytes, 4096ull);

    if (tc->width == 0u || tc->height == 0u ||
        tc->width > NVMTL_GFX11_RT_MAX_DIM || tc->height > NVMTL_GFX11_RT_MAX_DIM ||
        pitch_bytes < row_bytes || (pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0u) {
        fprintf(stderr, "LIVE [%s] FAIL invalid target geometry %ux%u pitch=%u\n",
                tc->name, tc->width, tc->height, pitch_bytes);
        return PROBE_EXIT_ARGS;
    }

    /* 1. Allocate 3 low-window VMID B CPU-mappable GTT BOs (4 KiB aligned). */
    if (!nvmtl_phxn_c_bo_alloc(conn, PROBE_ISA_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0,
                               &isa_handle, &isa_va, &isa_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL ISA BO allocation\n", tc->name);
        goto cleanup;
    }
    if (!nvmtl_phxn_c_bo_alloc(conn, rt_alloc_bytes, 4096u, PROBE_GTT_DOMAIN, 0,
                               &rt_handle, &rt_va, &rt_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL Color Target BO allocation (%llu bytes)\n",
                tc->name, (unsigned long long)rt_alloc_bytes);
        goto cleanup;
    }
    if (!nvmtl_phxn_c_bo_alloc(conn, PROBE_IB_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0,
                               &ib_handle, &ib_va, &ib_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL IB BO allocation\n", tc->name);
        goto cleanup;
    }

    if ((isa_va % 256ull) != 0ull || (rt_va % 256ull) != 0ull || (ib_va % 256ull) != 0ull) {
        fprintf(stderr, "LIVE [%s] FAIL BO GPU VA not 256-byte aligned (isa=0x%llX rt=0x%llX ib=0x%llX)\n",
                tc->name, (unsigned long long)isa_va, (unsigned long long)rt_va, (unsigned long long)ib_va);
        goto cleanup;
    }

    uint8_t *isa_cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, isa_handle);
    uint8_t *rt_cpu  = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, rt_handle);
    uint8_t *ib_cpu  = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ib_handle);
    if (!isa_cpu || !rt_cpu || !ib_cpu) {
        fprintf(stderr, "LIVE [%s] FAIL missing CPU mapping on allocated BO\n", tc->name);
        goto cleanup;
    }

    /* 2. Upload reference Wave32 ACO NGG-VS (+0x000) and PS (+0x100) into ISA BO. */
    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);
    if ((size_t)vs_ref.ndw * 4u > PROBE_PS_ISA_OFFSET ||
        (size_t)PROBE_PS_ISA_OFFSET + (size_t)ps_ref.ndw * 4u > PROBE_ISA_BO_BYTES) {
        fprintf(stderr, "LIVE [%s] FAIL reference shader ISA exceeds 4 KiB ISA BO layout\n", tc->name);
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    memset(isa_cpu, 0, (size_t)PROBE_ISA_BO_BYTES);
    memcpy(isa_cpu + PROBE_VS_ISA_OFFSET, vs_ref.dwords, (size_t)vs_ref.ndw * sizeof(uint32_t));
    memcpy(isa_cpu + PROBE_PS_ISA_OFFSET, ps_ref.dwords, (size_t)ps_ref.ndw * sizeof(uint32_t));

    /* 3. Pre-fill Color Target BO with sentinel/background + row-padding sentinels. */
    const uint32_t prefill_px = (tc->blend == NVMTL_GFX11_BLEND_OPAQUE)
                                    ? NVMTL_G0_OPAQUE_SENTINEL_U32
                                    : nvmtl_g0_pack_pixel(tc->fmt,
                                                          nvmtl_g0_unorm8(tc->bg_rgba[0]),
                                                          nvmtl_g0_unorm8(tc->bg_rgba[1]),
                                                          nvmtl_g0_unorm8(tc->bg_rgba[2]),
                                                          nvmtl_g0_unorm8(tc->bg_rgba[3]));
    memset(rt_cpu, 0, (size_t)rt_alloc_bytes);
    nvmtl_g0_prefill_surface(rt_cpu, tc->width, tc->height, pitch_bytes,
                             prefill_px, NVMTL_G0_PAD_SENTINEL_BYTE);

    /* 4. Encode render IB using real VMID B BO GPU VAs and strictly validate BEFORE submit. */
    const uint64_t vs_va = isa_va + PROBE_VS_ISA_OFFSET;
    const uint64_t ps_va = isa_va + PROBE_PS_ISA_OFFSET;
    nvmtl_gfx11_rt_desc rt_desc;
    rt_desc.gpu_va = rt_va;
    rt_desc.width = tc->width;
    rt_desc.height = tc->height;
    rt_desc.pitch_bytes = pitch_bytes;
    rt_desc.format = tc->fmt;

    nvmtl_gfx11_render_draw_desc draw;
    nvmtl_gfx11_render_status st = nvmtl_gfx11_init_solid_fullscreen_draw(
        &draw, &rt_desc, tc->blend, vs_va, ps_va, tc->fg_rgba);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL draw init: %s\n", tc->name, nvmtl_gfx11_render_status_name(st));
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    uint32_t ib_words[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
    st = nvmtl_gfx11_encode_render_ib(&ib, &draw);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL encode IB: %s\n", tc->name, nvmtl_gfx11_render_status_name(st));
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    nvmtl_gfx11_validate_info vinfo;
    st = nvmtl_pm4_gfx11_render_validate_ib(ib.buf, ib.ndw, &vinfo);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL IB validation at dw=%u: %s (refusing submit)\n",
                tc->name, vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    if (ib.ndw * sizeof(uint32_t) > PROBE_IB_BO_BYTES) {
        fprintf(stderr, "LIVE [%s] FAIL IB (%zu bytes) exceeds IB BO (%llu bytes)\n",
                tc->name, ib.ndw * sizeof(uint32_t), (unsigned long long)PROBE_IB_BO_BYTES);
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    if (verbose) {
        printf("LIVE [%s] packet_dump (ndw=%zu):\n", tc->name, ib.ndw);
        dump_ib(ib.buf, ib.ndw, 1);
    }

    memset(ib_cpu, 0, (size_t)PROBE_IB_BO_BYTES);
    memcpy(ib_cpu, ib.buf, ib.ndw * sizeof(uint32_t));
    __sync_synchronize();

    /* 5. Submit on IP_GFX (PHX_AMDGPU_HW_IP_GFX = 0) & bounded WAITSEQ. */
    const uint64_t t0_ns = mono_time_ns();
    uint64_t seqno = 0ull;
    if (!nvmtl_phxn_c_submit(conn, ctx_id, ib_va, (uint32_t)ib.ndw, NVMTL_PM4_IP_GFX, &seqno)) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_SUBMIT(IP_GFX)\n", tc->name);
        rc = PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }

    const uint64_t timeout_ns = (uint64_t)timeout_ms * 1000000ull;
    int retired = 0;
    if (!nvmtl_phxn_c_wait_seq(conn, seqno, timeout_ns, &retired) || !retired) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_WAITSEQ did not retire within %u ms (seq=%llu)\n",
                tc->name, timeout_ms, (unsigned long long)seqno);
        rc = PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    const uint64_t t1_ns = mono_time_ns();
    const double elapsed_ms = (double)(t1_ns - t0_ns) / 1e6;

    /* 6. Post-flight health check immediately after wait. */
    const probe_health_snapshot post = take_health_snapshot();
    if (health_drifted(base_health, &post, "post-submit")) {
        rc = PROBE_EXIT_HEALTH_DRIFT;
        goto cleanup;
    }

    /* 7. Full pixel-by-pixel + row-padding readback verification. */
    __sync_synchronize();
    uint8_t expect_rgba[4];
    const uint32_t expected_px = nvmtl_g0_expected_pixel(tc->fmt, tc->blend,
                                                         tc->bg_rgba, tc->fg_rgba, expect_rgba);
    const uint32_t tol = (tc->tol_override >= 0)
                             ? (uint32_t)tc->tol_override
                             : ((tc->blend == NVMTL_GFX11_BLEND_OPAQUE) ? 0u : 1u);

    nvmtl_g0_readback_report rep;
    const int ok = nvmtl_g0_verify_surface(rt_cpu, tc->width, tc->height, pitch_bytes, tc->fmt,
                                           expected_px, tol, check_padding,
                                           NVMTL_G0_PAD_SENTINEL_BYTE, &rep);

    printf("LIVE [%s] %s %ux%u pitch=%uB %s %s seq=%llu gpu=%.3fms "
           "pixels=%llu exact=%llu within_tol=%llu(tol=%u) max_delta=%u "
           "want=0x%08X(RGBA=%u,%u,%u,%u)",
           tc->name, ok ? "PASS" : "FAIL",
           tc->width, tc->height, pitch_bytes, fmt_name(tc->fmt), blend_name(tc->blend),
           (unsigned long long)seqno, elapsed_ms,
           (unsigned long long)rep.total_pixels,
           (unsigned long long)rep.exact_matches,
           (unsigned long long)rep.within_tol_matches, tol, rep.max_channel_delta,
           expected_px, expect_rgba[0], expect_rgba[1], expect_rgba[2], expect_rgba[3]);
    if (check_padding && rep.pad_bytes_checked > 0u) {
        printf(" pad_checked=%llu pad_corrupt=%llu",
               (unsigned long long)rep.pad_bytes_checked,
               (unsigned long long)rep.pad_corruptions);
    }
    if (rep.has_mismatch) {
        printf(" first_mismatch=(%u,%u got=0x%08X want=0x%08X)",
               rep.first_bad_x, rep.first_bad_y, rep.first_bad_got, rep.first_bad_want);
    }
    if (rep.has_pad_corruption) {
        printf(" first_pad_corrupt=(y=%u off=%u got=0x%02X want=0x%02X)",
               rep.first_pad_y, rep.first_pad_off, rep.first_pad_got, rep.first_pad_want);
    }
    printf("\n");

    rc = ok ? PROBE_EXIT_OK : PROBE_EXIT_READBACK;

cleanup:
    if (ib_handle && !nvmtl_phxn_c_bo_free(conn, ib_handle)) {
        fprintf(stderr, "LIVE [%s] WARN failed to free IB BO handle=%u\n", tc->name, ib_handle);
        if (rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    }
    if (rt_handle && !nvmtl_phxn_c_bo_free(conn, rt_handle)) {
        fprintf(stderr, "LIVE [%s] WARN failed to free Color Target BO handle=%u\n", tc->name, rt_handle);
        if (rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    }
    if (isa_handle && !nvmtl_phxn_c_bo_free(conn, isa_handle)) {
        fprintf(stderr, "LIVE [%s] WARN failed to free ISA BO handle=%u\n", tc->name, isa_handle);
        if (rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    }
    return rc;
}

static int run_live(const live_render_case *single_case, int suite_mode,
                    uint32_t timeout_ms, int check_padding, int verbose)
{
    /* 1. Pre-flight live safety snapshot BEFORE opening IOKit or touching GPU. */
    const probe_health_snapshot pre = take_health_snapshot();
    if (!pre.ok) {
        fprintf(stderr, "native_render_g0_probe: REFUSED --live: unable to read WindowServer PID or Phx fault sysctls (0 GPU submissions)\n");
        return PROBE_EXIT_HEALTH_DRIFT;
    }
    printf("native_render_g0_probe: Stage G0B LIVE IP_GFX run starting\n");
    print_health_snapshot("preflight", &pre);
    if (!health_faults_zero(&pre)) {
        fprintf(stderr, "native_render_g0_probe: REFUSED --live: non-zero Phx fault counter before start (0 GPU submissions)\n");
        return PROBE_EXIT_HEALTH_DRIFT;
    }

    /* 2. Open PhxBringup user client & verify kext_build == 36 via QUERYINFO. */
    nvmtl_phxn_c *conn = NULL;
    char err[160] = "";
    if (!nvmtl_phxn_c_open(&conn, err, sizeof err)) {
        fprintf(stderr, "native_render_g0_probe: nvmtl_phxn_c_open failed: %s\n", err[0] ? err : "unknown");
        return PROBE_EXIT_TRANSPORT_BO;
    }

    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(conn, &info)) {
        fprintf(stderr, "native_render_g0_probe: PHXN_SEL_QUERYINFO failed\n");
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_TRANSPORT_BO;
    }
    printf("  phxn_info: abi_version=%u kext_build=%u vmid=%u va_low=0x%llX..0x%llX\n",
           info.abi_version, info.kext_build, info.vmid,
           (unsigned long long)info.va_low_first, (unsigned long long)info.va_low_last);
    if (info.kext_build != PROBE_EXPECTED_KEXT_BUILD) {
        fprintf(stderr, "native_render_g0_probe: REFUSED --live: kext_build=%u, expected %u (0 GPU submissions)\n",
                info.kext_build, PROBE_EXPECTED_KEXT_BUILD);
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_PREFLIGHT_BUILD;
    }

    uint32_t ctx_id = 0u;
    if (!nvmtl_phxn_c_ctx_id(conn, &ctx_id)) {
        fprintf(stderr, "native_render_g0_probe: missing PhxNativeABI context id\n");
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_TRANSPORT_BO;
    }

    /* 3. Execute single case or compact 4-case fail-fast suite. */
    int rc = PROBE_EXIT_OK;
    if (suite_mode) {
        const live_render_case suite[4] = {
            {
                .name = "bgra8-opaque",
                .width = 256u, .height = 256u, .pitch_bytes = 0u,
                .fmt = NVMTL_GFX11_RT_BGRA8_UNORM,
                .blend = NVMTL_GFX11_BLEND_OPAQUE,
                .fg_rgba = { 0.25f, 0.50f, 0.75f, 1.00f },
                .bg_rgba = { 0.00f, 0.00f, 0.00f, 0.00f },
                .tol_override = single_case->tol_override,
            },
            {
                .name = "rgba8-opaque",
                .width = 256u, .height = 256u, .pitch_bytes = 0u,
                .fmt = NVMTL_GFX11_RT_RGBA8_UNORM,
                .blend = NVMTL_GFX11_BLEND_OPAQUE,
                .fg_rgba = { 0.25f, 0.50f, 0.75f, 1.00f },
                .bg_rgba = { 0.00f, 0.00f, 0.00f, 0.00f },
                .tol_override = single_case->tol_override,
            },
            {
                .name = "bgra8-premul",
                .width = 256u, .height = 256u, .pitch_bytes = 0u,
                .fmt = NVMTL_GFX11_RT_BGRA8_UNORM,
                .blend = NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                /* Premultiplied src: RGB <= A (0.40, 0.20, 0.10, A=0.50) over non-zero bg */
                .fg_rgba = { 0.40f, 0.20f, 0.10f, 0.50f },
                .bg_rgba = { 0.25f, 0.50f, 0.75f, 1.00f },
                .tol_override = single_case->tol_override,
            },
            {
                .name = "bgra8-srcalpha",
                .width = 256u, .height = 256u, .pitch_bytes = 0u,
                .fmt = NVMTL_GFX11_RT_BGRA8_UNORM,
                .blend = NVMTL_GFX11_BLEND_SRC_ALPHA_OVER,
                /* Straight alpha src: (0.80, 0.40, 0.20, A=0.50) over non-zero bg */
                .fg_rgba = { 0.80f, 0.40f, 0.20f, 0.50f },
                .bg_rgba = { 0.25f, 0.50f, 0.75f, 1.00f },
                .tol_override = single_case->tol_override,
            },
        };
        for (int i = 0; i < 4; i++) {
            rc = run_single_live_case(conn, ctx_id, &pre, &suite[i], timeout_ms, check_padding, verbose);
            if (rc != PROBE_EXIT_OK) break;
        }
    } else {
        rc = run_single_live_case(conn, ctx_id, &pre, single_case, timeout_ms, check_padding, verbose);
    }

    /* 4. Guaranteed teardown: assert 0 live BOs before closing connection. */
    const int live_bos = nvmtl_phxn_c_bo_live_count(conn);
    if (live_bos != 0) {
        fprintf(stderr, "native_render_g0_probe: LEAK CHECK FAILED: nvmtl_phxn_c_bo_live_count=%d (expected 0)\n",
                live_bos);
        if (rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    }
    nvmtl_phxn_c_close(conn);

    /* 5. Final post-flight snapshot after teardown. */
    const probe_health_snapshot final_snap = take_health_snapshot();
    print_health_snapshot("postflight", &final_snap);
    if (rc == PROBE_EXIT_OK && health_drifted(&pre, &final_snap, "post-teardown")) {
        rc = PROBE_EXIT_HEALTH_DRIFT;
    }

    if (rc == PROBE_EXIT_OK) {
        printf("native_render_g0_probe: LIVE PASS (%s, 0 faults, WindowServer=%d unchanged, 0 leaked BOs)\n",
               suite_mode ? "4-case suite" : single_case->name, (int)final_snap.ws_pid);
    }
    return rc;
}

static void print_usage(const char *argv0)
{
    printf("Usage: %s [--dry-run] [--verbose] [--width N] [--height N] [--pitch N]\n"
           "          [--rgba8|--bgra8] [--blend opaque|premul|srcalpha]\n"
           "          [--color R,G,B,A] [--bg R,G,B,A] [--tol N] [--no-pad-check]\n"
           "          [--timeout-ms N] [--suite]\n"
           "          [--live --i-understand-live-gpu]\n"
           "\n"
           "Default mode is strictly --dry-run (0 IOKit calls, 0 GPU submissions).\n"
           "Live hardware execution requires BOTH --live AND --i-understand-live-gpu.\n",
           argv0);
}

int main(int argc, char **argv)
{
    int live_flag = 0;
    int live_ack = 0;
    int suite_mode = 0;
    int verbose = 0;
    int check_padding = 1;
    uint32_t timeout_ms = PROBE_DEFAULT_TIMEOUT_MS;

    live_render_case tc;
    memset(&tc, 0, sizeof tc);
    tc.name = "custom";
    tc.width = 256u;
    tc.height = 256u;
    tc.pitch_bytes = 0u;
    tc.fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
    tc.blend = NVMTL_GFX11_BLEND_OPAQUE;
    tc.fg_rgba[0] = 0.25f; tc.fg_rgba[1] = 0.50f; tc.fg_rgba[2] = 0.75f; tc.fg_rgba[3] = 1.00f;
    tc.bg_rgba[0] = 0.25f; tc.bg_rgba[1] = 0.50f; tc.bg_rgba[2] = 0.75f; tc.bg_rgba[3] = 1.00f;
    tc.tol_override = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return PROBE_EXIT_OK;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            live_flag = 0;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--rgba8") == 0) {
            tc.fmt = NVMTL_GFX11_RT_RGBA8_UNORM;
        } else if (strcmp(argv[i], "--bgra8") == 0) {
            tc.fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            tc.width = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            tc.height = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--pitch") == 0 && i + 1 < argc) {
            tc.pitch_bytes = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--blend") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "opaque") == 0) tc.blend = NVMTL_GFX11_BLEND_OPAQUE;
            else if (strcmp(m, "premul") == 0) tc.blend = NVMTL_GFX11_BLEND_PREMUL_SRCOVER;
            else if (strcmp(m, "srcalpha") == 0) tc.blend = NVMTL_GFX11_BLEND_SRC_ALPHA_OVER;
            else {
                fprintf(stderr, "native_render_g0_probe: unknown blend mode '%s'\n", m);
                return PROBE_EXIT_ARGS;
            }
        } else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%f,%f,%f,%f",
                       &tc.fg_rgba[0], &tc.fg_rgba[1], &tc.fg_rgba[2], &tc.fg_rgba[3]) != 4) {
                fprintf(stderr, "native_render_g0_probe: --color expects R,G,B,A\n");
                return PROBE_EXIT_ARGS;
            }
        } else if (strcmp(argv[i], "--bg") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%f,%f,%f,%f",
                       &tc.bg_rgba[0], &tc.bg_rgba[1], &tc.bg_rgba[2], &tc.bg_rgba[3]) != 4) {
                fprintf(stderr, "native_render_g0_probe: --bg expects R,G,B,A\n");
                return PROBE_EXIT_ARGS;
            }
        } else if (strcmp(argv[i], "--tol") == 0 && i + 1 < argc) {
            long t = strtol(argv[++i], NULL, 10);
            if (t < 0 || t > 255) {
                fprintf(stderr, "native_render_g0_probe: --tol must be in 0..255\n");
                return PROBE_EXIT_ARGS;
            }
            tc.tol_override = (int)t;
        } else if (strcmp(argv[i], "--no-pad-check") == 0) {
            check_padding = 0;
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            if (ms == 0ul || ms > 10000ul) {
                fprintf(stderr, "native_render_g0_probe: --timeout-ms must be in 1..10000\n");
                return PROBE_EXIT_ARGS;
            }
            timeout_ms = (uint32_t)ms;
        } else if (strcmp(argv[i], "--suite") == 0) {
            suite_mode = 1;
        } else if (strcmp(argv[i], "--live") == 0) {
            live_flag = 1;
        } else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) {
            live_ack = 1;
        } else {
            fprintf(stderr, "native_render_g0_probe: unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return PROBE_EXIT_ARGS;
        }
    }

    if (live_flag) {
        if (!live_ack) {
            fprintf(stderr,
                    "native_render_g0_probe: REFUSED --live without --i-understand-live-gpu (0 IOKit calls, 0 GPU submissions).\n");
            return PROBE_EXIT_LIVE_NO_ACK;
        }
        return run_live(&tc, suite_mode, timeout_ms, check_padding, verbose);
    }

    /* Offline --dry-run synthetic VMID B addresses (all 256-byte aligned, canonical 48-bit).
     * Strictly ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions. */
    const uint64_t synthetic_rt_va = 0x0000000100100000ull;
    const uint64_t synthetic_vs_va = 0x0000000100010000ull;
    const uint64_t synthetic_ps_va = 0x0000000100010100ull;
    const uint32_t row_bytes = tc.width * 4u;
    const uint32_t pitch_bytes = tc.pitch_bytes
                                     ? tc.pitch_bytes
                                     : nvmtl_g0_align_up_u32(row_bytes, NVMTL_GFX11_RT_PITCH_ALIGN);

    nvmtl_gfx11_rt_desc rt;
    rt.gpu_va = synthetic_rt_va;
    rt.width = tc.width;
    rt.height = tc.height;
    rt.pitch_bytes = pitch_bytes;
    rt.format = tc.fmt;

    nvmtl_gfx11_render_draw_desc draw;
    nvmtl_gfx11_render_status st = nvmtl_gfx11_init_solid_fullscreen_draw(
        &draw, &rt, tc.blend, synthetic_vs_va, synthetic_ps_va, tc.fg_rgba);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: init draw failed: %s\n",
                nvmtl_gfx11_render_status_name(st));
        return PROBE_EXIT_ENCODE;
    }

    uint32_t ib_words[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));

    st = nvmtl_gfx11_encode_render_ib(&ib, &draw);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: encode IB failed: %s\n",
                nvmtl_gfx11_render_status_name(st));
        return PROBE_EXIT_ENCODE;
    }

    nvmtl_gfx11_validate_info vinfo;
    st = nvmtl_pm4_gfx11_render_validate_ib(ib.buf, ib.ndw, &vinfo);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: IB validation FAILED at dw=%u: %s\n",
                vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        return PROBE_EXIT_ENCODE;
    }

    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);

    uint8_t expect_rgba[4];
    const uint32_t expected_px = nvmtl_g0_expected_pixel(tc.fmt, tc.blend,
                                                         tc.bg_rgba, tc.fg_rgba, expect_rgba);

    printf("native_render_g0_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)\n");
    printf("  target: %ux%u pitch=%uB format=%s blend=%s rt_va=0x%012llX\n",
           rt.width, rt.height, rt.pitch_bytes, fmt_name(rt.format), blend_name(tc.blend),
           (unsigned long long)rt.gpu_va);
    printf("  color:  fg=RGBA(%.3f, %.3f, %.3f, %.3f) bg=RGBA(%.3f, %.3f, %.3f, %.3f) expect=0x%08X(RGBA=%u,%u,%u,%u)\n",
           tc.fg_rgba[0], tc.fg_rgba[1], tc.fg_rgba[2], tc.fg_rgba[3],
           tc.bg_rgba[0], tc.bg_rgba[1], tc.bg_rgba[2], tc.bg_rgba[3],
           expected_px, expect_rgba[0], expect_rgba[1], expect_rgba[2], expect_rgba[3]);
    printf("  ngg_vs: va=0x%012llX ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X\n",
           (unsigned long long)draw.ngg_vs.gpu_va, vs_ref.ndw, vs_ref.exec_bytes,
           vs_ref.rsrc1, vs_ref.rsrc2, vs_ref.rsrc3, vs_ref.rsrc4);
    printf("  ps:     va=0x%012llX ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X\n",
           (unsigned long long)draw.ps.gpu_va, ps_ref.ndw, ps_ref.exec_bytes,
           ps_ref.rsrc1, ps_ref.rsrc2, ps_ref.rsrc3, ps_ref.rsrc4);
    printf("  ib:     ndw=%zu (%zu bytes) packets=%u ctx_regs=%u sh_regs=%u ucfg_regs=%u draws=%u\n",
           ib.ndw, ib.ndw * 4u, vinfo.packet_count, vinfo.context_reg_writes,
           vinfo.sh_reg_writes, vinfo.uconfig_reg_writes, vinfo.draw_count);
    printf("  checks: context_ctrl=%d cb0=%d ngg_gs=%d ps=%d draw=%d cb_flush=%d\n",
           vinfo.saw_context_control, vinfo.saw_cb0, vinfo.saw_ngg_gs,
           vinfo.saw_ps, vinfo.saw_draw, vinfo.saw_cb_flush);

    if (verbose) {
        printf("  packet_dump:\n");
        dump_ib(ib.buf, ib.ndw, 1);
    }

    return PROBE_EXIT_OK;
}
#endif /* !NVMTL_G0_PROBE_TEST_HELPERS_ONLY */
