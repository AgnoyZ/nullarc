/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_present_iosurface.h - Offline IOSurface / CAMetalLayer Native Present
 * handoff validator and GFX11 post-render Present flush epilogue encoder.
 *
 * Scope: Item 185 (P7-3), Native Render modern extensions.
 *   - Pure C11, ZERO Objective-C, ZERO IOSurface/Metal/IOKit calls, ZERO live
 *     GPU submissions. Callers pass plain GPU virtual addresses and descriptors.
 *   - Geometry and wire-format rules are aligned with the live SurfaceShare /
 *     ZeroCopy ABI (nvmtl_surf_share.c fourcc table, nvrm_surfshare_abi.h plane-0
 *     contract) and with the GFX11 CB SW_LINEAR 256-byte row-pitch contract.
 *   - Post-render Present epilogue emits the split GFX11 sync sequence:
 *       1. VGT_FLUSH event,
 *       2. color-only: FLUSH_AND_INV_CB_META event; depth-active: none
 *          (CACHE_FLUSH_AND_INV_TS covers both CB and DB on GFX11),
 *       3. PWS RELEASE_MEM (PWS_ENABLE=1, w2..w7=0, GLM/GL2 WB+INV, SEQ=FWD),
 *       4. PWS ACQUIRE_MEM waiting in CP_ME with explicit GL2 writeback + SEQ=FWD
 *          in GCR_CNTL so the DCN 3.1.4 scanout engine reads coherent pixels,
 *       5. separate non-PWS 64-bit EOP fence RELEASE_MEM (PWS_ENABLE=0,
 *          DATA_SEL=64BIT, BOTTOM_OF_PIPE_TS) — never merged with the PWS packet.
 */
#ifndef NVMTL_NATIVE_PRESENT_IOSURFACE_H
#define NVMTL_NATIVE_PRESENT_IOSURFACE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_pm4_gfx11_render.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- IOSurface / SurfaceShare wire constants (nvmtl_surf_share.c) ------------------------------------------------ */
#define NVMTL_PRESENT_FOURCC_BGRA         0x42475241u /* 'BGRA' -> PHXN_SS_FMT_BGRA8 (1) */
#define NVMTL_PRESENT_FOURCC_RGBA         0x52474241u /* 'RGBA' -> PHXN_SS_FMT_RGBA8 (2) */
#define NVMTL_PRESENT_FOURCC_L10R         0x6C313072u /* 'l10r' ARGB2101010 -> PHXN_SS_FMT_BGR10A2 (3) */
#define NVMTL_PRESENT_FOURCC_RGHA         0x52476841u /* 'RGhA' 64RGBAHalf (no SurfaceShare v1 wire format) */
#define NVMTL_PRESENT_FOURCC_XF20         0x78663230u /* 'xf20' P010 (unsupported for color present) */
#define NVMTL_PRESENT_FOURCC_X420         0x78343230u /* 'x420' P010 (unsupported for color present) */

#define NVMTL_PRESENT_SHARE_FMT_NONE      0u
#define NVMTL_PRESENT_SHARE_FMT_BGRA8     1u
#define NVMTL_PRESENT_SHARE_FMT_RGBA8     2u
#define NVMTL_PRESENT_SHARE_FMT_BGR10A2   3u
#define NVMTL_PRESENT_SHARE_FMT_P010      4u

/* GFX11 CB linear surface contract */
#define NVMTL_PRESENT_VA_ALIGN            256ull /* CB_COLOR0_BASE is va >> 8 */
#define NVMTL_PRESENT_PITCH_ALIGN         256u   /* GFX10.3-11 custom linear pitch alignment */
#define NVMTL_PRESENT_MAX_DIM             16384u /* 14-bit MIP0_WIDTH/HEIGHT + 1 */
#define NVMTL_PRESENT_FENCE_VA_ALIGN      8ull   /* 64-bit RELEASE_MEM address alignment */

