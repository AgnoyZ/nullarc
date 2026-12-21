/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_present_iosurface.c - Offline IOSurface / CAMetalLayer Native Present
 * handoff validator and GFX11 post-render Present flush epilogue encoder.
 *
 * Pure C11: no Objective-C, no IOSurface/Metal/IOKit calls, no live GPU submissions.
 */
#include "nvmtl_native_present_iosurface.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Format table aligned with nvmtl_surf_share_fourcc() + nvrm_surfshare_abi.h ------------------------------- */

static const nvmtl_present_format_info g_present_formats[] = {
    {
        NVMTL_PRESENT_FMT_BGRA8_UNORM,
        "BGRA8Unorm",
        4u,
        NVMTL_PRESENT_FOURCC_BGRA,
        NVMTL_PRESENT_SHARE_FMT_BGRA8,
    },
    {
        NVMTL_PRESENT_FMT_BGRA8_SRGB,
        "BGRA8Unorm_sRGB",
        4u,
        NVMTL_PRESENT_FOURCC_BGRA,
        NVMTL_PRESENT_SHARE_FMT_BGRA8,
    },
    {
        NVMTL_PRESENT_FMT_RGBA16_FLOAT,
        "RGBA16Float",
        8u,
        NVMTL_PRESENT_FOURCC_RGHA,
        NVMTL_PRESENT_SHARE_FMT_NONE, /* direct native grant only; no SurfaceShare v1 wire format */
    },
    {
        NVMTL_PRESENT_FMT_BGR10A2_UNORM,
        "BGR10A2Unorm",
        4u,
        NVMTL_PRESENT_FOURCC_L10R,
        NVMTL_PRESENT_SHARE_FMT_BGR10A2,
    },
};

static const nvmtl_present_format_info *present_format_entry(nvmtl_present_format fmt)
{
    for (size_t i = 0; i < sizeof(g_present_formats) / sizeof(g_present_formats[0]); i++) {
        if (g_present_formats[i].format == fmt)
            return &g_present_formats[i];
    }
    return NULL;
}

/* ---- Name helpers ----------------------------------------------------------------------------------------------- */

const char *nvmtl_present_status_name(nvmtl_present_status st)
{
    switch (st) {
    case NVMTL_PRESENT_OK: return "OK";
    case NVMTL_PRESENT_ERR_ARG: return "ERR_ARG";
    case NVMTL_PRESENT_ERR_DESC: return "ERR_DESC";
    case NVMTL_PRESENT_ERR_OVERFLOW: return "ERR_OVERFLOW";
    case NVMTL_PRESENT_ERR_STATE: return "ERR_STATE";
    case NVMTL_PRESENT_ERR_VALIDATE: return "ERR_VALIDATE";
    default: return "UNKNOWN";
    }
}

const char *nvmtl_present_state_name(nvmtl_present_state state)
{
    switch (state) {
    case NVMTL_PRESENT_STATE_IDLE: return "IDLE";
    case NVMTL_PRESENT_STATE_ACQUIRED: return "ACQUIRED";
    case NVMTL_PRESENT_STATE_RENDERING: return "RENDERING";
    case NVMTL_PRESENT_STATE_FLUSHED: return "FLUSHED";
    case NVMTL_PRESENT_STATE_PRESENTED: return "PRESENTED";
    case NVMTL_PRESENT_STATE_RETIRED: return "RETIRED";
    default: return "UNKNOWN";
    }
}

const char *nvmtl_present_format_name(nvmtl_present_format fmt)
{
    const nvmtl_present_format_info *fi = present_format_entry(fmt);
    if (fi)
        return fi->name;
    switch (fmt) {
    case NVMTL_PRESENT_FMT_UNSUPPORTED_COMPRESSED: return "UnsupportedCompressed";
    case NVMTL_PRESENT_FMT_UNSUPPORTED_P010: return "UnsupportedP010";
    case NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8: return "UnsupportedRGBA8";
    default: return "Unknown";
    }
}

const nvmtl_present_format_info *nvmtl_present_format_lookup(nvmtl_present_format fmt)
{
    return present_format_entry(fmt);
}

uint32_t nvmtl_present_format_bpp(nvmtl_present_format fmt)
{
    const nvmtl_present_format_info *fi = present_format_entry(fmt);
    return fi ? fi->bpp : 0u;
}

uint32_t nvmtl_present_format_fourcc(nvmtl_present_format fmt)
{
    const nvmtl_present_format_info *fi = present_format_entry(fmt);
    return fi ? fi->fourcc : 0u;
}

uint32_t nvmtl_present_format_share_format(nvmtl_present_format fmt)
{
    const nvmtl_present_format_info *fi = present_format_entry(fmt);
    return fi ? fi->share_format : 0u;
}

/* ---- Addressing helpers ---------------------------------------------------------------------------------------- */

int nvmtl_present_va_canonical(uint64_t va)
{
    const uint64_t upper = va >> 47;
    return upper == 0ull || upper == 0x1FFFFull;
}

int nvmtl_present_validate_fence_va(uint64_t fence_va)
{
    if (fence_va == 0ull)
        return 0;
    if ((fence_va & (NVMTL_PRESENT_FENCE_VA_ALIGN - 1ull)) != 0ull)
        return 0;
    return nvmtl_present_va_canonical(fence_va);
}

/* ---- Descriptor validation + fail-closed stats ------------------------------------------------------------------ */

