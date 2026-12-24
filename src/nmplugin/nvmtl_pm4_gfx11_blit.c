/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_blit.c - Native Compute P3: Standalone GFX11 MEC (IP_COMPUTE) CP-DMA blit PM4 engine,
 * coherence planner, and strict CP packet-walk validator.
 *
 * Offline only. Zero IOKit/Metal/Vulkan/device calls, zero dynamic allocation, zero locks.
 * See nvmtl_pm4_gfx11_blit.h and docs/NATIVE-COMPUTE-P3-BLIT.md for exact Mesa GFX11 citations.
 */
#include "nvmtl_pm4_gfx11_blit.h"

#include <limits.h>
#include <string.h>

/* ---- Compile-time proofs against Mesa GFX11 MEC packet definitions ------------------------------------------- */

#define NVMTL_BLIT_STATIC_ASSERT(cond, name) typedef char nvmtl_blit_assert_##name[(cond) ? 1 : -1]

/* PKT3(PKT3_DMA_DATA=0x50, count=5, pred=0) == 0xC0055000 (sid.h:201,286; radv_cp_dma.c:85) */
NVMTL_BLIT_STATIC_ASSERT(NVMTL_PKT3_DMA_DATA_HEADER == 0xC0055000u, dma_data_header_word);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_GFX11_DMA_DATA_DWORDS == 7u, dma_data_7_dwords);

/* MEC word 1 L2 selectors (amd_cp_packets_gfx11.h:3591-3611):
 *   COPY: DST_SEL=3 (<<20 = 0x00300000) | SRC_SEL=3 (<<29 = 0x60000000) == 0x60300000
 *   FILL: DST_SEL=3 (<<20 = 0x00300000) | SRC_SEL=2 (<<29 = 0x40000000) == 0x40300000
 *   Bit 31 (PFP CP_SYNC) MUST remain 0 on MEC (reserved66). */
NVMTL_BLIT_STATIC_ASSERT(NVMTL_DMA_W1_MEC_COPY_L2 == 0x60300000u, dma_w1_copy_l2);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_DMA_W1_MEC_FILL_L2 == 0x40300000u, dma_w1_fill_l2);
NVMTL_BLIT_STATIC_ASSERT((NVMTL_DMA_W1_MEC_COPY_L2 & NVMTL_DMA_W1_PFP_CP_SYNC_BIT) == 0u, mec_copy_no_pfp_sync);
NVMTL_BLIT_STATIC_ASSERT((NVMTL_DMA_W1_MEC_FILL_L2 & NVMTL_DMA_W1_PFP_CP_SYNC_BIT) == 0u, mec_fill_no_pfp_sync);

/* GFX11 max CP-DMA chunk size: 32767 & ~31 == 32736 (radv_cp_dma.c:32,36-42; si_cp_dma.c:24-32). */
NVMTL_BLIT_STATIC_ASSERT(NVMTL_GFX11_CPDMA_MAX_BYTES == 32736u, gfx11_cpdma_max_32736);
NVMTL_BLIT_STATIC_ASSERT((NVMTL_GFX11_CPDMA_MAX_BYTES % NVMTL_GFX11_CPDMA_FILL_ALIGN) == 0u, max_chunk_4b_aligned);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_GFX11_CPDMA_MAX_BYTES <= NVMTL_DMA_W6_BYTE_COUNT_MASK, max_chunk_fits_26b);

/* MEC ACQUIRE_MEM and GCR_CNTL (amd_cp_packets_gfx11.h:3197-3215; amdgfxregs.h:1194-1250). */
NVMTL_BLIT_STATIC_ASSERT(NVMTL_MEC_ACQUIRE_HEADER == 0xC0065800u, mec_acquire_header);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_BLIT_GCR_L0_L1_INV == 0x00000380u, gcr_l0_l1_inv_word);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_BLIT_GCR_FULL_COMPUTE == 0x0000C381u, gcr_full_compute_word);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_BLIT_GCR_FULL_WITH_GLM == 0x0000C3B1u, gcr_full_glm_word);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH == 0xC0004600u, event_write_header);
NVMTL_BLIT_STATIC_ASSERT(NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH == 0x00000407u, event_write_cs_partial_flush);

/* ---- Status Strings ------------------------------------------------------------------------------------------ */

const char *nvmtl_blit_status_name(nvmtl_blit_status s)
{
    switch (s) {
    case NVMTL_BLIT_OK:               return "ok";
    case NVMTL_BLIT_ERR_ARG:          return "bad argument";
    case NVMTL_BLIT_ERR_ZERO_VA:      return "zero GPU virtual address";
    case NVMTL_BLIT_ERR_VA_OVERFLOW:  return "GPU virtual address + size overflow";
    case NVMTL_BLIT_ERR_VMID_POISON:  return "VMID A address (poison)";
    case NVMTL_BLIT_ERR_VMID_FOREIGN: return "address range outside VMID B arena";
    case NVMTL_BLIT_ERR_OVERLAP:      return "overlapping copy ranges";
    case NVMTL_BLIT_ERR_UNALIGNED:    return "fill destination or size not 4-byte aligned";
    case NVMTL_BLIT_ERR_IB_OVERFLOW:  return "IB capacity too small";
    case NVMTL_BLIT_ERR_INVALID_IB:   return "invalid GFX11 MEC blit IB";
    case NVMTL_BLIT_ERR_TOO_MANY_OPS: return "blit plan exceeded max ops";
    }
    return "unknown";
}

/* ---- Internal Helpers ---------------------------------------------------------------------------------------- */

static int emit_dw(nvmtl_pm4_cmd *c, uint32_t v)
{
    if (!c || c->overflow) return 0;
    if (!c->buf || c->count_dwords >= c->capacity_dwords) {
        c->overflow = 1;
        return 0;
    }
    c->buf[c->count_dwords++] = v;
    return 1;
}

static int add_size_checked(size_t a, size_t b, size_t *out)
{
    if (a > SIZE_MAX - b) return 0;
    *out = a + b;
    return 1;
}

/* Check whether [va, va + size) intersects any registered VMID A poison range. */
static int range_hits_poison(const nvmtl_native_poison *p, uint64_t va, uint64_t size)
{
    if (!p || !p->n) return 0;
    if (size == 0) {
        return nvmtl_native_poison_hits(p, va);
    }
    if (va > UINT64_MAX - size) return 1; /* fail-closed on wrap */
    const uint64_t end = va + size;
    for (uint32_t i = 0; i < p->n; i++) {
        const uint64_t plo = p->va[i];
        const uint64_t psize = p->size[i];
        if (!psize) continue;
        if (plo > UINT64_MAX - psize) continue;
        const uint64_t phi = plo + psize;
        if (va < phi && plo < end) return 1;
    }
    return 0;
}

/* Check whether the entire range [va, va + size) lies inside one live VMID B BO in `a`. */
static int range_in_arena(const nvmtl_native_arena *a, uint64_t va, uint64_t size)
{
    if (!a) return 1;
    if (!va) return 0;
    if (size > 0 && va > UINT64_MAX - size) return 0;
    const uint64_t end = va + size;
    for (uint32_t i = 0; i < a->n; i++) {
        const nvmtl_native_bo *b = &a->bo[i];
        if (!b->live || !b->size) continue;
        if (b->gpu_va > UINT64_MAX - b->size) continue;
        const uint64_t bo_end = b->gpu_va + b->size;
        if (size == 0) {
            if (va >= b->gpu_va && va < bo_end) return 1;
        } else {
            if (va >= b->gpu_va && end <= bo_end) return 1;
        }
    }
    return 0;
}

static nvmtl_blit_status validate_copy_params(uint64_t src_va, uint64_t dst_va,
                                              uint64_t size, uint32_t flags)
{
    if (flags & ~NVMTL_BLIT_FLAGS_VALID_MASK) return NVMTL_BLIT_ERR_ARG;
    if (!src_va || !dst_va) return NVMTL_BLIT_ERR_ZERO_VA;
    if (size > 0) {
        if (src_va > UINT64_MAX - size) return NVMTL_BLIT_ERR_VA_OVERFLOW;
        if (dst_va > UINT64_MAX - size) return NVMTL_BLIT_ERR_VA_OVERFLOW;
        if (nvmtl_pm4_gfx11_ranges_overlap(src_va, size, dst_va, size)) {
            return NVMTL_BLIT_ERR_OVERLAP;
        }
    }
    return NVMTL_BLIT_OK;
}

