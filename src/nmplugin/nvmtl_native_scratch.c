/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_scratch.c - GFX11 (RDNA 3 / Phoenix 780M) dynamic scratch ring
 * allocator and TMPRING / scratch-base register programming foundation.
 *
 * See nvmtl_native_scratch.h for the exact register/bitfield provenance and
 * the fail-closed allocator contract. Pure C11; strictly offline.
 */
#include "nvmtl_native_scratch.h"

#include <string.h>

/* ---- status -------------------------------------------------------------------------------------------------- */

const char *nvmtl_scratch_status_name(nvmtl_scratch_status s)
{
    switch (s) {
    case NVMTL_SCRATCH_OK:               return "ok";
    case NVMTL_SCRATCH_ERR_ARG:          return "invalid argument";
    case NVMTL_SCRATCH_ERR_ALIGN:        return "alignment violation";
    case NVMTL_SCRATCH_ERR_WAVES:        return "wave count out of range";
    case NVMTL_SCRATCH_ERR_WAVESIZE:     return "wavesize exceeds GFX11 field";
    case NVMTL_SCRATCH_ERR_OVERFLOW:     return "arithmetic overflow";
    case NVMTL_SCRATCH_ERR_BUDGET:       return "scratch budget exceeded";
    case NVMTL_SCRATCH_ERR_TOO_SMALL:    return "scratch BO too small";
    case NVMTL_SCRATCH_ERR_VA_ZERO:      return "scratch base VA is zero";
    case NVMTL_SCRATCH_ERR_ALIAS:        return "scratch VA aliases live/deferred BO";
    case NVMTL_SCRATCH_ERR_RETIRED_FULL: return "deferred retirement queue full";
    case NVMTL_SCRATCH_ERR_CAPACITY:     return "PM4 output buffer too small";
    case NVMTL_SCRATCH_ERR_CONFIG:       return "invalid GPU configuration";
    }
    return "unknown";
}

/* ---- GPU geometry -------------------------------------------------------------------------------------------- */

nvmtl_scratch_status nvmtl_scratch_gpu_info_phoenix(nvmtl_scratch_gpu_info *out)
{
    if (!out) return NVMTL_SCRATCH_ERR_ARG;
    out->max_se = NVMTL_SCRATCH_PHOENIX_MAX_SE;
    out->max_cu = NVMTL_SCRATCH_PHOENIX_MAX_CU;
    out->simd_per_cu = NVMTL_SCRATCH_PHOENIX_SIMD_PER_CU;
    out->max_waves_per_simd = NVMTL_SCRATCH_PHOENIX_MAX_WAVES_PER_SIMD;
    out->wavesize_granularity = NVMTL_SCRATCH_GRANULE_BYTES;
    out->wavesize_granularity_shift = NVMTL_SCRATCH_GRANULE_SHIFT;
    out->max_wavesize_256b = NVMTL_SCRATCH_MAX_STRIDE_FIELD;
    out->max_budget_bytes = NVMTL_SCRATCH_DEFAULT_BUDGET_BYTES;
    return NVMTL_SCRATCH_OK;
}

static nvmtl_scratch_status gpu_validate(const nvmtl_scratch_gpu_info *gpu)
{
    if (!gpu) return NVMTL_SCRATCH_ERR_ARG;
    if (gpu->max_se == 0u || gpu->max_se > 16u) return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->max_cu == 0u || gpu->max_cu > 1024u) return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->simd_per_cu == 0u || gpu->simd_per_cu > 16u) return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->max_waves_per_simd == 0u || gpu->max_waves_per_simd > 64u) return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->wavesize_granularity != NVMTL_SCRATCH_GRANULE_BYTES ||
        gpu->wavesize_granularity_shift != NVMTL_SCRATCH_GRANULE_SHIFT)
        return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->max_wavesize_256b == 0u || gpu->max_wavesize_256b > NVMTL_SCRATCH_MAX_STRIDE_FIELD)
        return NVMTL_SCRATCH_ERR_CONFIG;
    if (gpu->max_budget_bytes == 0ull || gpu->max_budget_bytes > NVMTL_SCRATCH_DEFAULT_BUDGET_BYTES)
        return NVMTL_SCRATCH_ERR_CONFIG;

    const uint64_t waves = (uint64_t)gpu->max_se * (uint64_t)gpu->max_cu *
                           (uint64_t)gpu->simd_per_cu * (uint64_t)gpu->max_waves_per_simd;
    if (waves == 0ull) return NVMTL_SCRATCH_ERR_CONFIG;
    if (waves / (uint64_t)gpu->max_se > (uint64_t)NVMTL_SCRATCH_TMPRING_WAVES_MAX)
        return NVMTL_SCRATCH_ERR_CONFIG;
    return NVMTL_SCRATCH_OK;
}