static uint64_t *present_stat_slot(nvmtl_present_stats *s, uint32_t bit)
{
    switch (bit) {
    case NVMTL_PRESENT_REJECT_BAD_DIMENSIONS: return &s->bad_dimensions;
    case NVMTL_PRESENT_REJECT_MISALIGNED_PITCH: return &s->misaligned_pitch;
    case NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT: return &s->unsupported_format;
    case NVMTL_PRESENT_REJECT_ZERO_VA: return &s->zero_va;
    case NVMTL_PRESENT_REJECT_MISALIGNED_VA: return &s->misaligned_va;
    case NVMTL_PRESENT_REJECT_INVALID_VA: return &s->invalid_va;
    case NVMTL_PRESENT_REJECT_BAD_LENGTH: return &s->bad_length;
    case NVMTL_PRESENT_REJECT_ZERO_SURFACE_ID: return &s->zero_surface_id;
    case NVMTL_PRESENT_REJECT_ZERO_SHARE_COOKIE: return &s->zero_share_cookie;
    case NVMTL_PRESENT_REJECT_BAD_PLANE: return &s->bad_plane;
    case NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING: return &s->non_displayable_tiling;
    case NVMTL_PRESENT_REJECT_BAD_FOURCC: return &s->bad_fourcc;
    case NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT: return &s->bad_share_format;
    case NVMTL_PRESENT_REJECT_BAD_FENCE_VA: return &s->bad_fence_va;
    case NVMTL_PRESENT_REJECT_DOUBLE_PRESENT: return &s->double_present;
    case NVMTL_PRESENT_REJECT_OUT_OF_ORDER: return &s->out_of_order;
    case NVMTL_PRESENT_REJECT_IB_OVERFLOW: return &s->ib_overflow;
    case NVMTL_PRESENT_REJECT_INVALID_EPILOGUE: return &s->invalid_epilogue;
    case NVMTL_PRESENT_REJECT_BAD_ARG: return &s->bad_arg;
    default: return NULL;
    }
}

static void present_record_reject(nvmtl_present_stats *s, uint32_t bit)
{
    if (!s || bit == NVMTL_PRESENT_REJECT_NONE)
        return;
    s->total_checks++;
    s->rejected++;
    uint64_t *slot = present_stat_slot(s, bit);
    if (slot)
        (*slot)++;
}

uint32_t nvmtl_present_validate_desc(const nvmtl_present_desc *desc, nvmtl_present_stats *stats)
{
    if (!desc) {
        if (stats) {
            stats->total_checks++;
            stats->rejected++;
            stats->bad_arg++;
        }
        return NVMTL_PRESENT_REJECT_BAD_ARG;
    }

    uint32_t rej = NVMTL_PRESENT_REJECT_NONE;
    const nvmtl_present_format_info *fi = present_format_entry(desc->format);

    if (!fi)
        rej |= NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT;

    if (desc->width == 0u || desc->height == 0u ||
        desc->width > NVMTL_PRESENT_MAX_DIM || desc->height > NVMTL_PRESENT_MAX_DIM)
        rej |= NVMTL_PRESENT_REJECT_BAD_DIMENSIONS;

    if (fi) {
        const uint32_t bpp = fi->bpp;
        if (desc->bytes_per_row == 0u ||
            (desc->bytes_per_row % NVMTL_PRESENT_PITCH_ALIGN) != 0u ||
            (desc->bytes_per_row % bpp) != 0u ||
            (uint64_t)desc->bytes_per_row < (uint64_t)desc->width * (uint64_t)bpp ||
            (desc->bytes_per_row / bpp) > NVMTL_PRESENT_MAX_DIM)
            rej |= NVMTL_PRESENT_REJECT_MISALIGNED_PITCH;
    }

    if (desc->gpu_va == 0ull) {
        rej |= NVMTL_PRESENT_REJECT_ZERO_VA;
    } else {
        if ((desc->gpu_va & (NVMTL_PRESENT_VA_ALIGN - 1ull)) != 0ull)
            rej |= NVMTL_PRESENT_REJECT_MISALIGNED_VA;
        if (!nvmtl_present_va_canonical(desc->gpu_va))
            rej |= NVMTL_PRESENT_REJECT_INVALID_VA;
    }

    const uint64_t required_bytes = (uint64_t)desc->bytes_per_row * (uint64_t)desc->height;
    if (desc->length == 0ull || desc->length < required_bytes)
        rej |= NVMTL_PRESENT_REJECT_BAD_LENGTH;

    if (desc->surface_id == 0u)
        rej |= NVMTL_PRESENT_REJECT_ZERO_SURFACE_ID;
    if (desc->share_cookie == 0ull)
        rej |= NVMTL_PRESENT_REJECT_ZERO_SHARE_COOKIE;
    if (desc->plane != 0u)
        rej |= NVMTL_PRESENT_REJECT_BAD_PLANE;
    if (desc->tiling != (uint32_t)NVMTL_PRESENT_TILING_LINEAR)
        rej |= NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING;

    if (desc->fourcc != 0u) {
        if (!fi || desc->fourcc != fi->fourcc)
            rej |= NVMTL_PRESENT_REJECT_BAD_FOURCC;
    }
    if (desc->share_format != 0u) {
        if (!fi || desc->share_format != fi->share_format)
            rej |= NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT;
    }

    if (stats) {
        stats->total_checks++;
        if (rej == NVMTL_PRESENT_REJECT_NONE) {
            stats->accepted++;
        } else {
            stats->rejected++;
            for (uint32_t bit = 1u; bit != 0u; bit <<= 1) {
                if ((rej & bit) != 0u) {
                    uint64_t *slot = present_stat_slot(stats, bit);
                    if (slot)
                        (*slot)++;
                }
            }
        }
    }
    return rej;
}