/* Present epilogue constants (verified against Mesa amdgfxregs.h / amd_cp_packets_gfx11.h) */
#define NVMTL_PRESENT_V_028A90_VGT_FLUSH             36u /* event 36, index 0 */
#define NVMTL_PRESENT_V_028A90_BOTTOM_OF_PIPE_TS     40u /* event 40, index 5 */
#define NVMTL_PRESENT_S_492_DST_SEL(x)               (((uint32_t)(x) & 0x3u) << 16)
#define NVMTL_PRESENT_S_492_INT_SEL(x)               (((uint32_t)(x) & 0x7u) << 24)
#define NVMTL_PRESENT_S_492_DATA_SEL(x)              (((uint32_t)(x) & 0x7u) << 29)
#define NVMTL_PRESENT_V_492_DST_MEMORY_CONTROLLER    0u
#define NVMTL_PRESENT_V_492_INT_NONE                 0u
#define NVMTL_PRESENT_V_492_DATA_NONE                0u
#define NVMTL_PRESENT_V_492_DATA_64BIT               2u

/* ACQUIRE_MEM PWS wait word (CP_ME, TS_SELECT=0, PWS_ENA2=1, PWS_COUNT=0). */
#define NVMTL_PRESENT_ACQUIRE_W1 \
    (NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) | \
     NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) | \
     NVMTL_GFX11_S_581B_PWS_ENA2(1u) | \
     NVMTL_GFX11_S_581B_PWS_COUNT(0u))
/* GCR_CNTL: GL2 writeback + forward sequence so DCN 3.1.4 scanout sees coherent pixels. */
#define NVMTL_PRESENT_ACQUIRE_GCR_CNTL \
    (NVMTL_GFX11_S_587_GL2_WB(1u) | NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD))
#define NVMTL_PRESENT_ACQUIRE_W6 NVMTL_GFX11_S_586B_PWS_ENA(1u)

/* 64-bit EOP fence RELEASE_MEM word 1/2 (PWS_ENABLE=0). */
#define NVMTL_PRESENT_FENCE_W1 \
    (NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_PRESENT_V_028A90_BOTTOM_OF_PIPE_TS) | \
     NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) | \
     NVMTL_GFX11_S_491_PWS_ENABLE(0u))
#define NVMTL_PRESENT_FENCE_W2 \
    (NVMTL_PRESENT_S_492_DST_SEL(NVMTL_PRESENT_V_492_DST_MEMORY_CONTROLLER) | \
     NVMTL_PRESENT_S_492_INT_SEL(NVMTL_PRESENT_V_492_INT_NONE) | \
     NVMTL_PRESENT_S_492_DATA_SEL(NVMTL_PRESENT_V_492_DATA_64BIT))

/* Epilogue dword counts: color-only 28 (5 packets), depth-active 26 (4 packets). */
#define NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY   28u
#define NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE 26u
#define NVMTL_PRESENT_EPILOGUE_PKTS_COLOR_ONLY   5u
#define NVMTL_PRESENT_EPILOGUE_PKTS_DEPTH_ACTIVE 4u

/* ---- Enums & descriptor types ------------------------------------------------------------------------------------ */
typedef enum {
    NVMTL_PRESENT_FMT_BGRA8_UNORM = 1,  /* 32bpp BGRA8 linear displayable */
    NVMTL_PRESENT_FMT_BGRA8_SRGB = 2,   /* 32bpp BGRA8 sRGB (same wire format, colorspace metadata) */
    NVMTL_PRESENT_FMT_RGBA16_FLOAT = 3, /* 64bpp RGBA16Float (EDR/HDR layers; direct native grant) */
    NVMTL_PRESENT_FMT_BGR10A2_UNORM = 4,/* 32bpp ARGB2101010 packed, 'l10r' */
    NVMTL_PRESENT_FMT_UNSUPPORTED_COMPRESSED = 0xE1,
    NVMTL_PRESENT_FMT_UNSUPPORTED_P010 = 0xE2,
    NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8 = 0xE3,
} nvmtl_present_format;