static nvmtl_blit_status validate_fill_params(uint64_t dst_va, uint64_t size, uint32_t flags)
{
    if (flags & ~NVMTL_BLIT_FLAGS_VALID_MASK) return NVMTL_BLIT_ERR_ARG;
    if (!dst_va) return NVMTL_BLIT_ERR_ZERO_VA;
    /* GFX11 PKT3_DMA_DATA SRC_SEL=DATA writes 32-bit dwords: both dst_va and size MUST be 4-byte aligned
     * (radv_cp_dma.c:339, radv_meta_buffer.c:270-271, si_cp_dma.c:150). Fail closed for unaligned requests. */
    if ((dst_va & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u) return NVMTL_BLIT_ERR_UNALIGNED;
    if ((size & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u) return NVMTL_BLIT_ERR_UNALIGNED;
    if (size > 0 && dst_va > UINT64_MAX - size) return NVMTL_BLIT_ERR_VA_OVERFLOW;
    return NVMTL_BLIT_OK;
}

static size_t barrier_before_dwords(uint32_t flags)
{
    if (!(flags & NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE)) return 0;
    return (size_t)NVMTL_EVENT_WRITE_DWORDS + (size_t)NVMTL_ACQUIRE_MEM_DWORDS; /* 2 + 8 = 10 */
}

static size_t barrier_after_dwords(uint32_t flags)
{
    if (!(flags & NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE)) return 0;
    return (size_t)NVMTL_ACQUIRE_MEM_DWORDS; /* 8 */
}

/* ---- Public Geometry, Range & Sizing Helpers ----------------------------------------------------------------- */

uint64_t nvmtl_pm4_gfx11_blit_chunk_count(uint64_t size)
{
    if (size == 0) return 0;
    const uint64_t max_chunk = (uint64_t)NVMTL_GFX11_CPDMA_MAX_BYTES;
    return (size / max_chunk) + ((size % max_chunk) ? 1ull : 0ull);
}

int nvmtl_pm4_gfx11_ranges_overlap(uint64_t a_va, uint64_t a_size, uint64_t b_va, uint64_t b_size)
{
    if (a_size == 0 || b_size == 0) return 0;
    if (a_va > UINT64_MAX - a_size) return 1;
    if (b_va > UINT64_MAX - b_size) return 1;
    const uint64_t a_end = a_va + a_size;
    const uint64_t b_end = b_va + b_size;
    return (a_va < b_end && b_va < a_end) ? 1 : 0;
}

nvmtl_blit_status nvmtl_pm4_gfx11_validate_range(uint64_t va, uint64_t size,
                                                 const nvmtl_native_arena *arena,
                                                 const nvmtl_native_poison *poison)
{
    if (!va) return NVMTL_BLIT_ERR_ZERO_VA;
    if (size > 0 && va > UINT64_MAX - size) return NVMTL_BLIT_ERR_VA_OVERFLOW;
    /* Poison check ALWAYS runs before arena check (matches nvmtl_native_vmid.h:234-236). */
    if (range_hits_poison(poison, va, size)) return NVMTL_BLIT_ERR_VMID_POISON;
    if (arena && !range_in_arena(arena, va, size)) return NVMTL_BLIT_ERR_VMID_FOREIGN;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_copy_estimate_dwords(uint64_t src_va, uint64_t dst_va,
                                                       uint64_t size, uint32_t flags,
                                                       size_t *out_dwords)
{
    if (!out_dwords) return NVMTL_BLIT_ERR_ARG;
    *out_dwords = 0;

    nvmtl_blit_status st = validate_copy_params(src_va, dst_va, size, flags);
    if (st != NVMTL_BLIT_OK) return st;

    if (size == 0) {
        /* Zero-byte copy is a clean no-op: no DMA packets and no barriers needed. */
        return NVMTL_BLIT_OK;
    }

    const uint64_t chunks = nvmtl_pm4_gfx11_blit_chunk_count(size);
    if (chunks > (uint64_t)(SIZE_MAX / NVMTL_GFX11_DMA_DATA_DWORDS)) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }
    size_t total = (size_t)(chunks * (uint64_t)NVMTL_GFX11_DMA_DATA_DWORDS);
    if (!add_size_checked(total, barrier_before_dwords(flags), &total)) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    if (!add_size_checked(total, barrier_after_dwords(flags), &total)) return NVMTL_BLIT_ERR_IB_OVERFLOW;

    *out_dwords = total;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_fill_estimate_dwords(uint64_t dst_va, uint64_t size,
                                                       uint32_t flags, size_t *out_dwords)
{
    if (!out_dwords) return NVMTL_BLIT_ERR_ARG;
    *out_dwords = 0;

    nvmtl_blit_status st = validate_fill_params(dst_va, size, flags);
    if (st != NVMTL_BLIT_OK) return st;

    if (size == 0) {
        return NVMTL_BLIT_OK;
    }

    const uint64_t chunks = nvmtl_pm4_gfx11_blit_chunk_count(size);
    if (chunks > (uint64_t)(SIZE_MAX / NVMTL_GFX11_DMA_DATA_DWORDS)) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }
    size_t total = (size_t)(chunks * (uint64_t)NVMTL_GFX11_DMA_DATA_DWORDS);
    if (!add_size_checked(total, barrier_before_dwords(flags), &total)) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    if (!add_size_checked(total, barrier_after_dwords(flags), &total)) return NVMTL_BLIT_ERR_IB_OVERFLOW;

    *out_dwords = total;
    return NVMTL_BLIT_OK;
}

/* ---- Low-Level Packet Emitters ------------------------------------------------------------------------------- */

nvmtl_blit_status nvmtl_pm4_gfx11_emit_cs_partial_flush(nvmtl_pm4_cmd *c)
{
    if (!c) return NVMTL_BLIT_ERR_ARG;
    if (c->overflow) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    if ((size_t)c->capacity_dwords - (size_t)c->count_dwords < (size_t)NVMTL_EVENT_WRITE_DWORDS) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    const uint32_t saved = c->count_dwords;
    emit_dw(c, NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH); /* 0xC0004600 */
    emit_dw(c, NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH);      /* 0x00000407 */
    if (c->overflow || c->count_dwords != saved + NVMTL_EVENT_WRITE_DWORDS) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_emit_mec_acquire_mem(nvmtl_pm4_cmd *c, uint32_t gcr_cntl)
{
    if (!c) return NVMTL_BLIT_ERR_ARG;
    if (gcr_cntl == 0 || (gcr_cntl & ~NVMTL_GCR_VALID_MASK) != 0u) return NVMTL_BLIT_ERR_ARG;
    if (c->overflow) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    if ((size_t)c->capacity_dwords - (size_t)c->count_dwords < (size_t)NVMTL_ACQUIRE_MEM_DWORDS) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    /* Exact GFX11 MEC PKT3_ACQUIRE_MEM layout (ac_cmdbuf_cp.c:412-429, amd_cp_packets_gfx11.h:3197-3215):
     *   [0] PKT3(PKT3_ACQUIRE_MEM, 6, 0) = 0xC0065800
     *   [1] 0 (MEC reserved; ENGINE_SEL is GFX-only)
     *   [2] 0xFFFFFFFF (COHER_SIZE)
     *   [3] 0x000000FF (COHER_SIZE_HI: 8-bit on MEC)
     *   [4] 0 (COHER_BASE_LO)
     *   [5] 0 (COHER_BASE_HI)
     *   [6] 0x0000000A (POLL_INTERVAL)
     *   [7] gcr_cntl (GCR_CNTL [18:0]) */
    const uint32_t saved = c->count_dwords;
    emit_dw(c, NVMTL_MEC_ACQUIRE_HEADER);
    emit_dw(c, 0u);
    emit_dw(c, NVMTL_MEC_ACQUIRE_COHER_SIZE);
    emit_dw(c, NVMTL_MEC_ACQUIRE_COHER_SIZE_HI);
    emit_dw(c, 0u);
    emit_dw(c, 0u);
    emit_dw(c, NVMTL_ACQUIRE_POLL_INTERVAL);
    emit_dw(c, gcr_cntl);

    if (c->overflow || c->count_dwords != saved + NVMTL_ACQUIRE_MEM_DWORDS) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }
    return NVMTL_BLIT_OK;
}

static int emit_one_mec_dma_data(nvmtl_pm4_cmd *c, uint32_t dma_header,
                                 uint32_t src_lo, uint32_t src_hi,
                                 uint64_t dst_va, uint32_t byte_count, int raw_wait)
{
    /* GFX11 MEC PKT3_DMA_DATA (amd_cp_packets_gfx11.h:3582-3646; radv_cp_dma.c:62-91):
     *   [0] 0xC0055000 = PKT3(PKT3_DMA_DATA, 5, 0)
     *   [1] dma_header (SRC_SEL | DST_SEL; bit 31 MUST be 0 on MEC!)
     *   [2] src_lo (SRC_ADDR_LO or 32-bit fill DATA)
     *   [3] src_hi (SRC_ADDR_HI, or 0 for fill)
     *   [4] dst_va lo
     *   [5] dst_va hi
     *   [6] command = S_506_BYTE_COUNT(byte_count) | S_506_RAW_WAIT(raw_wait) */
    uint32_t command = NVMTL_DMA_W6_BYTE_COUNT(byte_count);
    if (raw_wait) command |= NVMTL_DMA_W6_RAW_WAIT(1u);

    if (!emit_dw(c, NVMTL_PKT3_DMA_DATA_HEADER)) return 0;
    if (!emit_dw(c, dma_header)) return 0;
    if (!emit_dw(c, src_lo)) return 0;
    if (!emit_dw(c, src_hi)) return 0;
    if (!emit_dw(c, (uint32_t)(dst_va & 0xFFFFFFFFu))) return 0;
    if (!emit_dw(c, (uint32_t)(dst_va >> 32))) return 0;
    if (!emit_dw(c, command)) return 0;
    return 1;
}

nvmtl_blit_status nvmtl_pm4_gfx11_emit_copy_buffer(nvmtl_pm4_cmd *c,
                                                   uint64_t src_va, uint64_t dst_va,
                                                   uint64_t size, uint32_t flags)
{
    if (!c) return NVMTL_BLIT_ERR_ARG;

    size_t need = 0;
    nvmtl_blit_status st = nvmtl_pm4_gfx11_copy_estimate_dwords(src_va, dst_va, size, flags, &need);
    if (st != NVMTL_BLIT_OK) return st;
    if (need == 0) return NVMTL_BLIT_OK;

    if (c->overflow || (size_t)c->capacity_dwords - (size_t)c->count_dwords < need) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    const uint32_t saved = c->count_dwords;

    if (flags & NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE) {
        st = nvmtl_pm4_gfx11_emit_cs_partial_flush(c);
        if (st != NVMTL_BLIT_OK) goto fail;
        st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, NVMTL_BLIT_GCR_FULL_COMPUTE);
        if (st != NVMTL_BLIT_OK) goto fail;
    }

    uint64_t rem = size;
    uint64_t cur_src = src_va;
    uint64_t cur_dst = dst_va;
    int first_chunk = 1;
    while (rem > 0) {
        const uint32_t chunk = (rem > (uint64_t)NVMTL_GFX11_CPDMA_MAX_BYTES)
                                   ? NVMTL_GFX11_CPDMA_MAX_BYTES
                                   : (uint32_t)rem;
        const int raw_wait = (first_chunk && (flags & NVMTL_BLIT_FLAG_RAW_WAIT)) ? 1 : 0;
        if (!emit_one_mec_dma_data(c, NVMTL_DMA_W1_MEC_COPY_L2,
                                   (uint32_t)(cur_src & 0xFFFFFFFFu),
                                   (uint32_t)(cur_src >> 32),
                                   cur_dst, chunk, raw_wait)) {
            st = NVMTL_BLIT_ERR_IB_OVERFLOW;
            goto fail;
        }
        rem -= (uint64_t)chunk;
        cur_src += (uint64_t)chunk;
        cur_dst += (uint64_t)chunk;
        first_chunk = 0;
    }

    if (flags & NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE) {
        const uint32_t post_gcr = (flags & NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER)
                                      ? NVMTL_BLIT_GCR_FULL_COMPUTE
                                      : NVMTL_BLIT_GCR_L0_L1_INV;
        st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, post_gcr);
        if (st != NVMTL_BLIT_OK) goto fail;
    }

    if (c->overflow || (size_t)(c->count_dwords - saved) != need) {
        st = NVMTL_BLIT_ERR_IB_OVERFLOW;
        goto fail;
    }
    return NVMTL_BLIT_OK;

fail:
    c->count_dwords = saved;
    c->overflow = 0;
    return st;
}