/* ---- Present flush epilogue encoder ----------------------------------------------------------------------------- */

static uint32_t present_ib_push(nvmtl_gfx11_ib *ib, uint32_t v)
{
    ib->buf[ib->ndw++] = v;
    return v;
}

static uint32_t present_pws_release_w1(int depth_active)
{
    const uint32_t eop_event = depth_active ? NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS
                                            : NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS;
    return NVMTL_GFX11_S_491_EVENT_TYPE(eop_event) |
           NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
           NVMTL_GFX11_S_491_GLM_WB(1u) |
           NVMTL_GFX11_S_491_GLM_INV(1u) |
           NVMTL_GFX11_S_491_GLV_INV(1u) |
           NVMTL_GFX11_S_491_GL1_INV(1u) |
           NVMTL_GFX11_S_491_GL2_INV(1u) |
           NVMTL_GFX11_S_491_GL2_WB(1u) |
           NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
           NVMTL_GFX11_S_491_PWS_ENABLE(1u);
}

/* Raw emitter: assumes args are validated and capacity is sufficient. */
static void present_emit_epilogue_raw(nvmtl_gfx11_ib *ib, uint64_t fence_va, uint64_t fence_seq, int depth_active,
                                      nvmtl_present_epilogue_info *info)
{
    const uint32_t rel_w1 = present_pws_release_w1(depth_active);
    const uint32_t acq_w1 = NVMTL_PRESENT_ACQUIRE_W1;
    const uint32_t acq_w6 = NVMTL_PRESENT_ACQUIRE_W6;
    const uint32_t acq_gcr = NVMTL_PRESENT_ACQUIRE_GCR_CNTL;

    /* 1. VGT_FLUSH event (2 dw) */
    present_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    present_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_PRESENT_V_028A90_VGT_FLUSH) |
                        NVMTL_GFX11_EVENT_INDEX(0u));

    /* 2. Color-only: FLUSH_AND_INV_CB_META event (2 dw). Depth-active relies on TS cache flush (event 20). */
    if (!depth_active) {
        present_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
        present_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                            NVMTL_GFX11_EVENT_INDEX(0u));
    }

    /* 3. PWS flush RELEASE_MEM (8 dw): PWS_ENABLE=1, w2..w7=0 (never merged with fence). */
    present_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    present_ib_push(ib, rel_w1);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);

    /* 4. PWS ACQUIRE_MEM wait in CP_ME with explicit GL2 writeback + forward sequence (8 dw). */
    present_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    present_ib_push(ib, acq_w1);
    present_ib_push(ib, 0xFFFFFFFFu);
    present_ib_push(ib, 0x01FFFFFFu);
    present_ib_push(ib, 0u);
    present_ib_push(ib, 0u);
    present_ib_push(ib, acq_w6);
    present_ib_push(ib, acq_gcr);

    /* 5. Separate 64-bit EOP completion witness RELEASE_MEM (8 dw): PWS_ENABLE=0, DATA_SEL=64BIT. */
    present_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    present_ib_push(ib, NVMTL_PRESENT_FENCE_W1);
    present_ib_push(ib, NVMTL_PRESENT_FENCE_W2);
    present_ib_push(ib, (uint32_t)(fence_va & 0xFFFFFFFFull));
    present_ib_push(ib, (uint32_t)(fence_va >> 32));
    present_ib_push(ib, (uint32_t)(fence_seq & 0xFFFFFFFFull));
    present_ib_push(ib, (uint32_t)(fence_seq >> 32));
    present_ib_push(ib, 0u);

    if (info) {
        memset(info, 0, sizeof(*info));
        info->ndw = depth_active ? NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE : NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY;
        info->packet_count = depth_active ? NVMTL_PRESENT_EPILOGUE_PKTS_DEPTH_ACTIVE
                                          : NVMTL_PRESENT_EPILOGUE_PKTS_COLOR_ONLY;
        info->release_w1 = rel_w1;
        info->acquire_w1 = acq_w1;
        info->acquire_gcr_cntl = acq_gcr;
        info->fence_w1 = NVMTL_PRESENT_FENCE_W1;
        info->fence_w2 = NVMTL_PRESENT_FENCE_W2;
        info->fence_va = fence_va;
        info->fence_seq = fence_seq;
        info->depth_active = depth_active ? 1 : 0;
        info->saw_vgt_flush = 1;
        info->saw_cb_meta_flush = depth_active ? 0 : 1;
        info->saw_ts_flush = 1;
        info->saw_pws_release = 1;
        info->saw_pws_acquire = 1;
        info->saw_gl2_wb = 1;
        info->saw_eop_fence = 1;
        info->first_bad_dw = 0u;
        info->error_reason = NULL;
    }
}

