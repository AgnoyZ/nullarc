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
