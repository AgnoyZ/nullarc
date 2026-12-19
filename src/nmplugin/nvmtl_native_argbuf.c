/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_argbuf.c - Standalone Native Metal Argument Buffers (Tier 1/2)
 * layout engine, GFX11 RDNA 3 SRD encoder, and residency validator.
 *
 * Pure C11, strictly offline. No Vulkan, no RADV, no Mesa runtime, no ObjC,
 * no IOKit calls.
 */
#include "nvmtl_native_argbuf.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal Types ------------------------------------------------------ */

struct nvmtl_argbuf_layout {
    nvmtl_argbuf_tier_t          tier;
    uint32_t                     encoded_length;
    uint32_t                     alignment;
    uint32_t                     n_fields;
    uint32_t                     total_slots;
    uint32_t                     n_buffers;
    uint32_t                     n_textures;
    uint32_t                     n_samplers;
    uint32_t                     n_icbs;
    nvmtl_argbuf_field_layout_t *fields; /* sorted by base `index` ascending */
};

typedef struct {
    uint64_t bo_handle; /* 0 if slot does not reference a BO (sampler/inline/pipeline) */
    uint64_t heap_id;   /* optional MTLHeap id */
} argbuf_slot_ref_t;

struct nvmtl_argbuf_encoder {
    const nvmtl_argbuf_layout_t *layout;
    uint8_t                     *base_ptr;     /* dst_ptr + offset */
    uint64_t                     base_gpu_va;  /* gpu_va + offset */
    size_t                       slice_size;   /* layout->encoded_length */
    nvmtl_argbuf_telemetry_t    *tel;          /* optional borrowed telemetry */
    uint64_t                    *init_bitmap;  /* ceil(total_slots / 64) words */
    uint32_t                     bitmap_words;
    argbuf_slot_ref_t           *slot_refs;    /* total_slots entries */
};

/* ---- Helpers ------------------------------------------------------------- */

static int is_pow2_u32(uint32_t x)
{
    return x != 0u && (x & (x - 1u)) == 0u;
}

static int align_up_u32(uint32_t val, uint32_t align, uint32_t *out)
{
    if (!out || !is_pow2_u32(align)) return 0;
    const uint32_t mask = align - 1u;
    if (val > UINT32_MAX - mask) return 0;
    *out = (val + mask) & ~mask;
    return 1;
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; ++i)
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

int nvmtl_argbuf_va_is_canonical_48(uint64_t va)
{
    if (va == 0ull) return 0;
    if (va < NVMTL_ARGBUF_VA_LOW_LIMIT) return 1;
    if (va >= NVMTL_ARGBUF_VA_HIGH_BASE) {
        /* Reject 0xFFFF8000_00000000 exact null-offset alias in low 48 bits */
        if ((va & NVMTL_ARGBUF_VA_MASK) == 0ull) return 0;
        return 1;
    }
    return 0;
}

static int va_range_valid(uint64_t va, uint64_t len)
{
    if (!nvmtl_argbuf_va_is_canonical_48(va)) return 0;
    if (len == 0ull) return 0;
    if (va > UINT64_MAX - (len - 1ull)) return 0;
    const uint64_t end = va + (len - 1ull);
    if (!nvmtl_argbuf_va_is_canonical_48(end)) return 0;
    /* Must not cross between low canonical half and high canonical half. */
    const int start_low = (va < NVMTL_ARGBUF_VA_LOW_LIMIT);
    const int end_low = (end < NVMTL_ARGBUF_VA_LOW_LIMIT);
    return start_low == end_low;
}

const char *nvmtl_argbuf_status_name(nvmtl_argbuf_status_t status)
{
    switch (status) {
    case NVMTL_ARGBUF_OK:                return "ok";
    case NVMTL_ARGBUF_ERR_ARG:           return "invalid argument";
    case NVMTL_ARGBUF_ERR_OOM:           return "out of memory";
    case NVMTL_ARGBUF_ERR_TIER_LIMIT:    return "tier descriptor limit exceeded";
    case NVMTL_ARGBUF_ERR_OVERFLOW:      return "integer or layout size overflow";
    case NVMTL_ARGBUF_ERR_DUPLICATE_ID:  return "duplicate or overlapping argument index";
    case NVMTL_ARGBUF_ERR_OOB_INDEX:     return "argument index out of bounds";
    case NVMTL_ARGBUF_ERR_TYPE_MISMATCH: return "argument descriptor kind mismatch";
    case NVMTL_ARGBUF_ERR_ALIGNMENT:     return "alignment requirement violated";
    case NVMTL_ARGBUF_ERR_VA_INVALID:    return "invalid or non-canonical 48-bit GPUVA";
    case NVMTL_ARGBUF_ERR_BOUNDS:        return "buffer range out of bounds";
    case NVMTL_ARGBUF_ERR_SRD_INVALID:   return "invalid GFX11 SRD parameters";
    case NVMTL_ARGBUF_ERR_RESIDENCY:     return "referenced BO missing from residency set";
    case NVMTL_ARGBUF_ERR_UNINITIALIZED: return "required argument slot uninitialized";
    }
    return "unknown";
}

void nvmtl_argbuf_telemetry_reset(nvmtl_argbuf_telemetry_t *tel)
{
    if (tel) memset(tel, 0, sizeof(*tel));
}

/* ---- Layout Construction ------------------------------------------------- */

static int field_desc_cmp(const void *a, const void *b)
{
    const nvmtl_argbuf_field_desc_t *fa = (const nvmtl_argbuf_field_desc_t *)a;
    const nvmtl_argbuf_field_desc_t *fb = (const nvmtl_argbuf_field_desc_t *)b;
    if (fa->index < fb->index) return -1;
    if (fa->index > fb->index) return 1;
    return 0;
}

static uint32_t default_inline_align(uint32_t sz)
{
    if (sz >= 16u) return 16u;
    if (sz >= 8u) return 8u;
    if (sz >= 4u) return 4u;
    if (sz >= 2u) return 2u;
    return 1u;
}