nvmtl_present_status nvmtl_present_emit_flush_epilogue(nvmtl_gfx11_ib *ib,
                                                       uint64_t fence_va,
                                                       uint64_t fence_seq,
                                                       int depth_active,
                                                       uint32_t *ndw_out,
                                                       nvmtl_present_epilogue_info *info_out)
{
    if (!ib || !ib->buf)
        return NVMTL_PRESENT_ERR_ARG;
    if (depth_active != 0 && depth_active != 1) {
        if (info_out) {
            memset(info_out, 0, sizeof(*info_out));
            info_out->error_reason = "depth_active must be 0 or 1";
        }
        return NVMTL_PRESENT_ERR_ARG;
    }
    if (!nvmtl_present_validate_fence_va(fence_va)) {
        if (info_out) {
            memset(info_out, 0, sizeof(*info_out));
            info_out->first_bad_dw = 0u;
            info_out->error_reason = "invalid 64-bit fence VA (must be non-zero, 8B aligned, canonical)";
        }
        return NVMTL_PRESENT_ERR_DESC;
    }

    const size_t need_dw = depth_active ? (size_t)NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE
                                        : (size_t)NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY;
    if (ib->ndw > ib->cap_dw || ib->cap_dw - ib->ndw < need_dw) {
        if (info_out) {
            memset(info_out, 0, sizeof(*info_out));
            info_out->error_reason = "IB capacity overflow";
        }
        return NVMTL_PRESENT_ERR_OVERFLOW;
    }

    const size_t saved = ib->ndw;
    present_emit_epilogue_raw(ib, fence_va, fence_seq, depth_active, info_out);

    /* Self-validate emitted slice; roll back atomically on any mismatch. */
    nvmtl_present_epilogue_info check;
    const nvmtl_present_status vst =
        nvmtl_present_validate_epilogue(ib->buf + saved, need_dw, depth_active, &check);
    if (vst != NVMTL_PRESENT_OK) {
        ib->ndw = saved;
        if (info_out) {
            *info_out = check;
            if (!info_out->error_reason)
                info_out->error_reason = "epilogue self-validation failed";
        }
        return NVMTL_PRESENT_ERR_VALIDATE;
    }

    if (ndw_out)
        *ndw_out = (uint32_t)need_dw;
    if (info_out)
        *info_out = check;
    return NVMTL_PRESENT_OK;
}

/* ---- Strict present epilogue validator -------------------------------------------------------------------------- */

static nvmtl_present_status present_fail(nvmtl_present_epilogue_info *info, uint32_t dw, const char *reason)
{
    info->first_bad_dw = dw;
    info->error_reason = reason;
    return NVMTL_PRESENT_ERR_VALIDATE;
}