nvmtl_blit_status nvmtl_pm4_gfx11_emit_fill_buffer(nvmtl_pm4_cmd *c,
                                                   uint64_t dst_va, uint64_t size,
                                                   uint8_t value, uint32_t flags)
{
    if (!c) return NVMTL_BLIT_ERR_ARG;

    size_t need = 0;
    nvmtl_blit_status st = nvmtl_pm4_gfx11_fill_estimate_dwords(dst_va, size, flags, &need);
    if (st != NVMTL_BLIT_OK) return st;
    if (need == 0) return NVMTL_BLIT_OK;

    if (c->overflow || (size_t)c->capacity_dwords - (size_t)c->count_dwords < need) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    const uint32_t saved = c->count_dwords;
    const uint32_t fill32 = nvmtl_pm4_gfx11_fill_pattern32(value);

    if (flags & NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE) {
        st = nvmtl_pm4_gfx11_emit_cs_partial_flush(c);
        if (st != NVMTL_BLIT_OK) goto fail;
        st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, NVMTL_BLIT_GCR_FULL_COMPUTE);
        if (st != NVMTL_BLIT_OK) goto fail;
    }

    uint64_t rem = size;
    uint64_t cur_dst = dst_va;
    int first_chunk = 1;
    while (rem > 0) {
        const uint32_t chunk = (rem > (uint64_t)NVMTL_GFX11_CPDMA_MAX_BYTES)
                                   ? NVMTL_GFX11_CPDMA_MAX_BYTES
                                   : (uint32_t)rem;
        const int raw_wait = (first_chunk && (flags & NVMTL_BLIT_FLAG_RAW_WAIT)) ? 1 : 0;
        if (!emit_one_mec_dma_data(c, NVMTL_DMA_W1_MEC_FILL_L2,
                                   fill32, 0u, cur_dst, chunk, raw_wait)) {
            st = NVMTL_BLIT_ERR_IB_OVERFLOW;
            goto fail;
        }
        rem -= (uint64_t)chunk;
        cur_dst += (uint64_t)chunk;
        first_chunk = 0;
    }

    if (flags & NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE) {
        const uint32_t post_gcr = (flags & NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER)
                                      ? NVMTL_BLIT_GCR_FULL_COMPUTE
                                      : NVMTL_BLIT_GCR_L0_L1_INV;
        st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, post_gcr);
        if (st != NVMTL_BLIT_OK) goto fail;
    }

    if (c->overflow || (size_t)(c->count_dwords - saved) != need) {
        st = NVMTL_BLIT_ERR_IB_OVERFLOW;
        goto fail;
    }
    return NVMTL_BLIT_OK;

fail:
    c->count_dwords = saved;
    c->overflow = 0;
    return st;
}

/* ---- Batch Blit Planner -------------------------------------------------------------------------------------- */