static nvmtl_argbuf_status_t resolve_field_geometry(
    nvmtl_argbuf_tier_t tier,
    const nvmtl_argbuf_field_desc_t *f,
    uint32_t *out_elem_size,
    uint32_t *out_elem_stride,
    uint32_t *out_align)
{
    switch (f->kind) {
    case NVMTL_ARGBUF_KIND_BUFFER:
        *out_elem_size = NVMTL_ARGBUF_SLOT_BUFFER_BYTES;
        *out_elem_stride = NVMTL_ARGBUF_SLOT_BUFFER_BYTES;
        *out_align = NVMTL_ARGBUF_SLOT_BUFFER_ALIGN;
        return NVMTL_ARGBUF_OK;

    case NVMTL_ARGBUF_KIND_TEXTURE:
        *out_elem_size = NVMTL_ARGBUF_SLOT_TEXTURE_BYTES;
        *out_elem_stride = NVMTL_ARGBUF_SLOT_TEXTURE_BYTES;
        *out_align = NVMTL_ARGBUF_SLOT_TEXTURE_ALIGN;
        return NVMTL_ARGBUF_OK;

    case NVMTL_ARGBUF_KIND_SAMPLER:
        *out_elem_size = NVMTL_ARGBUF_SLOT_SAMPLER_BYTES;
        *out_elem_stride = NVMTL_ARGBUF_SLOT_SAMPLER_BYTES;
        *out_align = NVMTL_ARGBUF_SLOT_SAMPLER_ALIGN;
        return NVMTL_ARGBUF_OK;

    case NVMTL_ARGBUF_KIND_INLINE_CONSTANT: {
        if (f->inline_size == 0u || f->inline_size > NVMTL_ARGBUF_MAX_INLINE_BYTES)
            return NVMTL_ARGBUF_ERR_ARG;
        const uint32_t al = f->inline_align ? f->inline_align
                                            : default_inline_align(f->inline_size);
        if (!is_pow2_u32(al) || al > NVMTL_ARGBUF_MAX_INLINE_ALIGN)
            return NVMTL_ARGBUF_ERR_ALIGNMENT;
        uint32_t stride = 0u;
        if (!align_up_u32(f->inline_size, al, &stride))
            return NVMTL_ARGBUF_ERR_OVERFLOW;
        *out_elem_size = f->inline_size;
        *out_elem_stride = stride;
        *out_align = al;
        return NVMTL_ARGBUF_OK;
    }

    case NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER:
        *out_elem_size = NVMTL_ARGBUF_SLOT_ICB_BYTES;
        *out_elem_stride = NVMTL_ARGBUF_SLOT_ICB_BYTES;
        *out_align = NVMTL_ARGBUF_SLOT_ICB_ALIGN;
        return NVMTL_ARGBUF_OK;

    case NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE:
    case NVMTL_ARGBUF_KIND_RENDER_PIPELINE:
        if (tier != NVMTL_ARGBUF_TIER_2)
            return NVMTL_ARGBUF_ERR_TIER_LIMIT;
        *out_elem_size = NVMTL_ARGBUF_SLOT_PIPELINE_BYTES;
        *out_elem_stride = NVMTL_ARGBUF_SLOT_PIPELINE_BYTES;
        *out_align = NVMTL_ARGBUF_SLOT_PIPELINE_ALIGN;
        return NVMTL_ARGBUF_OK;

    case NVMTL_ARGBUF_KIND_NONE:
    default:
        return NVMTL_ARGBUF_ERR_ARG;
    }
}