nvmtl_present_status nvmtl_present_validate_epilogue(const uint32_t *ib,
                                                     size_t ndw,
                                                     int expect_depth_active,
                                                     nvmtl_present_epilogue_info *info_out)
{
    nvmtl_present_epilogue_info local;
    memset(&local, 0, sizeof(local));
    nvmtl_present_epilogue_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof(*info));

    if (!ib)
        return present_fail(info, 0u, "null IB pointer");
    if (expect_depth_active != 0 && expect_depth_active != 1)
        return present_fail(info, 0u, "expect_depth_active must be 0 or 1");
    const int depth = expect_depth_active ? 1 : 0;

    const size_t expect_dw = depth ? (size_t)NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE
                                   : (size_t)NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY;
    if (ndw == 0u)
        return present_fail(info, 0u, "empty IB");
    if (ndw < expect_dw)
        return present_fail(info, (uint32_t)ndw, "truncated Present epilogue");
    if (ndw > expect_dw)
        return present_fail(info, (uint32_t)expect_dw, "trailing dwords after Present epilogue");

    size_t pos = 0u;
    uint32_t packets = 0u;

    /* 1. EVENT_WRITE(VGT_FLUSH) */
    if (ib[pos] != NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u))
        return present_fail(info, (uint32_t)pos, "expected EVENT_WRITE(VGT_FLUSH) packet header");
    if (ib[pos + 1u] != (NVMTL_GFX11_EVENT_TYPE(NVMTL_PRESENT_V_028A90_VGT_FLUSH) |
                         NVMTL_GFX11_EVENT_INDEX(0u)))
        return present_fail(info, (uint32_t)(pos + 1u), "expected VGT_FLUSH event word");
    info->saw_vgt_flush = 1;
    packets++;
    pos += 2u;

    /* 2. Color-only: EVENT_WRITE(FLUSH_AND_INV_CB_META) */
    if (!depth) {
        if (ib[pos] != NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u))
            return present_fail(info, (uint32_t)pos, "expected EVENT_WRITE(FLUSH_AND_INV_CB_META) packet header");
        if (ib[pos + 1u] != (NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                             NVMTL_GFX11_EVENT_INDEX(0u)))
            return present_fail(info, (uint32_t)(pos + 1u), "expected FLUSH_AND_INV_CB_META event word");
        info->saw_cb_meta_flush = 1;
        packets++;
        pos += 2u;
    }

    /* 3. PWS flush RELEASE_MEM */
    const uint32_t expect_rel_w1 = present_pws_release_w1(depth);
    if (ib[pos] != NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u))
        return present_fail(info, (uint32_t)pos, "expected PWS RELEASE_MEM packet header");
    if (ib[pos + 1u] != expect_rel_w1)
        return present_fail(info, (uint32_t)(pos + 1u), "PWS RELEASE_MEM word1 mismatch");
    for (size_t i = 2u; i <= 7u; i++) {
        if (ib[pos + i] != 0u)
            return present_fail(info, (uint32_t)(pos + i),
                                "PWS RELEASE_MEM memory-write fields must be zero (never merge PWS with EOP fence)");
    }
    info->release_w1 = expect_rel_w1;
    info->saw_pws_release = 1;
    info->saw_ts_flush = 1;
    info->saw_gl2_wb = 1;
    packets++;
    pos += 8u;

    /* 4. PWS ACQUIRE_MEM with GL2 writeback + forward sequence */
    if (ib[pos] != NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u))
        return present_fail(info, (uint32_t)pos, "expected PWS ACQUIRE_MEM packet header");
    if (ib[pos + 1u] != NVMTL_PRESENT_ACQUIRE_W1)
        return present_fail(info, (uint32_t)(pos + 1u), "ACQUIRE_MEM PWS wait word1 mismatch");
    if (ib[pos + 2u] != 0xFFFFFFFFu)
        return present_fail(info, (uint32_t)(pos + 2u), "ACQUIRE_MEM GCR_SIZE mismatch");
    if (ib[pos + 3u] != 0x01FFFFFFu)
        return present_fail(info, (uint32_t)(pos + 3u), "ACQUIRE_MEM GCR_SIZE_HI mismatch");
    if (ib[pos + 4u] != 0u || ib[pos + 5u] != 0u)
        return present_fail(info, (uint32_t)(pos + 4u), "ACQUIRE_MEM GCR_BASE mismatch");
    if (ib[pos + 6u] != NVMTL_PRESENT_ACQUIRE_W6)
        return present_fail(info, (uint32_t)(pos + 6u), "ACQUIRE_MEM PWS_ENA mismatch");
    if (ib[pos + 7u] != NVMTL_PRESENT_ACQUIRE_GCR_CNTL)
        return present_fail(info, (uint32_t)(pos + 7u),
                            "ACQUIRE_MEM GCR_CNTL must request GL2 writeback + forward sequence");
    info->acquire_w1 = NVMTL_PRESENT_ACQUIRE_W1;
    info->acquire_gcr_cntl = NVMTL_PRESENT_ACQUIRE_GCR_CNTL;
    info->saw_pws_acquire = 1;
    packets++;
    pos += 8u;

    /* 5. Separate 64-bit EOP completion witness RELEASE_MEM */
    if (ib[pos] != NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u))
        return present_fail(info, (uint32_t)pos, "expected 64-bit EOP fence RELEASE_MEM packet header");
    if (ib[pos + 1u] != NVMTL_PRESENT_FENCE_W1)
        return present_fail(info, (uint32_t)(pos + 1u), "EOP fence RELEASE_MEM word1 mismatch (PWS must be 0)");
    if (ib[pos + 2u] != NVMTL_PRESENT_FENCE_W2)
        return present_fail(info, (uint32_t)(pos + 2u), "EOP fence RELEASE_MEM word2 mismatch (DATA_SEL=64BIT)");
    const uint64_t fva = (uint64_t)ib[pos + 3u] | ((uint64_t)ib[pos + 4u] << 32);
    const uint64_t fseq = (uint64_t)ib[pos + 5u] | ((uint64_t)ib[pos + 6u] << 32);
    if (!nvmtl_present_validate_fence_va(fva))
        return present_fail(info, (uint32_t)(pos + 3u), "EOP fence VA invalid (zero, misaligned, or non-canonical)");
    if (ib[pos + 7u] != 0u)
        return present_fail(info, (uint32_t)(pos + 7u), "EOP fence INT_CTXID must be zero");
    info->fence_w1 = NVMTL_PRESENT_FENCE_W1;
    info->fence_w2 = NVMTL_PRESENT_FENCE_W2;
    info->fence_va = fva;
    info->fence_seq = fseq;
    info->saw_eop_fence = 1;
    packets++;
    pos += 8u;

    if (pos != ndw)
        return present_fail(info, (uint32_t)pos, "Present epilogue length mismatch");
    if (packets != (depth ? NVMTL_PRESENT_EPILOGUE_PKTS_DEPTH_ACTIVE : NVMTL_PRESENT_EPILOGUE_PKTS_COLOR_ONLY))
        return present_fail(info, (uint32_t)ndw, "Present epilogue packet count mismatch");

    info->ndw = (uint32_t)ndw;
    info->packet_count = packets;
    info->depth_active = depth;
    info->first_bad_dw = 0u;
    info->error_reason = NULL;
    return NVMTL_PRESENT_OK;
}

/* ---- Present handoff state machine ------------------------------------------------------------------------------ */

void nvmtl_present_tracker_init(nvmtl_present_tracker *tracker)
{
    if (!tracker)
        return;
    memset(tracker, 0, sizeof(*tracker));
    tracker->state = NVMTL_PRESENT_STATE_IDLE;
}

static void present_tracker_reject(nvmtl_present_tracker *tracker, uint32_t bit)
{
    present_record_reject(&tracker->stats, bit);
}

nvmtl_present_status nvmtl_present_acquire(nvmtl_present_tracker *tracker, const nvmtl_present_desc *desc)
{
    if (!tracker)
        return NVMTL_PRESENT_ERR_ARG;

    if (tracker->state == NVMTL_PRESENT_STATE_PRESENTED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_DOUBLE_PRESENT);
        return NVMTL_PRESENT_ERR_STATE;
    }
    if (tracker->state != NVMTL_PRESENT_STATE_IDLE && tracker->state != NVMTL_PRESENT_STATE_RETIRED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_OUT_OF_ORDER);
        return NVMTL_PRESENT_ERR_STATE;
    }

    const uint32_t rej = nvmtl_present_validate_desc(desc, &tracker->stats);
    if (rej != NVMTL_PRESENT_REJECT_NONE)
        return NVMTL_PRESENT_ERR_DESC;

    tracker->desc = *desc;
    tracker->has_desc = 1;
    tracker->fence_va = 0ull;
    tracker->fence_seq = 0ull;
    tracker->epilogue_dw = 0u;
    tracker->state = NVMTL_PRESENT_STATE_ACQUIRED;
    return NVMTL_PRESENT_OK;
}

