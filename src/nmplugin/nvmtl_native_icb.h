/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_icb.h - Standalone pure-C11 Native Metal Indirect Command Buffer
 * (MTLIndirectCommandBuffer) engine for RDNA 3 / GFX11 (gfx1103 Phoenix).
 *
 * Scope (Item 190 / P8-5):
 *   - Pure C11, ZERO Vulkan, ZERO RADV, ZERO Mesa runtime, ZERO Objective-C,
 *     ZERO IOKit calls, strictly offline safe.
 *   - Implements Metal's MTLIndirectCommandBuffer command slot model, CPU/GPU
 *     command encoding (DRAW, DRAW_INDEXED, CONCURRENT_DISPATCH,
 *     CONCURRENT_DISPATCH_THREADS), range reset, redundant pipeline/buffer
 *     state optimization, and GFX11 PM4 Type-3 expansion.
 *
 * GFX11 PM4 provenance (aligned with nvmtl_pm4_compute.h,
 * nvmtl_pm4_gfx11_render.h, nvmtl_native_render_g2.h, nvmtl_native_sync.h):
 *   - Graphics draws:
 *       * Pipeline state update (when !inherit_pipeline_state and changed):
 *         SET_SH_REG (0x76) on SPI_SHADER_PGM_LO_ES/HI_ES (0xB320/0xB324, NGG-VS)
 *         and SPI_SHADER_PGM_LO_PS/HI_PS (0xB020/0xB024, PS) using VA >> 8.
 *       * Vertex / Fragment buffer bindings (when !inherit_buffers and changed):
 *         SET_SH_REG (0x76) on SPI_SHADER_USER_DATA_GS_0 + 2*i (0xB230) and
 *         SPI_SHADER_USER_DATA_PS_0 + 2*i (0xB030) writing 64-bit effective VA.
 *       * Draw parameters:
 *         SET_UCONFIG_REG_INDEX (0x7A, idx=1) VGT_PRIMITIVE_TYPE (0x30908)
 *         SET_UCONFIG_REG (0x79) GE_INDX_OFFSET (0x30928) = base_vertex
 *         SET_UCONFIG_REG (0x79) VGT_INSTANCE_BASE_ID (0x30968) = base_instance
 *         PKT3_NUM_INSTANCES (0x2F, 1 payload)
 *         Non-indexed: PKT3_DRAW_INDEX_AUTO (0x2D, 2 payload: count, DI_SRC_SEL_AUTO_INDEX=2)
 *         Indexed:     SET_UCONFIG_REG_INDEX (0x7A, idx=2) VGT_INDEX_TYPE (0x3090C)
 *                      PKT3_DRAW_INDEX_2 (0x27, 5 payload: max_size, va_lo, va_hi, count, DI_SRC_SEL_DMA=0)
 *   - Compute dispatches:
 *       * Pipeline state update (when !inherit_pipeline_state and changed):
 *         SET_SH_REG (0x76) on COMPUTE_PGM_LO/HI (0xB830/0xB834) using VA >> 8.
 *       * Kernel buffer bindings (when !inherit_buffers and changed):
 *         SET_SH_REG (0x76) on COMPUTE_USER_DATA_0 + 2*i (0xB900) writing 64-bit effective VA.
 *       * Threadgroup dimensions:
 *         SET_SH_REG (0x76) on COMPUTE_NUM_THREAD_X/Y/Z (0xB81C/0xB820/0xB824).
 *       * Direct dispatch:
 *         PKT3_DISPATCH_DIRECT (0x15, 4 payload | SHADER_TYPE_BIT = 0xC0031502):
 *           grid_x, grid_y, grid_z, COMPUTE_DISPATCH_INITIATOR (COMPUTE_SHADER_EN |
 *           FORCE_START_AT_000 | CS_W32_EN [| PARTIAL_TG_EN for dispatch_threads]).
 *       * Optional indirect dispatch:
 *         PKT3_DISPATCH_INDIRECT (0x16, 3 payload | SHADER_TYPE_BIT = 0xC0021602):
 *           va_lo, va_hi, initiator (never emits PKT3_SET_BASE on MEC).
 *       * Non-concurrent compute barrier (when requested between active slots):
 *         PKT3_EVENT_WRITE (0x46, 1 payload = 0x0407 CS_PARTIAL_FLUSH) +
 *         PKT3_ACQUIRE_MEM (0x58, 7 payload, GCR_CNTL = 0xC381).
 */