nvmtl_argbuf_status_t nvmtl_argbuf_layout_create(
    const nvmtl_argbuf_layout_config_t *cfg,
    const nvmtl_argbuf_field_desc_t *fields,
    uint32_t n_fields,
    nvmtl_argbuf_telemetry_t *tel,
    nvmtl_argbuf_layout_t **out_layout)
{
    if (out_layout) *out_layout = NULL;
    if (!cfg || !fields || !out_layout || n_fields == 0u || n_fields > NVMTL_ARGBUF_MAX_FIELDS) {
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_ARG;
    }
    if (cfg->tier != NVMTL_ARGBUF_TIER_1 && cfg->tier != NVMTL_ARGBUF_TIER_2) {
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_ARG;
    }

    const uint32_t tier_max_bytes = (cfg->tier == NVMTL_ARGBUF_TIER_1)
                                        ? NVMTL_ARGBUF_TIER1_MAX_BYTES
                                        : NVMTL_ARGBUF_TIER2_HARD_MAX_BYTES;
    const uint32_t default_max_bytes = (cfg->tier == NVMTL_ARGBUF_TIER_1)
                                           ? NVMTL_ARGBUF_TIER1_MAX_BYTES
                                           : NVMTL_ARGBUF_TIER2_DEFAULT_MAX_BYTES;
    const uint32_t tier_max_slots = (cfg->tier == NVMTL_ARGBUF_TIER_1)
                                        ? NVMTL_ARGBUF_TIER1_MAX_SLOTS
                                        : NVMTL_ARGBUF_TIER2_MAX_SLOTS;

    const uint32_t max_bytes = cfg->max_bytes ? cfg->max_bytes : default_max_bytes;
    const uint32_t max_slots = cfg->max_slots ? cfg->max_slots : tier_max_slots;
    if (max_bytes > tier_max_bytes || max_slots > tier_max_slots) {
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_TIER_LIMIT;
    }

    nvmtl_argbuf_field_desc_t *sorted = (nvmtl_argbuf_field_desc_t *)calloc(
        n_fields, sizeof(*sorted));
    if (!sorted) {
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_OOM;
    }
    memcpy(sorted, fields, (size_t)n_fields * sizeof(*sorted));
    qsort(sorted, n_fields, sizeof(*sorted), field_desc_cmp);

    nvmtl_argbuf_field_layout_t *resolved = (nvmtl_argbuf_field_layout_t *)calloc(
        n_fields, sizeof(*resolved));
    if (!resolved) {
        free(sorted);
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_OOM;
    }

    uint64_t total_slots = 0u;
    uint64_t n_buf = 0u, n_tex = 0u, n_samp = 0u, n_icb = 0u;
    uint32_t cursor = 0u;
    uint32_t max_align = NVMTL_ARGBUF_TARGET_ALIGN;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;

    for (uint32_t i = 0u; i < n_fields; ++i) {
        const nvmtl_argbuf_field_desc_t *f = &sorted[i];
        if (f->array_length == 0u) {
            st = NVMTL_ARGBUF_ERR_ARG;
            break;
        }
        /* Reject unknown access flags. */
        if (f->access_flags & ~(NVMTL_ARGBUF_ACCESS_READ | NVMTL_ARGBUF_ACCESS_WRITE)) {
            st = NVMTL_ARGBUF_ERR_ARG;
            break;
        }
        /* Check index + array_length - 1 overflow. */
        if ((uint64_t)f->index + (uint64_t)f->array_length - 1ull > UINT32_MAX) {
            st = NVMTL_ARGBUF_ERR_OVERFLOW;
            break;
        }
        /* Check overlap with previous sorted field. */
        if (i > 0u) {
            const nvmtl_argbuf_field_desc_t *prev = &sorted[i - 1u];
            const uint64_t prev_end = (uint64_t)prev->index + (uint64_t)prev->array_length;
            if ((uint64_t)f->index < prev_end) {
                st = NVMTL_ARGBUF_ERR_DUPLICATE_ID;
                break;
            }
        }

        uint32_t elem_size = 0u, elem_stride = 0u, align = 0u;
        st = resolve_field_geometry(cfg->tier, f, &elem_size, &elem_stride, &align);
        if (st != NVMTL_ARGBUF_OK) break;

        total_slots += (uint64_t)f->array_length;
        if (total_slots > max_slots) {
            st = NVMTL_ARGBUF_ERR_TIER_LIMIT;
            break;
        }

        switch (f->kind) {
        case NVMTL_ARGBUF_KIND_BUFFER:
            n_buf += f->array_length;
            if (cfg->tier == NVMTL_ARGBUF_TIER_1 && n_buf > NVMTL_ARGBUF_TIER1_MAX_BUFFERS)
                st = NVMTL_ARGBUF_ERR_TIER_LIMIT;
            break;
        case NVMTL_ARGBUF_KIND_TEXTURE:
            n_tex += f->array_length;
            if (cfg->tier == NVMTL_ARGBUF_TIER_1 && n_tex > NVMTL_ARGBUF_TIER1_MAX_TEXTURES)
                st = NVMTL_ARGBUF_ERR_TIER_LIMIT;
            break;
        case NVMTL_ARGBUF_KIND_SAMPLER:
            n_samp += f->array_length;
            if (cfg->tier == NVMTL_ARGBUF_TIER_1 && n_samp > NVMTL_ARGBUF_TIER1_MAX_SAMPLERS)
                st = NVMTL_ARGBUF_ERR_TIER_LIMIT;
            break;
        case NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER:
            n_icb += f->array_length;
            if (cfg->tier == NVMTL_ARGBUF_TIER_1 && n_icb > NVMTL_ARGBUF_TIER1_MAX_ICBS)
                st = NVMTL_ARGBUF_ERR_TIER_LIMIT;
            break;
        default:
            break;
        }
        if (st != NVMTL_ARGBUF_OK) break;

        uint32_t aligned_off = 0u;
        if (!align_up_u32(cursor, align, &aligned_off)) {
            st = NVMTL_ARGBUF_ERR_OVERFLOW;
            break;
        }
        if ((uint64_t)elem_stride > (uint64_t)UINT32_MAX / (uint64_t)f->array_length) {
            st = NVMTL_ARGBUF_ERR_OVERFLOW;
            break;
        }
        const uint64_t span = (uint64_t)elem_stride * (uint64_t)f->array_length;
        if ((uint64_t)aligned_off + span > (uint64_t)max_bytes) {
            st = NVMTL_ARGBUF_ERR_OVERFLOW;
            break;
        }

        resolved[i].index = f->index;
        resolved[i].kind = f->kind;
        resolved[i].array_length = f->array_length;
        resolved[i].byte_offset = aligned_off;
        resolved[i].elem_size = elem_size;
        resolved[i].elem_stride = elem_stride;
        resolved[i].alignment = align;
        resolved[i].slot_base = (uint32_t)(total_slots - f->array_length);
        resolved[i].access_flags = f->access_flags ? f->access_flags : NVMTL_ARGBUF_ACCESS_READ;
        resolved[i].required = f->required ? 1u : 0u;

        cursor = (uint32_t)((uint64_t)aligned_off + span);
        if (align > max_align) max_align = align;
    }

    free(sorted);
    if (st != NVMTL_ARGBUF_OK) {
        free(resolved);
        if (tel) tel->layouts_rejected++;
        return st;
    }

    uint32_t total_len = 0u;
    if (!align_up_u32(cursor, max_align, &total_len) || total_len > max_bytes) {
        free(resolved);
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_OVERFLOW;
    }

    nvmtl_argbuf_layout_t *layout = (nvmtl_argbuf_layout_t *)calloc(1u, sizeof(*layout));
    if (!layout) {
        free(resolved);
        if (tel) tel->layouts_rejected++;
        return NVMTL_ARGBUF_ERR_OOM;
    }

    layout->tier = cfg->tier;
    layout->encoded_length = total_len;
    layout->alignment = max_align;
    layout->n_fields = n_fields;
    layout->total_slots = (uint32_t)total_slots;
    layout->n_buffers = (uint32_t)n_buf;
    layout->n_textures = (uint32_t)n_tex;
    layout->n_samplers = (uint32_t)n_samp;
    layout->n_icbs = (uint32_t)n_icb;
    layout->fields = resolved;

    if (tel) {
        tel->layouts_built++;
        if (cfg->tier == NVMTL_ARGBUF_TIER_1) tel->layouts_tier1++;
        else tel->layouts_tier2++;
    }

    *out_layout = layout;
    return NVMTL_ARGBUF_OK;
}

void nvmtl_argbuf_layout_destroy(nvmtl_argbuf_layout_t *layout)
{
    if (!layout) return;
    free(layout->fields);
    free(layout);
}