typedef enum {
    NVMTL_PRESENT_TILING_LINEAR = 0,       /* only displayable/linear-eligible mode on this path */
    NVMTL_PRESENT_TILING_DISPLAY_TILED = 1,
    NVMTL_PRESENT_TILING_COMPRESSED = 2,
} nvmtl_present_tiling;

typedef struct {
    nvmtl_present_format format;
    const char *name;
    uint32_t bpp;          /* bytes per pixel: 4 or 8 */
    uint32_t fourcc;       /* IOSurface fourcc mapped by nvmtl_surf_share_fourcc() */
    uint32_t share_format; /* PHXN_SS_FMT_* wire format; 0 = direct native grant only */
} nvmtl_present_format_info;

typedef struct {
    uint32_t surface_id;       /* IOSurface ID (surfaceID), must be non-zero */
    uint32_t plane;            /* must be 0 (SurfaceShare v1 is plane 0 only) */
    uint64_t share_cookie;     /* non-zero per-binding share/registration cookie */
    uint64_t gpu_va;           /* 256-byte aligned, 48-bit canonical GPU VA */
    uint32_t width;            /* 1..16384 pixels */
    uint32_t height;           /* 1..16384 pixels */
    uint32_t bytes_per_row;    /* 256-byte aligned row pitch; >= width * bpp; pitch_px <= 16384 */
    uint64_t length;           /* allocation bytes; >= bytes_per_row * height */
    nvmtl_present_format format;
    uint32_t tiling;           /* nvmtl_present_tiling; only LINEAR (0) eligible */
    uint32_t fourcc;           /* optional cross-check (0 = unspecified); must match ABI mapping */
    uint32_t share_format;     /* optional cross-check (0 = unspecified); must match PHXN_SS_FMT */
} nvmtl_present_desc;

/* Fail-closed rejection bitmask (nvmtl_present_validate_desc / stats). */
#define NVMTL_PRESENT_REJECT_NONE                  0x00000000u
#define NVMTL_PRESENT_REJECT_BAD_DIMENSIONS        (1u << 0)
#define NVMTL_PRESENT_REJECT_MISALIGNED_PITCH      (1u << 1)
#define NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT    (1u << 2)
#define NVMTL_PRESENT_REJECT_ZERO_VA               (1u << 3)
#define NVMTL_PRESENT_REJECT_MISALIGNED_VA         (1u << 4)
#define NVMTL_PRESENT_REJECT_INVALID_VA            (1u << 5)
#define NVMTL_PRESENT_REJECT_BAD_LENGTH            (1u << 6)
#define NVMTL_PRESENT_REJECT_ZERO_SURFACE_ID       (1u << 7)
#define NVMTL_PRESENT_REJECT_ZERO_SHARE_COOKIE     (1u << 8)
#define NVMTL_PRESENT_REJECT_BAD_PLANE             (1u << 9)
#define NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING (1u << 10)
#define NVMTL_PRESENT_REJECT_BAD_FOURCC            (1u << 11)
#define NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT      (1u << 12)
#define NVMTL_PRESENT_REJECT_BAD_FENCE_VA          (1u << 13)
#define NVMTL_PRESENT_REJECT_DOUBLE_PRESENT        (1u << 14)
#define NVMTL_PRESENT_REJECT_OUT_OF_ORDER          (1u << 15)
#define NVMTL_PRESENT_REJECT_IB_OVERFLOW           (1u << 16)
#define NVMTL_PRESENT_REJECT_INVALID_EPILOGUE      (1u << 17)
#define NVMTL_PRESENT_REJECT_BAD_ARG               (1u << 18)
#define NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF       (1u << 19) /* NVMTL_RENDER_PRESENT != "1": RADV present path */
#define NVMTL_PRESENT_REJECT_MISSING_FENCE         (1u << 20) /* native present requires a valid 64-bit fence witness */
#define NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE     (1u << 21) /* headless CAMetalLayer: native present never eligible */