#ifndef NVMTL_NATIVE_ICB_H
#define NVMTL_NATIVE_ICB_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & alignment constants ------------------------------------------------------------------------------ */

#define NVMTL_ICB_MAX_COMMANDS               65536u /* hard upper bound to prevent runaway allocations */
#define NVMTL_ICB_MAX_BUFFER_BINDS           8u     /* max vertex / fragment / kernel buffer slots per ICB command */
#define NVMTL_ICB_SLOT_ALIGN                 16u    /* GPU-friendly 16-byte command slot alignment */
#define NVMTL_ICB_ISA_ALIGN                  256ull /* GFX11 shader PGM VA alignment */
#define NVMTL_ICB_VA_LOW_LIMIT               (1ull << 47)
#define NVMTL_ICB_VA_HIGH_BASE               0xFFFF800000000000ull

/* GFX11 threadgroup limits (RDNA 3 gfx1103 Phoenix) */
#define NVMTL_ICB_GFX11_MAX_TG_DIM           1024u
#define NVMTL_ICB_GFX11_MAX_TG_INVOCATIONS   1024u

/* ---- Metal ICB command type bitmask (MTLIndirectCommandType) --------------------------------------------------- */

#define NVMTL_ICB_CMD_TYPE_DRAW                         (1u << 0)
#define NVMTL_ICB_CMD_TYPE_DRAW_INDEXED                 (1u << 1)
#define NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH          (1u << 5)
#define NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS  (1u << 6)

#define NVMTL_ICB_CMD_TYPE_RENDER_MASK \
    (NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED)
#define NVMTL_ICB_CMD_TYPE_COMPUTE_MASK \
    (NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH | NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS)
#define NVMTL_ICB_CMD_TYPE_KNOWN_MASK \
    (NVMTL_ICB_CMD_TYPE_RENDER_MASK | NVMTL_ICB_CMD_TYPE_COMPUTE_MASK)

/* ---- GFX11 PM4 constants aligned with repo headers ------------------------------------------------------------- */

#define NVMTL_ICB_PKT3_HEADER(op, payload_dwords) \
    ((3u << 30) | (((uint32_t)(op) & 0xFFu) << 8) | \
     ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))
#define NVMTL_ICB_PKT3_SHADER_TYPE_COMPUTE   0x00000002u

#define NVMTL_ICB_PKT3_OP_DISPATCH_DIRECT    0x15u
#define NVMTL_ICB_PKT3_OP_DISPATCH_INDIRECT  0x16u
#define NVMTL_ICB_PKT3_OP_DRAW_INDEX_2       0x27u
#define NVMTL_ICB_PKT3_OP_DRAW_INDEX_AUTO    0x2Du
#define NVMTL_ICB_PKT3_OP_NUM_INSTANCES      0x2Fu
#define NVMTL_ICB_PKT3_OP_EVENT_WRITE        0x46u
#define NVMTL_ICB_PKT3_OP_ACQUIRE_MEM        0x58u
#define NVMTL_ICB_PKT3_OP_SET_SH_REG         0x76u
#define NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG    0x79u
#define NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG_IDX 0x7Au

#define NVMTL_ICB_PKT3_DISPATCH_DIRECT_HDR \
    (NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_DISPATCH_DIRECT, 4u) | NVMTL_ICB_PKT3_SHADER_TYPE_COMPUTE) /* 0xC0031502 */
#define NVMTL_ICB_PKT3_DISPATCH_INDIRECT_HDR \
    (NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_DISPATCH_INDIRECT, 3u) | NVMTL_ICB_PKT3_SHADER_TYPE_COMPUTE) /* 0xC0021602 */

/* GFX11 SH / UCONFIG register offsets */
#define NVMTL_ICB_SH_REG_BASE                0x0000B000u
#define NVMTL_ICB_UCONFIG_REG_BASE           0x00030000u
#define NVMTL_ICB_SH_IDX(reg)                (((uint32_t)(reg) - NVMTL_ICB_SH_REG_BASE) >> 2)
#define NVMTL_ICB_UCFG_IDX(reg)              (((uint32_t)(reg) - NVMTL_ICB_UCONFIG_REG_BASE) >> 2)