void nvmtl_pm4_gfx11_blit_plan_init(nvmtl_pm4_gfx11_blit_plan *plan, int emit_tail_nops)
{
    if (!plan) return;
    memset(plan, 0, sizeof *plan);
    plan->emit_tail_nops = emit_tail_nops ? 1 : 0;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_copy(nvmtl_pm4_gfx11_blit_plan *plan,
                                                     uint64_t src_va, uint64_t dst_va,
                                                     uint64_t size, int raw_wait)
{
    if (!plan) return NVMTL_BLIT_ERR_ARG;
    if (plan->n_ops >= NVMTL_BLIT_PLAN_MAX_OPS) return NVMTL_BLIT_ERR_TOO_MANY_OPS;
    nvmtl_blit_status st = validate_copy_params(src_va, dst_va, size,
                                                raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
    if (st != NVMTL_BLIT_OK) return st;

    nvmtl_blit_op *op = &plan->ops[plan->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_BLIT_OP_COPY;
    op->src_va = src_va;
    op->dst_va = dst_va;
    op->size = size;
    op->raw_wait = raw_wait ? 1 : 0;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_fill(nvmtl_pm4_gfx11_blit_plan *plan,
                                                     uint64_t dst_va, uint64_t size,
                                                     uint8_t value, int raw_wait)
{
    if (!plan) return NVMTL_BLIT_ERR_ARG;
    if (plan->n_ops >= NVMTL_BLIT_PLAN_MAX_OPS) return NVMTL_BLIT_ERR_TOO_MANY_OPS;
    nvmtl_blit_status st = validate_fill_params(dst_va, size,
                                                raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
    if (st != NVMTL_BLIT_OK) return st;

    nvmtl_blit_op *op = &plan->ops[plan->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_BLIT_OP_FILL;
    op->dst_va = dst_va;
    op->size = size;
    op->fill_value = value;
    op->raw_wait = raw_wait ? 1 : 0;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_barrier_before_compute(nvmtl_pm4_gfx11_blit_plan *plan)
{
    if (!plan) return NVMTL_BLIT_ERR_ARG;
    if (plan->n_ops >= NVMTL_BLIT_PLAN_MAX_OPS) return NVMTL_BLIT_ERR_TOO_MANY_OPS;

    nvmtl_blit_op *op = &plan->ops[plan->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_BLIT_OP_BARRIER_BEFORE_COMPUTE;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_barrier_after_compute(nvmtl_pm4_gfx11_blit_plan *plan,
                                                                      int full_l2_flush)
{
    if (!plan) return NVMTL_BLIT_ERR_ARG;
    if (plan->n_ops >= NVMTL_BLIT_PLAN_MAX_OPS) return NVMTL_BLIT_ERR_TOO_MANY_OPS;

    nvmtl_blit_op *op = &plan->ops[plan->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_BLIT_OP_BARRIER_AFTER_COMPUTE;
    op->full_l2_flush = full_l2_flush ? 1 : 0;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_estimate_dwords(const nvmtl_pm4_gfx11_blit_plan *plan,
                                                       const nvmtl_native_arena *arena,
                                                       const nvmtl_native_poison *poison,
                                                       size_t *out_dwords)
{
    if (!plan || !out_dwords) return NVMTL_BLIT_ERR_ARG;
    *out_dwords = 0;
    if (plan->n_ops > NVMTL_BLIT_PLAN_MAX_OPS) return NVMTL_BLIT_ERR_TOO_MANY_OPS;

    size_t total = 0;
    for (uint32_t i = 0; i < plan->n_ops; i++) {
        const nvmtl_blit_op *op = &plan->ops[i];
        size_t op_dw = 0;
        nvmtl_blit_status st = NVMTL_BLIT_OK;

        switch (op->kind) {
        case NVMTL_BLIT_OP_COPY:
            st = nvmtl_pm4_gfx11_copy_estimate_dwords(op->src_va, op->dst_va, op->size,
                                                      op->raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE,
                                                      &op_dw);
            if (st != NVMTL_BLIT_OK) return st;
            st = nvmtl_pm4_gfx11_validate_range(op->src_va, op->size, arena, poison);
            if (st != NVMTL_BLIT_OK) return st;
            st = nvmtl_pm4_gfx11_validate_range(op->dst_va, op->size, arena, poison);
            if (st != NVMTL_BLIT_OK) return st;
            break;

        case NVMTL_BLIT_OP_FILL:
            st = nvmtl_pm4_gfx11_fill_estimate_dwords(op->dst_va, op->size,
                                                      op->raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE,
                                                      &op_dw);
            if (st != NVMTL_BLIT_OK) return st;
            st = nvmtl_pm4_gfx11_validate_range(op->dst_va, op->size, arena, poison);
            if (st != NVMTL_BLIT_OK) return st;
            break;

        case NVMTL_BLIT_OP_BARRIER_BEFORE_COMPUTE:
            op_dw = (size_t)NVMTL_EVENT_WRITE_DWORDS + (size_t)NVMTL_ACQUIRE_MEM_DWORDS;
            break;

        case NVMTL_BLIT_OP_BARRIER_AFTER_COMPUTE:
            op_dw = (size_t)NVMTL_ACQUIRE_MEM_DWORDS;
            break;

        default:
            return NVMTL_BLIT_ERR_ARG;
        }

        if (!add_size_checked(total, op_dw, &total)) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    if (plan->emit_tail_nops) {
        if (!add_size_checked(total, (size_t)NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS, &total)) {
            return NVMTL_BLIT_ERR_IB_OVERFLOW;
        }
    }

    *out_dwords = total;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_emit(nvmtl_pm4_cmd *c,
                                                 const nvmtl_pm4_gfx11_blit_plan *plan,
                                                 const nvmtl_native_arena *arena,
                                                 const nvmtl_native_poison *poison,
                                                 size_t *out_emitted_dwords)
{
    if (out_emitted_dwords) *out_emitted_dwords = 0;
    if (!c || !plan) return NVMTL_BLIT_ERR_ARG;

    size_t need = 0;
    nvmtl_blit_status st = nvmtl_pm4_gfx11_blit_estimate_dwords(plan, arena, poison, &need);
    if (st != NVMTL_BLIT_OK) return st;

    if (need == 0) return NVMTL_BLIT_OK;
    if (c->overflow || (size_t)c->capacity_dwords - (size_t)c->count_dwords < need) {
        return NVMTL_BLIT_ERR_IB_OVERFLOW;
    }

    const uint32_t saved = c->count_dwords;
    for (uint32_t i = 0; i < plan->n_ops; i++) {
        const nvmtl_blit_op *op = &plan->ops[i];
        switch (op->kind) {
        case NVMTL_BLIT_OP_COPY:
            st = nvmtl_pm4_gfx11_emit_copy_buffer(c, op->src_va, op->dst_va, op->size,
                                                  op->raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
            if (st != NVMTL_BLIT_OK) goto fail;
            break;

        case NVMTL_BLIT_OP_FILL:
            st = nvmtl_pm4_gfx11_emit_fill_buffer(c, op->dst_va, op->size, op->fill_value,
                                                  op->raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
            if (st != NVMTL_BLIT_OK) goto fail;
            break;

        case NVMTL_BLIT_OP_BARRIER_BEFORE_COMPUTE:
            st = nvmtl_pm4_gfx11_emit_cs_partial_flush(c);
            if (st != NVMTL_BLIT_OK) goto fail;
            st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, NVMTL_BLIT_GCR_FULL_COMPUTE);
            if (st != NVMTL_BLIT_OK) goto fail;
            break;

        case NVMTL_BLIT_OP_BARRIER_AFTER_COMPUTE:
            st = nvmtl_pm4_gfx11_emit_mec_acquire_mem(c, op->full_l2_flush
                                                             ? NVMTL_BLIT_GCR_FULL_COMPUTE
                                                             : NVMTL_BLIT_GCR_L0_L1_INV);
            if (st != NVMTL_BLIT_OK) goto fail;
            break;

        default:
            st = NVMTL_BLIT_ERR_ARG;
            goto fail;
        }
    }

    if (plan->emit_tail_nops) {
        for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS; i++) {
            if (!emit_dw(c, NVMTL_PM4_VERIFIED_CLEAR_NOP)) {
                st = NVMTL_BLIT_ERR_IB_OVERFLOW;
                goto fail;
            }
        }
    }

    const size_t emitted = (size_t)(c->count_dwords - saved);
    if (c->overflow || emitted != need) {
        st = NVMTL_BLIT_ERR_IB_OVERFLOW;
        goto fail;
    }

    /* Mandatory self-check gate: packet-walk everything we just emitted. */
    const uint32_t vflags = plan->emit_tail_nops
                                ? NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS
                                : NVMTL_BLIT_VALIDATE_NONE;
    size_t bad_at = 0;
    st = nvmtl_pm4_gfx11_blit_validate_ib(&c->buf[saved], emitted, vflags, arena, poison, NULL, &bad_at);
    if (st != NVMTL_BLIT_OK) goto fail;

    /* Belt-and-suspenders raw dword poison scan matching nvmtl_native_vmid.h. */
    if (poison && nvmtl_native_ib_scan_poison(&c->buf[saved], emitted, poison, &bad_at)) {
        st = NVMTL_BLIT_ERR_VMID_POISON;
        goto fail;
    }

    if (out_emitted_dwords) *out_emitted_dwords = emitted;
    return NVMTL_BLIT_OK;

fail:
    c->count_dwords = saved;
    c->overflow = 0;
    return st;
}

/* ---- P0 Coherence Helpers ------------------------------------------------------------------------------------ */

nvmtl_blit_status nvmtl_blit_coh_acquire_copy(nvmtl_buf_coh *src_coh, nvmtl_buf_coh *dst_coh,
                                              int dst_full_overwrite,
                                              nvmtl_blit_coh_acquire_result *out_res)
{
    if (!src_coh || !dst_coh || !out_res) return NVMTL_BLIT_ERR_ARG;
    out_res->src_need_sync_in = 0;
    out_res->dst_need_sync_in = 0;

    if (src_coh == dst_coh) {
        /* Distinct non-overlapping sub-ranges of the same MTLBuffer: acquire once.
         * Even if dst_full_overwrite were mistakenly passed as 1, a same-buffer copy reads src first,
         * so an RADV-authoritative buffer MUST sync A->B before running. */
        out_res->src_need_sync_in = nvmtl_coh_native_acquire(src_coh);
        out_res->dst_need_sync_in = 0;
        return NVMTL_BLIT_OK;
    }

    out_res->src_need_sync_in = nvmtl_coh_native_acquire(src_coh);

    if (dst_full_overwrite && dst_coh->state == NVMTL_COH_RADV) {
        /* Whole destination buffer is being overwritten by native CP-DMA; no need to copy stale A->B first.
         * Mark native authoritative before acquiring so nvmtl_coh_native_acquire skips sync_in_copies. */
        nvmtl_coh_mark_native(dst_coh);
    }
    out_res->dst_need_sync_in = nvmtl_coh_native_acquire(dst_coh);
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_blit_coh_acquire_fill(nvmtl_buf_coh *dst_coh, int dst_full_overwrite,
                                              int *out_dst_need_sync_in)
{
    if (!dst_coh || !out_dst_need_sync_in) return NVMTL_BLIT_ERR_ARG;
    *out_dst_need_sync_in = 0;

    if (dst_full_overwrite && dst_coh->state == NVMTL_COH_RADV) {
        nvmtl_coh_mark_native(dst_coh);
    }
    *out_dst_need_sync_in = nvmtl_coh_native_acquire(dst_coh);
    return NVMTL_BLIT_OK;
}

void nvmtl_blit_coh_release_copy(nvmtl_buf_coh *src_coh, nvmtl_buf_coh *dst_coh, int succeeded,
                                 int *out_free_src, int *out_free_dst)
{
    if (out_free_src) *out_free_src = 0;
    if (out_free_dst) *out_free_dst = 0;
    if (!src_coh || !dst_coh) return;

    if (src_coh == dst_coh) {
        const int free_both = nvmtl_coh_native_release(src_coh, succeeded ? 1 : 0);
        if (out_free_src) *out_free_src = free_both;
        if (out_free_dst) *out_free_dst = free_both;
        return;
    }

    /* src was only read (gpu_wrote=0); dst was written when the submission succeeded (gpu_wrote=1). */
    const int free_src = nvmtl_coh_native_release(src_coh, 0);
    const int free_dst = nvmtl_coh_native_release(dst_coh, succeeded ? 1 : 0);
    if (out_free_src) *out_free_src = free_src;
    if (out_free_dst) *out_free_dst = free_dst;
}

void nvmtl_blit_coh_release_fill(nvmtl_buf_coh *dst_coh, int succeeded, int *out_free_dst)
{
    if (out_free_dst) *out_free_dst = 0;
    if (!dst_coh) return;
    const int free_dst = nvmtl_coh_native_release(dst_coh, succeeded ? 1 : 0);
    if (out_free_dst) *out_free_dst = free_dst;
}

/* ---- Strict GFX11 MEC Blit CP Packet-Walk Validator ---------------------------------------------------------- */

nvmtl_blit_status nvmtl_pm4_gfx11_blit_validate_ib(const uint32_t *ib, size_t dwords,
                                                   uint32_t validate_flags,
                                                   const nvmtl_native_arena *arena,
                                                   const nvmtl_native_poison *poison,
                                                   nvmtl_blit_ib_stats *out_stats,
                                                   size_t *bad_at)
{
    if (bad_at) *bad_at = 0;
    nvmtl_blit_ib_stats stats;
    memset(&stats, 0, sizeof stats);
    if (out_stats) *out_stats = stats;

    if (!ib || dwords == 0) return NVMTL_BLIT_ERR_ARG;

    const uint32_t allowed_flags = NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS |
                                   NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP    |
                                   NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE;
    if (validate_flags & ~allowed_flags) return NVMTL_BLIT_ERR_ARG;

    size_t i = 0;
    int saw_tail = 0;

    while (i < dwords) {
        const uint32_t h = ib[i];
        const uint32_t pkt_type = (h >> 30) & 0x3u;
        if (pkt_type != NVMTL_PKT3_TYPE3) {
            if (bad_at) *bad_at = i;
            return NVMTL_BLIT_ERR_INVALID_IB;
        }

        const uint32_t op = (h >> 8) & 0xFFu;
        const uint32_t count = (h >> 16) & 0x3FFFu;
        const size_t payload = (size_t)count + 1u;

        /* Proven 2-dword 0xFFFF1000 NOP tail terminator: legal ONLY at the exact end of the IB. */
        if (op == NVMTL_PKT3_OP_NOP && count == 0x3FFFu) {
            if (i + 2u != dwords ||
                ib[i] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
                ib[i + 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.nop_packets++;
            saw_tail = 1;
            i += 2u;
            break;
        }

        if (payload > dwords - i - 1u) {
            if (bad_at) *bad_at = i;
            return NVMTL_BLIT_ERR_INVALID_IB;
        }

        switch (op) {
        case NVMTL_PKT3_OP_DMA_DATA: {
            /* Exact header: PKT3(0x50, 5, 0) = 0xC0055000 (6 payload dwords, 7 total, no predication). */
            if (payload != NVMTL_GFX11_DMA_DATA_PAYLOAD_DWORDS || h != NVMTL_PKT3_DMA_DATA_HEADER) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }

            const uint32_t w1 = ib[i + 1u];
            const uint32_t src_lo = ib[i + 2u];
            const uint32_t src_hi = ib[i + 3u];
            const uint32_t dst_lo = ib[i + 4u];
            const uint32_t dst_hi = ib[i + 5u];
            const uint32_t w6 = ib[i + 6u];

            /* MEC word 1: NO reserved bits, NO bit 31 (PFP CP_SYNC is reserved66 on MEC!). */
            if ((w1 & ~NVMTL_DMA_W1_MEC_VALID_MASK) != 0u) {
                if (bad_at) *bad_at = i + 1u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }

            const uint32_t dst_sel = (w1 & NVMTL_DMA_W1_DST_SEL_MASK) >> NVMTL_DMA_W1_DST_SEL_SHIFT;
            const uint32_t src_sel = (w1 & NVMTL_DMA_W1_SRC_SEL_MASK) >> NVMTL_DMA_W1_SRC_SEL_SHIFT;

            /* GFX11 L2-coherent blit requires DST_SEL == DST_ADDR_USING_L2 (3). */
            if (dst_sel != NVMTL_DMA_DST_SEL_ADDR_USING_L2) {
                if (bad_at) *bad_at = i + 1u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            if (src_sel != NVMTL_DMA_SRC_SEL_ADDR_USING_L2 && src_sel != NVMTL_DMA_SRC_SEL_DATA) {
                if (bad_at) *bad_at = i + 1u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }

            /* MEC word 6: SAS=0, DAS=0 (1 is reserved on MEC), SAIC=0, DAIC=0, DIS_WC=0.
             * Only BYTE_COUNT [25:0] and RAW_WAIT [30] are permitted on a valid copy/fill blit. */
            const uint32_t forbidden_w6 = NVMTL_DMA_W6_SAS_BIT | NVMTL_DMA_W6_DAS_BIT |
                                          NVMTL_DMA_W6_SAIC_BIT | NVMTL_DMA_W6_DAIC_BIT |
                                          NVMTL_DMA_W6_DIS_WC_BIT;
            if ((w6 & forbidden_w6) != 0u) {
                if (bad_at) *bad_at = i + 6u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }

            const uint32_t byte_count = w6 & NVMTL_DMA_W6_BYTE_COUNT_MASK;
            if (byte_count == 0 || byte_count > NVMTL_GFX11_CPDMA_MAX_BYTES) {
                if (bad_at) *bad_at = i + 6u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }

            const uint64_t dst_va = ((uint64_t)dst_hi << 32) | (uint64_t)dst_lo;
            nvmtl_blit_status rst = nvmtl_pm4_gfx11_validate_range(dst_va, (uint64_t)byte_count, arena, poison);
            if (rst != NVMTL_BLIT_OK) {
                if (bad_at) *bad_at = i + 4u;
                return (rst == NVMTL_BLIT_ERR_VMID_POISON || rst == NVMTL_BLIT_ERR_VMID_FOREIGN)
                           ? rst
                           : NVMTL_BLIT_ERR_INVALID_IB;
            }

            if (src_sel == NVMTL_DMA_SRC_SEL_ADDR_USING_L2) {
                const uint64_t src_va = ((uint64_t)src_hi << 32) | (uint64_t)src_lo;
                rst = nvmtl_pm4_gfx11_validate_range(src_va, (uint64_t)byte_count, arena, poison);
                if (rst != NVMTL_BLIT_OK) {
                    if (bad_at) *bad_at = i + 2u;
                    return (rst == NVMTL_BLIT_ERR_VMID_POISON || rst == NVMTL_BLIT_ERR_VMID_FOREIGN)
                               ? rst
                               : NVMTL_BLIT_ERR_INVALID_IB;
                }
                if (nvmtl_pm4_gfx11_ranges_overlap(src_va, (uint64_t)byte_count,
                                                   dst_va, (uint64_t)byte_count)) {
                    if (bad_at) *bad_at = i + 2u;
                    return NVMTL_BLIT_ERR_INVALID_IB;
                }
                stats.copy_packets++;
            } else {
                /* Fill: SRC_ADDR_HI must be 0; dst_va and byte_count must be 4-byte aligned. */
                if (src_hi != 0u) {
                    if (bad_at) *bad_at = i + 3u;
                    return NVMTL_BLIT_ERR_INVALID_IB;
                }
                if ((dst_va & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u ||
                    (byte_count & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u) {
                    if (bad_at) *bad_at = i + 4u;
                    return NVMTL_BLIT_ERR_INVALID_IB;
                }
                stats.fill_packets++;
            }

            stats.dma_packets++;
            stats.total_dma_bytes += (uint64_t)byte_count;
            break;
        }

        case NVMTL_PKT3_OP_ACQUIRE_MEM: {
            if (payload != 7u || h != NVMTL_MEC_ACQUIRE_HEADER) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            /* MEC ACQUIRE_MEM word 1 must be 0; word 3 COHER_SIZE_HI is 8-bit (<= 0xFF);
             * word 7 GCR_CNTL must be non-zero and fit bits [18:0]. */
            if (ib[i + 1u] != 0u) {
                if (bad_at) *bad_at = i + 1u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            if ((ib[i + 3u] & ~0xFFu) != 0u) {
                if (bad_at) *bad_at = i + 3u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            const uint32_t gcr = ib[i + 7u];
            if (gcr == 0u || (gcr & ~NVMTL_GCR_VALID_MASK) != 0u) {
                if (bad_at) *bad_at = i + 7u;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.acquire_mem_packets++;
            break;
        }

        case NVMTL_PKT3_OP_EVENT_WRITE: {
            if (payload != 1u || h != NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH ||
                ib[i + 1u] != NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.event_write_packets++;
            break;
        }

        case NVMTL_PKT3_OP_NOP:
            /* Short NOP (count != 0x3FFF) is bounded padding; accepted cleanly. */
            stats.nop_packets++;
            break;

        case NVMTL_PKT3_OP_DISPATCH_DIRECT:
            if (!(validate_flags & NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE) || payload != 4u) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.compute_packets++;
            break;

        case NVMTL_PKT3_OP_DISPATCH_INDIRECT:
            if (!(validate_flags & NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE) ||
                payload != 3u || h != NVMTL_PKT3_DISPATCH_INDIRECT_HEADER) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.compute_packets++;
            break;

        case NVMTL_PKT3_OP_SET_SH_REG:
        case NVMTL_PKT3_OP_SET_UCONFIG_REG:
        case NVMTL_PKT3_OP_SET_SH_REG_INDEX:
            if (!(validate_flags & NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE) || payload < 1u) {
                if (bad_at) *bad_at = i;
                return NVMTL_BLIT_ERR_INVALID_IB;
            }
            stats.compute_packets++;
            break;

        default:
            /* Unknown or GFX-only opcode (e.g. SET_BASE 0x11, PFP_SYNC_ME 0x42, SET_CONTEXT_REG 0x69,
             * DRAW_*): refuse fail-closed on MEC. */
            if (bad_at) *bad_at = i;
            return NVMTL_BLIT_ERR_INVALID_IB;
        }

        i += 1u + payload;
    }

    if ((validate_flags & NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS) && !saw_tail) {
        if (bad_at) *bad_at = dwords;
        return NVMTL_BLIT_ERR_INVALID_IB;
    }
    if ((validate_flags & NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP) && stats.dma_packets == 0) {
        if (bad_at) *bad_at = 0;
        return NVMTL_BLIT_ERR_INVALID_IB;
    }

    if (out_stats) *out_stats = stats;
    return NVMTL_BLIT_OK;
}

/* ---- P3B: Fallback Reason Strings & 2D Linear Sub-Rect Planning ---------------------------------------------- */

const char *nvmtl_blit_fallback_reason_name(nvmtl_blit_fallback_reason r)
{
    switch (r) {
    case NVMTL_BLIT_FB_NONE:             return "none";
    case NVMTL_BLIT_FB_DISABLED:         return "disabled";
    case NVMTL_BLIT_FB_EXCLUDED_PROCESS: return "excluded process";
    case NVMTL_BLIT_FB_NOT_INITIALISED:  return "not initialised";
    case NVMTL_BLIT_FB_MISSING_GPUVA:    return "missing VMID B GPUVA";
    case NVMTL_BLIT_FB_TILED:            return "tiled or non-linear texture";
    case NVMTL_BLIT_FB_UNSUPPORTED_FMT:  return "unsupported pixel format";
    case NVMTL_BLIT_FB_MULTISAMPLE:      return "multisample texture";
    case NVMTL_BLIT_FB_TEXTURE_TYPE:     return "unsupported texture type";
    case NVMTL_BLIT_FB_MIP_LEVEL:        return "mip level != 0";
    case NVMTL_BLIT_FB_ARRAY_SLICE:      return "array slice != 0";
    case NVMTL_BLIT_FB_UNALIGNED:        return "unaligned fill address/size";
    case NVMTL_BLIT_FB_OVERLAP:          return "overlapping or out-of-bounds range";
    case NVMTL_BLIT_FB_INELIGIBLE_OP:    return "unsupported blit operation";
    case NVMTL_BLIT_FB_LIMIT:            return "batch/IB capacity limit";
    case NVMTL_BLIT_FB_VMID_GATE:        return "VMID arena/poison gate";
    case NVMTL_BLIT_FB_REASON_COUNT:     break;
    }
    return "unknown";
}

static int add_u64_checked(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) return 0;
    *out = a + b;
    return 1;
}

static int mul_u64_checked(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static int bpp_is_supported(uint32_t bpp)
{
    return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

/* Compute exact start offset and bounding span [start, end) of a 2D sub-rect inside a linear buffer. */
static int compute_rect_bounds(uint64_t base_offset, uint64_t stride, uint64_t buf_size,
                               uint32_t ox, uint32_t oy, uint32_t w, uint32_t h, uint32_t bpp,
                               uint64_t *out_start, uint64_t *out_span_bytes, uint64_t *out_row_bytes)
{
    if (w == 0 || h == 0 || !bpp_is_supported(bpp)) return 0;
    uint64_t row_bytes = 0;
    if (!mul_u64_checked((uint64_t)w, (uint64_t)bpp, &row_bytes)) return 0;
    if (h > 1u && stride < row_bytes) return 0;
    uint64_t y_off = 0, x_off = 0, rel = 0, start = 0;
    if (!mul_u64_checked((uint64_t)oy, stride, &y_off)) return 0;
    if (!mul_u64_checked((uint64_t)ox, (uint64_t)bpp, &x_off)) return 0;
    if (!add_u64_checked(y_off, x_off, &rel)) return 0;
    if (!add_u64_checked(base_offset, rel, &start)) return 0;
    uint64_t rows_m1_stride = 0, span_bytes = 0, end = 0;
    if (!mul_u64_checked((uint64_t)(h - 1u), stride, &rows_m1_stride)) return 0;
    if (!add_u64_checked(rows_m1_stride, row_bytes, &span_bytes)) return 0;
    if (!add_u64_checked(start, span_bytes, &end)) return 0;
    if (end > buf_size) return 0;
    *out_start = start;
    *out_span_bytes = span_bytes;
    *out_row_bytes = row_bytes;
    return 1;
}

nvmtl_blit_fallback_reason nvmtl_blit_check_tex2d_rect(const nvmtl_blit_tex2d_info *tex,
                                                       uint32_t slice, uint32_t level,
                                                       uint32_t ox, uint32_t oy, uint32_t oz,
                                                       uint32_t w, uint32_t h, uint32_t d)
{
    if (!tex) return NVMTL_BLIT_FB_INELIGIBLE_OP;
    if (!tex->is_2d) return NVMTL_BLIT_FB_TEXTURE_TYPE;
    if (tex->sample_count > 1u) return NVMTL_BLIT_FB_MULTISAMPLE;
    if (level != 0u || tex->mip_levels != 1u) return NVMTL_BLIT_FB_MIP_LEVEL;
    if (slice != 0u || tex->array_length != 1u || oz != 0u || d != 1u) return NVMTL_BLIT_FB_ARRAY_SLICE;
    if (tex->is_compressed || tex->is_depth_stencil || !tex->format_supported || !bpp_is_supported(tex->bpp))
        return NVMTL_BLIT_FB_UNSUPPORTED_FMT;
    if (!tex->is_linear) return NVMTL_BLIT_FB_TILED;
    if (!tex->gpu_va || !tex->buf_size) return NVMTL_BLIT_FB_MISSING_GPUVA;
    if (!tex->width || !tex->height || w == 0u || h == 0u) return NVMTL_BLIT_FB_OVERLAP;
    if (ox > tex->width || oy > tex->height || w > tex->width - ox || h > tex->height - oy)
        return NVMTL_BLIT_FB_OVERLAP;
    uint64_t full_row = 0;
    if (!mul_u64_checked((uint64_t)tex->width, (uint64_t)tex->bpp, &full_row))
        return NVMTL_BLIT_FB_OVERLAP;
    if ((uint64_t)tex->bytes_per_row < full_row || (tex->bytes_per_row % tex->bpp) != 0u)
        return NVMTL_BLIT_FB_UNALIGNED;
    uint64_t start = 0, span_bytes = 0, row_bytes = 0;
    if (!compute_rect_bounds(tex->base_offset, (uint64_t)tex->bytes_per_row, tex->buf_size,
                             ox, oy, w, h, tex->bpp, &start, &span_bytes, &row_bytes))
        return NVMTL_BLIT_FB_OVERLAP;
    uint64_t end_va = 0;
    if (!add_u64_checked(tex->gpu_va, tex->buf_size, &end_va)) return NVMTL_BLIT_FB_OVERLAP;
    return NVMTL_BLIT_FB_NONE;
}

/* Wave 17 W17-NM1 (Item 269): pure-C descriptor builder/validator for a G2 _g2NativeBuf SW_LINEAR color
 * texture (linear 1x 2D plane). Fail-closed for anything outside that shape; the returned descriptor is
 * directly consumable by nvmtl_blit_plan_tex2d_to_buf()/nvmtl_blit_check_tex2d_rect(). */
nvmtl_blit_fallback_reason nvmtl_blit_describe_g2_linear_tex2d(uint64_t gpu_va, uint64_t buf_size,
                                                              uint32_t bytes_per_row,
                                                              uint32_t width, uint32_t height,
                                                              uint32_t bpp,
                                                              int is_2d, int is_linear,
                                                              uint32_t base_level, uint32_t base_slice,
                                                              uint32_t mip_levels, uint32_t array_length,
                                                              uint32_t sample_count,
                                                              int is_compressed, int is_depth_stencil,
                                                              int format_supported,
                                                              nvmtl_blit_tex2d_info *out_info)
{
    nvmtl_blit_tex2d_info t;
    memset(&t, 0, sizeof t);
    t.gpu_va = gpu_va;
    t.buf_size = buf_size;
    t.base_offset = 0ull;
    t.bytes_per_row = bytes_per_row;
    t.width = width;
    t.height = height;
    t.bpp = bpp;
    t.mip_levels = mip_levels;
    t.array_length = array_length;
    t.sample_count = sample_count;
    t.is_2d = is_2d ? 1 : 0;
    t.is_compressed = is_compressed ? 1 : 0;
    t.is_depth_stencil = is_depth_stencil ? 1 : 0;
    t.format_supported = format_supported ? 1 : 0;
    /* The plane is linear only when it is a plain level-0/slice-0 1x 2D attachment with no mip/array/format
     * refusal; missing VA/pitch/span is reported with the planner's exact MISSING_GPUVA/UNALIGNED reasons. */
    const int shape_ok = is_linear && is_2d && base_level == 0u && base_slice == 0u &&
                         mip_levels == 1u && array_length == 1u && sample_count <= 1u &&
                         !is_compressed && !is_depth_stencil && format_supported;
    t.is_linear = shape_ok ? 1 : 0;
    if (out_info) *out_info = t;

    if (!t.is_2d) return NVMTL_BLIT_FB_TEXTURE_TYPE;
    if (t.sample_count > 1u) return NVMTL_BLIT_FB_MULTISAMPLE;
    if (base_level != 0u || mip_levels != 1u) return NVMTL_BLIT_FB_MIP_LEVEL;
    if (base_slice != 0u || array_length != 1u) return NVMTL_BLIT_FB_ARRAY_SLICE;
    if (t.is_compressed || t.is_depth_stencil || !t.format_supported || !bpp_is_supported(t.bpp))
        return NVMTL_BLIT_FB_UNSUPPORTED_FMT;
    if (!is_linear) return NVMTL_BLIT_FB_TILED;
    if (!t.gpu_va || !t.buf_size || !t.bytes_per_row) return NVMTL_BLIT_FB_MISSING_GPUVA;
    uint64_t full_row = 0ull;
    if (!mul_u64_checked((uint64_t)t.width, (uint64_t)t.bpp, &full_row)) return NVMTL_BLIT_FB_OVERLAP;
    if ((uint64_t)t.bytes_per_row < full_row || (t.bytes_per_row % t.bpp) != 0u)
        return NVMTL_BLIT_FB_UNALIGNED;
    if (!t.width || !t.height) return NVMTL_BLIT_FB_OVERLAP;
    return nvmtl_blit_check_tex2d_rect(&t, 0u, 0u, 0u, 0u, 0u, t.width, t.height, 1u);
}

static int span2d_ranges_overlap(uint64_t src_va, uint64_t src_stride,
                                 uint64_t dst_va, uint64_t dst_stride,
                                 uint64_t row_bytes, uint32_t rows)
{
    if (rows == 0u || row_bytes == 0u) return 0;
    uint64_t src_tail = 0, dst_tail = 0, src_span = 0, dst_span = 0;
    if (!mul_u64_checked((uint64_t)(rows - 1u), src_stride, &src_tail)) return 1;
    if (!mul_u64_checked((uint64_t)(rows - 1u), dst_stride, &dst_tail)) return 1;
    if (!add_u64_checked(src_tail, row_bytes, &src_span)) return 1;
    if (!add_u64_checked(dst_tail, row_bytes, &dst_span)) return 1;
    /* Conservative bounding-box check: rejects any interleaved/overlapping sub-rects in the same buffer
     * fail-closed so CP-DMA row ordering can never corrupt overlapping regions. */
    return nvmtl_pm4_gfx11_ranges_overlap(src_va, src_span, dst_va, dst_span);
}

static nvmtl_blit_fallback_reason fill_buf_tex_span(uint64_t buf_va, uint64_t buf_size,
                                                    uint64_t buf_offset, uint64_t buf_bpr,
                                                    uint64_t buf_bpi,
                                                    const nvmtl_blit_tex2d_info *tex,
                                                    uint32_t slice, uint32_t level,
                                                    uint32_t tx, uint32_t ty, uint32_t tz,
                                                    uint32_t w, uint32_t h, uint32_t d,
                                                    int buf_is_src,
                                                    nvmtl_blit_2d_span *out_span)
{
    if (!out_span) return NVMTL_BLIT_FB_INELIGIBLE_OP;
    memset(out_span, 0, sizeof *out_span);
    nvmtl_blit_fallback_reason tr = nvmtl_blit_check_tex2d_rect(tex, slice, level, tx, ty, tz, w, h, d);
    if (tr != NVMTL_BLIT_FB_NONE) return tr;
    if (!buf_va || !buf_size) return NVMTL_BLIT_FB_MISSING_GPUVA;
    uint64_t buf_end_va = 0;
    if (!add_u64_checked(buf_va, buf_size, &buf_end_va)) return NVMTL_BLIT_FB_OVERLAP;

    uint64_t row_bytes = 0;
    if (!mul_u64_checked((uint64_t)w, (uint64_t)tex->bpp, &row_bytes)) return NVMTL_BLIT_FB_OVERLAP;
    const uint64_t eff_bpr = buf_bpr ? buf_bpr : row_bytes;
    if (h > 1u && eff_bpr < row_bytes) return NVMTL_BLIT_FB_OVERLAP;
    if (buf_bpi != 0u) {
        uint64_t min_bpi = 0;
        if (!mul_u64_checked(eff_bpr, (uint64_t)h, &min_bpi)) return NVMTL_BLIT_FB_OVERLAP;
        if (buf_bpi < min_bpi) return NVMTL_BLIT_FB_OVERLAP;
    }
    uint64_t buf_start = 0, buf_span = 0, buf_rb = 0;
    if (!compute_rect_bounds(buf_offset, eff_bpr, buf_size, 0u, 0u, w, h, tex->bpp,
                             &buf_start, &buf_span, &buf_rb))
        return NVMTL_BLIT_FB_OVERLAP;

    uint64_t tex_start = 0, tex_span = 0, tex_rb = 0;
    if (!compute_rect_bounds(tex->base_offset, (uint64_t)tex->bytes_per_row, tex->buf_size,
                             tx, ty, w, h, tex->bpp, &tex_start, &tex_span, &tex_rb))
        return NVMTL_BLIT_FB_OVERLAP;

    uint64_t buf_row0 = 0, tex_row0 = 0, total = 0;
    if (!add_u64_checked(buf_va, buf_start, &buf_row0)) return NVMTL_BLIT_FB_OVERLAP;
    if (!add_u64_checked(tex->gpu_va, tex_start, &tex_row0)) return NVMTL_BLIT_FB_OVERLAP;
    if (!mul_u64_checked(row_bytes, (uint64_t)h, &total)) return NVMTL_BLIT_FB_OVERLAP;

    const uint64_t src_va = buf_is_src ? buf_row0 : tex_row0;
    const uint64_t dst_va = buf_is_src ? tex_row0 : buf_row0;
    const uint64_t src_stride = buf_is_src ? eff_bpr : (uint64_t)tex->bytes_per_row;
    const uint64_t dst_stride = buf_is_src ? (uint64_t)tex->bytes_per_row : eff_bpr;

    if (span2d_ranges_overlap(src_va, src_stride, dst_va, dst_stride, row_bytes, h))
        return NVMTL_BLIT_FB_OVERLAP;

    out_span->src_va = src_va;
    out_span->dst_va = dst_va;
    out_span->src_stride = src_stride;
    out_span->dst_stride = dst_stride;
    out_span->row_bytes = row_bytes;
    out_span->rows = h;
    out_span->total_bytes = total;
    out_span->contiguous = (h == 1u || (src_stride == row_bytes && dst_stride == row_bytes)) ? 1 : 0;
    return NVMTL_BLIT_FB_NONE;
}

nvmtl_blit_fallback_reason nvmtl_blit_plan_buf_to_tex2d(uint64_t buf_va, uint64_t buf_size,
                                                        uint64_t buf_offset, uint64_t buf_bpr,
                                                        uint64_t buf_bpi,
                                                        const nvmtl_blit_tex2d_info *dst_tex,
                                                        uint32_t dst_slice, uint32_t dst_level,
                                                        uint32_t dx, uint32_t dy, uint32_t dz,
                                                        uint32_t w, uint32_t h, uint32_t d,
                                                        nvmtl_blit_2d_span *out_span)
{
    return fill_buf_tex_span(buf_va, buf_size, buf_offset, buf_bpr, buf_bpi,
                             dst_tex, dst_slice, dst_level, dx, dy, dz, w, h, d, 1, out_span);
}

nvmtl_blit_fallback_reason nvmtl_blit_plan_tex2d_to_buf(const nvmtl_blit_tex2d_info *src_tex,
                                                        uint32_t src_slice, uint32_t src_level,
                                                        uint32_t sx, uint32_t sy, uint32_t sz,
                                                        uint32_t w, uint32_t h, uint32_t d,
                                                        uint64_t buf_va, uint64_t buf_size,
                                                        uint64_t buf_offset, uint64_t buf_bpr,
                                                        uint64_t buf_bpi,
                                                        nvmtl_blit_2d_span *out_span)
{
    return fill_buf_tex_span(buf_va, buf_size, buf_offset, buf_bpr, buf_bpi,
                             src_tex, src_slice, src_level, sx, sy, sz, w, h, d, 0, out_span);
}

nvmtl_blit_fallback_reason nvmtl_blit_plan_tex2d_to_tex2d(const nvmtl_blit_tex2d_info *src_tex,
                                                          uint32_t src_slice, uint32_t src_level,
                                                          uint32_t sx, uint32_t sy, uint32_t sz,
                                                          uint32_t w, uint32_t h, uint32_t d,
                                                          const nvmtl_blit_tex2d_info *dst_tex,
                                                          uint32_t dst_slice, uint32_t dst_level,
                                                          uint32_t dx, uint32_t dy, uint32_t dz,
                                                          int same_format,
                                                          nvmtl_blit_2d_span *out_span)
{
    if (!out_span) return NVMTL_BLIT_FB_INELIGIBLE_OP;
    memset(out_span, 0, sizeof *out_span);
    nvmtl_blit_fallback_reason sr = nvmtl_blit_check_tex2d_rect(src_tex, src_slice, src_level, sx, sy, sz, w, h, d);
    if (sr != NVMTL_BLIT_FB_NONE) return sr;
    nvmtl_blit_fallback_reason dr = nvmtl_blit_check_tex2d_rect(dst_tex, dst_slice, dst_level, dx, dy, dz, w, h, d);
    if (dr != NVMTL_BLIT_FB_NONE) return dr;
    if (!same_format || src_tex->bpp != dst_tex->bpp) return NVMTL_BLIT_FB_UNSUPPORTED_FMT;

    uint64_t src_start = 0, src_span = 0, row_bytes = 0;
    uint64_t dst_start = 0, dst_span = 0, dst_rb = 0;
    if (!compute_rect_bounds(src_tex->base_offset, (uint64_t)src_tex->bytes_per_row, src_tex->buf_size,
                             sx, sy, w, h, src_tex->bpp, &src_start, &src_span, &row_bytes))
        return NVMTL_BLIT_FB_OVERLAP;
    if (!compute_rect_bounds(dst_tex->base_offset, (uint64_t)dst_tex->bytes_per_row, dst_tex->buf_size,
                             dx, dy, w, h, dst_tex->bpp, &dst_start, &dst_span, &dst_rb))
        return NVMTL_BLIT_FB_OVERLAP;

    uint64_t src_row0 = 0, dst_row0 = 0, total = 0;
    if (!add_u64_checked(src_tex->gpu_va, src_start, &src_row0)) return NVMTL_BLIT_FB_OVERLAP;
    if (!add_u64_checked(dst_tex->gpu_va, dst_start, &dst_row0)) return NVMTL_BLIT_FB_OVERLAP;
    if (!mul_u64_checked(row_bytes, (uint64_t)h, &total)) return NVMTL_BLIT_FB_OVERLAP;

    if (span2d_ranges_overlap(src_row0, (uint64_t)src_tex->bytes_per_row,
                              dst_row0, (uint64_t)dst_tex->bytes_per_row, row_bytes, h))
        return NVMTL_BLIT_FB_OVERLAP;

    out_span->src_va = src_row0;
    out_span->dst_va = dst_row0;
    out_span->src_stride = (uint64_t)src_tex->bytes_per_row;
    out_span->dst_stride = (uint64_t)dst_tex->bytes_per_row;
    out_span->row_bytes = row_bytes;
    out_span->rows = h;
    out_span->total_bytes = total;
    out_span->contiguous = (h == 1u || (out_span->src_stride == row_bytes && out_span->dst_stride == row_bytes)) ? 1 : 0;
    return NVMTL_BLIT_FB_NONE;
}

nvmtl_blit_status nvmtl_pm4_gfx11_span2d_estimate_dwords(const nvmtl_blit_2d_span *span,
                                                         int raw_wait,
                                                         size_t *out_dwords)
{
    if (!span || !out_dwords) return NVMTL_BLIT_ERR_ARG;
    *out_dwords = 0;
    if (span->rows == 0u || span->row_bytes == 0u) return NVMTL_BLIT_OK;
    if (span->contiguous) {
        return nvmtl_pm4_gfx11_copy_estimate_dwords(span->src_va, span->dst_va, span->total_bytes,
                                                    raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE,
                                                    out_dwords);
    }
    size_t row_dw = 0;
    nvmtl_blit_status st = nvmtl_pm4_gfx11_copy_estimate_dwords(span->src_va, span->dst_va, span->row_bytes,
                                                                NVMTL_BLIT_FLAG_NONE, &row_dw);
    if (st != NVMTL_BLIT_OK) return st;
    if (row_dw > 0 && (size_t)span->rows > SIZE_MAX / row_dw) return NVMTL_BLIT_ERR_IB_OVERFLOW;
    *out_dwords = row_dw * (size_t)span->rows;
    return NVMTL_BLIT_OK;
}

nvmtl_blit_status nvmtl_pm4_gfx11_emit_span2d(nvmtl_pm4_cmd *c,
                                              const nvmtl_blit_2d_span *span,
                                              int raw_wait)
{
    if (!c || !span) return NVMTL_BLIT_ERR_ARG;
    if (span->rows == 0u || span->row_bytes == 0u) return NVMTL_BLIT_OK;
    if (span->contiguous) {
        return nvmtl_pm4_gfx11_emit_copy_buffer(c, span->src_va, span->dst_va, span->total_bytes,
                                                raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
    }
    size_t need = 0;
    nvmtl_blit_status st = nvmtl_pm4_gfx11_span2d_estimate_dwords(span, raw_wait, &need);
    if (st != NVMTL_BLIT_OK) return st;
    if (c->overflow || (size_t)c->capacity_dwords - (size_t)c->count_dwords < need)
        return NVMTL_BLIT_ERR_IB_OVERFLOW;

    const uint32_t saved = c->count_dwords;
    uint64_t cur_src = span->src_va;
    uint64_t cur_dst = span->dst_va;
    for (uint32_t y = 0u; y < span->rows; y++) {
        const uint32_t flags = (y == 0u && raw_wait) ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE;
        st = nvmtl_pm4_gfx11_emit_copy_buffer(c, cur_src, cur_dst, span->row_bytes, flags);
        if (st != NVMTL_BLIT_OK) {
            c->count_dwords = saved;
            c->overflow = 0;
            return st;
        }
        cur_src += span->src_stride;
        cur_dst += span->dst_stride;
    }
    return NVMTL_BLIT_OK;
}