typedef enum {
    NVMTL_PRESENT_OK = 0,
    NVMTL_PRESENT_ERR_ARG,
    NVMTL_PRESENT_ERR_DESC,
    NVMTL_PRESENT_ERR_OVERFLOW,
    NVMTL_PRESENT_ERR_STATE,
    NVMTL_PRESENT_ERR_VALIDATE,
} nvmtl_present_status;

typedef enum {
    NVMTL_PRESENT_STATE_IDLE = 0,
    NVMTL_PRESENT_STATE_ACQUIRED = 1,
    NVMTL_PRESENT_STATE_RENDERING = 2,
    NVMTL_PRESENT_STATE_FLUSHED = 3,
    NVMTL_PRESENT_STATE_PRESENTED = 4,
    NVMTL_PRESENT_STATE_RETIRED = 5,
} nvmtl_present_state;

typedef struct {
    uint64_t total_checks;
    uint64_t accepted;
    uint64_t rejected;
    uint64_t bad_dimensions;
    uint64_t misaligned_pitch;
    uint64_t unsupported_format;
    uint64_t zero_va;
    uint64_t misaligned_va;
    uint64_t invalid_va;
    uint64_t bad_length;
    uint64_t zero_surface_id;
    uint64_t zero_share_cookie;
    uint64_t bad_plane;
    uint64_t non_displayable_tiling;
    uint64_t bad_fourcc;
    uint64_t bad_share_format;
    uint64_t bad_fence_va;
    uint64_t double_present;
    uint64_t out_of_order;
    uint64_t ib_overflow;
    uint64_t invalid_epilogue;
    uint64_t bad_arg;
} nvmtl_present_stats;

typedef struct {
    uint32_t ndw;
    uint32_t packet_count;
    uint32_t release_w1;
    uint32_t acquire_w1;
    uint32_t acquire_gcr_cntl;
    uint32_t fence_w1;
    uint32_t fence_w2;
    uint32_t first_bad_dw;
    const char *error_reason;
    uint64_t fence_va;
    uint64_t fence_seq;
    int depth_active;
    int saw_vgt_flush;
    int saw_cb_meta_flush;
    int saw_ts_flush;
    int saw_pws_release;
    int saw_pws_acquire;
    int saw_gl2_wb;
    int saw_eop_fence;
} nvmtl_present_epilogue_info;

typedef struct {
    nvmtl_present_state state;
    nvmtl_present_desc desc;
    int has_desc;
    uint64_t fence_va;
    uint64_t fence_seq;
    uint32_t epilogue_dw;
    uint64_t present_count;
    nvmtl_present_stats stats;
} nvmtl_present_tracker;

/* ---- Wave 7C / P10-3b (Item 206): Native Present Opt-In Gate & Fence-Sync Glue -------------------------------- */

/* Explicit opt-in gate: active only when NVMTL_RENDER_PRESENT == exact "1" AND the native render
 * opt-in contract already holds (NVMTL_RENDER_BACKEND=native + exact NVMTL_RENDER_ALLOW_PROC +
 * no NVMTL_NO_NATIVE_RENDER=1). Default OFF leaves every present on the untouched RADV path. */
#define NVMTL_PRESENT_ENV_RENDER_PRESENT "NVMTL_RENDER_PRESENT"

/* -1 uninitialized, 0 disabled (default), 1 opt-in native present fence-sync enabled. */
extern int nvmtl_present_gate_state_cached;

int nvmtl_present_gate_init_from_env(void);
void nvmtl_present_gate_reset_cache(void);
void nvmtl_present_gate_configure(const char *enable_env, int reset_stats);
int nvmtl_present_gate_parse_env(const char *enable_env);

