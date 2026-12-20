/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_argbuf.h - Standalone Native Metal Argument Buffers (Bindless
 * Tier 1 and Tier 2) descriptor layout planner, GFX11 RDNA 3 SRD encoder,
 * initialized-slot tracker, and BO residency validator (Item 188 / P8-3).
 *
 * Pure C11. ZERO Vulkan, ZERO RADV, ZERO Mesa runtime, ZERO Objective-C,
 * ZERO IOKit calls. All operations are strictly offline / CPU-mapped buffer
 * encoding with fail-closed validation.
 *
 * GFX11 RDNA 3 SRD conventions (cross-checked against nvmtl_pm4_compute.h and
 * nvmtl_pm4_gfx11_tex.h):
 *   - BUFFER (V#):   16 B (4 DW), 16 B aligned, SQ_BUF_RSRC_WORD0..3,
 *                    word3 = 0x1003DFAC (DST_SEL XYZW + FORMAT_32_UINT + OOB=1)
 *                    followed by optional 16 B sideband (64-bit canonical GPUVA
 *                    + 64-bit byte length) when inline pointer metadata is kept
 *                    in the slot -> total 32 B, 16 B aligned (or compact 16 B
 *                    pure V#; here each BUFFER slot stores the 4-DW GFX11 V#
 *                    at +0..+15 AND 64-bit GPUVA + 64-bit length at +16..+31 so
 *                    shaders can use either typed/raw V# buffer instructions or
 *                    64-bit BDA loads without re-encoding).
 *   - TEXTURE (T#):  32 B (8 DW), 32 B aligned, SQ_IMG_RSRC_WORD0..7
 *                    (2D linear SRV, 2D-array linear SRV, or writable 2D/2D-array
 *                    UAV; validated via nvmtl_pm4_gfx11_tex.h builders).
 *   - SAMPLER (S#):  16 B (4 DW), 16 B aligned, SQ_IMG_SAMP_WORD0..3
 *                    (validated via nvmtl_pm4_write_gfx11_sampler).
 *   - INLINE_CONSTANT: caller-specified byte size (1..65536) and power-of-two
 *                    alignment (1..64), packed deterministically.
 *   - INDIRECT_COMMAND_BUFFER: 16 B, 16 B aligned: { u64 gpu_va, u32 handle,
 *                    u32 max_commands }.
 *   - COMPUTE_PIPELINE / RENDER_PIPELINE (Tier 2 GPU resource ID):
 *                    16 B, 16 B aligned: { u64 gpu_resource_id, u32 kind_tag,
 *                    u32 reserved }.
 *
 * Tier 1 vs Tier 2 limits:
 *   - Tier 1 (Metal MTLArgumentBuffersTier1):
 *       max 31 buffer descriptors, 128 texture descriptors, 16 sampler
 *       descriptors, 4096 total slots, 256 KiB total layout size.
 *       COMPUTE_PIPELINE / RENDER_PIPELINE fields are rejected on Tier 1.
 *   - Tier 2 (Metal MTLArgumentBuffersTier2 / Bindless):
 *       up to 65,536 total descriptor slots per layout, explicit memory cap
 *       (default 4 MiB, hard cap 16 MiB), supports Tier 2 pipeline resource IDs
 *       and arbitrary bindless resource arrays.
 *
 * Residency contract (useResource: / useHeap:):
 *   Every non-inline resource write records the referenced BO handle (and
 *   optional heap ID) into the encoder's residency tracker and sets the
 *   per-slot initialized bit. Before command submission, callers run
 *   nvmtl_argbuf_validate_residency() against the declared resident BO / heap
 *   sets. Missing BOs, uninitialized required slots, or dangling/zero handles
 *   fail closed and are counted in structured telemetry.
 */
#ifndef NVMTL_NATIVE_ARGBUF_H
#define NVMTL_NATIVE_ARGBUF_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Tier & Limit Constants ---------------------------------------------- */

typedef enum {
    NVMTL_ARGBUF_TIER_1 = 1,
    NVMTL_ARGBUF_TIER_2 = 2
} nvmtl_argbuf_tier_t;

/* Tier 1 per-stage descriptor ceilings (Metal Feature Set / Tier 1). */
#define NVMTL_ARGBUF_TIER1_MAX_BUFFERS          31u
#define NVMTL_ARGBUF_TIER1_MAX_TEXTURES         128u
#define NVMTL_ARGBUF_TIER1_MAX_SAMPLERS         16u
#define NVMTL_ARGBUF_TIER1_MAX_ICBS             16u
#define NVMTL_ARGBUF_TIER1_MAX_SLOTS            4096u
#define NVMTL_ARGBUF_TIER1_MAX_BYTES            (256u * 1024u)

/* Tier 2 bindless descriptor ceilings. */
#define NVMTL_ARGBUF_TIER2_MAX_SLOTS            65536u
#define NVMTL_ARGBUF_TIER2_DEFAULT_MAX_BYTES    (4u * 1024u * 1024u)
#define NVMTL_ARGBUF_TIER2_HARD_MAX_BYTES       (16u * 1024u * 1024u)

/* Per-field structural bounds. */
#define NVMTL_ARGBUF_MAX_FIELDS                 4096u
#define NVMTL_ARGBUF_MAX_INLINE_BYTES           65536u
#define NVMTL_ARGBUF_MAX_INLINE_ALIGN           64u
#define NVMTL_ARGBUF_TARGET_ALIGN               16u

/* Encoded slot byte sizes and alignments. */
#define NVMTL_ARGBUF_SLOT_BUFFER_BYTES          32u /* 16 B V# SRD + 8 B GPUVA + 8 B length */
#define NVMTL_ARGBUF_SLOT_BUFFER_ALIGN          16u
#define NVMTL_ARGBUF_SLOT_TEXTURE_BYTES         32u /* 32 B T# SRD (8 DW) */
#define NVMTL_ARGBUF_SLOT_TEXTURE_ALIGN         32u
#define NVMTL_ARGBUF_SLOT_SAMPLER_BYTES         16u /* 16 B S# SRD (4 DW) */
#define NVMTL_ARGBUF_SLOT_SAMPLER_ALIGN         16u
#define NVMTL_ARGBUF_SLOT_ICB_BYTES             16u /* 8 B GPUVA + 4 B handle + 4 B max_cmds */
#define NVMTL_ARGBUF_SLOT_ICB_ALIGN             16u
#define NVMTL_ARGBUF_SLOT_PIPELINE_BYTES        16u /* 8 B resource_id + 4 B kind + 4 B flags */
#define NVMTL_ARGBUF_SLOT_PIPELINE_ALIGN        16u

/* Canonical 48-bit GPUVM VA bounds (matches nvmtl_native_device.h). */
#define NVMTL_ARGBUF_VA_LOW_LIMIT               (1ull << 47)
#define NVMTL_ARGBUF_VA_HIGH_BASE               0xFFFF800000000000ull
#define NVMTL_ARGBUF_VA_MASK                    0x0000FFFFFFFFFFFFull

/* ---- Status Codes -------------------------------------------------------- */

typedef enum {
    NVMTL_ARGBUF_OK                  =  0,
    NVMTL_ARGBUF_ERR_ARG             = -1,
    NVMTL_ARGBUF_ERR_OOM             = -2,
    NVMTL_ARGBUF_ERR_TIER_LIMIT      = -3,
    NVMTL_ARGBUF_ERR_OVERFLOW        = -4,
    NVMTL_ARGBUF_ERR_DUPLICATE_ID    = -5,
    NVMTL_ARGBUF_ERR_OOB_INDEX       = -6,
    NVMTL_ARGBUF_ERR_TYPE_MISMATCH   = -7,
    NVMTL_ARGBUF_ERR_ALIGNMENT       = -8,
    NVMTL_ARGBUF_ERR_VA_INVALID      = -9,
    NVMTL_ARGBUF_ERR_BOUNDS          = -10,
    NVMTL_ARGBUF_ERR_SRD_INVALID     = -11,
    NVMTL_ARGBUF_ERR_RESIDENCY       = -12,
    NVMTL_ARGBUF_ERR_UNINITIALIZED   = -13
} nvmtl_argbuf_status_t;

const char *nvmtl_argbuf_status_name(nvmtl_argbuf_status_t status);

/* ---- Field Schema & Layout Types ----------------------------------------- */

typedef enum {
    NVMTL_ARGBUF_KIND_NONE                    = 0,
    NVMTL_ARGBUF_KIND_BUFFER                  = 1,
    NVMTL_ARGBUF_KIND_TEXTURE                 = 2,
    NVMTL_ARGBUF_KIND_SAMPLER                 = 3,
    NVMTL_ARGBUF_KIND_INLINE_CONSTANT         = 4,
    NVMTL_ARGBUF_KIND_INDIRECT_COMMAND_BUFFER = 5,
    NVMTL_ARGBUF_KIND_COMPUTE_PIPELINE        = 6,
    NVMTL_ARGBUF_KIND_RENDER_PIPELINE         = 7
} nvmtl_argbuf_field_kind_t;

/* Access flags for residency / read-write validation. */
#define NVMTL_ARGBUF_ACCESS_READ                (1u << 0)
#define NVMTL_ARGBUF_ACCESS_WRITE               (1u << 1)

/* Caller-provided field descriptor used when constructing a layout. */
typedef struct {
    uint32_t                  index;         /* Metal [[id(N)]] base index */
    nvmtl_argbuf_field_kind_t kind;
    uint32_t                  array_length;  /* >= 1; occupies indices [index, index + array_length - 1] */
    uint32_t                  inline_size;   /* INLINE_CONSTANT only: 1..65536 bytes */
    uint32_t                  inline_align;  /* INLINE_CONSTANT only: power of two in 1..64 (0 -> natural up to 16) */
    uint32_t                  access_flags;  /* NVMTL_ARGBUF_ACCESS_READ / _WRITE (0 -> READ) */
    uint32_t                  required;      /* 1 -> residency validator requires slot(s) initialized */
} nvmtl_argbuf_field_desc_t;

/* Resolved immutable field record inside a compiled layout (sorted by base index). */
typedef struct {
    uint32_t                  index;
    nvmtl_argbuf_field_kind_t kind;
    uint32_t                  array_length;
    uint32_t                  byte_offset;   /* byte offset of element 0 in argument buffer */
    uint32_t                  elem_size;     /* encoded bytes per array element */
    uint32_t                  elem_stride;   /* aligned byte stride between array elements */
    uint32_t                  alignment;     /* required alignment of element 0 */
    uint32_t                  slot_base;     /* dense logical slot index for bitmap tracking */
    uint32_t                  access_flags;
    uint32_t                  required;
} nvmtl_argbuf_field_layout_t;

typedef struct nvmtl_argbuf_layout nvmtl_argbuf_layout_t;

/* Optional layout builder limits (0 fields use tier defaults). */
typedef struct {
    nvmtl_argbuf_tier_t tier;
    uint32_t            max_bytes; /* 0 -> tier default (256 KiB T1, 4 MiB T2); capped at 16 MiB */
    uint32_t            max_slots; /* 0 -> tier default (4096 T1, 65536 T2) */
} nvmtl_argbuf_layout_config_t;

/* ---- Concrete Resource Payloads ------------------------------------------ */

typedef struct {
    uint64_t bo_handle;      /* non-zero BO identity for residency tracking */
    uint64_t heap_id;        /* optional MTLHeap id (0 if standalone BO) */
    uint64_t gpu_va;         /* canonical 48-bit GPUVA of buffer base */
    uint64_t offset;         /* byte offset within buffer */
    uint64_t size_bytes;     /* total buffer byte length (offset < size_bytes) */
    uint32_t stride_bytes;   /* element stride for GFX11 V# (0 -> 4; must be multiple of 4) */
} nvmtl_argbuf_buffer_binding_t;

typedef enum {
    NVMTL_ARGBUF_TEX_SUBKIND_2D_SRV       = 1,
    NVMTL_ARGBUF_TEX_SUBKIND_2D_ARRAY_SRV = 2,
    NVMTL_ARGBUF_TEX_SUBKIND_UAV          = 3
} nvmtl_argbuf_tex_subkind_t;

typedef struct {
    uint64_t                   bo_handle;    /* non-zero BO identity for residency tracking */
    uint64_t                   heap_id;      /* optional MTLHeap id (0 if standalone BO) */
    nvmtl_argbuf_tex_subkind_t subkind;
    union {
        nvmtl_gfx11_tex2d_linear_desc       tex2d;
        nvmtl_gfx11_tex2d_array_linear_desc tex2d_array;
        nvmtl_gfx11_uav_tex_desc            uav;
    } u;
} nvmtl_argbuf_texture_binding_t;

typedef struct {
    uint64_t bo_handle;      /* non-zero BO identity of ICB backing store */
    uint64_t heap_id;        /* optional MTLHeap id */
    uint64_t gpu_va;         /* canonical 48-bit GPUVA (16-byte aligned) */
    uint32_t icb_handle;     /* non-zero ICB object handle */
    uint32_t max_commands;   /* > 0 */
} nvmtl_argbuf_icb_binding_t;

typedef struct {
    uint64_t gpu_resource_id;/* non-zero Tier 2 pipeline resource ID */
    uint32_t flags;          /* optional pipeline metadata flags */
} nvmtl_argbuf_pipeline_binding_t;

/* Tagged union for bulk array-range encoding. */
typedef struct {
    nvmtl_argbuf_field_kind_t kind;
    union {
        nvmtl_argbuf_buffer_binding_t   buffer;
        nvmtl_argbuf_texture_binding_t  texture;
        nvmtl_gfx11_sampler_desc        sampler;
        nvmtl_argbuf_icb_binding_t      icb;
        nvmtl_argbuf_pipeline_binding_t pipeline;
        struct {
            const void *data;
            uint32_t    size_bytes;
        } inline_const;
    } u;
} nvmtl_argbuf_array_elem_t;

/* ---- Residency & Telemetry Types ----------------------------------------- */

/* Resident resource declaration passed to nvmtl_argbuf_validate_residency(). */
typedef struct {
    const uint64_t *resident_bo_handles;
    uint32_t        n_resident_bos;
    const uint64_t *resident_heap_ids;
    uint32_t        n_resident_heaps;
    uint32_t        require_all_slots_initialized; /* 1 -> reject any uninitialized slot (even optional) */
} nvmtl_argbuf_residency_set_t;

typedef struct {
    uint32_t total_slots;
    uint32_t initialized_slots;
    uint32_t missing_required_slots;
    uint32_t referenced_bos;
    uint32_t missing_bos;
    uint64_t first_missing_bo_handle;
    uint32_t first_uninit_index;
} nvmtl_argbuf_residency_report_t;

typedef struct {
    uint64_t layouts_built;
    uint64_t layouts_tier1;
    uint64_t layouts_tier2;
    uint64_t layouts_rejected;
    uint64_t srds_buffer_encoded;
    uint64_t srds_texture_encoded;
    uint64_t srds_sampler_encoded;
    uint64_t srds_inline_encoded;
    uint64_t srds_icb_encoded;
    uint64_t srds_pipeline_encoded;
    uint64_t rejects_oob;
    uint64_t rejects_type_mismatch;
    uint64_t rejects_unaligned;
    uint64_t rejects_va_invalid;
    uint64_t rejects_srd_invalid;
    uint64_t rejects_residency_missing_bo;
    uint64_t rejects_residency_uninit;
} nvmtl_argbuf_telemetry_t;

/* ---- Encoder Handle ------------------------------------------------------ */

typedef struct nvmtl_argbuf_encoder nvmtl_argbuf_encoder_t;

/* ---- Pure Validation Helpers --------------------------------------------- */

/* Canonical 48-bit GPUVM VA check: low [1, 2^47) or high [0xFFFF8000_00000000, 2^64). */
int nvmtl_argbuf_va_is_canonical_48(uint64_t va);

/* ---- Telemetry Accessors ------------------------------------------------- */

/* Initialize a telemetry struct to zero. */
void nvmtl_argbuf_telemetry_reset(nvmtl_argbuf_telemetry_t *tel);

/* ---- Layout API ---------------------------------------------------------- */

/* Build an immutable Tier 1 or Tier 2 Argument Buffer layout.
 * Validates tier limits, duplicate/overlapping indices, alignment, inline sizes,
 * and arithmetic overflow. On failure *out_layout is set to NULL.
 * `tel` is optional (may be NULL). */
nvmtl_argbuf_status_t nvmtl_argbuf_layout_create(
    const nvmtl_argbuf_layout_config_t *cfg,
    const nvmtl_argbuf_field_desc_t *fields,
    uint32_t n_fields,
    nvmtl_argbuf_telemetry_t *tel,
    nvmtl_argbuf_layout_t **out_layout);

void nvmtl_argbuf_layout_destroy(nvmtl_argbuf_layout_t *layout);

nvmtl_argbuf_tier_t nvmtl_argbuf_layout_tier(const nvmtl_argbuf_layout_t *layout);
uint32_t nvmtl_argbuf_layout_encoded_length(const nvmtl_argbuf_layout_t *layout);
uint32_t nvmtl_argbuf_layout_alignment(const nvmtl_argbuf_layout_t *layout);
uint32_t nvmtl_argbuf_layout_field_count(const nvmtl_argbuf_layout_t *layout);
uint32_t nvmtl_argbuf_layout_total_slots(const nvmtl_argbuf_layout_t *layout);

const nvmtl_argbuf_field_layout_t *nvmtl_argbuf_layout_get_field(
    const nvmtl_argbuf_layout_t *layout,
    uint32_t field_ordinal);

/* Look up the field owning Metal argument index `arg_index`, plus the element
 * offset within that field's array (`*out_elem_idx`, optional). Returns NULL
 * if `arg_index` is not part of the layout. */
const nvmtl_argbuf_field_layout_t *nvmtl_argbuf_layout_find_index(
    const nvmtl_argbuf_layout_t *layout,
    uint32_t arg_index,
    uint32_t *out_elem_idx);

/* ---- Encoder Lifecycle & Binding API ------------------------------------- */

/* Bind an encoder to a CPU-mapped argument buffer slice `[dst_ptr + offset,
 * dst_ptr + offset + layout_len)` with canonical 48-bit GPUVA `gpu_va + offset`.
 * Validates:
 *   - non-NULL layout and dst_ptr
 *   - offset + encoded_length <= dst_size (overflow-safe)
 *   - effective alignment >= max(16, layout_alignment) for both offset and gpu_va + offset
 *   - canonical 48-bit GPUVA without wrap or canonical-half crossing
 * Zero-initializes the target slice on success so unwritten padding is deterministic.
 * `tel` is optional (borrowed pointer, must outlive the encoder if non-NULL). */
nvmtl_argbuf_status_t nvmtl_argbuf_encoder_init(
    const nvmtl_argbuf_layout_t *layout,
    void *dst_ptr,
    size_t dst_size,
    size_t offset,
    uint64_t gpu_va,
    nvmtl_argbuf_telemetry_t *tel,
    nvmtl_argbuf_encoder_t **out_enc);

void nvmtl_argbuf_encoder_destroy(nvmtl_argbuf_encoder_t *enc);

/* Reset slot bitmap, residency set, and re-zero the bound target slice. */
nvmtl_argbuf_status_t nvmtl_argbuf_encoder_reset(nvmtl_argbuf_encoder_t *enc);

/* Encode a GFX11 4-DW V# buffer SRD + 64-bit effective GPUVA/length at `arg_index`. */
nvmtl_argbuf_status_t nvmtl_argbuf_set_buffer(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_buffer_binding_t *binding);

/* Encode a GFX11 8-DW T# texture SRD (2D SRV, 2D-Array SRV, or UAV) at `arg_index`. */
nvmtl_argbuf_status_t nvmtl_argbuf_set_texture(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_texture_binding_t *binding);

/* Encode a GFX11 4-DW S# sampler SRD at `arg_index`. */
nvmtl_argbuf_status_t nvmtl_argbuf_set_sampler(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_gfx11_sampler_desc *sampler);

/* Copy `size_bytes` of inline constant data into `arg_index` (exact size match). */
nvmtl_argbuf_status_t nvmtl_argbuf_set_inline_constant(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const void *data,
    uint32_t size_bytes);

/* Encode an Indirect Command Buffer handle + GPUVA at `arg_index`. */
nvmtl_argbuf_status_t nvmtl_argbuf_set_icb(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    const nvmtl_argbuf_icb_binding_t *icb);

/* Encode a Tier 2 Compute or Render Pipeline GPU resource ID at `arg_index`. */
nvmtl_argbuf_status_t nvmtl_argbuf_set_pipeline(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t arg_index,
    nvmtl_argbuf_field_kind_t pipeline_kind,
    const nvmtl_argbuf_pipeline_binding_t *pipeline);

/* Atomically validate and encode a contiguous range `[start_index, start_index + count - 1]`
 * belonging to a single array field (fail-closed: if any element fails validation,
 * no element in the range is written or marked initialized). */
nvmtl_argbuf_status_t nvmtl_argbuf_set_array_range(
    nvmtl_argbuf_encoder_t *enc,
    uint32_t start_index,
    uint32_t count,
    const nvmtl_argbuf_array_elem_t *elems);

/* Query whether logical Metal argument index `arg_index` has been initialized. */
int nvmtl_argbuf_is_slot_initialized(const nvmtl_argbuf_encoder_t *enc,
                                     uint32_t arg_index);

/* Query the unique BO handles currently referenced by initialized slots.
 * Writes up to `cap` handles into `out_handles` and returns total unique count in `*out_count`. */
nvmtl_argbuf_status_t nvmtl_argbuf_get_referenced_bos(
    const nvmtl_argbuf_encoder_t *enc,
    uint64_t *out_handles,
    uint32_t cap,
    uint32_t *out_count);

/* Fail-closed residency & completeness validator.
 * Verifies:
 *   1. Every required slot (or every slot if `require_all_slots_initialized` is set)
 *      in the layout has been initialized.
 *   2. Every BO referenced by any initialized slot is present in either
 *      `resident_bo_handles` (useResource:) or backed by a `heap_id` present in
 *      `resident_heap_ids` (useHeap:).
 * Returns NVMTL_ARGBUF_OK iff all checks pass; otherwise returns
 * NVMTL_ARGBUF_ERR_UNINITIALIZED or NVMTL_ARGBUF_ERR_RESIDENCY and populates
 * `*out_report` (if non-NULL). */
nvmtl_argbuf_status_t nvmtl_argbuf_validate_residency(
    const nvmtl_argbuf_encoder_t *enc,
    const nvmtl_argbuf_residency_set_t *residency,
    nvmtl_argbuf_residency_report_t *out_report);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_ARGBUF_H */
