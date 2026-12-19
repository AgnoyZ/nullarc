/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Pure-C patch-draw validation shared by NVMTLObjects.m and the offline tests.
 * The synthesized tessellation control stage reads its factor, patch-index and
 * control-point-index buffers through raw physical-storage-buffer addresses, so
 * an out-of-range draw can fault GPUVM and leave a wave stuck on the ring. Check
 * every range the draw will touch before encoding it.
 */
#ifndef NVMTL_TESS_DRAW_H
#define NVMTL_TESS_DRAW_H

#include <stdint.h>

enum {
    NVMTL_TESS_DRAW_OK = 0,
    NVMTL_TESS_DRAW_FACTOR,
    NVMTL_TESS_DRAW_PATCH_INDEX,
    NVMTL_TESS_DRAW_CONTROL_POINT_INDEX,
    NVMTL_TESS_DRAW_INDIRECT
};

typedef struct {
    uint32_t fsz;       /* factor bytes per patch: 12 for quads, 8 for triangles/isolines */
    uint32_t stepfn;    /* MTLTessellationFactorStepFunction bits: 1 per-patch, 2 per-instance */
    uint32_t indexed, cpidx, n;
    int has_pib, has_cpib, has_ind;
    uint64_t fac_size, fac_off, istride;
    uint64_t pib_size, pib_off;
    uint64_t cpib_size, cpib_off;
    uint64_t ind_size, ind_off;
    uint64_t start, count, instances, base;
    uint64_t need;      /* required end offset inside the failing buffer, relative to its start */
} nvmtl_tess_draw_bounds;

/* A direct Metal patch draw with zero patches or zero instances draws nothing; do not turn
 * instanceCount 0 into one instance. Indirect draws read their counts from GPU memory. */
static inline int nvmtl_tess_direct_draw_ok(uint32_t count, uint32_t instances)
{
    return count != 0 && instances != 0;
}

static inline int nvmtl_tess_add_ovf(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) return 1;
    *out = a + b;
    return 0;
}

static inline int nvmtl_tess_mul_ovf(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a && b > UINT64_MAX / a) return 1;
    *out = a * b;
    return 0;
}

/* Validates the GPU buffer ranges a patch draw will touch before it is encoded.
 * Indirect draws carry their counts in GPU memory, so only the 16-byte
 * MTLDrawPatchIndirectArguments range can be checked here. Direct draws are
 * checked for the factor buffer (per-patch and per-instance slots), the patch
 * index buffer, and the control-point index buffer when the patch index buffer
 * does not remap patch ids. */
static inline int nvmtl_tess_draw_bounds_check(nvmtl_tess_draw_bounds *b)
{
    b->need = 0;
    if (b->has_ind) {
        uint64_t end;
        if (nvmtl_tess_add_ovf(b->ind_off, 16, &end)) { b->need = UINT64_MAX; return NVMTL_TESS_DRAW_INDIRECT; }
        if (end > b->ind_size) { b->need = end; return NVMTL_TESS_DRAW_INDIRECT; }
        return NVMTL_TESS_DRAW_OK;
    }
    if (!b->count || !b->instances) return NVMTL_TESS_DRAW_OK;

    uint64_t end = b->fac_off;
    int ovf = 0;
    if (b->stepfn & 2) {
        uint64_t last, bytes;
        if (nvmtl_tess_add_ovf(b->base, b->instances - 1, &last) ||
            nvmtl_tess_mul_ovf(last, b->istride, &bytes) ||
            nvmtl_tess_add_ovf(end, bytes, &end)) ovf = 1;
    }
    uint64_t span = 0;
    if (b->stepfn & 1) {
        if (!b->has_pib) {
            uint64_t patches;
            if (nvmtl_tess_add_ovf(b->start, b->count, &patches) ||
                nvmtl_tess_mul_ovf(patches, b->fsz, &span)) ovf = 1;
        } else span = b->fsz;
    } else span = b->fsz;
    if (!ovf && nvmtl_tess_add_ovf(end, span, &end)) ovf = 1;
    if (ovf) { b->need = UINT64_MAX; return NVMTL_TESS_DRAW_FACTOR; }
    if (end > b->fac_size) { b->need = end; return NVMTL_TESS_DRAW_FACTOR; }

    if (b->has_pib) {
        uint64_t patches, pib_end;
        int povf = 0;
        if (nvmtl_tess_add_ovf(b->start, b->count, &patches) ||
            nvmtl_tess_mul_ovf(patches, 4, &span) ||
            nvmtl_tess_add_ovf(b->pib_off, span, &pib_end)) { povf = 1; pib_end = UINT64_MAX; }
        if (povf || pib_end > b->pib_size) { b->need = pib_end; return NVMTL_TESS_DRAW_PATCH_INDEX; }
    }

    if (b->indexed && b->has_cpib && !b->has_pib) {
        uint64_t patches, elems, cp_end = UINT64_MAX;
        int covf = 0;
        if (nvmtl_tess_add_ovf(b->start, b->count, &patches) ||
            nvmtl_tess_mul_ovf(patches, b->n, &elems)) covf = 1;
        /* The 16-bit path fetches an aligned 32-bit word, but only the index bytes themselves must be inside
           the buffer: the allocation behind it is page-granular, so the trailing two bytes never leave it. */
        if (!covf && (nvmtl_tess_mul_ovf(elems, b->cpidx == 1 ? 2 : 4, &span) ||
                      nvmtl_tess_add_ovf(b->cpib_off, span, &cp_end))) covf = 1;
        if (covf || cp_end > b->cpib_size) { b->need = cp_end; return NVMTL_TESS_DRAW_CONTROL_POINT_INDEX; }
    }
    return NVMTL_TESS_DRAW_OK;
}

#endif /* NVMTL_TESS_DRAW_H */