#define NVMTL_ICB_R_SPI_SHADER_PGM_LO_PS     0x0000B020u
#define NVMTL_ICB_R_SPI_SHADER_USER_DATA_PS0 0x0000B030u
#define NVMTL_ICB_R_SPI_SHADER_USER_DATA_GS0 0x0000B230u
#define NVMTL_ICB_R_SPI_SHADER_PGM_LO_ES     0x0000B320u /* NGG-VS on GFX11 (never legacy 0xB120) */
#define NVMTL_ICB_R_COMPUTE_NUM_THREAD_X     0x0000B81Cu
#define NVMTL_ICB_R_COMPUTE_PGM_LO           0x0000B830u
#define NVMTL_ICB_R_COMPUTE_USER_DATA_0      0x0000B900u

#define NVMTL_ICB_R_VGT_PRIMITIVE_TYPE       0x00030908u /* SET_UCONFIG_REG_INDEX idx=1 */
#define NVMTL_ICB_R_VGT_INDEX_TYPE           0x0003090Cu /* SET_UCONFIG_REG_INDEX idx=2 */
#define NVMTL_ICB_R_GE_INDX_OFFSET           0x00030928u
#define NVMTL_ICB_R_VGT_INSTANCE_BASE_ID     0x00030968u

#define NVMTL_ICB_UCFG_IDX_PRIM_TYPE         1u
#define NVMTL_ICB_UCFG_IDX_INDEX_TYPE        2u

/* Draw / dispatch initiators & barriers */
#define NVMTL_ICB_DI_SRC_SEL_DMA             0u
#define NVMTL_ICB_DI_SRC_SEL_AUTO_INDEX      2u
#define NVMTL_ICB_VGT_INDEX_16               0u
#define NVMTL_ICB_VGT_INDEX_32               1u

#define NVMTL_ICB_INIT_COMPUTE_SHADER_EN     (1u << 0)
#define NVMTL_ICB_INIT_PARTIAL_TG_EN         (1u << 1)
#define NVMTL_ICB_INIT_FORCE_START_AT_000    (1u << 2)
#define NVMTL_ICB_INIT_CS_W32_EN             (1u << 15) /* RDNA 3 Wave32 compute interlock */

#define NVMTL_ICB_EVENT_CS_PARTIAL_FLUSH     0x00000407u /* event 7 | index 4 << 8 */
#define NVMTL_ICB_ACQUIRE_GCR_CNTL           0x0000C381u
#define NVMTL_ICB_ACQUIRE_POLL_INTERVAL      0x0000000Au

/* ---- Status codes ---------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_ICB_OK = 0,
    NVMTL_ICB_ERR_ARG = -22,            /* NULL pointer, invalid enum, or out-of-policy arg */
    NVMTL_ICB_ERR_NOMEM = -12,          /* allocation failure */
    NVMTL_ICB_ERR_RANGE = -34,          /* slot index or [start, start+count) out of bounds / overflow */
    NVMTL_ICB_ERR_CMD_MASK = -45,       /* command type not permitted by descriptor command_types */
    NVMTL_ICB_ERR_INHERIT = -1,         /* attempted to override inherited pipeline/buffers or missing required state */
    NVMTL_ICB_ERR_ALIGN = -14,          /* unaligned or non-canonical 48-bit GPUVA / offset */
    NVMTL_ICB_ERR_MIXED_QUEUE = -28,    /* incompatible GFX/Compute commands for target encoder pass */
    NVMTL_ICB_ERR_OVERFLOW = -84        /* output PM4 buffer too small (atomic: nothing written) */
} nvmtl_icb_status;

const char *nvmtl_icb_status_name(nvmtl_icb_status st);

/* ---- Enums ----------------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_ICB_SLOT_EMPTY = 0,
    NVMTL_ICB_SLOT_DRAW = 1,
    NVMTL_ICB_SLOT_DRAW_INDEXED = 2,
    NVMTL_ICB_SLOT_DISPATCH = 3,
    NVMTL_ICB_SLOT_DISPATCH_THREADS = 4,
    NVMTL_ICB_SLOT_DISPATCH_INDIRECT = 5
} nvmtl_icb_slot_opcode;

/* Matches Metal MTLPrimitiveType mapped to GFX11 VGT_PRIMITIVE_TYPE */
typedef enum {
    NVMTL_ICB_PRIM_POINT = 1,           /* DI_PT_POINTLIST (1) */
    NVMTL_ICB_PRIM_LINE = 2,            /* DI_PT_LINELIST (2) */
    NVMTL_ICB_PRIM_LINE_STRIP = 3,      /* DI_PT_LINESTRIP (3) */
    NVMTL_ICB_PRIM_TRIANGLE = 4,        /* DI_PT_TRILIST (4) */
    NVMTL_ICB_PRIM_TRIANGLE_STRIP = 6   /* DI_PT_TRISTRIP (6) */
} nvmtl_icb_prim_type;