static inline int nvmtl_present_native_gate_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_present_gate_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_present_gate_init_from_env();
}

typedef struct {
    uint64_t attempts;
    uint64_t native_presents;
    uint64_t radv_fallbacks;
    uint64_t gate_off;
    uint64_t invalid_desc;
    uint64_t non_linear;
    uint64_t bad_fence;
    uint64_t fence_wait_failed;
    uint64_t state_errors;
    uint64_t headless_rejects; /* headless CAMetalLayer drawable: native present refused, RADV fallback */
} nvmtl_present_native_stats;

void nvmtl_present_native_stats_reset(void);
void nvmtl_present_native_stats_get(nvmtl_present_native_stats *out);
size_t nvmtl_present_native_format_stats(const nvmtl_present_native_stats *st, char *buf, size_t buf_len);

/* Injectable post-fence hooks used by the native completion path (offline tests drive mock hooks). */
typedef struct {
    /* Block until the native GPU fence (fence_seq) retires. Return 0 on success. NULL = already waited. */
    int (*wait_native_fence)(void *ctx, uint64_t fence_seq);
    /* Present the linear IOSurface drawable (only invoked AFTER wait_native_fence succeeds). */
    void (*present_drawable)(void *ctx);
    void *ctx;
} nvmtl_present_native_ops;

typedef struct {
    int                         native_used; /* 1 = native present fence-sync succeeded; 0 = RADV fallback */
    uint32_t                    reject_mask; /* NVMTL_PRESENT_REJECT_* reason when native_used == 0 */
    uint64_t                    fence_va;
    uint64_t                    fence_seq;
    uint32_t                    epilogue_dw;
    nvmtl_present_epilogue_info epilogue;
} nvmtl_present_native_result;

/* Pre-submit validation: returns 1 when native present fence-sync is eligible (gate ON + valid
 * linear IOSurface drawable), 0 to fall back cleanly to RADV. Never mutates the tracker. */
int nvmtl_present_native_prepare(const nvmtl_present_desc *desc, uint32_t *reject_mask_out);

/* ---- Wave 9A W9-NATIVE: headless vs windowed CAMetalLayer drawable present contract ---------------------------- */

typedef enum {
    NVMTL_PRESENT_DRAWABLE_HEADLESS = 0, /* no WindowServer drawable/window attached: RADV present only */
    NVMTL_PRESENT_DRAWABLE_WINDOWED = 1, /* attached to a WindowServer CAMetalLayer drawable */
} nvmtl_present_drawable_kind;

typedef struct {
    nvmtl_present_drawable_kind kind;
    int                         native_eligible; /* 1 iff windowed + gate ON + valid linear desc + fence */
    uint32_t                    reject_mask;     /* exact NVMTL_PRESENT_REJECT_* reason when not eligible */
    const char                 *contract;        /* "windowed_native" | "windowed_radv_fallback" | "headless_radv_fallback" */
} nvmtl_present_drawable_verdict;

/* Pure classifier (no getenv, no global telemetry mutation). A headless CAMetalLayer drawable is NEVER eligible
 * for native present, even if a descriptor happens to look valid: the verdict's reject_mask always includes
 * NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE. A windowed drawable is eligible only when the gate is ON, the linear
 * IOSurface descriptor validates, and the 64-bit fence witness is present. Returns 1 when native eligible. */
int nvmtl_present_drawable_contract(int window_attached, const nvmtl_present_desc *desc,
                                    uint64_t fence_va, uint64_t fence_seq, int gate_on,
                                    nvmtl_present_drawable_verdict *out);

/* Window-attached wrapper: when window_attached is non-zero this is exactly nvmtl_present_native_execute();
 * when zero the headless contract is enforced and the call always returns a clean RADV fallback (native_used=0,
 * reject_mask containing HEADLESS_DRAWABLE) with zero wait/present side effects. */