uint32_t nvmtl_scratch_max_waves(const nvmtl_scratch_gpu_info *gpu)
{
    if (!gpu) return 0u;
    if (gpu_validate(gpu) != NVMTL_SCRATCH_OK) return 0u;
    const uint64_t waves = (uint64_t)gpu->max_se * (uint64_t)gpu->max_cu *
                           (uint64_t)gpu->simd_per_cu * (uint64_t)gpu->max_waves_per_simd;
    if (waves > 0xFFFFFFFFull) return 0u;
    return (uint32_t)waves;
}

/* ---- encoding helpers ---------------------------------------------------------------------------------------- */

nvmtl_scratch_status nvmtl_scratch_align_wavesize(uint32_t raw_bytes_per_wave,
                                                  uint32_t *aligned_out)
{
    if (!aligned_out) return NVMTL_SCRATCH_ERR_ARG;
    *aligned_out = 0u;
    if (raw_bytes_per_wave == 0u) return NVMTL_SCRATCH_ERR_ARG;
    if (raw_bytes_per_wave > NVMTL_SCRATCH_MAX_STRIDE_BYTES) return NVMTL_SCRATCH_ERR_WAVESIZE;
    if (raw_bytes_per_wave > UINT32_MAX - (NVMTL_SCRATCH_GRANULE_BYTES - 1u))
        return NVMTL_SCRATCH_ERR_OVERFLOW;
    const uint32_t aligned = (raw_bytes_per_wave + (NVMTL_SCRATCH_GRANULE_BYTES - 1u)) &
                             ~(NVMTL_SCRATCH_GRANULE_BYTES - 1u);
    if (aligned == 0u) return NVMTL_SCRATCH_ERR_OVERFLOW;
    /* Mesa ac_compute_scratch_wavesize() ORs 256 to make the item count odd;
     * reject values whose rounded stride cannot be represented in the 15-bit
     * GFX11 WAVESIZE field. */
    if ((aligned >> NVMTL_SCRATCH_GRANULE_SHIFT) > NVMTL_SCRATCH_MAX_STRIDE_FIELD ||
        ((aligned | NVMTL_SCRATCH_GRANULE_BYTES) >> NVMTL_SCRATCH_GRANULE_SHIFT) >
            NVMTL_SCRATCH_MAX_STRIDE_FIELD)
        return NVMTL_SCRATCH_ERR_WAVESIZE;
    *aligned_out = aligned;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_encoded_stride(uint32_t aligned_bytes_per_wave,
                                                  uint32_t *stride_out)
{
    if (!stride_out) return NVMTL_SCRATCH_ERR_ARG;
    *stride_out = 0u;
    if (aligned_bytes_per_wave == 0u) return NVMTL_SCRATCH_ERR_ARG;
    if ((aligned_bytes_per_wave & (NVMTL_SCRATCH_GRANULE_BYTES - 1u)) != 0u)
        return NVMTL_SCRATCH_ERR_ALIGN;
    if ((aligned_bytes_per_wave >> NVMTL_SCRATCH_GRANULE_SHIFT) > NVMTL_SCRATCH_MAX_STRIDE_FIELD)
        return NVMTL_SCRATCH_ERR_WAVESIZE;
    /* GFX11: ac_compute_scratch_wavesize() = bytes_per_wave | 256 (odd stride). */
    const uint32_t stride = aligned_bytes_per_wave | NVMTL_SCRATCH_GRANULE_BYTES;
    if ((stride >> NVMTL_SCRATCH_GRANULE_SHIFT) > NVMTL_SCRATCH_MAX_STRIDE_FIELD)
        return NVMTL_SCRATCH_ERR_WAVESIZE;
    *stride_out = stride;
    return NVMTL_SCRATCH_OK;
}

typedef struct {
    uint32_t stride_bytes;
    uint32_t waves_total;
    uint32_t waves_per_se;
    uint32_t tmpring_word;
    uint64_t required_bytes;
} scratch_layout;

static nvmtl_scratch_status scratch_layout_compute(const nvmtl_scratch_gpu_info *gpu_in,
                                                   uint32_t bytes_per_wave,
                                                   uint32_t requested_waves,
                                                   uint64_t budget_bytes,
                                                   scratch_layout *out)
{
    nvmtl_scratch_gpu_info fallback;
    if (!out) return NVMTL_SCRATCH_ERR_ARG;
    memset(out, 0, sizeof(*out));

    const nvmtl_scratch_gpu_info *gpu = gpu_in;
    if (!gpu) {
        (void)nvmtl_scratch_gpu_info_phoenix(&fallback);
        gpu = &fallback;
    }
    nvmtl_scratch_status st = gpu_validate(gpu);
    if (st != NVMTL_SCRATCH_OK) return st;
    if (budget_bytes == 0ull || budget_bytes > NVMTL_SCRATCH_DEFAULT_BUDGET_BYTES)
        return NVMTL_SCRATCH_ERR_BUDGET;

    if (bytes_per_wave == 0u) return NVMTL_SCRATCH_ERR_ARG;
    if ((bytes_per_wave & (NVMTL_SCRATCH_GRANULE_BYTES - 1u)) != 0u)
        return NVMTL_SCRATCH_ERR_ALIGN;

    uint32_t stride = 0u;
    st = nvmtl_scratch_encoded_stride(bytes_per_wave, &stride);
    if (st != NVMTL_SCRATCH_OK) return st;
    const uint32_t wavesize_field = stride >> NVMTL_SCRATCH_GRANULE_SHIFT;
    if (wavesize_field == 0u || wavesize_field > gpu->max_wavesize_256b)
        return NVMTL_SCRATCH_ERR_WAVESIZE;

    const uint32_t max_waves = nvmtl_scratch_max_waves(gpu);
    if (max_waves == 0u) return NVMTL_SCRATCH_ERR_CONFIG;

    const uint32_t waves_total = (requested_waves == 0u) ? max_waves : requested_waves;
    if (waves_total == 0u || waves_total > max_waves) return NVMTL_SCRATCH_ERR_WAVES;

    /* GFX11 WAVES is per shader engine (Mesa ac_get_scratch_tmpring_size). */
    const uint32_t waves_per_se = waves_total / gpu->max_se;
    if (waves_per_se == 0u || waves_per_se > NVMTL_SCRATCH_TMPRING_WAVES_MAX)
        return NVMTL_SCRATCH_ERR_WAVES;

    if ((uint64_t)waves_total > UINT64_MAX / (uint64_t)stride) return NVMTL_SCRATCH_ERR_OVERFLOW;
    const uint64_t required = (uint64_t)waves_total * (uint64_t)stride;
    if (required > budget_bytes) return NVMTL_SCRATCH_ERR_BUDGET;

    out->stride_bytes = stride;
    out->waves_total = waves_total;
    out->waves_per_se = waves_per_se;
    out->tmpring_word = NVMTL_SCRATCH_TMPRING_WAVES(waves_per_se) |
                        NVMTL_SCRATCH_TMPRING_WAVESIZE(wavesize_field);
    out->required_bytes = required;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_encode_tmpring(const nvmtl_scratch_gpu_info *gpu,
                                                  uint32_t bytes_per_wave,
                                                  uint32_t requested_waves,
                                                  uint32_t *tmpring_out,
                                                  uint32_t *waves_enc_out)
{
    if (!tmpring_out) return NVMTL_SCRATCH_ERR_ARG;
    *tmpring_out = 0u;
    if (waves_enc_out) *waves_enc_out = 0u;

    nvmtl_scratch_gpu_info fallback;
    const nvmtl_scratch_gpu_info *eff = gpu;
    if (!eff) {
        (void)nvmtl_scratch_gpu_info_phoenix(&fallback);
        eff = &fallback;
    }
    scratch_layout layout;
    nvmtl_scratch_status st = scratch_layout_compute(eff, bytes_per_wave, requested_waves,
                                                     eff->max_budget_bytes, &layout);
    if (st != NVMTL_SCRATCH_OK) return st;
    *tmpring_out = layout.tmpring_word;
    if (waves_enc_out) *waves_enc_out = layout.waves_per_se;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_required_bytes(const nvmtl_scratch_gpu_info *gpu,
                                                  uint32_t bytes_per_wave,
                                                  uint32_t requested_waves,
                                                  uint64_t *required_out,
                                                  uint32_t *stride_out,
                                                  uint32_t *waves_out)
{
    if (required_out) *required_out = 0ull;
    if (stride_out) *stride_out = 0u;
    if (waves_out) *waves_out = 0u;

    nvmtl_scratch_gpu_info fallback;
    const nvmtl_scratch_gpu_info *eff = gpu;
    if (!eff) {
        (void)nvmtl_scratch_gpu_info_phoenix(&fallback);
        eff = &fallback;
    }
    scratch_layout layout;
    nvmtl_scratch_status st = scratch_layout_compute(eff, bytes_per_wave, requested_waves,
                                                     eff->max_budget_bytes, &layout);
    if (st != NVMTL_SCRATCH_OK) return st;
    if (required_out) *required_out = layout.required_bytes;
    if (stride_out) *stride_out = layout.stride_bytes;
    if (waves_out) *waves_out = layout.waves_total;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_encode_base_va(uint64_t scratch_va,
                                                  uint32_t *base_lo_out,
                                                  uint32_t *base_hi_out)
{
    if (!base_lo_out || !base_hi_out) return NVMTL_SCRATCH_ERR_ARG;
    *base_lo_out = 0u;
    *base_hi_out = 0u;
    if ((scratch_va & (NVMTL_SCRATCH_ALIGN_BYTES - 1u)) != 0u)
        return NVMTL_SCRATCH_ERR_ALIGN;
    if ((scratch_va & 0x0000FFFFFFFFFFFFull) == 0ull)
        return NVMTL_SCRATCH_ERR_VA_ZERO;
    *base_lo_out = (uint32_t)(scratch_va >> 8);
    *base_hi_out = (uint32_t)((scratch_va >> 40) & NVMTL_SCRATCH_BASE_HI_MASK);
    return NVMTL_SCRATCH_OK;
}

/* ---- allocator helpers --------------------------------------------------------------------------------------- */

static int scratch_ranges_overlap(uint64_t a_va, uint64_t a_size,
                                  uint64_t b_va, uint64_t b_size)
{
    if (a_size == 0ull || b_size == 0ull) return 0;
    const uint64_t a_end = (a_va > UINT64_MAX - a_size) ? UINT64_MAX : a_va + a_size;
    const uint64_t b_end = (b_va > UINT64_MAX - b_size) ? UINT64_MAX : b_va + b_size;
    return (a_va < b_end) && (b_va < a_end);
}

static void scratch_fill_binding(const nvmtl_scratch_bo *bo,
                                 uint32_t requested_bytes_per_wave,
                                 uint32_t requested_waves,
                                 int grew,
                                 nvmtl_scratch_binding *out)
{
    memset(out, 0, sizeof(*out));
    out->enabled = 1;
    out->va = bo->va;
    out->bo_size_bytes = bo->size_bytes;
    out->requested_bytes_per_wave = requested_bytes_per_wave;
    out->requested_waves = requested_waves;
    out->bytes_per_wave = bo->bytes_per_wave;
    out->stride_bytes = bo->stride_bytes;
    out->waves = bo->waves;
    out->waves_per_se = bo->waves_per_se;
    out->tmpring_word = bo->tmpring_word;
    out->base_lo = bo->base_lo;
    out->base_hi = bo->base_hi;
    out->grew = grew;
}

static void scratch_update_peaks(nvmtl_scratch_allocator *a)
{
    if (a->has_active) {
        if (a->active.size_bytes > a->peak_active_bytes)
            a->peak_active_bytes = a->active.size_bytes;
        if (a->active.waves > a->max_waves_seen)
            a->max_waves_seen = a->active.waves;
        if (a->active.stride_bytes > a->max_stride_bytes_seen)
            a->max_stride_bytes_seen = a->active.stride_bytes;
    }
    const uint64_t live = (a->has_active ? a->active.size_bytes : 0ull) + a->retired_pending_bytes;
    if (live > a->peak_live_bytes) a->peak_live_bytes = live;
}

/* ---- allocator public API ------------------------------------------------------------------------------------ */

nvmtl_scratch_status nvmtl_scratch_init(nvmtl_scratch_allocator *a,
                                        const nvmtl_scratch_gpu_info *gpu)
{
    if (!a) return NVMTL_SCRATCH_ERR_ARG;
    nvmtl_scratch_gpu_info info;
    if (gpu) {
        info = *gpu;
    } else {
        (void)nvmtl_scratch_gpu_info_phoenix(&info);
    }
    nvmtl_scratch_status st = gpu_validate(&info);
    if (st != NVMTL_SCRATCH_OK) return st;
    memset(a, 0, sizeof(*a));
    a->gpu = info;
    a->budget_bytes = info.max_budget_bytes;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_set_budget(nvmtl_scratch_allocator *a,
                                              uint64_t budget_bytes)
{
    if (!a) return NVMTL_SCRATCH_ERR_ARG;
    if (budget_bytes == 0ull || budget_bytes > a->gpu.max_budget_bytes) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_BUDGET;
    }
    a->budget_bytes = budget_bytes;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_acquire(nvmtl_scratch_allocator *a,
                                           uint32_t bytes_per_wave,
                                           uint32_t requested_waves,
                                           uint64_t candidate_va,
                                           uint64_t candidate_bo_bytes,
                                           uint64_t submit_fence,
                                           nvmtl_scratch_binding *out)
{
    if (!a || !out) return NVMTL_SCRATCH_ERR_ARG;
    memset(out, 0, sizeof(*out));

    /* Explicit scratch-free path: emit disabled binding, leave active state intact. */
    if (bytes_per_wave == 0u) return NVMTL_SCRATCH_OK;

    if (submit_fence == 0ull) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_ARG;
    }

    scratch_layout layout;
    nvmtl_scratch_status st = scratch_layout_compute(&a->gpu, bytes_per_wave, requested_waves,
                                                     a->budget_bytes, &layout);
    if (st != NVMTL_SCRATCH_OK) {
        a->reject_count++;
        return st;
    }

    /* High-water reuse: never shrink a live scratch BO or change WAVESIZE while
     * in-flight fences may still reference it. */
    if (a->has_active &&
        layout.stride_bytes <= a->active.stride_bytes &&
        layout.waves_total <= a->active.waves) {
        if (submit_fence > a->active.bound_fence)
            a->active.bound_fence = submit_fence;
        scratch_fill_binding(&a->active, bytes_per_wave, requested_waves, 0, out);
        a->reuse_count++;
        return NVMTL_SCRATCH_OK;
    }

    /* Grow path: validate the candidate BO atomically before mutating state. */
    uint32_t base_lo = 0u, base_hi = 0u;
    st = nvmtl_scratch_encode_base_va(candidate_va, &base_lo, &base_hi);
    if (st != NVMTL_SCRATCH_OK) {
        a->reject_count++;
        return st;
    }
    if (candidate_bo_bytes > UINT64_MAX - candidate_va) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_OVERFLOW;
    }
    if (candidate_bo_bytes < layout.required_bytes) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_TOO_SMALL;
    }
    if (candidate_bo_bytes > a->budget_bytes) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_BUDGET;
    }
    if (a->has_active &&
        scratch_ranges_overlap(candidate_va, candidate_bo_bytes,
                               a->active.va, a->active.size_bytes)) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_ALIAS;
    }
    for (uint32_t i = 0u; i < a->retired_count; i++) {
        if (a->retired[i].used &&
            scratch_ranges_overlap(candidate_va, candidate_bo_bytes,
                                   a->retired[i].bo.va, a->retired[i].bo.size_bytes)) {
            a->reject_count++;
            return NVMTL_SCRATCH_ERR_ALIAS;
        }
    }

    const int need_defer = a->has_active && a->active.bound_fence > a->completed_fence;
    if (need_defer && a->retired_count >= NVMTL_SCRATCH_MAX_RETIRED) {
        a->reject_count++;
        return NVMTL_SCRATCH_ERR_RETIRED_FULL;
    }

    /* Commit retirement of the old BO, then install the new active BO. */
    if (a->has_active) {
        if (!need_defer) {
            a->freed_bo_count++;
        } else {
            nvmtl_scratch_retired_entry *slot = &a->retired[a->retired_count++];
            memset(slot, 0, sizeof(*slot));
            slot->used = 1;
            slot->bo = a->active;
            slot->retire_fence = a->active.bound_fence;
            a->retired_pending_bytes += a->active.size_bytes;
        }
    }

    memset(&a->active, 0, sizeof(a->active));
    a->has_active = 1;
    a->active.va = candidate_va;
    a->active.size_bytes = candidate_bo_bytes;
    a->active.bytes_per_wave = bytes_per_wave;
    a->active.stride_bytes = layout.stride_bytes;
    a->active.waves = layout.waves_total;
    a->active.waves_per_se = layout.waves_per_se;
    a->active.tmpring_word = layout.tmpring_word;
    a->active.base_lo = base_lo;
    a->active.base_hi = base_hi;
    a->active.bound_fence = submit_fence;

    a->grow_count++;
    scratch_update_peaks(a);
    scratch_fill_binding(&a->active, bytes_per_wave, requested_waves, 1, out);
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_complete(nvmtl_scratch_allocator *a,
                                            uint64_t completed_fence)
{
    if (!a) return NVMTL_SCRATCH_ERR_ARG;
    if (completed_fence > a->completed_fence)
        a->completed_fence = completed_fence;

    uint32_t write = 0u;
    for (uint32_t i = 0u; i < a->retired_count; i++) {
        if (!a->retired[i].used) continue;
        if (a->retired[i].retire_fence <= a->completed_fence) {
            if (a->retired_pending_bytes >= a->retired[i].bo.size_bytes)
                a->retired_pending_bytes -= a->retired[i].bo.size_bytes;
            else
                a->retired_pending_bytes = 0ull;
            a->freed_bo_count++;
            memset(&a->retired[i], 0, sizeof(a->retired[i]));
        } else {
            if (write != i) a->retired[write] = a->retired[i];
            write++;
        }
    }
    for (uint32_t i = write; i < a->retired_count; i++)
        memset(&a->retired[i], 0, sizeof(a->retired[i]));
    a->retired_count = write;
    return NVMTL_SCRATCH_OK;
}

/* ---- PM4 emission -------------------------------------------------------------------------------------------- */

nvmtl_scratch_status nvmtl_scratch_emit_gfx_config(const nvmtl_scratch_binding *b,
                                                   uint32_t *out_dwords,
                                                   size_t cap_dwords,
                                                   size_t *out_count)
{
    if (out_count) *out_count = 0u;
    if (!b || !out_dwords) return NVMTL_SCRATCH_ERR_ARG;
    if (cap_dwords < NVMTL_SCRATCH_GFX_CONFIG_DWORDS) return NVMTL_SCRATCH_ERR_CAPACITY;

    uint32_t tmpring = 0u, base_lo = 0u, base_hi = 0u;
    if (b->enabled) {
        nvmtl_scratch_status st = nvmtl_scratch_encode_base_va(b->va, &base_lo, &base_hi);
        if (st != NVMTL_SCRATCH_OK) return st;
        if ((b->tmpring_word & ~(NVMTL_SCRATCH_TMPRING_WAVES_MASK |
                                 NVMTL_SCRATCH_TMPRING_WAVESIZE_MASK)) != 0u)
            return NVMTL_SCRATCH_ERR_WAVESIZE;
        if (NVMTL_SCRATCH_TMPRING_G_WAVES(b->tmpring_word) == 0u)
            return NVMTL_SCRATCH_ERR_WAVES;
        if (NVMTL_SCRATCH_TMPRING_G_WAVESIZE(b->tmpring_word) == 0u)
            return NVMTL_SCRATCH_ERR_WAVESIZE;
        tmpring = b->tmpring_word;
    }

    out_dwords[0] = NVMTL_SCRATCH_PKT3_SET_CONTEXT_REG_N4;
    out_dwords[1] = NVMTL_SCRATCH_CTX_IDX_SPI_TMPRING_SIZE;
    out_dwords[2] = tmpring;
    out_dwords[3] = base_lo;
    out_dwords[4] = base_hi;
    if (out_count) *out_count = NVMTL_SCRATCH_GFX_CONFIG_DWORDS;
    return NVMTL_SCRATCH_OK;
}

nvmtl_scratch_status nvmtl_scratch_emit_compute_config(const nvmtl_scratch_binding *b,
                                                       uint32_t *out_dwords,
                                                       size_t cap_dwords,
                                                       size_t *out_count)
{
    if (out_count) *out_count = 0u;
    if (!b || !out_dwords) return NVMTL_SCRATCH_ERR_ARG;
    if (cap_dwords < NVMTL_SCRATCH_COMPUTE_CONFIG_DWORDS) return NVMTL_SCRATCH_ERR_CAPACITY;

    uint32_t tmpring = 0u, base_lo = 0u, base_hi = 0u;
    if (b->enabled) {
        nvmtl_scratch_status st = nvmtl_scratch_encode_base_va(b->va, &base_lo, &base_hi);
        if (st != NVMTL_SCRATCH_OK) return st;
        if ((b->tmpring_word & ~(NVMTL_SCRATCH_TMPRING_WAVES_MASK |
                                 NVMTL_SCRATCH_TMPRING_WAVESIZE_MASK)) != 0u)
            return NVMTL_SCRATCH_ERR_WAVESIZE;
        if (NVMTL_SCRATCH_TMPRING_G_WAVES(b->tmpring_word) == 0u)
            return NVMTL_SCRATCH_ERR_WAVES;
        if (NVMTL_SCRATCH_TMPRING_G_WAVESIZE(b->tmpring_word) == 0u)
            return NVMTL_SCRATCH_ERR_WAVESIZE;
        tmpring = b->tmpring_word;
    }

    out_dwords[0] = NVMTL_SCRATCH_PKT3_SET_SH_REG_N3_MEC;
    out_dwords[1] = NVMTL_SCRATCH_SH_IDX_COMPUTE_SCRATCH_BASE_LO;
    out_dwords[2] = base_lo;
    out_dwords[3] = base_hi;
    out_dwords[4] = NVMTL_SCRATCH_PKT3_SET_SH_REG_N2_MEC;
    out_dwords[5] = NVMTL_SCRATCH_SH_IDX_COMPUTE_TMPRING_SIZE;
    out_dwords[6] = tmpring;
    if (out_count) *out_count = NVMTL_SCRATCH_COMPUTE_CONFIG_DWORDS;
    return NVMTL_SCRATCH_OK;
}

void nvmtl_scratch_get_stats(const nvmtl_scratch_allocator *a,
                             nvmtl_scratch_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!a) return;
    out->active = a->has_active;
    if (a->has_active) {
        out->active_va = a->active.va;
        out->active_bytes = a->active.size_bytes;
        out->active_stride_bytes = a->active.stride_bytes;
        out->active_waves = a->active.waves;
        out->active_tmpring_word = a->active.tmpring_word;
    }
    out->retired_pending_count = a->retired_count;
    out->retired_pending_bytes = a->retired_pending_bytes;
    out->peak_bytes = a->peak_active_bytes;
    out->peak_live_bytes = a->peak_live_bytes;
    out->grow_count = a->grow_count;
    out->reuse_count = a->reuse_count;
    out->freed_bo_count = a->freed_bo_count;
    out->reject_count = a->reject_count;
    out->max_waves_seen = a->max_waves_seen;
    out->max_stride_bytes_seen = a->max_stride_bytes_seen;
    out->completed_fence = a->completed_fence;
}
