/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Descriptor-array aware SPIR-V binding analysis.
 *
 * RADV/ACO lays a descriptor array out contiguously in the descriptor set:
 * a shader declaring OpTypeArray(OpTypeImage, 128) at Binding 96 reads
 * bindings 96..223 (and the MPSImageBatch convolution shaders declare
 * exactly that, plus OpTypeArray(OpTypeImage, 128) at Binding 480). The
 * scalar-only scans this replaces saw only the base binding, so every slot
 * above it stayed unwritten and the GPU read stale descriptor-pool memory.
 *
 * This header is pure C (no Vulkan/ObjC headers) so nvmtl_vk.c and the
 * offline ASan/UBSan tests run exactly the same parser and span arithmetic.
 */
#ifndef NVMTL_SPIRV_DESC_H
#define NVMTL_SPIRV_DESC_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The driver's descriptor index bands (mirrors nvmtl_vk.c's NVMTL_NBUF etc.). */
#define NVMTL_SD_NBUF 32
#define NVMTL_SD_NTEX 128
#define NVMTL_SD_NSAMP 32
#define NVMTL_SD_ADDRESS_BINDING (NVMTL_SD_NBUF + NVMTL_SD_NTEX + NVMTL_SD_NSAMP) /* 192 */
#define NVMTL_SD_ADDRESS_BINDING_NUMBER 640
#define NVMTL_SD_NSTEX 128
#define NVMTL_SD_STEX_BASE (NVMTL_SD_ADDRESS_BINDING + 1) /* 193 */
#define NVMTL_SD_STEX_BINDING_NUMBER 480
#define NVMTL_SD_NBIND (NVMTL_SD_STEX_BASE + NVMTL_SD_NSTEX) /* 321 */
#define NVMTL_SD_BIND_WORDS ((NVMTL_SD_NBIND + 63) / 64)     /* 6 */

_Static_assert(NVMTL_SD_BIND_WORDS * 64 >= NVMTL_SD_NBIND,
               "the dirty-slot bitmap must cover every binding index");
_Static_assert(NVMTL_SD_STEX_BASE <= 256,
               "nvmtl_bindtable::lastw[4] covers every pre-storage binding");

enum {
    NVMTL_SD_EMPTY = 0,
    NVMTL_SD_CONST,
    NVMTL_SD_ARRAY,
    NVMTL_SD_RUNTIME_ARRAY,
    NVMTL_SD_POINTER,
    NVMTL_SD_IMAGE,
    NVMTL_SD_VARIABLE
};

typedef struct {
    uint32_t id;
    uint32_t kind;
    uint32_t a; /* CONST value | ARRAY/RUNTIME_ARRAY element id | POINTER pointee | IMAGE Dim | VARIABLE result type */
    uint32_t b; /* ARRAY length-constant id while parsing, resolved count after */
    uint32_t c; /* ARRAY: 1 when b holds a decoded non-zero count */
    uint32_t set;
    uint32_t binding;
    uint8_t has_set;
    uint8_t has_binding;
    uint8_t used;
} nvmtl_sd_node;

typedef struct {
    nvmtl_sd_node *node;
    uint32_t cap; /* power of two */
    uint32_t used;
    int truncated;
    int oom;
} nvmtl_sd_map;

static inline uint32_t nvmtl_sd_hash(uint32_t id)
{
    id ^= id >> 16;
    id *= 0x7feb352du;
    id ^= id >> 15;
    id *= 0x846ca68bu;
    id ^= id >> 16;
    return id;
}

static inline nvmtl_sd_node *nvmtl_sd_insert(nvmtl_sd_map *m, uint32_t id)
{
    if (!m->node || !m->cap) return NULL;
    const uint32_t mask = m->cap - 1;
    uint32_t i = nvmtl_sd_hash(id) & mask;
    for (uint32_t n = 0; n < m->cap; n++) {
        nvmtl_sd_node *e = &m->node[i];
        if (!e->used) {
            memset(e, 0, sizeof *e);
            e->used = 1;
            e->id = id;
            m->used++;
            return e;
        }
        if (e->id == id) return e;
        i = (i + 1) & mask;
    }
    m->oom = 1;
    return NULL;
}

static inline const nvmtl_sd_node *nvmtl_sd_lookup(const nvmtl_sd_map *m, uint32_t id)
{
    if (!m->node || !m->cap) return NULL;
    const uint32_t mask = m->cap - 1;
    uint32_t i = nvmtl_sd_hash(id) & mask;
    for (uint32_t n = 0; n < m->cap; n++) {
        const nvmtl_sd_node *e = &m->node[i];
        if (!e->used) return NULL;
        if (e->id == id) return e;
        i = (i + 1) & mask;
    }
    return NULL;
}