nvmtl_present_status nvmtl_present_native_execute_ex(nvmtl_present_tracker *tracker,
                                                      const nvmtl_present_desc *desc,
                                                      uint64_t fence_va, uint64_t fence_seq,
                                                      int depth_active, int window_attached,
                                                      const nvmtl_present_native_ops *ops,
                                                      nvmtl_present_native_result *out);

/* Full native present handoff: gate + descriptor validation -> ACQUIRE -> RENDERING ->
 * validated Present flush epilogue (fence witness) -> wait native GPU fence -> PRESENTED ->
 * RETIRED. On any refusal returns non-OK with native_used == 0 (clean RADV fallback). */
nvmtl_present_status nvmtl_present_native_execute(nvmtl_present_tracker *tracker,
                                                   const nvmtl_present_desc *desc,
                                                   uint64_t fence_va,
                                                   uint64_t fence_seq,
                                                   int depth_active,
                                                   const nvmtl_present_native_ops *ops,
                                                   nvmtl_present_native_result *out);

/* ---- Public API -------------------------------------------------------------------------------------------------- */
const char *nvmtl_present_status_name(nvmtl_present_status st);
const char *nvmtl_present_state_name(nvmtl_present_state state);
const char *nvmtl_present_format_name(nvmtl_present_format fmt);

const nvmtl_present_format_info *nvmtl_present_format_lookup(nvmtl_present_format fmt);
uint32_t nvmtl_present_format_bpp(nvmtl_present_format fmt);
uint32_t nvmtl_present_format_fourcc(nvmtl_present_format fmt);
uint32_t nvmtl_present_format_share_format(nvmtl_present_format fmt);

/* 48-bit canonical VA check (bits 63:47 must be all 0 or all 1). */
int nvmtl_present_va_canonical(uint64_t va);
/* 64-bit RELEASE_MEM fence witness VA: non-zero, 8-byte aligned, canonical. */
int nvmtl_present_validate_fence_va(uint64_t fence_va);

/* Validate one IOSurface present descriptor; returns reject bitmask (0 = accepted) and updates stats if non-NULL. */
uint32_t nvmtl_present_validate_desc(const nvmtl_present_desc *desc, nvmtl_present_stats *stats);

/* Standalone post-render Present flush epilogue encoder (atomic rollback on failure). */
nvmtl_present_status nvmtl_present_emit_flush_epilogue(nvmtl_gfx11_ib *ib,
                                                       uint64_t fence_va,
                                                       uint64_t fence_seq,
                                                       int depth_active,
                                                       uint32_t *ndw_out,
                                                       nvmtl_present_epilogue_info *info_out);

/* Strict fail-closed validator for an encoded Present flush epilogue slice. */
nvmtl_present_status nvmtl_present_validate_epilogue(const uint32_t *ib,
                                                     size_t ndw,
                                                     int expect_depth_active,
                                                     nvmtl_present_epilogue_info *info_out);

/* Present handoff state machine: IDLE -> ACQUIRED -> RENDERING -> FLUSHED -> PRESENTED -> RETIRED (-> ACQUIRED). */
void nvmtl_present_tracker_init(nvmtl_present_tracker *tracker);
nvmtl_present_status nvmtl_present_acquire(nvmtl_present_tracker *tracker, const nvmtl_present_desc *desc);
nvmtl_present_status nvmtl_present_begin_render(nvmtl_present_tracker *tracker);
nvmtl_present_status nvmtl_present_emit_epilogue(nvmtl_present_tracker *tracker,
                                                 nvmtl_gfx11_ib *ib,
                                                 uint64_t fence_va,
                                                 uint64_t fence_seq,
                                                 int depth_active,
                                                 nvmtl_present_epilogue_info *info_out);
nvmtl_present_status nvmtl_present_present(nvmtl_present_tracker *tracker);
nvmtl_present_status nvmtl_present_retire(nvmtl_present_tracker *tracker);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_PRESENT_IOSURFACE_H */