nvmtl_present_status nvmtl_present_begin_render(nvmtl_present_tracker *tracker)
{
    if (!tracker)
        return NVMTL_PRESENT_ERR_ARG;
    if (tracker->state != NVMTL_PRESENT_STATE_ACQUIRED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_OUT_OF_ORDER);
        return NVMTL_PRESENT_ERR_STATE;
    }
    tracker->state = NVMTL_PRESENT_STATE_RENDERING;
    return NVMTL_PRESENT_OK;
}

nvmtl_present_status nvmtl_present_emit_epilogue(nvmtl_present_tracker *tracker,
                                                 nvmtl_gfx11_ib *ib,
                                                 uint64_t fence_va,
                                                 uint64_t fence_seq,
                                                 int depth_active,
                                                 nvmtl_present_epilogue_info *info_out)
{
    if (!tracker)
        return NVMTL_PRESENT_ERR_ARG;
    if (tracker->state != NVMTL_PRESENT_STATE_RENDERING) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_OUT_OF_ORDER);
        return NVMTL_PRESENT_ERR_STATE;
    }
    if (!nvmtl_present_validate_fence_va(fence_va)) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_BAD_FENCE_VA);
        if (info_out) {
            memset(info_out, 0, sizeof(*info_out));
            info_out->error_reason = "invalid 64-bit fence VA";
        }
        return NVMTL_PRESENT_ERR_DESC;
    }
    if (depth_active != 0 && depth_active != 1) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_BAD_ARG);
        return NVMTL_PRESENT_ERR_ARG;
    }

    uint32_t ndw = 0u;
    nvmtl_present_epilogue_info info;
    memset(&info, 0, sizeof(info));
    const nvmtl_present_status st =
        nvmtl_present_emit_flush_epilogue(ib, fence_va, fence_seq, depth_active, &ndw, &info);
    if (st == NVMTL_PRESENT_ERR_OVERFLOW) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_IB_OVERFLOW);
    } else if (st == NVMTL_PRESENT_ERR_VALIDATE) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_INVALID_EPILOGUE);
    } else if (st == NVMTL_PRESENT_ERR_DESC) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_BAD_FENCE_VA);
    } else if (st == NVMTL_PRESENT_ERR_ARG) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_BAD_ARG);
    }
    if (st != NVMTL_PRESENT_OK) {
        if (info_out)
            *info_out = info;
        return st;
    }

    tracker->fence_va = fence_va;
    tracker->fence_seq = fence_seq;
    tracker->epilogue_dw = ndw;
    tracker->state = NVMTL_PRESENT_STATE_FLUSHED;
    if (info_out)
        *info_out = info;
    return NVMTL_PRESENT_OK;
}

nvmtl_present_status nvmtl_present_present(nvmtl_present_tracker *tracker)
{
    if (!tracker)
        return NVMTL_PRESENT_ERR_ARG;
    if (tracker->state == NVMTL_PRESENT_STATE_PRESENTED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_DOUBLE_PRESENT);
        return NVMTL_PRESENT_ERR_STATE;
    }
    if (tracker->state != NVMTL_PRESENT_STATE_FLUSHED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_OUT_OF_ORDER);
        return NVMTL_PRESENT_ERR_STATE;
    }
    tracker->state = NVMTL_PRESENT_STATE_PRESENTED;
    tracker->present_count++;
    return NVMTL_PRESENT_OK;
}

nvmtl_present_status nvmtl_present_retire(nvmtl_present_tracker *tracker)
{
    if (!tracker)
        return NVMTL_PRESENT_ERR_ARG;
    if (tracker->state != NVMTL_PRESENT_STATE_PRESENTED) {
        present_tracker_reject(tracker, NVMTL_PRESENT_REJECT_OUT_OF_ORDER);
        return NVMTL_PRESENT_ERR_STATE;
    }
    tracker->state = NVMTL_PRESENT_STATE_RETIRED;
    return NVMTL_PRESENT_OK;
}

/* ---- Wave 7C / P10-3b (Item 206): Native Present Opt-In Gate & Fence-Sync Glue ------------------------------- */

int nvmtl_present_gate_state_cached = -1;
static nvmtl_present_native_stats g_present_native_stats;

int nvmtl_present_gate_parse_env(const char *enable_env)
{
    return (enable_env && enable_env[0] == '1' && enable_env[1] == '\0') ? 1 : 0;
}

void nvmtl_present_gate_configure(const char *enable_env, int reset_stats)
{
    __atomic_store_n(&nvmtl_present_gate_state_cached,
                     nvmtl_present_gate_parse_env(enable_env) ? 1 : 0, __ATOMIC_RELEASE);
    if (reset_stats) nvmtl_present_native_stats_reset();
}

int nvmtl_present_gate_init_from_env(void)
{
    const int st = nvmtl_present_gate_parse_env(getenv(NVMTL_PRESENT_ENV_RENDER_PRESENT)) ? 1 : 0;
    __atomic_store_n(&nvmtl_present_gate_state_cached, st, __ATOMIC_RELEASE);
    return st;
}