/* One pass over the module records constants, aggregate/image types, pointers,
 * variables and the two decorations this driver keys on. Array lengths are
 * resolved afterwards so a length constant declared below its OpTypeArray
 * still counts. Truncated modules stop early; the caller decides whether a
 * partial answer is safe (stex_hi) or must be refused (bmask). */
static inline int nvmtl_sd_parse(const void *p, size_t n, nvmtl_sd_map *m)
{
    memset(m, 0, sizeof *m);
    const uint32_t *w = (const uint32_t *)p;
    const size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    const uint32_t bound = w[3];
    if (!bound || bound >= (1u << 24)) return 0;
    /* Capacity is driven by the module size, not by bound: a corrupt bound
     * must never turn into a multi-hundred-megabyte allocation. Every
     * instruction can introduce at most one fresh id, so 2*nw slots keep the
     * load factor at or below one half. */
    size_t want = nw > (1u << 21) ? (size_t)(1u << 22) : nw * 2;
    uint32_t cap = 16;
    while ((size_t)cap < want) cap <<= 1;
    m->node = (nvmtl_sd_node *)calloc(cap, sizeof *m->node);
    if (!m->node) return 0;
    m->cap = cap;
    for (size_t i = 5; i < nw;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) {
            m->truncated = 1;
            break;
        }
        switch (op) {
        case 43: /* OpConstant */
        case 50: /* OpSpecConstant: w[i+3] is the fallback default */
            if (wc >= 4) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 2]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_CONST;
                    e->a = w[i + 3];
                }
            }
            break;
        case 28: { /* OpTypeArray result elem length-id */
            if (wc >= 4) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 1]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_ARRAY;
                    e->a = w[i + 2];
                    e->b = w[i + 3];
                    e->c = 0;
                }
            }
            break;
        }
        case 29: { /* OpTypeRuntimeArray result elem */
            if (wc >= 3) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 1]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_RUNTIME_ARRAY;
                    e->a = w[i + 2];
                }
            }
            break;
        }
        case 32: { /* OpTypePointer result storage-class pointee */
            if (wc >= 4) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 1]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_POINTER;
                    e->a = w[i + 3];
                }
            }
            break;
        }
        case 25: { /* OpTypeImage result sampled-type Dim ... */
            if (wc >= 4) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 1]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_IMAGE;
                    e->a = w[i + 3];
                }
            }
            break;
        }
        case 59: { /* OpVariable result-type result-id storage-class */
            if (wc >= 4) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 2]);
                if (e && e->kind == NVMTL_SD_EMPTY) {
                    e->kind = NVMTL_SD_VARIABLE;
                    e->a = w[i + 1];
                }
            }
            break;
        }
        case 71: /* OpDecorate target decoration operand */
            if (wc == 4 && (w[i + 2] == 33 || w[i + 2] == 34)) {
                nvmtl_sd_node *e = nvmtl_sd_insert(m, w[i + 1]);
                if (e) {
                    if (w[i + 2] == 33) {
                        e->binding = w[i + 3];
                        e->has_binding = 1;
                    } else {
                        e->set = w[i + 3];
                        e->has_set = 1;
                    }
                }
            }
            break;
        default: break;
        }
        i += wc;
    }
    if (m->oom) {
        free(m->node);
        memset(m, 0, sizeof *m);
        return 0;
    }
    for (uint32_t k = 0; k < m->cap; k++) {
        nvmtl_sd_node *e = &m->node[k];
        if (!e->used || e->kind != NVMTL_SD_ARRAY) continue;
        const nvmtl_sd_node *len = nvmtl_sd_lookup(m, e->b);
        if (len && len->kind == NVMTL_SD_CONST && len->a != 0) {
            e->b = len->a;
            e->c = 1;
        } else {
            e->b = 0;
            e->c = 0; /* unknown length: conservatively cover the whole band */
        }
    }
    return 1;
}

static inline int nvmtl_sd_excluded(const nvmtl_sd_node *e, int skip_fetch)
{
    return e->has_set && (e->set == 2 || (skip_fetch && e->set == 3));
}

/* Descriptor array count for a variable. Returns 1 and *known = 1 for a
 * scalar (or for a binding decoration with no OpVariable behind it), the
 * decoded product for an OpTypeArray, and *known = 0 for a runtime array,
 * an unknown/zero length, or an absurd product. */