typedef enum {
    NVMTL_ICB_INDEX_UINT16 = 0,
    NVMTL_ICB_INDEX_UINT32 = 1
} nvmtl_icb_index_type;

typedef enum {
    NVMTL_ICB_PASS_RENDER = 0,
    NVMTL_ICB_PASS_COMPUTE = 1
} nvmtl_icb_pass_kind;

/* ---- Descriptor, pipeline handle, buffer binding & 16-byte aligned slot ---------------------------------------- */

typedef struct {
    uint32_t command_types;                  /* bitmask of NVMTL_ICB_CMD_TYPE_* */
    uint32_t max_command_count;              /* 1..NVMTL_ICB_MAX_COMMANDS */
    uint8_t  inherit_pipeline_state;         /* 1 = pipeline inherited from encoder (slots cannot override) */
    uint8_t  inherit_buffers;                /* 1 = buffers inherited from encoder (slots cannot override) */
    uint8_t  max_vertex_buffer_bind_count;   /* 0..NVMTL_ICB_MAX_BUFFER_BINDS (must be 0 if inherit_buffers=1) */
    uint8_t  max_fragment_buffer_bind_count; /* 0..NVMTL_ICB_MAX_BUFFER_BINDS (must be 0 if inherit_buffers=1) */
    uint8_t  max_kernel_buffer_bind_count;   /* 0..NVMTL_ICB_MAX_BUFFER_BINDS (must be 0 if inherit_buffers=1) */
    uint8_t  reserved[3];
} nvmtl_icb_descriptor;

/* Lightweight GPU pipeline reference used by ICB slots and inherited encoder state.
 * For render pipelines: vs_isa_va (NGG-VS, 256B aligned) and ps_isa_va (256B aligned).
 * For compute pipelines: cs_isa_va (256B aligned), wave32 enforced (default wave_size=32). */
typedef struct {
    uint64_t pipeline_id;   /* non-zero opaque pipeline handle */
    uint64_t vs_isa_va;     /* render NGG-VS ISA GPUVA (256-byte aligned) */
    uint64_t ps_isa_va;     /* render PS ISA GPUVA (256-byte aligned, optional = 0 for depth-only) */
    uint64_t cs_isa_va;     /* compute CS ISA GPUVA (256-byte aligned) */
    uint32_t wave_size;     /* 0 or 32 (Wave32); 64 rejected if nn_interlock is required */
    uint32_t reserved;
} nvmtl_icb_pipeline_ref;

typedef struct {
    uint64_t gpu_va;        /* canonical 48-bit GPUVA (4-byte aligned when bound) */
    uint64_t offset;        /* byte offset added to gpu_va (4-byte aligned, overflow-checked) */
} nvmtl_icb_buffer_bind;

/* Optimization flags computed by nvmtl_icb_optimize_range() per slot */
#define NVMTL_ICB_OPT_SKIP_PIPELINE          (1u << 0)
#define NVMTL_ICB_OPT_SKIP_VERTEX_BUFFERS    (1u << 1)
#define NVMTL_ICB_OPT_SKIP_FRAGMENT_BUFFERS  (1u << 2)
#define NVMTL_ICB_OPT_SKIP_KERNEL_BUFFERS    (1u << 3)
#define NVMTL_ICB_OPT_SKIP_PRIM_TYPE         (1u << 4)
#define NVMTL_ICB_OPT_SKIP_INDEX_TYPE        (1u << 5)