nvmtl_argbuf_tier_t nvmtl_argbuf_layout_tier(const nvmtl_argbuf_layout_t *layout)
{
    return layout ? layout->tier : NVMTL_ARGBUF_TIER_1;
}

uint32_t nvmtl_argbuf_layout_encoded_length(const nvmtl_argbuf_layout_t *layout)
{
    return layout ? layout->encoded_length : 0u;
}

uint32_t nvmtl_argbuf_layout_alignment(const nvmtl_argbuf_layout_t *layout)
{
    return layout ? layout->alignment : 0u;
}

uint32_t nvmtl_argbuf_layout_field_count(const nvmtl_argbuf_layout_t *layout)
{
    return layout ? layout->n_fields : 0u;
}

uint32_t nvmtl_argbuf_layout_total_slots(const nvmtl_argbuf_layout_t *layout)
{
    return layout ? layout->total_slots : 0u;
}

const nvmtl_argbuf_field_layout_t *nvmtl_argbuf_layout_get_field(
    const nvmtl_argbuf_layout_t *layout,
    uint32_t field_ordinal)
{
    if (!layout || field_ordinal >= layout->n_fields) return NULL;
    return &layout->fields[field_ordinal];
}

const nvmtl_argbuf_field_layout_t *nvmtl_argbuf_layout_find_index(
    const nvmtl_argbuf_layout_t *layout,
    uint32_t arg_index,
    uint32_t *out_elem_idx)
{
    if (!layout || layout->n_fields == 0u) return NULL;

    uint32_t lo = 0u;
    uint32_t hi = layout->n_fields;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const nvmtl_argbuf_field_layout_t *f = &layout->fields[mid];
        const uint64_t end = (uint64_t)f->index + (uint64_t)f->array_length;
        if (arg_index < f->index) {
            hi = mid;
        } else if ((uint64_t)arg_index >= end) {
            lo = mid + 1u;
        } else {
            if (out_elem_idx) *out_elem_idx = arg_index - f->index;
            return f;
        }
    }
    return NULL;
}

/* ---- Encoder Lifecycle --------------------------------------------------- */

nvmtl_argbuf_status_t nvmtl_argbuf_encoder_init(
    const nvmtl_argbuf_layout_t *layout,
    void *dst_ptr,
    size_t dst_size,
    size_t offset,
    uint64_t gpu_va,
    nvmtl_argbuf_telemetry_t *tel,
    nvmtl_argbuf_encoder_t **out_enc)
{
    if (out_enc) *out_enc = NULL;
    if (!layout || !dst_ptr || !out_enc || layout->encoded_length == 0u)
        return NVMTL_ARGBUF_ERR_ARG;

    const uint32_t req_align = layout->alignment > NVMTL_ARGBUF_TARGET_ALIGN
                                   ? layout->alignment
                                   : NVMTL_ARGBUF_TARGET_ALIGN;

    if ((offset & (size_t)(req_align - 1u)) != 0u) {
        if (tel) tel->rejects_unaligned++;
        return NVMTL_ARGBUF_ERR_ALIGNMENT;
    }
    if (((uintptr_t)dst_ptr & (uintptr_t)(req_align - 1u)) != 0u) {
        if (tel) tel->rejects_unaligned++;
        return NVMTL_ARGBUF_ERR_ALIGNMENT;
    }

    if (offset > dst_size || (dst_size - offset) < (size_t)layout->encoded_length) {
        if (tel) tel->rejects_oob++;
        return NVMTL_ARGBUF_ERR_BOUNDS;
    }

    /* Validate GPUVA + offset without overflow and verify canonical 48-bit VA + alignment. */
    if (gpu_va > UINT64_MAX - (uint64_t)offset) {
        if (tel) tel->rejects_va_invalid++;
        return NVMTL_ARGBUF_ERR_VA_INVALID;
    }
    const uint64_t eff_va = gpu_va + (uint64_t)offset;
    if (!va_range_valid(eff_va, (uint64_t)layout->encoded_length)) {
        if (tel) tel->rejects_va_invalid++;
        return NVMTL_ARGBUF_ERR_VA_INVALID;
    }
    if ((eff_va & (uint64_t)(req_align - 1u)) != 0ull) {
        if (tel) tel->rejects_unaligned++;
        return NVMTL_ARGBUF_ERR_ALIGNMENT;
    }

    nvmtl_argbuf_encoder_t *enc = (nvmtl_argbuf_encoder_t *)calloc(1u, sizeof(*enc));
    if (!enc) return NVMTL_ARGBUF_ERR_OOM;

    const uint32_t bitmap_words = (layout->total_slots + 63u) / 64u;
    enc->init_bitmap = (uint64_t *)calloc(bitmap_words ? bitmap_words : 1u, sizeof(uint64_t));
    enc->slot_refs = (argbuf_slot_ref_t *)calloc(layout->total_slots, sizeof(*enc->slot_refs));
    if (!enc->init_bitmap || !enc->slot_refs) {
        free(enc->init_bitmap);
        free(enc->slot_refs);
        free(enc);
        return NVMTL_ARGBUF_ERR_OOM;
    }

    enc->layout = layout;
    enc->base_ptr = (uint8_t *)dst_ptr + offset;
    enc->base_gpu_va = eff_va;
    enc->slice_size = (size_t)layout->encoded_length;
    enc->tel = tel;
    enc->bitmap_words = bitmap_words;

    memset(enc->base_ptr, 0, enc->slice_size);
    *out_enc = enc;
    return NVMTL_ARGBUF_OK;
}

void nvmtl_argbuf_encoder_destroy(nvmtl_argbuf_encoder_t *enc)
{
    if (!enc) return;
    free(enc->init_bitmap);
    free(enc->slot_refs);
    free(enc);
}

nvmtl_argbuf_status_t nvmtl_argbuf_encoder_reset(nvmtl_argbuf_encoder_t *enc)
{
    if (!enc) return NVMTL_ARGBUF_ERR_ARG;
    memset(enc->base_ptr, 0, enc->slice_size);
    memset(enc->init_bitmap, 0, (size_t)enc->bitmap_words * sizeof(uint64_t));
    memset(enc->slot_refs, 0, (size_t)enc->layout->total_slots * sizeof(*enc->slot_refs));
    return NVMTL_ARGBUF_OK;
}