static inline uint32_t nvmtl_sd_var_count(const nvmtl_sd_map *m, const nvmtl_sd_node *v, int *known)
{
    *known = 1;
    if (!v || v->kind != NVMTL_SD_VARIABLE) return 1;
    const nvmtl_sd_node *t = nvmtl_sd_lookup(m, v->a);
    if (t && t->kind == NVMTL_SD_POINTER) t = nvmtl_sd_lookup(m, t->a);
    uint64_t total = 1;
    while (t && t->kind == NVMTL_SD_ARRAY) {
        if (!t->c || !t->b) {
            *known = 0;
            return 0;
        }
        total *= t->b;
        if (total > 0x100000u) {
            *known = 0;
            return 0;
        }
        t = nvmtl_sd_lookup(m, t->a);
    }
    if (t && t->kind == NVMTL_SD_RUNTIME_ARRAY) {
        *known = 0;
        return 0;
    }
    return (uint32_t)total;
}

/* Span [b, end) of one binding, strictly clamped to the band that owns b.
 * count == 0 means "unknown length" and covers the rest of the band. */
static inline int nvmtl_sd_band_span(uint32_t b, uint32_t count, uint32_t *start, uint32_t *end)
{
    uint32_t hi;
    if (b < NVMTL_SD_NBUF) hi = NVMTL_SD_NBUF;
    else if (b < NVMTL_SD_NBUF + NVMTL_SD_NTEX) hi = NVMTL_SD_NBUF + NVMTL_SD_NTEX;
    else if (b < NVMTL_SD_ADDRESS_BINDING) hi = NVMTL_SD_ADDRESS_BINDING;
    else if (b >= NVMTL_SD_STEX_BINDING_NUMBER && b < NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX)
        hi = NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX;
    else return 0;
    uint64_t e = (uint64_t)b + (count ? count : (uint64_t)hi - b);
    if (e > hi) e = hi;
    *start = b;
    *end = (uint32_t)e;
    return 1;
}

static inline void nvmtl_sd_set_bit(uint64_t out[4], uint32_t bit)
{
    out[bit >> 6] |= 1ull << (bit & 63);
}

/* Highest storage-texture slot (end - 480) any non-set-2 variable reaches. */
static inline uint32_t nvmtl_spirv_stex_hi_impl(const void *p, size_t n)
{
    nvmtl_sd_map m;
    if (!nvmtl_sd_parse(p, n, &m)) return 0;
    uint32_t hi = 0;
    for (uint32_t k = 0; k < m.cap; k++) {
        const nvmtl_sd_node *e = &m.node[k];
        if (!e->used || !e->has_binding) continue;
        if (e->has_set && e->set == 2) continue;
        const uint32_t b = e->binding;
        if (b < NVMTL_SD_STEX_BINDING_NUMBER || b >= NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX) continue;
        int known = 1;
        const uint32_t count = nvmtl_sd_var_count(&m, e, &known);
        uint32_t s = 0, end = 0;
        if (!nvmtl_sd_band_span(b, known ? count : 0, &s, &end)) continue;
        if (end - NVMTL_SD_STEX_BINDING_NUMBER > hi) hi = end - NVMTL_SD_STEX_BINDING_NUMBER;
    }
    free(m.node);
    return hi;
}

/* Bind mask for buffers, sampled textures, samplers and the address table.
 * Descriptor arrays set every spanned bit; storage textures (480..607) are
 * tracked by nvmtl_spirv_stex_hi_impl and contribute nothing here. Returns 0
 * for a malformed module or a binding outside every band (the old behaviour). */
static inline int nvmtl_spirv_bmask_x_impl(const void *p, size_t n, uint64_t out[4], int skip_fetch)
{
    memset(out, 0, 4 * sizeof *out);
    nvmtl_sd_map m;
    if (!nvmtl_sd_parse(p, n, &m)) return 0;
    if (m.truncated || m.oom) {
        free(m.node);
        return 0;
    }
    int ok = 1;
    for (uint32_t k = 0; k < m.cap; k++) {
        const nvmtl_sd_node *e = &m.node[k];
        if (!e->used || !e->has_binding) continue;
        if (nvmtl_sd_excluded(e, skip_fetch)) continue;
        const uint32_t b = e->binding;
        if (b == NVMTL_SD_ADDRESS_BINDING_NUMBER) {
            nvmtl_sd_set_bit(out, NVMTL_SD_ADDRESS_BINDING);
            continue;
        }
        if (b >= NVMTL_SD_STEX_BINDING_NUMBER && b < NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX) continue;
        int known = 1;
        const uint32_t count = nvmtl_sd_var_count(&m, e, &known);
        uint32_t start = 0, end = 0;
        if (!nvmtl_sd_band_span(b, known ? count : 0, &start, &end)) {
            ok = 0;
            break;
        }
        for (uint32_t i = start; i < end; i++) nvmtl_sd_set_bit(out, i);
    }
    free(m.node);
    return ok;
}

/* True when a variable's type is OpTypePointer -> [OpTypeArray |
 * OpTypeRuntimeArray]* -> OpTypeImage with Dim == Buffer (5). *count is the
 * decoded array length, or 0 for an unknown/runtime length. */