void nvmtl_present_gate_reset_cache(void)
{
    __atomic_store_n(&nvmtl_present_gate_state_cached, -1, __ATOMIC_RELEASE);
}

void nvmtl_present_native_stats_reset(void)
{
    memset(&g_present_native_stats, 0, sizeof g_present_native_stats);
}

void nvmtl_present_native_stats_get(nvmtl_present_native_stats *out)
{
    if (!out) return;
    *out = g_present_native_stats;
}

size_t nvmtl_present_native_format_stats(const nvmtl_present_native_stats *st, char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!st) return 0u;
    const int n = snprintf(
        buf, buf_len,
        "present_native_attempts=%llu present_native_ok=%llu present_radv_fallbacks=%llu "
        "present_gate_off=%llu present_invalid_desc=%llu present_non_linear=%llu "
        "present_bad_fence=%llu present_fence_wait_failed=%llu present_state_errors=%llu "
        "present_headless_rejects=%llu",
        (unsigned long long)st->attempts, (unsigned long long)st->native_presents,
        (unsigned long long)st->radv_fallbacks, (unsigned long long)st->gate_off,
        (unsigned long long)st->invalid_desc, (unsigned long long)st->non_linear,
        (unsigned long long)st->bad_fence, (unsigned long long)st->fence_wait_failed,
        (unsigned long long)st->state_errors, (unsigned long long)st->headless_rejects);
    if (n < 0) { buf[0] = '\0'; return 0u; }
    if ((size_t)n >= buf_len) { buf[buf_len - 1u] = '\0'; return buf_len - 1u; }
    return (size_t)n;
}

int nvmtl_present_native_prepare(const nvmtl_present_desc *desc, uint32_t *reject_mask_out)
{
    if (reject_mask_out) *reject_mask_out = NVMTL_PRESENT_REJECT_NONE;
    if (!nvmtl_present_native_gate_enabled()) {
        g_present_native_stats.gate_off++;
        g_present_native_stats.radv_fallbacks++;
        if (reject_mask_out) *reject_mask_out = NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF;
        return 0;
    }
    if (!desc) {
        g_present_native_stats.invalid_desc++;
        g_present_native_stats.radv_fallbacks++;
        if (reject_mask_out) *reject_mask_out = NVMTL_PRESENT_REJECT_BAD_ARG;
        return 0;
    }
    /* Classify a non-linear (tiled/compressed) drawable before full descriptor validation so the
     * dedicated non_linear telemetry bucket is reachable and fail-closed. */
    if (desc->tiling != (uint32_t)NVMTL_PRESENT_TILING_LINEAR) {
        g_present_native_stats.non_linear++;
        g_present_native_stats.radv_fallbacks++;
        if (reject_mask_out) *reject_mask_out = NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING;
        return 0;
    }
    const uint32_t rej = nvmtl_present_validate_desc(desc, NULL);
    if (rej != NVMTL_PRESENT_REJECT_NONE) {
        g_present_native_stats.invalid_desc++;
        g_present_native_stats.radv_fallbacks++;
        if (reject_mask_out) *reject_mask_out = rej;
        return 0;
    }
    return 1;
}

nvmtl_present_status nvmtl_present_native_execute(nvmtl_present_tracker *tracker,
                                                   const nvmtl_present_desc *desc,
                                                   uint64_t fence_va,
                                                   uint64_t fence_seq,
                                                   int depth_active,
                                                   const nvmtl_present_native_ops *ops,
                                                   nvmtl_present_native_result *out)
{
    if (out) memset(out, 0, sizeof *out);
    g_present_native_stats.attempts++;
    uint32_t rej = NVMTL_PRESENT_REJECT_NONE;
    if (!nvmtl_present_native_prepare(desc, &rej)) {
        if (out) { out->native_used = 0; out->reject_mask = rej; }
        return NVMTL_PRESENT_OK; /* clean fallback to RADV */
    }
    if (!nvmtl_present_validate_fence_va(fence_va)) {
        g_present_native_stats.bad_fence++;
        g_present_native_stats.radv_fallbacks++;
        if (out) { out->native_used = 0; out->reject_mask = NVMTL_PRESENT_REJECT_MISSING_FENCE; }
        return NVMTL_PRESENT_ERR_DESC;
    }
    if (depth_active != 0 && depth_active != 1) {
        g_present_native_stats.state_errors++;
        g_present_native_stats.radv_fallbacks++;
        if (out) { out->native_used = 0; out->reject_mask = NVMTL_PRESENT_REJECT_BAD_ARG; }
        return NVMTL_PRESENT_ERR_ARG;
    }

    nvmtl_present_tracker local;
    nvmtl_present_tracker *trk = tracker ? tracker : &local;
    if (!tracker) nvmtl_present_tracker_init(trk);

    nvmtl_present_status st = nvmtl_present_acquire(trk, desc);
    if (st == NVMTL_PRESENT_OK) st = nvmtl_present_begin_render(trk);
    uint32_t epbuf[256];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, epbuf, sizeof(epbuf) / sizeof(epbuf[0]));
    nvmtl_present_epilogue_info einfo;
    memset(&einfo, 0, sizeof einfo);
    if (st == NVMTL_PRESENT_OK)
        st = nvmtl_present_emit_epilogue(trk, &ib, fence_va, fence_seq, depth_active, &einfo);
    if (st == NVMTL_PRESENT_OK) {
        nvmtl_present_epilogue_info vinfo;
        if (nvmtl_present_validate_epilogue(epbuf, ib.ndw, depth_active, &vinfo) != NVMTL_PRESENT_OK)
            st = NVMTL_PRESENT_ERR_VALIDATE;
    }
    if (st != NVMTL_PRESENT_OK) {
        g_present_native_stats.state_errors++;
        g_present_native_stats.radv_fallbacks++;
        if (out) { out->native_used = 0; out->reject_mask = NVMTL_PRESENT_REJECT_INVALID_EPILOGUE; }
        return st;
    }
    /* Wait for the native GPU fence before any present/scanout action executes. */
    if (ops && ops->wait_native_fence && ops->wait_native_fence(ops->ctx, fence_seq) != 0) {
        g_present_native_stats.fence_wait_failed++;
        g_present_native_stats.radv_fallbacks++;
        if (out) { out->native_used = 0; out->reject_mask = NVMTL_PRESENT_REJECT_MISSING_FENCE; }
        return NVMTL_PRESENT_ERR_STATE;
    }
    st = nvmtl_present_present(trk);
    if (st == NVMTL_PRESENT_OK) st = nvmtl_present_retire(trk);
    if (st != NVMTL_PRESENT_OK) {
        g_present_native_stats.state_errors++;
        g_present_native_stats.radv_fallbacks++;
        if (out) { out->native_used = 0; out->reject_mask = NVMTL_PRESENT_REJECT_OUT_OF_ORDER; }
        return st;
    }
    if (ops && ops->present_drawable) ops->present_drawable(ops->ctx);
    g_present_native_stats.native_presents++;
    if (out) {
        out->native_used = 1;
        out->reject_mask = NVMTL_PRESENT_REJECT_NONE;
        out->fence_va = fence_va;
        out->fence_seq = fence_seq;
        out->epilogue_dw = ib.ndw;
        out->epilogue = einfo;
    }
    return NVMTL_PRESENT_OK;
}