/* ---- Slot Helpers & SRD Builders ----------------------------------------- */

static inline void slot_mark_init(nvmtl_argbuf_encoder_t *enc, uint32_t slot,
                                  uint64_t bo_handle, uint64_t heap_id)
{
    enc->init_bitmap[slot >> 6] |= (1ull << (slot & 63u));
    enc->slot_refs[slot].bo_handle = bo_handle;
    enc->slot_refs[slot].heap_id = heap_id;
}

static inline int slot_is_init(const nvmtl_argbuf_encoder_t *enc, uint32_t slot)
{
    return (enc->init_bitmap[slot >> 6] & (1ull << (slot & 63u))) != 0ull;
}

static nvmtl_argbuf_status_t validate_and_build_buffer(
    const nvmtl_argbuf_buffer_binding_t *b,
    uint8_t out_bytes[NVMTL_ARGBUF_SLOT_BUFFER_BYTES],
    nvmtl_argbuf_telemetry_t *tel)
{
    if (!b || b->bo_handle == 0ull || b->size_bytes == 0ull) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }
    if (b->offset >= b->size_bytes) {
        if (tel) tel->rejects_oob++;
        return NVMTL_ARGBUF_ERR_BOUNDS;
    }
    if (b->gpu_va > UINT64_MAX - b->offset) {
        if (tel) tel->rejects_va_invalid++;
        return NVMTL_ARGBUF_ERR_VA_INVALID;
    }
    const uint64_t eff_va = b->gpu_va + b->offset;
    const uint64_t eff_len = b->size_bytes - b->offset;
    if (!va_range_valid(eff_va, eff_len)) {
        if (tel) tel->rejects_va_invalid++;
        return NVMTL_ARGBUF_ERR_VA_INVALID;
    }
    if ((eff_va & 3ull) != 0ull) {
        if (tel) tel->rejects_unaligned++;
        return NVMTL_ARGBUF_ERR_ALIGNMENT;
    }

    nvmtl_pm4_buf_desc pm4_buf;
    pm4_buf.gpu_va = eff_va;
    pm4_buf.size_bytes = eff_len;
    pm4_buf.stride_bytes = b->stride_bytes ? b->stride_bytes : 4u;

    uint32_t vsharp[4] = { 0u, 0u, 0u, 0u };
    if (nvmtl_pm4_write_gfx11_buf_desc(&pm4_buf, vsharp) != NVMTL_PM4_OK) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }

    if (out_bytes) {
        put_le32(out_bytes + 0u, vsharp[0]);
        put_le32(out_bytes + 4u, vsharp[1]);
        put_le32(out_bytes + 8u, vsharp[2]);
        put_le32(out_bytes + 12u, vsharp[3]);
        put_le64(out_bytes + 16u, eff_va);
        put_le64(out_bytes + 24u, eff_len);
    }
    return NVMTL_ARGBUF_OK;
}

static nvmtl_argbuf_status_t validate_and_build_texture(
    const nvmtl_argbuf_texture_binding_t *t,
    uint8_t out_bytes[NVMTL_ARGBUF_SLOT_TEXTURE_BYTES],
    nvmtl_argbuf_telemetry_t *tel)
{
    if (!t || t->bo_handle == 0ull) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }

    uint32_t tsharp[8] = { 0u };
    nvmtl_pm4_status pst = NVMTL_PM4_ERR_ARG;

    switch (t->subkind) {
    case NVMTL_ARGBUF_TEX_SUBKIND_2D_SRV:
        if (!va_range_valid(t->u.tex2d.gpu_va, t->u.tex2d.size_bytes)) {
            if (tel) tel->rejects_va_invalid++;
            return NVMTL_ARGBUF_ERR_VA_INVALID;
        }
        pst = nvmtl_pm4_write_gfx11_tex2d_linear(&t->u.tex2d, tsharp);
        break;

    case NVMTL_ARGBUF_TEX_SUBKIND_2D_ARRAY_SRV:
        if (!va_range_valid(t->u.tex2d_array.gpu_va, t->u.tex2d_array.size_bytes)) {
            if (tel) tel->rejects_va_invalid++;
            return NVMTL_ARGBUF_ERR_VA_INVALID;
        }
        pst = nvmtl_pm4_write_gfx11_tex2d_array_linear(&t->u.tex2d_array, tsharp);
        break;

    case NVMTL_ARGBUF_TEX_SUBKIND_UAV:
        if (!va_range_valid(t->u.uav.gpu_va, t->u.uav.size_bytes)) {
            if (tel) tel->rejects_va_invalid++;
            return NVMTL_ARGBUF_ERR_VA_INVALID;
        }
        pst = nvmtl_pm4_write_gfx11_uav_tex_srd(&t->u.uav, tsharp, NULL);
        break;

    default:
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }

    if (pst != NVMTL_PM4_OK) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }

    if (out_bytes) {
        for (unsigned i = 0u; i < 8u; ++i)
            put_le32(out_bytes + 4u * i, tsharp[i]);
    }
    return NVMTL_ARGBUF_OK;
}

static nvmtl_argbuf_status_t validate_and_build_sampler(
    const nvmtl_gfx11_sampler_desc *s,
    uint8_t out_bytes[NVMTL_ARGBUF_SLOT_SAMPLER_BYTES],
    nvmtl_argbuf_telemetry_t *tel)
{
    if (!s) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }
    uint32_t ssharp[4] = { 0u };
    if (nvmtl_pm4_write_gfx11_sampler(s, ssharp) != NVMTL_PM4_OK) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }
    if (out_bytes) {
        for (unsigned i = 0u; i < 4u; ++i)
            put_le32(out_bytes + 4u * i, ssharp[i]);
    }
    return NVMTL_ARGBUF_OK;
}