static inline int nvmtl_sd_texel_buffer_count(const nvmtl_sd_map *m, const nvmtl_sd_node *v, uint32_t *count)
{
    *count = 1;
    if (!v || v->kind != NVMTL_SD_VARIABLE) return 0;
    const nvmtl_sd_node *t = nvmtl_sd_lookup(m, v->a);
    if (!t || t->kind != NVMTL_SD_POINTER) return 0;
    t = nvmtl_sd_lookup(m, t->a);
    uint64_t total = 1;
    int known = 1;
    while (t && (t->kind == NVMTL_SD_ARRAY || t->kind == NVMTL_SD_RUNTIME_ARRAY)) {
        if (t->kind == NVMTL_SD_RUNTIME_ARRAY || !t->c || !t->b) known = 0;
        else total *= t->b;
        if (total > 0x100000u) known = 0;
        t = nvmtl_sd_lookup(m, t->a);
    }
    if (!t || t->kind != NVMTL_SD_IMAGE || t->a != 5) return 0; /* Dim = Buffer */
    *count = known ? (uint32_t)total : 0;
    return 1;
}

/* Texel-buffer mask: out[0..1] for sampled textures (binding 32..159),
 * out[2..3] for storage textures (binding 480..607). */
static inline void nvmtl_spirv_texel_mask_impl(const void *p, size_t n, uint64_t out[4])
{
    memset(out, 0, 4 * sizeof *out);
    nvmtl_sd_map m;
    if (!nvmtl_sd_parse(p, n, &m)) return;
    for (uint32_t k = 0; k < m.cap; k++) {
        const nvmtl_sd_node *e = &m.node[k];
        if (!e->used || !e->has_binding) continue;
        if (e->has_set && e->set == 2) continue;
        uint32_t count = 0;
        if (!nvmtl_sd_texel_buffer_count(&m, e, &count)) continue;
        const uint32_t b = e->binding;
        uint32_t start = 0, end = 0;
        if (!nvmtl_sd_band_span(b, count, &start, &end)) continue;
        if (b >= NVMTL_SD_NBUF && b < NVMTL_SD_NBUF + NVMTL_SD_NTEX) {
            for (uint32_t i = start; i < end; i++) nvmtl_sd_set_bit(out, i - NVMTL_SD_NBUF);
        } else if (b >= NVMTL_SD_STEX_BINDING_NUMBER && b < NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX) {
            for (uint32_t i = start; i < end; i++) nvmtl_sd_set_bit(out, 128 + (i - NVMTL_SD_STEX_BINDING_NUMBER));
        }
    }
    free(m.node);
}

/* --- dirty-slot bitmap helpers (nvmtl_bindtable::chg / copy mask) ---
 * NVMTL_NBIND is 321, so four words were two short: setTexture:atIndex:
 * 63..127 maps to binding 256..320 and wrote past chg[set][3], over the next
 * set's word 0 and then over texgen. All word arithmetic lives here so the
 * ASan regression test exercises the exact expressions production uses. */

static inline void nvmtl_sd_bind_chg_set(uint64_t chg[NVMTL_SD_BIND_WORDS], uint32_t binding)
{
    chg[binding >> 6] |= 1ull << (binding & 63);
}

/* True when every changed binding is a buffer slot (0..31): the only case
 * where a live descriptor set can be reused with a new dynamic table offset. */
static inline int nvmtl_sd_bind_only_buffers(const uint64_t chg[NVMTL_SD_BIND_WORDS])
{
    if (chg[0] >> 32) return 0;
    for (uint32_t k = 1; k < NVMTL_SD_BIND_WORDS; k++)
        if (chg[k]) return 0;
    return 1;
}

/* Copy mask for the dirty-only path: the last set's pre-storage mask, the
 * storage-texture slots it was written with (0..127), minus every changed
 * slot. Never truncated at bit 256 anymore. */
static inline void nvmtl_sd_bind_copym(uint64_t cm[NVMTL_SD_BIND_WORDS], const uint64_t lastw[4],
                                       uint32_t last_hi, const uint64_t chg[NVMTL_SD_BIND_WORDS])
{
    memset(cm, 0, NVMTL_SD_BIND_WORDS * sizeof *cm);
    for (uint32_t k = 0; k < 4; k++) cm[k] = lastw[k];
    for (uint32_t j = 0; j < NVMTL_SD_NSTEX; j++) {
        const uint32_t i = NVMTL_SD_STEX_BASE + j;
        if (j < last_hi) cm[i >> 6] |= 1ull << (i & 63);
        else cm[i >> 6] &= ~(1ull << (i & 63));
    }
    for (uint32_t k = 0; k < NVMTL_SD_BIND_WORDS; k++) cm[k] &= ~chg[k];
}

#endif /* NVMTL_SPIRV_DESC_H */
