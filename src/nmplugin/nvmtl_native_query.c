/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_query.c - Pure-C11 GFX11 Occlusion Query (ZPASS_DONE) and
 * GPU Timestamp / Pipeline-Stat Counter Sample Buffer implementation.
 */
#include "nvmtl_native_query.h"

#include <string.h>

/* Compile-time packet word verification */
_Static_assert(NVMTL_QUERY_PKT3_RELEASE_MEM_N7 == 0xC0064900u,
               "RELEASE_MEM header must be 0xC0064900");
_Static_assert(NVMTL_QUERY_PKT3_COPY_DATA_N5 == 0xC0044000u,
               "COPY_DATA header must be 0xC0044000");
_Static_assert(NVMTL_QUERY_DB_COUNT_CONTROL_ENABLE == 0x00000382u,
               "DB_COUNT_CONTROL enable word must match GFX11 PERFECT_ZPASS + ZPASS + SLICE_EVEN/ODD");
_Static_assert(NVMTL_QUERY_EVENT_WORD_ZPASS_DONE == 0x00000101u,
               "ZPASS_DONE event word must be (1 | 1<<8)");
_Static_assert(NVMTL_QUERY_EVENT_WORD_PIPELINESTAT == 0x0000021Eu,
               "SAMPLE_PIPELINESTAT event word must be (30 | 2<<8)");
_Static_assert(NVMTL_QUERY_W2_DATA_SEL_TIMESTAMP == 0x60000000u,
               "RELEASE_MEM DATA_SEL_TIMESTAMP must be 0x60000000 (DATA_SEL=3)");

const char *nvmtl_query_status_name(nvmtl_query_status st)
{
    switch (st) {
    case NVMTL_QUERY_OK:            return "OK";
    case NVMTL_QUERY_ERR_ARG:       return "ERR_ARG";
    case NVMTL_QUERY_ERR_RANGE:     return "ERR_RANGE";
    case NVMTL_QUERY_ERR_ALIGN:     return "ERR_ALIGN";
    case NVMTL_QUERY_ERR_OVERFLOW:  return "ERR_OVERFLOW";
    case NVMTL_QUERY_ERR_NOT_READY: return "ERR_NOT_READY";
    case NVMTL_QUERY_ERR_DOMAIN:    return "ERR_DOMAIN";
    case NVMTL_QUERY_ERR_STATE:     return "ERR_STATE";
    default:                        return "ERR_UNKNOWN";
    }
}

/* ---- Internal helpers ------------------------------------------------------------------------------------------ */

static int query_va_is_canonical(uint64_t va)
{
    if (va == 0ull) return 0;
    if (va < NVMTL_QUERY_VA_LOW_LIMIT) return 1;
    if (va >= NVMTL_QUERY_VA_HIGH_BASE) return 1;
    return 0;
}

static int query_va_span_valid(uint64_t base, uint64_t bytes, uint64_t align)
{
    if (!query_va_is_canonical(base)) return 0;
    if (align > 1ull && (base % align) != 0ull) return 0;
    if (bytes == 0ull) return 0;
    uint64_t last_off = bytes - 1ull;
    if (last_off > UINT64_MAX - base) return 0;
    uint64_t end_inclusive = base + last_off;
    if (!query_va_is_canonical(end_inclusive)) return 0;
    if ((base < NVMTL_QUERY_VA_LOW_LIMIT) != (end_inclusive < NVMTL_QUERY_VA_LOW_LIMIT)) return 0;
    return 1;
}

static int query_pm4_check(const nvmtl_query_pm4_buf *pm4, size_t needed)
{
    if (!pm4 || !pm4->dwords) return NVMTL_QUERY_ERR_ARG;
    if (pm4->count_dwords > pm4->capacity_dwords) return NVMTL_QUERY_ERR_ARG;
    if (pm4->capacity_dwords - pm4->count_dwords < needed) return NVMTL_QUERY_ERR_OVERFLOW;
    return NVMTL_QUERY_OK;
}