static nvmtl_argbuf_status_t validate_and_build_icb(
    const nvmtl_argbuf_icb_binding_t *icb,
    uint8_t out_bytes[NVMTL_ARGBUF_SLOT_ICB_BYTES],
    nvmtl_argbuf_telemetry_t *tel)
{
    if (!icb || icb->bo_handle == 0ull || icb->icb_handle == 0u || icb->max_commands == 0u) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }
    if (!nvmtl_argbuf_va_is_canonical_48(icb->gpu_va)) {
        if (tel) tel->rejects_va_invalid++;
        return NVMTL_ARGBUF_ERR_VA_INVALID;
    }
    if ((icb->gpu_va & (NVMTL_ARGBUF_SLOT_ICB_ALIGN - 1ull)) != 0ull) {
        if (tel) tel->rejects_unaligned++;
        return NVMTL_ARGBUF_ERR_ALIGNMENT;
    }
    if (out_bytes) {
        put_le64(out_bytes + 0u, icb->gpu_va);
        put_le32(out_bytes + 8u, icb->icb_handle);
        put_le32(out_bytes + 12u, icb->max_commands);
    }
    return NVMTL_ARGBUF_OK;
}

static nvmtl_argbuf_status_t validate_and_build_pipeline(
    nvmtl_argbuf_field_kind_t kind,
    const nvmtl_argbuf_pipeline_binding_t *p,
    uint8_t out_bytes[NVMTL_ARGBUF_SLOT_PIPELINE_BYTES],
    nvmtl_argbuf_telemetry_t *tel)
{
    if (!p || p->gpu_resource_id == 0ull) {
        if (tel) tel->rejects_srd_invalid++;
        return NVMTL_ARGBUF_ERR_SRD_INVALID;
    }
    if (kind != NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE &&
        kind != NVMTL_ARGBUF_KIND_RENDER_PIPELINE) {
        if (tel) tel->rejects_type_mismatch++;
        return NVMTL_ARGBUF_ERR_TYPE_MISMATCH;
    }
    if (out_bytes) {
        put_le64(out_bytes + 0u, p->gpu_resource_id);
        put_le32(out_bytes + 8u, (uint32_t)kind);
        put_le32(out_bytes + 12u, p->flags);
    }
    return NVMTL_ARGBUF_OK;
}

static const nvmtl_argbuf_field_layout_t *lookup_field_checked(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    nvmtl_argbuf_field_kind_t expected_kind,
    uint32_t *out_elem_idx,
    nvmtl_argbuf_status_t *out_status)
{
    uint32_t elem_idx = 0u;
    const nvmtl_argbuf_field_layout_t *f = nvmtl_argbuf_layout_find_index(
        enc->layout, arg_index, &elem_idx);
    if (!f) {
        if (enc->tel) enc->tel->rejects_oob++;
        *out_status = NVMTL_ARGBUF_ERR_OOB_INDEX;
        return NULL;
    }
    if (f->kind != expected_kind) {
        if (enc->tel) enc->tel->rejects_type_mismatch++;
        *out_status = NVMTL_ARGBUF_ERR_TYPE_MISMATCH;
        return NULL;
    }
    *out_elem_idx = elem_idx;
    *out_status = NVMTL_ARGBUF_OK;
    return f;
}

/* ---- Single-Slot Encoders ------------------------------------------------ */

nvmtl_argbuf_status_t nvmtl_argbuf_set_buffer(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_buffer_binding_t *binding)
{
    if (!enc || !binding) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, NVMTL_ARGBUF_KIND_BUFFER, &elem_idx, &st);
    if (!f) return st;

    uint8_t encoded[NVMTL_ARGBUF_SLOT_BUFFER_BYTES];
    st = validate_and_build_buffer(binding, encoded, enc->tel);
    if (st != NVMTL_ARGBUF_OK) return st;

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, encoded, sizeof(encoded));
    slot_mark_init(enc, f->slot_base + elem_idx, binding->bo_handle, binding->heap_id);
    if (enc->tel) enc->tel->srds_buffer_encoded++;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_set_texture(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_texture_binding_t *binding)
{
    if (!enc || !binding) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, NVMTL_ARGBUF_KIND_TEXTURE, &elem_idx, &st);
    if (!f) return st;

    uint8_t encoded[NVMTL_ARGBUF_SLOT_TEXTURE_BYTES];
    st = validate_and_build_texture(binding, encoded, enc->tel);
    if (st != NVMTL_ARGBUF_OK) return st;

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, encoded, sizeof(encoded));
    slot_mark_init(enc, f->slot_base + elem_idx, binding->bo_handle, binding->heap_id);
    if (enc->tel) enc->tel->srds_texture_encoded++;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_set_sampler(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_gfx11_sampler_desc *sampler)
{
    if (!enc || !sampler) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, NVMTL_ARGBUF_KIND_SAMPLER, &elem_idx, &st);
    if (!f) return st;

    uint8_t encoded[NVMTL_ARGBUF_SLOT_SAMPLER_BYTES];
    st = validate_and_build_sampler(sampler, encoded, enc->tel);
    if (st != NVMTL_ARGBUF_OK) return st;

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, encoded, sizeof(encoded));
    slot_mark_init(enc, f->slot_base + elem_idx, 0ull, 0ull);
    if (enc->tel) enc->tel->srds_sampler_encoded++;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_set_inline_constant(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const void *data,
    uint32_t size_bytes)
{
    if (!enc || !data || size_bytes == 0u) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, NVMTL_ARGBUF_KIND_INLINE_CONSTANT, &elem_idx, &st);
    if (!f) return st;

    if (size_bytes != f->elem_size) {
        if (enc->tel) enc->tel->rejects_oob++;
        return NVMTL_ARGBUF_ERR_BOUNDS;
    }

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, data, (size_t)size_bytes);
    if (f->elem_stride > f->elem_size) {
        memset(enc->base_ptr + dst_off + f->elem_size, 0,
               (size_t)(f->elem_stride - f->elem_size));
    }
    slot_mark_init(enc, f->slot_base + elem_idx, 0ull, 0ull);
    if (enc->tel) enc->tel->srds_inline_encoded++;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_set_icb(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_icb_binding_t *icb)
{
    if (!enc || !icb) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER, &elem_idx, &st);
    if (!f) return st;

    uint8_t encoded[NVMTL_ARGBUF_SLOT_ICB_BYTES];
    st = validate_and_build_icb(icb, encoded, enc->tel);
    if (st != NVMTL_ARGBUF_OK) return st;

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, encoded, sizeof(encoded));
    slot_mark_init(enc, f->slot_base + elem_idx, icb->bo_handle, icb->heap_id);
    if (enc->tel) enc->tel->srds_icb_encoded++;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_set_pipeline(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    nvmtl_argbuf_field_kind_t pipeline_kind,
    const nvmtl_argbuf_pipeline_binding_t *pipeline)
{
    if (!enc || !pipeline) return NVMTL_ARGBUF_ERR_ARG;
    if (pipeline_kind != NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE &&
        pipeline_kind != NVMTL_ARGBUF_KIND_RENDER_PIPELINE) {
        if (enc->tel) enc->tel->rejects_type_mismatch++;
        return NVMTL_ARGBUF_ERR_TYPE_MISMATCH;
    }

    uint32_t elem_idx = 0u;
    nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
    const nvmtl_argbuf_field_layout_t *f = lookup_field_checked(
        enc, arg_index, pipeline_kind, &elem_idx, &st);
    if (!f) return st;

    uint8_t encoded[NVMTL_ARGBUF_SLOT_PIPELINE_BYTES];
    st = validate_and_build_pipeline(pipeline_kind, pipeline, encoded, enc->tel);
    if (st != NVMTL_ARGBUF_OK) return st;

    const size_t dst_off = (size_t)f->byte_offset + (size_t)elem_idx * (size_t)f->elem_stride;
    memcpy(enc->base_ptr + dst_off, encoded, sizeof(encoded));
    slot_mark_init(enc, f->slot_base + elem_idx, 0ull, 0ull);
    if (enc->tel) enc->tel->srds_pipeline_encoded++;
    return NVMTL_ARGBUF_OK;
}