/* Fixed-stride, 16-byte aligned GPU-friendly command slot */
typedef struct {
    _Alignas(16) uint32_t opcode;   /* nvmtl_icb_slot_opcode */
    uint32_t opt_flags;             /* NVMTL_ICB_OPT_* hints populated by optimize_range */
    uint32_t has_pipeline;          /* 1 if slot carries explicit pipeline state */
    uint32_t vertex_buf_mask;       /* bit i set => vertex_buffers[i] bound */
    uint32_t fragment_buf_mask;     /* bit i set => fragment_buffers[i] bound */
    uint32_t kernel_buf_mask;       /* bit i set => kernel_buffers[i] bound */

    nvmtl_icb_pipeline_ref pipeline;

    nvmtl_icb_buffer_bind vertex_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind fragment_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind kernel_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];

    /* Draw parameters (DRAW / DRAW_INDEXED) */
    uint32_t prim_type;             /* nvmtl_icb_prim_type */
    uint32_t index_type;            /* nvmtl_icb_index_type */
    uint32_t vertex_or_index_count; /* > 0 */
    uint32_t instance_count;        /* > 0 */
    uint32_t first_vertex;          /* DRAW: vertex_start (emitted to GE_INDX_OFFSET) */
    int32_t  base_vertex;           /* DRAW_INDEXED: signed base vertex */
    uint32_t base_instance;         /* VGT_INSTANCE_BASE_ID */
    uint32_t index_max_count;       /* DRAW_INDEXED: max indices in IBO (for DRAW_INDEX_2 max_size) */
    uint64_t index_buffer_va;       /* DRAW_INDEXED: canonical 48-bit GPUVA (2B/4B aligned) */
    uint64_t index_buffer_offset;   /* DRAW_INDEXED: byte offset (2B/4B aligned) */

    /* Compute parameters (DISPATCH / DISPATCH_THREADS / DISPATCH_INDIRECT) */
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t grid_z;
    uint32_t tg_x;
    uint32_t tg_y;
    uint32_t tg_z;
    uint64_t indirect_args_va;      /* DISPATCH_INDIRECT: 4-byte aligned 48-bit GPUVA */
    uint32_t indirect_args_offset;  /* DISPATCH_INDIRECT: 4-byte aligned byte offset */
    uint32_t reserved_pad;
} nvmtl_icb_cmd_slot;

/* ---- Encoding parameter structs -------------------------------------------------------------------------------- */

typedef struct {
    const nvmtl_icb_pipeline_ref *pipeline;          /* NULL when inherit_pipeline_state=1 */
    const nvmtl_icb_buffer_bind  *vertex_buffers;    /* optional array of vertex_buffer_count */
    uint32_t                      vertex_buffer_count;
    const nvmtl_icb_buffer_bind  *fragment_buffers;  /* optional array of fragment_buffer_count */
    uint32_t                      fragment_buffer_count;
    nvmtl_icb_prim_type           prim_type;
    uint32_t                      vertex_start;
    uint32_t                      vertex_count;      /* > 0 */
    uint32_t                      instance_count;    /* > 0 */
    uint32_t                      base_instance;
} nvmtl_icb_draw_params;

typedef struct {
    const nvmtl_icb_pipeline_ref *pipeline;          /* NULL when inherit_pipeline_state=1 */
    const nvmtl_icb_buffer_bind  *vertex_buffers;
    uint32_t                      vertex_buffer_count;
    const nvmtl_icb_buffer_bind  *fragment_buffers;
    uint32_t                      fragment_buffer_count;
    nvmtl_icb_prim_type           prim_type;
    nvmtl_icb_index_type          index_type;
    uint64_t                      index_buffer_va;
    uint64_t                      index_buffer_offset;
    uint32_t                      index_buffer_max_indices; /* >= index_count */
    uint32_t                      index_count;       /* > 0 */
    uint32_t                      instance_count;    /* > 0 */
    int32_t                       base_vertex;
    uint32_t                      base_instance;
} nvmtl_icb_draw_indexed_params;

typedef struct {
    const nvmtl_icb_pipeline_ref *pipeline;          /* NULL when inherit_pipeline_state=1 */
    const nvmtl_icb_buffer_bind  *kernel_buffers;
    uint32_t                      kernel_buffer_count;
    int                           use_thread_dims;   /* 1 => CONCURRENT_DISPATCH_THREADS (partial TG enabled) */
    int                           indirect;          /* 1 => PKT3_DISPATCH_INDIRECT (0xC0021602, 64-bit VA) */
    uint32_t                      grid_or_threads[3];/* workgroups (or threads if use_thread_dims=1); ignored if indirect */
    uint32_t                      tg_size[3];        /* each > 0, <= 1024, product <= 1024 */
    uint64_t                      indirect_args_va;  /* used when indirect=1 (4B aligned canonical VA) */
    uint32_t                      indirect_args_offset; /* 4B aligned byte offset */
} nvmtl_icb_dispatch_params;

/* ---- Inherited encoder state, optimization stats, PM4 output & emit stats -------------------------------------- */