/* ---- Wave 9A W9-NATIVE: headless vs windowed CAMetalLayer drawable present contract ---------------------------- */

int nvmtl_present_drawable_contract(int window_attached, const nvmtl_present_desc *desc,
                                    uint64_t fence_va, uint64_t fence_seq, int gate_on,
                                    nvmtl_present_drawable_verdict *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    out->kind = window_attached ? NVMTL_PRESENT_DRAWABLE_WINDOWED : NVMTL_PRESENT_DRAWABLE_HEADLESS;
    out->native_eligible = 0;
    out->contract = "windowed_radv_fallback";

    /* Headless CAMetalLayer: no WindowServer drawable/window is attached, so native present/scanout is never
     * eligible. Preserve the exact descriptor refusal bits and always add the headless marker. */
    if (!window_attached) {
        const uint32_t rej = desc ? nvmtl_present_validate_desc(desc, NULL)
                                  : NVMTL_PRESENT_REJECT_BAD_ARG;
        out->reject_mask = rej | NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE;
        out->contract = "headless_radv_fallback";
        return 0;
    }
    if (!gate_on) {
        out->reject_mask = NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF;
        return 0;
    }
    if (!desc) {
        out->reject_mask = NVMTL_PRESENT_REJECT_BAD_ARG;
        return 0;
    }
    const uint32_t rej = nvmtl_present_validate_desc(desc, NULL);
    if (rej != NVMTL_PRESENT_REJECT_NONE) {
        out->reject_mask = rej;
        return 0;
    }
    if (fence_va == 0ull || (fence_va & (NVMTL_PRESENT_FENCE_VA_ALIGN - 1ull)) != 0ull || fence_seq == 0ull) {
        out->reject_mask = NVMTL_PRESENT_REJECT_MISSING_FENCE;
        return 0;
    }
    out->native_eligible = 1;
    out->reject_mask = NVMTL_PRESENT_REJECT_NONE;
    out->contract = "windowed_native";
    return 1;
}

nvmtl_present_status nvmtl_present_native_execute_ex(nvmtl_present_tracker *tracker,
                                                      const nvmtl_present_desc *desc,
                                                      uint64_t fence_va, uint64_t fence_seq,
                                                      int depth_active, int window_attached,
                                                      const nvmtl_present_native_ops *ops,
                                                      nvmtl_present_native_result *out)
{
    /* Windowed drawable: identical behaviour to the proven native present path. */
    if (window_attached) {
        return nvmtl_present_native_execute(tracker, desc, fence_va, fence_seq, depth_active, ops, out);
    }
    /* Headless drawable: enforce the contract and fall back cleanly to RADV with zero side effects. */
    if (out) memset(out, 0, sizeof *out);
    g_present_native_stats.attempts++;
    nvmtl_present_drawable_verdict verdict;
    memset(&verdict, 0, sizeof verdict);
    (void)nvmtl_present_drawable_contract(0, desc, fence_va, fence_seq,
                                          nvmtl_present_native_gate_enabled(), &verdict);
    if ((verdict.reject_mask & NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE) != 0u) {
        g_present_native_stats.headless_rejects++;
    } else if (verdict.reject_mask == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF) {
        g_present_native_stats.gate_off++;
    } else {
        g_present_native_stats.invalid_desc++;
    }
    g_present_native_stats.radv_fallbacks++;
    if (out) {
        out->native_used = 0;
        out->reject_mask = verdict.reject_mask;
    }
    return NVMTL_PRESENT_OK;
}