/* ---- Atomic Array Range Encoder ------------------------------------------ */

nvmtl_argbuf_status_t nvmtl_argbuf_set_array_range(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t start_index,
    uint32_t count,
    const nvmtl_argbuf_array_elem_t *elems)
{
    if (!enc || !elems || count == 0u) return NVMTL_ARGBUF_ERR_ARG;

    uint32_t start_elem = 0u;
    const nvmtl_argbuf_field_layout_t *f = nvmtl_argbuf_layout_find_index(
        enc->layout, start_index, &start_elem);
    if (!f) {
        if (enc->tel) enc->tel->rejects_oob++;
        return NVMTL_ARGBUF_ERR_OOB_INDEX;
    }
    if ((uint64_t)start_elem + (uint64_t)count > (uint64_t)f->array_length) {
        if (enc->tel) enc->tel->rejects_oob++;
        return NVMTL_ARGBUF_ERR_OOB_INDEX;
    }

    /* Pass 1: fail-closed validation of every element before writing any byte. */
    for (uint32_t i = 0u; i < count; ++i) {
        const nvmtl_argbuf_array_elem_t *e = &elems[i];
        if (e->kind != f->kind) {
            if (enc->tel) enc->tel->rejects_type_mismatch++;
            return NVMTL_ARGBUF_ERR_TYPE_MISMATCH;
        }
        nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
        switch (f->kind) {
        case NVMTL_ARGBUF_KIND_BUFFER:
            st = validate_and_build_buffer(&e->u.buffer, NULL, enc->tel);
            break;
        case NVMTL_ARGBUF_KIND_TEXTURE:
            st = validate_and_build_texture(&e->u.texture, NULL, enc->tel);
            break;
        case NVMTL_ARGBUF_KIND_SAMPLER:
            st = validate_and_build_sampler(&e->u.sampler, NULL, enc->tel);
            break;
        case NVMTL_ARGBUF_KIND_INLINE_CONSTANT:
            if (!e->u.inline_const.data || e->u.inline_const.size_bytes != f->elem_size) {
                if (enc->tel) enc->tel->rejects_oob++;
                st = NVMTL_ARGBUF_ERR_BOUNDS;
            }
            break;
        case NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER:
            st = validate_and_build_icb(&e->u.icb, NULL, enc->tel);
            break;
        case NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE:
        case NVMTL_ARGBUF_KIND_RENDER_PIPELINE:
            st = validate_and_build_pipeline(f->kind, &e->u.pipeline, NULL, enc->tel);
            break;
        default:
            st = NVMTL_ARGBUF_ERR_ARG;
            break;
        }
        if (st != NVMTL_ARGBUF_OK) return st;
    }

    /* Pass 2: commit all validated elements. */
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t idx = start_index + i;
        const nvmtl_argbuf_array_elem_t *e = &elems[i];
        nvmtl_argbuf_status_t st = NVMTL_ARGBUF_OK;
        switch (f->kind) {
        case NVMTL_ARGBUF_KIND_BUFFER:
            st = nvmtl_argbuf_set_buffer(enc, idx, &e->u.buffer);
            break;
        case NVMTL_ARGBUF_KIND_TEXTURE:
            st = nvmtl_argbuf_set_texture(enc, idx, &e->u.texture);
            break;
        case NVMTL_ARGBUF_KIND_SAMPLER:
            st = nvmtl_argbuf_set_sampler(enc, idx, &e->u.sampler);
            break;
        case NVMTL_ARGBUF_KIND_INLINE_CONSTANT:
            st = nvmtl_argbuf_set_inline_constant(
                enc, idx, e->u.inline_const.data, e->u.inline_const.size_bytes);
            break;
        case NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER:
            st = nvmtl_argbuf_set_icb(enc, idx, &e->u.icb);
            break;
        case NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE:
        case NVMTL_ARGBUF_KIND_RENDER_PIPELINE:
            st = nvmtl_argbuf_set_pipeline(enc, idx, f->kind, &e->u.pipeline);
            break;
        default:
            st = NVMTL_ARGBUF_ERR_ARG;
            break;
        }
        if (st != NVMTL_ARGBUF_OK) return st;
    }

    return NVMTL_ARGBUF_OK;
}

/* ---- Residency & Completeness Validation --------------------------------- */