static uint64_t query_read_u64_le(const uint8_t *p)
{
    uint64_t v = 0ull;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* ---- Occlusion Query Heap (ZPASS_DONE) ------------------------------------------------------------------------- */

nvmtl_query_status nvmtl_occlusion_heap_init(nvmtl_occlusion_heap *heap,
                                             uint64_t base_gpu_va,
                                             uint32_t slot_count,
                                             uint32_t rb_count,
                                             uint32_t active_rb_mask)
{
    if (!heap) return NVMTL_QUERY_ERR_ARG;
    memset(heap, 0, sizeof(*heap));

    if (slot_count == 0u || slot_count > NVMTL_QUERY_MAX_SLOTS)
        return NVMTL_QUERY_ERR_RANGE;

    if (rb_count == 0u) rb_count = NVMTL_QUERY_PHOENIX_RB_COUNT;
    if (rb_count > NVMTL_QUERY_MAX_RB_COUNT)
        return NVMTL_QUERY_ERR_ARG;

    uint32_t full_mask = (rb_count == 32u) ? 0xFFFFFFFFu : ((1u << rb_count) - 1u);
    if (active_rb_mask == 0u) {
        active_rb_mask = full_mask;
    } else if ((active_rb_mask & ~full_mask) != 0u) {
        return NVMTL_QUERY_ERR_ARG;
    }

    uint32_t stride = rb_count * (uint32_t)NVMTL_QUERY_OCCLUSION_RB_PAIR_BYTES;
    uint64_t total_bytes = (uint64_t)slot_count * (uint64_t)stride;

    if (!query_va_span_valid(base_gpu_va, total_bytes, 8ull))
        return NVMTL_QUERY_ERR_ALIGN;

    heap->base_gpu_va = base_gpu_va;
    heap->slot_count = slot_count;
    heap->rb_count = rb_count;
    heap->active_rb_mask = active_rb_mask;
    heap->slot_stride_bytes = stride;
    heap->total_bytes = total_bytes;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_occlusion_slot_vas(const nvmtl_occlusion_heap *heap,
                                            uint32_t slot_index,
                                            uint64_t *begin_va_out,
                                            uint64_t *end_va_out)
{
    if (!heap || heap->slot_count == 0u || heap->slot_stride_bytes == 0u)
        return NVMTL_QUERY_ERR_ARG;
    if (slot_index >= heap->slot_count)
        return NVMTL_QUERY_ERR_RANGE;

    uint64_t slot_va = heap->base_gpu_va + (uint64_t)slot_index * (uint64_t)heap->slot_stride_bytes;
    if (begin_va_out) *begin_va_out = slot_va;
    if (end_va_out)   *end_va_out   = slot_va + 8ull;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_occlusion_emit_begin_pm4(const nvmtl_occlusion_heap *heap,
                                                  uint32_t slot_index,
                                                  nvmtl_query_pm4_buf *pm4_out)
{
    uint64_t begin_va = 0ull;
    nvmtl_query_status st = nvmtl_occlusion_slot_vas(heap, slot_index, &begin_va, NULL);
    if (st != NVMTL_QUERY_OK) return st;

    st = (nvmtl_query_status)query_pm4_check(pm4_out, NVMTL_QUERY_OCCLUSION_BEGIN_DWORDS);
    if (st != NVMTL_QUERY_OK) return st;

    uint32_t *dw = &pm4_out->dwords[pm4_out->count_dwords];
    /* 1. SET_CONTEXT_REG DB_COUNT_CONTROL = enable */
    dw[0] = NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_SET_CONTEXT_REG, 2u);
    dw[1] = NVMTL_QUERY_CTX_IDX(NVMTL_QUERY_R_DB_COUNT_CONTROL);
    dw[2] = NVMTL_QUERY_DB_COUNT_CONTROL_ENABLE;

    /* 2. EVENT_WRITE ZPASS_DONE -> begin_va */
    dw[3] = NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_EVENT_WRITE, 3u);
    dw[4] = NVMTL_QUERY_EVENT_WORD_ZPASS_DONE;
    dw[5] = (uint32_t)(begin_va & 0xFFFFFFFFull);
    dw[6] = (uint32_t)(begin_va >> 32);

    pm4_out->count_dwords += NVMTL_QUERY_OCCLUSION_BEGIN_DWORDS;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_occlusion_emit_end_pm4(const nvmtl_occlusion_heap *heap,
                                                uint32_t slot_index,
                                                nvmtl_query_pm4_buf *pm4_out)
{
    uint64_t end_va = 0ull;
    nvmtl_query_status st = nvmtl_occlusion_slot_vas(heap, slot_index, NULL, &end_va);
    if (st != NVMTL_QUERY_OK) return st;

    st = (nvmtl_query_status)query_pm4_check(pm4_out, NVMTL_QUERY_OCCLUSION_END_DWORDS);
    if (st != NVMTL_QUERY_OK) return st;

    uint32_t *dw = &pm4_out->dwords[pm4_out->count_dwords];
    /* 1. EVENT_WRITE ZPASS_DONE -> end_va */
    dw[0] = NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_EVENT_WRITE, 3u);
    dw[1] = NVMTL_QUERY_EVENT_WORD_ZPASS_DONE;
    dw[2] = (uint32_t)(end_va & 0xFFFFFFFFull);
    dw[3] = (uint32_t)(end_va >> 32);

    /* 2. SET_CONTEXT_REG DB_COUNT_CONTROL = 0 (disable) */
    dw[4] = NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_SET_CONTEXT_REG, 2u);
    dw[5] = NVMTL_QUERY_CTX_IDX(NVMTL_QUERY_R_DB_COUNT_CONTROL);
    dw[6] = NVMTL_QUERY_DB_COUNT_CONTROL_DISABLE;

    pm4_out->count_dwords += NVMTL_QUERY_OCCLUSION_END_DWORDS;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_occlusion_resolve_slot(const nvmtl_occlusion_heap *heap,
                                                const void *raw_slot_bytes,
                                                size_t raw_slot_len,
                                                nvmtl_visibility_mode mode,
                                                uint64_t *result_out)
{
    if (!heap || !raw_slot_bytes || !result_out) return NVMTL_QUERY_ERR_ARG;
    if (heap->rb_count == 0u || heap->rb_count > NVMTL_QUERY_MAX_RB_COUNT ||
        heap->slot_stride_bytes == 0u || heap->active_rb_mask == 0u)
        return NVMTL_QUERY_ERR_ARG;
    if (raw_slot_len < (size_t)heap->slot_stride_bytes)
        return NVMTL_QUERY_ERR_RANGE;

    if (mode != NVMTL_VISIBILITY_DISABLED &&
        mode != NVMTL_VISIBILITY_BOOLEAN &&
        mode != NVMTL_VISIBILITY_COUNTING)
        return NVMTL_QUERY_ERR_ARG;

    if (mode == NVMTL_VISIBILITY_DISABLED) {
        *result_out = 0ull;
        return NVMTL_QUERY_OK;
    }

    const uint8_t *base = (const uint8_t *)raw_slot_bytes;
    uint64_t total_passed = 0ull;

    for (uint32_t rb = 0u; rb < heap->rb_count; rb++) {
        if ((heap->active_rb_mask & (1u << rb)) == 0u) continue;

        const uint8_t *pair = base + (size_t)rb * (size_t)NVMTL_QUERY_OCCLUSION_RB_PAIR_BYTES;
        uint64_t begin_raw = query_read_u64_le(pair + 0u);
        uint64_t end_raw   = query_read_u64_le(pair + 8u);

        /* Fail-closed if hardware valid bit (bit 63) is missing on either begin or end */
        if ((begin_raw & NVMTL_QUERY_ZPASS_VALID_BIT) == 0ull ||
            (end_raw & NVMTL_QUERY_ZPASS_VALID_BIT) == 0ull) {
            return NVMTL_QUERY_ERR_NOT_READY;
        }

        uint64_t begin_val = begin_raw & NVMTL_QUERY_ZPASS_COUNT_MASK;
        uint64_t end_val   = end_raw & NVMTL_QUERY_ZPASS_COUNT_MASK;
        /* Exact 63-bit modular delta handles wrap-around cleanly */
        uint64_t delta = (end_val - begin_val) & NVMTL_QUERY_ZPASS_COUNT_MASK;

        if (delta > UINT64_MAX - total_passed) {
            total_passed = UINT64_MAX;
        } else {
            total_passed += delta;
        }
    }

    if (mode == NVMTL_VISIBILITY_BOOLEAN) {
        *result_out = (total_passed > 0ull) ? 1ull : 0ull;
    } else {
        *result_out = total_passed;
    }
    return NVMTL_QUERY_OK;
}

/* ---- Timestamp & Pipeline-Stat Counter Sample Buffer ----------------------------------------------------------- */

nvmtl_query_status nvmtl_counter_buffer_init(nvmtl_counter_sample_buffer *csb,
                                             uint64_t timestamp_base_va,
                                             uint32_t timestamp_slot_count,
                                             uint64_t gpu_clock_hz,
                                             uint64_t pipelinestat_base_va,
                                             uint32_t pipelinestat_slot_count)
{
    if (!csb) return NVMTL_QUERY_ERR_ARG;
    memset(csb, 0, sizeof(*csb));

    if (timestamp_slot_count == 0u || timestamp_slot_count > NVMTL_QUERY_MAX_SLOTS)
        return NVMTL_QUERY_ERR_RANGE;

    if (gpu_clock_hz == 0ull) gpu_clock_hz = NVMTL_QUERY_PHOENIX_CLOCK_HZ;

    uint64_t ts_bytes = (uint64_t)timestamp_slot_count * 8ull;
    if (!query_va_span_valid(timestamp_base_va, ts_bytes, 8ull))
        return NVMTL_QUERY_ERR_ALIGN;

    if (pipelinestat_slot_count > 0u) {
        if (pipelinestat_slot_count > NVMTL_QUERY_MAX_SLOTS)
            return NVMTL_QUERY_ERR_RANGE;
        uint64_t ps_bytes = (uint64_t)pipelinestat_slot_count * NVMTL_QUERY_PIPELINESTAT_PAIR_BYTES;
        if (!query_va_span_valid(pipelinestat_base_va, ps_bytes, 8ull))
            return NVMTL_QUERY_ERR_ALIGN;
    } else if (pipelinestat_base_va != 0ull) {
        return NVMTL_QUERY_ERR_ARG;
    }

    csb->timestamp_base_va = timestamp_base_va;
    csb->timestamp_slot_count = timestamp_slot_count;
    csb->gpu_clock_hz = gpu_clock_hz;
    csb->pipelinestat_base_va = pipelinestat_base_va;
    csb->pipelinestat_slot_count = pipelinestat_slot_count;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_counter_timestamp_va(const nvmtl_counter_sample_buffer *csb,
                                              uint32_t slot_index,
                                              uint64_t *va_out)
{
    if (!csb || csb->timestamp_slot_count == 0u) return NVMTL_QUERY_ERR_ARG;
    if (slot_index >= csb->timestamp_slot_count) return NVMTL_QUERY_ERR_RANGE;
    if (va_out) *va_out = csb->timestamp_base_va + (uint64_t)slot_index * 8ull;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_counter_pipelinestat_vas(const nvmtl_counter_sample_buffer *csb,
                                                  uint32_t slot_index,
                                                  uint64_t *begin_va_out,
                                                  uint64_t *end_va_out)
{
    if (!csb || csb->pipelinestat_slot_count == 0u) return NVMTL_QUERY_ERR_ARG;
    if (slot_index >= csb->pipelinestat_slot_count) return NVMTL_QUERY_ERR_RANGE;

    uint64_t pair_va = csb->pipelinestat_base_va +
                       (uint64_t)slot_index * NVMTL_QUERY_PIPELINESTAT_PAIR_BYTES;
    if (begin_va_out) *begin_va_out = pair_va;
    if (end_va_out)   *end_va_out   = pair_va + NVMTL_QUERY_PIPELINESTAT_SNAP_BYTES;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_counter_emit_timestamp_pm4(const nvmtl_counter_sample_buffer *csb,
                                                    nvmtl_query_queue_kind queue_kind,
                                                    uint32_t slot_index,
                                                    nvmtl_query_pm4_buf *pm4_out)
{
    if (queue_kind != NVMTL_QUERY_QUEUE_GFX && queue_kind != NVMTL_QUERY_QUEUE_COMPUTE)
        return NVMTL_QUERY_ERR_DOMAIN;

    uint64_t va = 0ull;
    nvmtl_query_status st = nvmtl_counter_timestamp_va(csb, slot_index, &va);
    if (st != NVMTL_QUERY_OK) return st;

    st = (nvmtl_query_status)query_pm4_check(pm4_out, NVMTL_QUERY_TIMESTAMP_DWORDS);
    if (st != NVMTL_QUERY_OK) return st;

    uint32_t w1 = (queue_kind == NVMTL_QUERY_QUEUE_COMPUTE)
                      ? NVMTL_QUERY_W1_CS_DONE
                      : NVMTL_QUERY_W1_BOTTOM_OF_PIPE_TS;

    uint32_t *dw = &pm4_out->dwords[pm4_out->count_dwords];
    dw[0] = NVMTL_QUERY_PKT3_RELEASE_MEM_N7;
    dw[1] = w1;
    dw[2] = NVMTL_QUERY_W2_DATA_SEL_TIMESTAMP; /* PWS_ENABLE=0, DATA_SEL=3 (64-bit GPU clock) */
    dw[3] = (uint32_t)(va & 0xFFFFFFFFull);
    dw[4] = (uint32_t)(va >> 32);
    dw[5] = 0u;
    dw[6] = 0u;
    dw[7] = 0u;

    pm4_out->count_dwords += NVMTL_QUERY_TIMESTAMP_DWORDS;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_counter_emit_pipelinestat_pm4(const nvmtl_counter_sample_buffer *csb,
                                                       nvmtl_query_queue_kind queue_kind,
                                                       uint32_t slot_index,
                                                       int is_end,
                                                       nvmtl_query_pm4_buf *pm4_out)
{
    if (queue_kind != NVMTL_QUERY_QUEUE_GFX)
        return NVMTL_QUERY_ERR_DOMAIN;

    uint64_t begin_va = 0ull, end_va = 0ull;
    nvmtl_query_status st = nvmtl_counter_pipelinestat_vas(csb, slot_index, &begin_va, &end_va);
    if (st != NVMTL_QUERY_OK) return st;

    st = (nvmtl_query_status)query_pm4_check(pm4_out, NVMTL_QUERY_PIPELINESTAT_DWORDS);
    if (st != NVMTL_QUERY_OK) return st;

    uint64_t target_va = is_end ? end_va : begin_va;
    uint32_t *dw = &pm4_out->dwords[pm4_out->count_dwords];
    dw[0] = NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_EVENT_WRITE, 3u);
    dw[1] = NVMTL_QUERY_EVENT_WORD_PIPELINESTAT;
    dw[2] = (uint32_t)(target_va & 0xFFFFFFFFull);
    dw[3] = (uint32_t)(target_va >> 32);

    pm4_out->count_dwords += NVMTL_QUERY_PIPELINESTAT_DWORDS;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_query_emit_copy_data64_pm4(uint64_t src_va,
                                                    uint64_t dst_va,
                                                    nvmtl_query_pm4_buf *pm4_out)
{
    if (!query_va_span_valid(src_va, 8ull, 8ull) ||
        !query_va_span_valid(dst_va, 8ull, 8ull))
        return NVMTL_QUERY_ERR_ALIGN;

    nvmtl_query_status st = (nvmtl_query_status)query_pm4_check(pm4_out, NVMTL_QUERY_COPY_DATA_DWORDS);
    if (st != NVMTL_QUERY_OK) return st;

    uint32_t *dw = &pm4_out->dwords[pm4_out->count_dwords];
    dw[0] = NVMTL_QUERY_PKT3_COPY_DATA_N5;
    dw[1] = NVMTL_QUERY_COPY_FLAGS_MEM64;
    dw[2] = (uint32_t)(src_va & 0xFFFFFFFFull);
    dw[3] = (uint32_t)(src_va >> 32);
    dw[4] = (uint32_t)(dst_va & 0xFFFFFFFFull);
    dw[5] = (uint32_t)(dst_va >> 32);

    pm4_out->count_dwords += NVMTL_QUERY_COPY_DATA_DWORDS;
    return NVMTL_QUERY_OK;
}

/* ---- Overflow-safe 128-bit timestamp math & resolution --------------------------------------------------------- */

nvmtl_query_status nvmtl_query_ticks_to_ns(uint64_t delta_ticks,
                                           uint64_t gpu_clock_hz,
                                           uint64_t *ns_out)
{
    if (!ns_out || gpu_clock_hz == 0ull) return NVMTL_QUERY_ERR_ARG;

    const uint64_t ns_per_sec = 1000000000ull;
    unsigned __int128 num = (unsigned __int128)delta_ticks * (unsigned __int128)ns_per_sec;
    unsigned __int128 res = num / (unsigned __int128)gpu_clock_hz;

    /* Reserve UINT64_MAX for NVMTL_COUNTER_ERROR_VALUE */
    if (res >= (unsigned __int128)NVMTL_COUNTER_ERROR_VALUE)
        return NVMTL_QUERY_ERR_OVERFLOW;

    *ns_out = (uint64_t)res;
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_query_resolve_timestamps(const nvmtl_counter_sample_buffer *csb,
                                                  const uint64_t *raw_ticks,
                                                  uint32_t count,
                                                  const nvmtl_clock_calibration *calib,
                                                  uint64_t *resolved_ns_out)
{
    if (!csb || csb->gpu_clock_hz == 0ull) return NVMTL_QUERY_ERR_ARG;
    if (count > 0u && (!raw_ticks || !resolved_ns_out)) return NVMTL_QUERY_ERR_ARG;
    if (count > csb->timestamp_slot_count) return NVMTL_QUERY_ERR_RANGE;

    const int use_calib = (calib != NULL && calib->calibrated != 0);

    for (uint32_t i = 0u; i < count; i++) {
        uint64_t raw = raw_ticks[i];
        if (raw == 0ull || raw == NVMTL_COUNTER_ERROR_VALUE) {
            resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
            continue;
        }

        if (!use_calib) {
            uint64_t ns = 0ull;
            if (nvmtl_query_ticks_to_ns(raw, csb->gpu_clock_hz, &ns) != NVMTL_QUERY_OK) {
                resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
            } else {
                resolved_ns_out[i] = ns;
            }
        } else {
            if (raw >= calib->gpu_tick_0) {
                uint64_t delta_ticks = raw - calib->gpu_tick_0;
                uint64_t delta_ns = 0ull;
                if (nvmtl_query_ticks_to_ns(delta_ticks, csb->gpu_clock_hz, &delta_ns) != NVMTL_QUERY_OK) {
                    resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
                } else if (delta_ns >= NVMTL_COUNTER_ERROR_VALUE - calib->cpu_ns_0) {
                    resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
                } else {
                    resolved_ns_out[i] = calib->cpu_ns_0 + delta_ns;
                }
            } else {
                uint64_t back_ticks = calib->gpu_tick_0 - raw;
                uint64_t back_ns = 0ull;
                if (nvmtl_query_ticks_to_ns(back_ticks, csb->gpu_clock_hz, &back_ns) != NVMTL_QUERY_OK) {
                    resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
                } else if (back_ns > calib->cpu_ns_0) {
                    resolved_ns_out[i] = NVMTL_COUNTER_ERROR_VALUE;
                } else {
                    resolved_ns_out[i] = calib->cpu_ns_0 - back_ns;
                }
            }
        }
    }
    return NVMTL_QUERY_OK;
}

nvmtl_query_status nvmtl_query_resolve_pipelinestat(const void *raw_pair_bytes,
                                                    size_t raw_pair_len,
                                                    uint64_t deltas_out[NVMTL_QUERY_PIPELINESTAT_COUNTERS])
{
    if (!raw_pair_bytes || !deltas_out) return NVMTL_QUERY_ERR_ARG;
    if (raw_pair_len < (size_t)NVMTL_QUERY_PIPELINESTAT_PAIR_BYTES)
        return NVMTL_QUERY_ERR_RANGE;

    const uint8_t *begin_base = (const uint8_t *)raw_pair_bytes;
    const uint8_t *end_base   = begin_base + NVMTL_QUERY_PIPELINESTAT_SNAP_BYTES;

    for (uint32_t i = 0u; i < NVMTL_QUERY_PIPELINESTAT_COUNTERS; i++) {
        uint64_t b = query_read_u64_le(begin_base + (size_t)i * 8u);
        uint64_t e = query_read_u64_le(end_base   + (size_t)i * 8u);
        deltas_out[i] = e - b; /* unsigned 64-bit modular wrap delta */
    }
    return NVMTL_QUERY_OK;
}