typedef struct {
    nvmtl_icb_pass_kind    pass_kind;          /* RENDER or COMPUTE */
    int                    has_pipeline;       /* 1 if encoder provides inherited pipeline */
    nvmtl_icb_pipeline_ref pipeline;
    uint32_t               vertex_buf_mask;
    nvmtl_icb_buffer_bind  vertex_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];
    uint32_t               fragment_buf_mask;
    nvmtl_icb_buffer_bind  fragment_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];
    uint32_t               kernel_buf_mask;
    nvmtl_icb_buffer_bind  kernel_buffers[NVMTL_ICB_MAX_BUFFER_BINDS];
    int                    emit_compute_barriers; /* 1 => emit CS_PARTIAL_FLUSH + ACQUIRE_MEM between active dispatches */
} nvmtl_icb_inherited_state;

typedef struct {
    uint32_t slots_scanned;
    uint32_t active_slots;
    uint32_t empty_slots;
    uint32_t redundant_pipelines_elided;
    uint32_t redundant_buffer_sets_elided;
    uint32_t redundant_prim_types_elided;
    uint32_t redundant_index_types_elided;
} nvmtl_icb_opt_stats;

typedef struct {
    uint32_t *dwords;
    size_t    capacity_dwords;
    size_t    count_dwords;
} nvmtl_icb_pm4_buf;

typedef struct {
    uint32_t slots_processed;
    uint32_t empty_slots_skipped;
    uint32_t draws_emitted;
    uint32_t draws_indexed_emitted;
    uint32_t dispatches_direct_emitted;
    uint32_t dispatches_indirect_emitted;
    uint32_t pipeline_updates_emitted;
    uint32_t buffer_updates_emitted;
    uint32_t barriers_emitted;
    size_t   dwords_emitted;
} nvmtl_icb_emit_stats;

/* ---- Opaque ICB object ----------------------------------------------------------------------------------------- */

typedef struct nvmtl_native_icb nvmtl_native_icb;

/* ---- Public API ------------------------------------------------------------------------------------------------ */

/* Validate descriptor and allocate an ICB with `max_command_count` 16-byte aligned slots (all initialized EMPTY). */
nvmtl_icb_status nvmtl_icb_create(const nvmtl_icb_descriptor *desc, nvmtl_native_icb **out_icb);

/* Free an ICB and its command slot storage. Safe on NULL. */
void nvmtl_icb_destroy(nvmtl_native_icb *icb);

/* Inspect descriptor, slot count, and read-only slot pointer (returns NULL if OOB). */
const nvmtl_icb_descriptor *nvmtl_icb_get_descriptor(const nvmtl_native_icb *icb);
uint32_t nvmtl_icb_get_command_count(const nvmtl_native_icb *icb);
const nvmtl_icb_cmd_slot *nvmtl_icb_get_slot(const nvmtl_native_icb *icb, uint32_t index);

/* Reset command slots in [start, start + count) back to EMPTY with strict overflow/bounds checks. */
nvmtl_icb_status nvmtl_icb_reset_range(nvmtl_native_icb *icb, uint32_t start, uint32_t count);

/* Encode a non-indexed DRAW, indexed DRAW_INDEXED, or compute DISPATCH into `slot_index`.
 * Atomic on error: existing slot contents are untouched when a validation check fails. */
nvmtl_icb_status nvmtl_icb_encode_draw(nvmtl_native_icb *icb, uint32_t slot_index,
                                       const nvmtl_icb_draw_params *params);

nvmtl_icb_status nvmtl_icb_encode_draw_indexed(nvmtl_native_icb *icb, uint32_t slot_index,
                                               const nvmtl_icb_draw_indexed_params *params);

nvmtl_icb_status nvmtl_icb_encode_dispatch(nvmtl_native_icb *icb, uint32_t slot_index,
                                           const nvmtl_icb_dispatch_params *params);

/* Analyze consecutive active slots in [start, start + count), mark redundant pipeline/buffer/
 * topology/index-type transitions via opt_flags, and report statistics. */
nvmtl_icb_status nvmtl_icb_optimize_range(nvmtl_native_icb *icb, uint32_t start, uint32_t count,
                                          nvmtl_icb_opt_stats *stats_out);

/* Expand [start, start + count) into GFX11 PM4 Type-3 packets in `pm4_out`.
 * Atomic on error: if validation fails or `pm4_out` overflows, `pm4_out->count_dwords` is
 * restored to its entry value and `*stats_out` (if non-NULL) is zeroed. */
nvmtl_icb_status nvmtl_icb_emit_pm4_range(const nvmtl_native_icb *icb, uint32_t start, uint32_t count,
                                          const nvmtl_icb_inherited_state *inherited_state,
                                          nvmtl_icb_pm4_buf *pm4_out,
                                          nvmtl_icb_emit_stats *stats_out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_ICB_H */