int nvmtl_argbuf_is_slot_initialized(const nvmtl_argbuf_encoder_t *enc,
                                     uint32_t arg_index)
{
    if (!enc) return 0;
    uint32_t elem_idx = 0u;
    const nvmtl_argbuf_field_layout_t *f = nvmtl_argbuf_layout_find_index(
        enc->layout, arg_index, &elem_idx);
    if (!f) return 0;
    return slot_is_init(enc, f->slot_base + elem_idx);
}

static int u64_cmp(const void *a, const void *b)
{
    const uint64_t va = *(const uint64_t *)a;
    const uint64_t vb = *(const uint64_t *)b;
    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

static int u64_in_list(uint64_t needle, const uint64_t *arr, uint32_t n)
{
    if (!arr || n == 0u) return 0;
    for (uint32_t i = 0u; i < n; ++i) {
        if (arr[i] == needle) return 1;
    }
    return 0;
}

nvmtl_argbuf_status_t nvmtl_argbuf_get_referenced_bos(
    const nvmtl_argbuf_encoder_t *enc,
    uint64_t *out_handles,
    uint32_t cap,
    uint32_t *out_count)
{
    if (!enc || !out_count) return NVMTL_ARGBUF_ERR_ARG;
    *out_count = 0u;

    const uint32_t total = enc->layout->total_slots;
    uint64_t *tmp = (uint64_t *)malloc((size_t)total * sizeof(uint64_t));
    if (!tmp) return NVMTL_ARGBUF_ERR_OOM;

    uint32_t n_raw = 0u;
    for (uint32_t s = 0u; s < total; ++s) {
        if (slot_is_init(enc, s) && enc->slot_refs[s].bo_handle != 0ull) {
            tmp[n_raw++] = enc->slot_refs[s].bo_handle;
        }
    }

    if (n_raw == 0u) {
        free(tmp);
        return NVMTL_ARGBUF_OK;
    }

    qsort(tmp, n_raw, sizeof(uint64_t), u64_cmp);

    uint32_t unique = 0u;
    for (uint32_t i = 0u; i < n_raw; ++i) {
        if (i == 0u || tmp[i] != tmp[i - 1u]) {
            if (out_handles && unique < cap) out_handles[unique] = tmp[i];
            unique++;
        }
    }

    free(tmp);
    *out_count = unique;
    return NVMTL_ARGBUF_OK;
}

nvmtl_argbuf_status_t nvmtl_argbuf_validate_residency(
    const nvmtl_argbuf_encoder_t *enc,
    const nvmtl_argbuf_residency_set_t *residency,
    nvmtl_argbuf_residency_report_t *out_report)
{
    if (!enc || !residency) return NVMTL_ARGBUF_ERR_ARG;

    nvmtl_argbuf_residency_report_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.total_slots = enc->layout->total_slots;

    /* 1. Check initialized / required slots. */
    for (uint32_t fi = 0u; fi < enc->layout->n_fields; ++fi) {
        const nvmtl_argbuf_field_layout_t *f = &enc->layout->fields[fi];
        const int must_init = (f->required != 0u) ||
                              (residency->require_all_slots_initialized != 0u);
        for (uint32_t e = 0u; e < f->array_length; ++e) {
            const uint32_t slot = f->slot_base + e;
            if (slot_is_init(enc, slot)) {
                rep.initialized_slots++;
            } else if (must_init) {
                if (rep.missing_required_slots == 0u)
                    rep.first_uninit_index = f->index + e;
                rep.missing_required_slots++;
            }
        }
    }

    /* 2. Check BO / Heap residency for all initialized slots carrying a BO handle. */
    const uint32_t total = enc->layout->total_slots;
    uint64_t *seen_bos = (uint64_t *)malloc((size_t)total * sizeof(uint64_t));
    uint64_t *missing_bos = (uint64_t *)malloc((size_t)total * sizeof(uint64_t));
    if (!seen_bos || !missing_bos) {
        free(seen_bos);
        free(missing_bos);
        return NVMTL_ARGBUF_ERR_OOM;
    }

    uint32_t n_seen = 0u;
    uint32_t n_missing = 0u;

    for (uint32_t s = 0u; s < total; ++s) {
        if (!slot_is_init(enc, s)) continue;
        const uint64_t bo = enc->slot_refs[s].bo_handle;
        const uint64_t heap = enc->slot_refs[s].heap_id;
        if (bo == 0ull) continue;

        seen_bos[n_seen++] = bo;

        const int bo_ok = u64_in_list(bo, residency->resident_bo_handles,
                                      residency->n_resident_bos);
        const int heap_ok = (heap != 0ull) &&
                            u64_in_list(heap, residency->resident_heap_ids,
                                        residency->n_resident_heaps);
        if (!bo_ok && !heap_ok) {
            if (n_missing == 0u) rep.first_missing_bo_handle = bo;
            missing_bos[n_missing++] = bo;
        }
    }

    /* Count unique referenced and missing BOs. */
    if (n_seen > 0u) {
        qsort(seen_bos, n_seen, sizeof(uint64_t), u64_cmp);
        uint32_t u = 1u;
        for (uint32_t i = 1u; i < n_seen; ++i) {
            if (seen_bos[i] != seen_bos[i - 1u]) u++;
        }
        rep.referenced_bos = u;
    }
    if (n_missing > 0u) {
        qsort(missing_bos, n_missing, sizeof(uint64_t), u64_cmp);
        uint32_t u = 1u;
        for (uint32_t i = 1u; i < n_missing; ++i) {
            if (missing_bos[i] != missing_bos[i - 1u]) u++;
        }
        rep.missing_bos = u;
    }

    free(seen_bos);
    free(missing_bos);

    if (out_report) *out_report = rep;

    if (rep.missing_required_slots > 0u) {
        if (enc->tel) enc->tel->rejects_residency_uninit++;
        return NVMTL_ARGBUF_ERR_UNINITIALIZED;
    }
    if (rep.missing_bos > 0u) {
        if (enc->tel) enc->tel->rejects_residency_missing_bo++;
        return NVMTL_ARGBUF_ERR_RESIDENCY;
    }

    return NVMTL_ARGBUF_OK;
}
