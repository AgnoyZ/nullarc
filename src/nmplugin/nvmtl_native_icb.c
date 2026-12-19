/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_icb.c - Pure-C11 Native Metal Indirect Command Buffer (ICB)
 * command slot encoder, optimizer, and GFX11 PM4 expander.
 */
#include "nvmtl_native_icb.h"

#include <stdlib.h>
#include <string.h>

/* Compile-time layout sanity checks */
_Static_assert((sizeof(nvmtl_icb_cmd_slot) % NVMTL_ICB_SLOT_ALIGN) == 0u,
               "nvmtl_icb_cmd_slot stride must be 16-byte aligned");
_Static_assert(_Alignof(nvmtl_icb_cmd_slot) >= NVMTL_ICB_SLOT_ALIGN,
               "nvmtl_icb_cmd_slot must be at least 16-byte aligned");
_Static_assert(NVMTL_ICB_PKT3_DISPATCH_DIRECT_HDR == 0xC0031502u,
               "GFX11 DISPATCH_DIRECT MEC header must match 0xC0031502");
_Static_assert(NVMTL_ICB_PKT3_DISPATCH_INDIRECT_HDR == 0xC0021602u,
               "GFX11 DISPATCH_INDIRECT MEC header must match 0xC0021602");

struct nvmtl_native_icb {
    nvmtl_icb_descriptor desc;
    nvmtl_icb_cmd_slot  *slots;
};

const char *nvmtl_icb_status_name(nvmtl_icb_status st)
{
    switch (st) {
    case NVMTL_ICB_OK:              return "OK";
    case NVMTL_ICB_ERR_ARG:         return "ERR_ARG";
    case NVMTL_ICB_ERR_NOMEM:       return "ERR_NOMEM";
    case NVMTL_ICB_ERR_RANGE:       return "ERR_RANGE";
    case NVMTL_ICB_ERR_CMD_MASK:    return "ERR_CMD_MASK";
    case NVMTL_ICB_ERR_INHERIT:     return "ERR_INHERIT";
    case NVMTL_ICB_ERR_ALIGN:       return "ERR_ALIGN";
    case NVMTL_ICB_ERR_MIXED_QUEUE: return "ERR_MIXED_QUEUE";
    case NVMTL_ICB_ERR_OVERFLOW:    return "ERR_OVERFLOW";
    default:                        return "ERR_UNKNOWN";
    }
}

/* ---- Internal validation helpers ------------------------------------------------------------------------------- */

static int icb_va_is_canonical(uint64_t va)
{
    if (va == 0ull) return 0;
    if (va < NVMTL_ICB_VA_LOW_LIMIT) return 1;
    if (va >= NVMTL_ICB_VA_HIGH_BASE) return 1;
    return 0;
}

static int icb_va_add_checked(uint64_t base, uint64_t offset, uint64_t align, uint64_t *effective_out)
{
    if (!icb_va_is_canonical(base)) return 0;
    if (align > 1u && ((base % align) != 0ull || (offset % align) != 0ull)) return 0;
    if (offset > UINT64_MAX - base) return 0;
    uint64_t eff = base + offset;
    /* Must stay in the same canonical half (no crossing across non-canonical hole) */
    if (!icb_va_is_canonical(eff)) return 0;
    if ((base < NVMTL_ICB_VA_LOW_LIMIT) != (eff < NVMTL_ICB_VA_LOW_LIMIT)) return 0;
    if (effective_out) *effective_out = eff;
    return 1;
}

static int icb_range_valid(uint32_t max_count, uint32_t start, uint32_t count)
{
    if (start > max_count) return 0;
    if (count > max_count - start) return 0;
    return 1;
}

static int icb_prim_valid(uint32_t prim)
{
    switch (prim) {
    case NVMTL_ICB_PRIM_POINT:
    case NVMTL_ICB_PRIM_LINE:
    case NVMTL_ICB_PRIM_LINE_STRIP:
    case NVMTL_ICB_PRIM_TRIANGLE:
    case NVMTL_ICB_PRIM_TRIANGLE_STRIP:
        return 1;
    default:
        return 0;
    }
}

static int icb_index_type_valid(uint32_t it)
{
    return (it == NVMTL_ICB_INDEX_UINT16 || it == NVMTL_ICB_INDEX_UINT32);
}

static nvmtl_icb_status icb_validate_pipeline(const nvmtl_icb_pipeline_ref *p, int is_compute)
{
    if (!p || p->pipeline_id == 0ull) return NVMTL_ICB_ERR_ARG;
    if (is_compute) {
        if (!icb_va_is_canonical(p->cs_isa_va) || (p->cs_isa_va % NVMTL_ICB_ISA_ALIGN) != 0ull)
            return NVMTL_ICB_ERR_ALIGN;
        /* RDNA 3 compute Wave32 interlock: wave_size 0 defaults to 32; 32 allowed; reject others */
        if (p->wave_size != 0u && p->wave_size != 32u)
            return NVMTL_ICB_ERR_ARG;
    } else {
        if (!icb_va_is_canonical(p->vs_isa_va) || (p->vs_isa_va % NVMTL_ICB_ISA_ALIGN) != 0ull)
            return NVMTL_ICB_ERR_ALIGN;
        if (p->ps_isa_va != 0ull) {
            if (!icb_va_is_canonical(p->ps_isa_va) || (p->ps_isa_va % NVMTL_ICB_ISA_ALIGN) != 0ull)
                return NVMTL_ICB_ERR_ALIGN;
        }
    }
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status icb_copy_buffers(const nvmtl_icb_buffer_bind *src, uint32_t count,
                                         uint8_t inherit_buffers, uint8_t max_binds,
                                         nvmtl_icb_buffer_bind dst[NVMTL_ICB_MAX_BUFFER_BINDS],
                                         uint32_t *mask_out)
{
    memset(dst, 0, sizeof(nvmtl_icb_buffer_bind) * NVMTL_ICB_MAX_BUFFER_BINDS);
    *mask_out = 0u;

    if (inherit_buffers) {
        if (count > 0u) return NVMTL_ICB_ERR_INHERIT;
        return NVMTL_ICB_OK;
    }
    if (count > (uint32_t)max_binds || count > NVMTL_ICB_MAX_BUFFER_BINDS)
        return NVMTL_ICB_ERR_RANGE;
    if (count > 0u && !src)
        return NVMTL_ICB_ERR_ARG;

    for (uint32_t i = 0u; i < count; i++) {
        if (src[i].gpu_va == 0ull) {
            if (src[i].offset != 0ull) return NVMTL_ICB_ERR_ALIGN;
            continue;
        }
        if (!icb_va_add_checked(src[i].gpu_va, src[i].offset, 4ull, NULL))
            return NVMTL_ICB_ERR_ALIGN;
        dst[i] = src[i];
        *mask_out |= (1u << i);
    }
    return NVMTL_ICB_OK;
}

static int icb_pipelines_equal(const nvmtl_icb_pipeline_ref *a, const nvmtl_icb_pipeline_ref *b, int is_compute)
{
    if (a->pipeline_id != b->pipeline_id) return 0;
    if (is_compute) {
        return (a->cs_isa_va == b->cs_isa_va && a->wave_size == b->wave_size);
    }
    return (a->vs_isa_va == b->vs_isa_va && a->ps_isa_va == b->ps_isa_va);
}

static int icb_buf_sets_equal(uint32_t mask_a, const nvmtl_icb_buffer_bind a[NVMTL_ICB_MAX_BUFFER_BINDS],
                              uint32_t mask_b, const nvmtl_icb_buffer_bind b[NVMTL_ICB_MAX_BUFFER_BINDS])
{
    if (mask_a != mask_b) return 0;
    for (uint32_t i = 0u; i < NVMTL_ICB_MAX_BUFFER_BINDS; i++) {
        if (mask_a & (1u << i)) {
            if (a[i].gpu_va != b[i].gpu_va || a[i].offset != b[i].offset)
                return 0;
        }
    }
    return 1;
}

static int icb_slot_is_compute(uint32_t opcode)
{
    return (opcode == NVMTL_ICB_SLOT_DISPATCH ||
            opcode == NVMTL_ICB_SLOT_DISPATCH_THREADS ||
            opcode == NVMTL_ICB_SLOT_DISPATCH_INDIRECT);
}

static int icb_slot_is_render(uint32_t opcode)
{
    return (opcode == NVMTL_ICB_SLOT_DRAW ||
            opcode == NVMTL_ICB_SLOT_DRAW_INDEXED);
}

/* ---- PM4 emission helpers -------------------------------------------------------------------------------------- */

static nvmtl_icb_status pm4_push(nvmtl_icb_pm4_buf *buf, uint32_t dw)
{
    if (buf->count_dwords >= buf->capacity_dwords)
        return NVMTL_ICB_ERR_OVERFLOW;
    buf->dwords[buf->count_dwords++] = dw;
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status pm4_emit_sh_reg_seq(nvmtl_icb_pm4_buf *buf, uint32_t reg_addr,
                                            const uint32_t *vals, uint32_t n)
{
    if (buf->capacity_dwords - buf->count_dwords < (size_t)(n + 2u))
        return NVMTL_ICB_ERR_OVERFLOW;
    (void)pm4_push(buf, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_SET_SH_REG, n + 1u));
    (void)pm4_push(buf, NVMTL_ICB_SH_IDX(reg_addr));
    for (uint32_t i = 0u; i < n; i++) {
        (void)pm4_push(buf, vals[i]);
    }
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status pm4_emit_ucfg_reg(nvmtl_icb_pm4_buf *buf, uint32_t reg_addr, uint32_t val)
{
    if (buf->capacity_dwords - buf->count_dwords < 3u)
        return NVMTL_ICB_ERR_OVERFLOW;
    (void)pm4_push(buf, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG, 2u));
    (void)pm4_push(buf, NVMTL_ICB_UCFG_IDX(reg_addr));
    (void)pm4_push(buf, val);
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status pm4_emit_ucfg_reg_idx(nvmtl_icb_pm4_buf *buf, uint32_t reg_addr,
                                              uint32_t index_val, uint32_t val)
{
    if (buf->capacity_dwords - buf->count_dwords < 3u)
        return NVMTL_ICB_ERR_OVERFLOW;
    (void)pm4_push(buf, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG_IDX, 2u));
    (void)pm4_push(buf, NVMTL_ICB_UCFG_IDX(reg_addr) | ((index_val & 0xFu) << 28));
    (void)pm4_push(buf, val);
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status pm4_emit_compute_barrier(nvmtl_icb_pm4_buf *buf)
{
    /* EVENT_WRITE(CS_PARTIAL_FLUSH, 2 dwords) + ACQUIRE_MEM(GCR=0xC381, 8 dwords) = 10 dwords */
    if (buf->capacity_dwords - buf->count_dwords < 10u)
        return NVMTL_ICB_ERR_OVERFLOW;
    (void)pm4_push(buf, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_EVENT_WRITE, 1u));
    (void)pm4_push(buf, NVMTL_ICB_EVENT_CS_PARTIAL_FLUSH);

    (void)pm4_push(buf, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_ACQUIRE_MEM, 7u));
    (void)pm4_push(buf, 0u);
    (void)pm4_push(buf, 0xFFFFFFFFu);
    (void)pm4_push(buf, 0x00FFFFFFu);
    (void)pm4_push(buf, 0u);
    (void)pm4_push(buf, 0u);
    (void)pm4_push(buf, NVMTL_ICB_ACQUIRE_POLL_INTERVAL);
    (void)pm4_push(buf, NVMTL_ICB_ACQUIRE_GCR_CNTL);
    return NVMTL_ICB_OK;
}

static nvmtl_icb_status pm4_emit_buffer_table(nvmtl_icb_pm4_buf *buf, uint32_t user_data_base_reg,
                                              uint32_t new_mask,
                                              const nvmtl_icb_buffer_bind new_bufs[NVMTL_ICB_MAX_BUFFER_BINDS],
                                              uint32_t *cur_mask,
                                              nvmtl_icb_buffer_bind cur_bufs[NVMTL_ICB_MAX_BUFFER_BINDS],
                                              uint32_t *updates_counter)
{
    for (uint32_t i = 0u; i < NVMTL_ICB_MAX_BUFFER_BINDS; i++) {
        uint32_t bit = (1u << i);
        if ((new_mask & bit) == 0u) continue;
        if ((*cur_mask & bit) != 0u &&
            cur_bufs[i].gpu_va == new_bufs[i].gpu_va &&
            cur_bufs[i].offset == new_bufs[i].offset) {
            continue;
        }
        uint64_t eff = 0ull;
        if (!icb_va_add_checked(new_bufs[i].gpu_va, new_bufs[i].offset, 4ull, &eff))
            return NVMTL_ICB_ERR_ALIGN;
        uint32_t words[2] = { (uint32_t)(eff & 0xFFFFFFFFull), (uint32_t)(eff >> 32) };
        nvmtl_icb_status st = pm4_emit_sh_reg_seq(buf, user_data_base_reg + i * 8u, words, 2u);
        if (st != NVMTL_ICB_OK) return st;
        cur_bufs[i] = new_bufs[i];
        *cur_mask |= bit;
        if (updates_counter) (*updates_counter)++;
    }
    return NVMTL_ICB_OK;
}

/* ---- Lifecycle API --------------------------------------------------------------------------------------------- */

nvmtl_icb_status nvmtl_icb_create(const nvmtl_icb_descriptor *desc, nvmtl_native_icb **out_icb)
{
    if (!desc || !out_icb) return NVMTL_ICB_ERR_ARG;
    *out_icb = NULL;

    if (desc->command_types == 0u || (desc->command_types & ~NVMTL_ICB_CMD_TYPE_KNOWN_MASK) != 0u)
        return NVMTL_ICB_ERR_ARG;
    if (desc->max_command_count == 0u || desc->max_command_count > NVMTL_ICB_MAX_COMMANDS)
        return NVMTL_ICB_ERR_RANGE;
    if (desc->inherit_pipeline_state > 1u || desc->inherit_buffers > 1u)
        return NVMTL_ICB_ERR_ARG;

    if (desc->max_vertex_buffer_bind_count > NVMTL_ICB_MAX_BUFFER_BINDS ||
        desc->max_fragment_buffer_bind_count > NVMTL_ICB_MAX_BUFFER_BINDS ||
        desc->max_kernel_buffer_bind_count > NVMTL_ICB_MAX_BUFFER_BINDS)
        return NVMTL_ICB_ERR_RANGE;

    if (desc->inherit_buffers) {
        if (desc->max_vertex_buffer_bind_count != 0u ||
            desc->max_fragment_buffer_bind_count != 0u ||
            desc->max_kernel_buffer_bind_count != 0u)
            return NVMTL_ICB_ERR_INHERIT;
    }

    if ((desc->command_types & NVMTL_ICB_CMD_TYPE_RENDER_MASK) == 0u &&
        (desc->max_vertex_buffer_bind_count != 0u || desc->max_fragment_buffer_bind_count != 0u))
        return NVMTL_ICB_ERR_ARG;
    if ((desc->command_types & NVMTL_ICB_CMD_TYPE_COMPUTE_MASK) == 0u &&
        desc->max_kernel_buffer_bind_count != 0u)
        return NVMTL_ICB_ERR_ARG;

    /* Overflow-checked allocation size */
    size_t count = (size_t)desc->max_command_count;
    if (count > SIZE_MAX / sizeof(nvmtl_icb_cmd_slot))
        return NVMTL_ICB_ERR_NOMEM;
    size_t bytes = count * sizeof(nvmtl_icb_cmd_slot);

    nvmtl_native_icb *icb = (nvmtl_native_icb *)calloc(1u, sizeof(*icb));
    if (!icb) return NVMTL_ICB_ERR_NOMEM;

    void *raw_slots = NULL;
    if (posix_memalign(&raw_slots, NVMTL_ICB_SLOT_ALIGN, bytes) != 0 || !raw_slots) {
        free(icb);
        return NVMTL_ICB_ERR_NOMEM;
    }
    memset(raw_slots, 0, bytes);

    icb->desc = *desc;
    icb->slots = (nvmtl_icb_cmd_slot *)raw_slots;
    *out_icb = icb;
    return NVMTL_ICB_OK;
}

void nvmtl_icb_destroy(nvmtl_native_icb *icb)
{
    if (!icb) return;
    free(icb->slots);
    free(icb);
}

const nvmtl_icb_descriptor *nvmtl_icb_get_descriptor(const nvmtl_native_icb *icb)
{
    return icb ? &icb->desc : NULL;
}

uint32_t nvmtl_icb_get_command_count(const nvmtl_native_icb *icb)
{
    return icb ? icb->desc.max_command_count : 0u;
}

const nvmtl_icb_cmd_slot *nvmtl_icb_get_slot(const nvmtl_native_icb *icb, uint32_t index)
{
    if (!icb || index >= icb->desc.max_command_count) return NULL;
    return &icb->slots[index];
}

/* ---- Range reset ----------------------------------------------------------------------------------------------- */

nvmtl_icb_status nvmtl_icb_reset_range(nvmtl_native_icb *icb, uint32_t start, uint32_t count)
{
    if (!icb) return NVMTL_ICB_ERR_ARG;
    if (!icb_range_valid(icb->desc.max_command_count, start, count))
        return NVMTL_ICB_ERR_RANGE;
    if (count == 0u) return NVMTL_ICB_OK;

    memset(&icb->slots[start], 0, (size_t)count * sizeof(nvmtl_icb_cmd_slot));
    return NVMTL_ICB_OK;
}

/* ---- Slot encoders --------------------------------------------------------------------------------------------- */

nvmtl_icb_status nvmtl_icb_encode_draw(nvmtl_native_icb *icb, uint32_t slot_index,
                                       const nvmtl_icb_draw_params *params)
{
    if (!icb || !params) return NVMTL_ICB_ERR_ARG;
    if (slot_index >= icb->desc.max_command_count) return NVMTL_ICB_ERR_RANGE;
    if ((icb->desc.command_types & NVMTL_ICB_CMD_TYPE_DRAW) == 0u)
        return NVMTL_ICB_ERR_CMD_MASK;

    if (!icb_prim_valid((uint32_t)params->prim_type)) return NVMTL_ICB_ERR_ARG;
    if (params->vertex_count == 0u || params->instance_count == 0u) return NVMTL_ICB_ERR_ARG;

    nvmtl_icb_cmd_slot tmp;
    memset(&tmp, 0, sizeof(tmp));

    if (icb->desc.inherit_pipeline_state) {
        if (params->pipeline != NULL) return NVMTL_ICB_ERR_INHERIT;
    } else {
        if (params->pipeline == NULL) return NVMTL_ICB_ERR_INHERIT;
        nvmtl_icb_status pst = icb_validate_pipeline(params->pipeline, 0);
        if (pst != NVMTL_ICB_OK) return pst;
        tmp.has_pipeline = 1u;
        tmp.pipeline = *params->pipeline;
    }

    nvmtl_icb_status bst = icb_copy_buffers(params->vertex_buffers, params->vertex_buffer_count,
                                            icb->desc.inherit_buffers,
                                            icb->desc.max_vertex_buffer_bind_count,
                                            tmp.vertex_buffers, &tmp.vertex_buf_mask);
    if (bst != NVMTL_ICB_OK) return bst;

    bst = icb_copy_buffers(params->fragment_buffers, params->fragment_buffer_count,
                           icb->desc.inherit_buffers,
                           icb->desc.max_fragment_buffer_bind_count,
                           tmp.fragment_buffers, &tmp.fragment_buf_mask);
    if (bst != NVMTL_ICB_OK) return bst;

    tmp.opcode = NVMTL_ICB_SLOT_DRAW;
    tmp.prim_type = (uint32_t)params->prim_type;
    tmp.vertex_or_index_count = params->vertex_count;
    tmp.instance_count = params->instance_count;
    tmp.first_vertex = params->vertex_start;
    tmp.base_instance = params->base_instance;

    icb->slots[slot_index] = tmp;
    return NVMTL_ICB_OK;
}

nvmtl_icb_status nvmtl_icb_encode_draw_indexed(nvmtl_native_icb *icb, uint32_t slot_index,
                                               const nvmtl_icb_draw_indexed_params *params)
{
    if (!icb || !params) return NVMTL_ICB_ERR_ARG;
    if (slot_index >= icb->desc.max_command_count) return NVMTL_ICB_ERR_RANGE;
    if ((icb->desc.command_types & NVMTL_ICB_CMD_TYPE_DRAW_INDEXED) == 0u)
        return NVMTL_ICB_ERR_CMD_MASK;

    if (!icb_prim_valid((uint32_t)params->prim_type)) return NVMTL_ICB_ERR_ARG;
    if (!icb_index_type_valid((uint32_t)params->index_type)) return NVMTL_ICB_ERR_ARG;
    if (params->index_count == 0u || params->instance_count == 0u) return NVMTL_ICB_ERR_ARG;
    if (params->index_buffer_max_indices < params->index_count) return NVMTL_ICB_ERR_RANGE;

    uint64_t idx_align = (params->index_type == NVMTL_ICB_INDEX_UINT32) ? 4ull : 2ull;
    if (!icb_va_add_checked(params->index_buffer_va, params->index_buffer_offset, idx_align, NULL))
        return NVMTL_ICB_ERR_ALIGN;

    nvmtl_icb_cmd_slot tmp;
    memset(&tmp, 0, sizeof(tmp));

    if (icb->desc.inherit_pipeline_state) {
        if (params->pipeline != NULL) return NVMTL_ICB_ERR_INHERIT;
    } else {
        if (params->pipeline == NULL) return NVMTL_ICB_ERR_INHERIT;
        nvmtl_icb_status pst = icb_validate_pipeline(params->pipeline, 0);
        if (pst != NVMTL_ICB_OK) return pst;
        tmp.has_pipeline = 1u;
        tmp.pipeline = *params->pipeline;
    }

    nvmtl_icb_status bst = icb_copy_buffers(params->vertex_buffers, params->vertex_buffer_count,
                                            icb->desc.inherit_buffers,
                                            icb->desc.max_vertex_buffer_bind_count,
                                            tmp.vertex_buffers, &tmp.vertex_buf_mask);
    if (bst != NVMTL_ICB_OK) return bst;

    bst = icb_copy_buffers(params->fragment_buffers, params->fragment_buffer_count,
                           icb->desc.inherit_buffers,
                           icb->desc.max_fragment_buffer_bind_count,
                           tmp.fragment_buffers, &tmp.fragment_buf_mask);
    if (bst != NVMTL_ICB_OK) return bst;

    tmp.opcode = NVMTL_ICB_SLOT_DRAW_INDEXED;
    tmp.prim_type = (uint32_t)params->prim_type;
    tmp.index_type = (uint32_t)params->index_type;
    tmp.vertex_or_index_count = params->index_count;
    tmp.instance_count = params->instance_count;
    tmp.base_vertex = params->base_vertex;
    tmp.base_instance = params->base_instance;
    tmp.index_max_count = params->index_buffer_max_indices;
    tmp.index_buffer_va = params->index_buffer_va;
    tmp.index_buffer_offset = params->index_buffer_offset;

    icb->slots[slot_index] = tmp;
    return NVMTL_ICB_OK;
}

nvmtl_icb_status nvmtl_icb_encode_dispatch(nvmtl_native_icb *icb, uint32_t slot_index,
                                           const nvmtl_icb_dispatch_params *params)
{
    if (!icb || !params) return NVMTL_ICB_ERR_ARG;
    if (slot_index >= icb->desc.max_command_count) return NVMTL_ICB_ERR_RANGE;

    uint32_t required_mask = params->use_thread_dims
                                 ? NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS
                                 : NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH;
    if ((icb->desc.command_types & required_mask) == 0u)
        return NVMTL_ICB_ERR_CMD_MASK;

    /* Validate threadgroup dimensions against GFX11 limits (1..1024 per axis, product <= 1024) */
    uint64_t tg_prod = 1ull;
    for (int i = 0; i < 3; i++) {
        if (params->tg_size[i] == 0u || params->tg_size[i] > NVMTL_ICB_GFX11_MAX_TG_DIM)
            return NVMTL_ICB_ERR_ARG;
        tg_prod *= (uint64_t)params->tg_size[i];
    }
    if (tg_prod > NVMTL_ICB_GFX11_MAX_TG_INVOCATIONS)
        return NVMTL_ICB_ERR_ARG;

    if (params->indirect) {
        if (params->use_thread_dims) return NVMTL_ICB_ERR_ARG;
        if (!icb_va_add_checked(params->indirect_args_va, (uint64_t)params->indirect_args_offset, 4ull, NULL))
            return NVMTL_ICB_ERR_ALIGN;
    } else {
        if (params->grid_or_threads[0] == 0u ||
            params->grid_or_threads[1] == 0u ||
            params->grid_or_threads[2] == 0u)
            return NVMTL_ICB_ERR_ARG;
    }

    nvmtl_icb_cmd_slot tmp;
    memset(&tmp, 0, sizeof(tmp));

    if (icb->desc.inherit_pipeline_state) {
        if (params->pipeline != NULL) return NVMTL_ICB_ERR_INHERIT;
    } else {
        if (params->pipeline == NULL) return NVMTL_ICB_ERR_INHERIT;
        nvmtl_icb_status pst = icb_validate_pipeline(params->pipeline, 1);
        if (pst != NVMTL_ICB_OK) return pst;
        tmp.has_pipeline = 1u;
        tmp.pipeline = *params->pipeline;
    }

    nvmtl_icb_status bst = icb_copy_buffers(params->kernel_buffers, params->kernel_buffer_count,
                                            icb->desc.inherit_buffers,
                                            icb->desc.max_kernel_buffer_bind_count,
                                            tmp.kernel_buffers, &tmp.kernel_buf_mask);
    if (bst != NVMTL_ICB_OK) return bst;

    if (params->indirect) {
        tmp.opcode = NVMTL_ICB_SLOT_DISPATCH_INDIRECT;
        tmp.indirect_args_va = params->indirect_args_va;
        tmp.indirect_args_offset = params->indirect_args_offset;
    } else if (params->use_thread_dims) {
        /* Compute ceiling workgroup count for partial threadgroup dispatch */
        tmp.opcode = NVMTL_ICB_SLOT_DISPATCH_THREADS;
        uint64_t gx = ((uint64_t)params->grid_or_threads[0] + (uint64_t)params->tg_size[0] - 1ull) /
                      (uint64_t)params->tg_size[0];
        uint64_t gy = ((uint64_t)params->grid_or_threads[1] + (uint64_t)params->tg_size[1] - 1ull) /
                      (uint64_t)params->tg_size[1];
        uint64_t gz = ((uint64_t)params->grid_or_threads[2] + (uint64_t)params->tg_size[2] - 1ull) /
                      (uint64_t)params->tg_size[2];
        if (gx > UINT32_MAX || gy > UINT32_MAX || gz > UINT32_MAX)
            return NVMTL_ICB_ERR_ARG;
        tmp.grid_x = (uint32_t)gx;
        tmp.grid_y = (uint32_t)gy;
        tmp.grid_z = (uint32_t)gz;
    } else {
        tmp.opcode = NVMTL_ICB_SLOT_DISPATCH;
        tmp.grid_x = params->grid_or_threads[0];
        tmp.grid_y = params->grid_or_threads[1];
        tmp.grid_z = params->grid_or_threads[2];
    }

    tmp.tg_x = params->tg_size[0];
    tmp.tg_y = params->tg_size[1];
    tmp.tg_z = params->tg_size[2];

    icb->slots[slot_index] = tmp;
    return NVMTL_ICB_OK;
}

/* ---- Range optimization ---------------------------------------------------------------------------------------- */

nvmtl_icb_status nvmtl_icb_optimize_range(nvmtl_native_icb *icb, uint32_t start, uint32_t count,
                                          nvmtl_icb_opt_stats *stats_out)
{
    if (!icb) return NVMTL_ICB_ERR_ARG;
    if (!icb_range_valid(icb->desc.max_command_count, start, count))
        return NVMTL_ICB_ERR_RANGE;

    nvmtl_icb_opt_stats st;
    memset(&st, 0, sizeof(st));
    st.slots_scanned = count;

    int have_prev = 0;
    int prev_is_compute = 0;
    nvmtl_icb_pipeline_ref prev_pipe;
    memset(&prev_pipe, 0, sizeof(prev_pipe));
    int have_prev_pipe = 0;

    uint32_t prev_vbuf_mask = 0u, prev_fbuf_mask = 0u, prev_kbuf_mask = 0u;
    nvmtl_icb_buffer_bind prev_vbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind prev_fbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind prev_kbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    memset(prev_vbufs, 0, sizeof(prev_vbufs));
    memset(prev_fbufs, 0, sizeof(prev_fbufs));
    memset(prev_kbufs, 0, sizeof(prev_kbufs));

    int have_prev_prim = 0;
    uint32_t prev_prim = 0u;
    int have_prev_index = 0;
    uint32_t prev_index = 0u;

    for (uint32_t i = 0u; i < count; i++) {
        nvmtl_icb_cmd_slot *slot = &icb->slots[start + i];
        slot->opt_flags = 0u;

        if (slot->opcode == NVMTL_ICB_SLOT_EMPTY) {
            st.empty_slots++;
            continue;
        }

        st.active_slots++;
        int is_compute = icb_slot_is_compute(slot->opcode);

        /* Reset cross-domain tracking if stream switches render <-> compute */
        if (have_prev && is_compute != prev_is_compute) {
            have_prev_pipe = 0;
            prev_vbuf_mask = 0u;
            prev_fbuf_mask = 0u;
            prev_kbuf_mask = 0u;
            have_prev_prim = 0;
            have_prev_index = 0;
        }
        have_prev = 1;
        prev_is_compute = is_compute;

        if (slot->has_pipeline) {
            if (have_prev_pipe && icb_pipelines_equal(&prev_pipe, &slot->pipeline, is_compute)) {
                slot->opt_flags |= NVMTL_ICB_OPT_SKIP_PIPELINE;
                st.redundant_pipelines_elided++;
            } else {
                prev_pipe = slot->pipeline;
                have_prev_pipe = 1;
            }
        }

        if (is_compute) {
            if (slot->kernel_buf_mask != 0u) {
                if (icb_buf_sets_equal(prev_kbuf_mask, prev_kbufs,
                                       slot->kernel_buf_mask, slot->kernel_buffers)) {
                    slot->opt_flags |= NVMTL_ICB_OPT_SKIP_KERNEL_BUFFERS;
                    st.redundant_buffer_sets_elided++;
                } else {
                    prev_kbuf_mask = slot->kernel_buf_mask;
                    memcpy(prev_kbufs, slot->kernel_buffers, sizeof(prev_kbufs));
                }
            }
        } else {
            if (slot->vertex_buf_mask != 0u) {
                if (icb_buf_sets_equal(prev_vbuf_mask, prev_vbufs,
                                       slot->vertex_buf_mask, slot->vertex_buffers)) {
                    slot->opt_flags |= NVMTL_ICB_OPT_SKIP_VERTEX_BUFFERS;
                    st.redundant_buffer_sets_elided++;
                } else {
                    prev_vbuf_mask = slot->vertex_buf_mask;
                    memcpy(prev_vbufs, slot->vertex_buffers, sizeof(prev_vbufs));
                }
            }
            if (slot->fragment_buf_mask != 0u) {
                if (icb_buf_sets_equal(prev_fbuf_mask, prev_fbufs,
                                       slot->fragment_buf_mask, slot->fragment_buffers)) {
                    slot->opt_flags |= NVMTL_ICB_OPT_SKIP_FRAGMENT_BUFFERS;
                    st.redundant_buffer_sets_elided++;
                } else {
                    prev_fbuf_mask = slot->fragment_buf_mask;
                    memcpy(prev_fbufs, slot->fragment_buffers, sizeof(prev_fbufs));
                }
            }
            if (have_prev_prim && prev_prim == slot->prim_type) {
                slot->opt_flags |= NVMTL_ICB_OPT_SKIP_PRIM_TYPE;
                st.redundant_prim_types_elided++;
            } else {
                prev_prim = slot->prim_type;
                have_prev_prim = 1;
            }
            if (slot->opcode == NVMTL_ICB_SLOT_DRAW_INDEXED) {
                if (have_prev_index && prev_index == slot->index_type) {
                    slot->opt_flags |= NVMTL_ICB_OPT_SKIP_INDEX_TYPE;
                    st.redundant_index_types_elided++;
                } else {
                    prev_index = slot->index_type;
                    have_prev_index = 1;
                }
            }
        }
    }

    if (stats_out) *stats_out = st;
    return NVMTL_ICB_OK;
}

/* ---- GFX11 PM4 expansion --------------------------------------------------------------------------------------- */

nvmtl_icb_status nvmtl_icb_emit_pm4_range(const nvmtl_native_icb *icb, uint32_t start, uint32_t count,
                                          const nvmtl_icb_inherited_state *inherited_state,
                                          nvmtl_icb_pm4_buf *pm4_out,
                                          nvmtl_icb_emit_stats *stats_out)
{
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
    if (!icb || !inherited_state || !pm4_out || !pm4_out->dwords)
        return NVMTL_ICB_ERR_ARG;
    if (pm4_out->count_dwords > pm4_out->capacity_dwords)
        return NVMTL_ICB_ERR_ARG;
    if (inherited_state->pass_kind != NVMTL_ICB_PASS_RENDER &&
        inherited_state->pass_kind != NVMTL_ICB_PASS_COMPUTE)
        return NVMTL_ICB_ERR_ARG;
    if (!icb_range_valid(icb->desc.max_command_count, start, count))
        return NVMTL_ICB_ERR_RANGE;

    const int is_compute_pass = (inherited_state->pass_kind == NVMTL_ICB_PASS_COMPUTE);
    const size_t saved_count = pm4_out->count_dwords;

    /* Pre-flight validation pass (fail-closed before mutating output) */
    if (icb->desc.inherit_pipeline_state && count > 0u) {
        /* If there is at least one active slot and pipeline is inherited, encoder must supply valid pipeline */
        int any_active = 0;
        for (uint32_t i = 0u; i < count; i++) {
            if (icb->slots[start + i].opcode != NVMTL_ICB_SLOT_EMPTY) {
                any_active = 1;
                break;
            }
        }
        if (any_active) {
            if (!inherited_state->has_pipeline) return NVMTL_ICB_ERR_INHERIT;
            nvmtl_icb_status pst = icb_validate_pipeline(&inherited_state->pipeline, is_compute_pass);
            if (pst != NVMTL_ICB_OK) return pst;
        }
    }

    for (uint32_t i = 0u; i < count; i++) {
        const nvmtl_icb_cmd_slot *slot = &icb->slots[start + i];
        if (slot->opcode == NVMTL_ICB_SLOT_EMPTY) continue;
        if (is_compute_pass && !icb_slot_is_compute(slot->opcode))
            return NVMTL_ICB_ERR_MIXED_QUEUE;
        if (!is_compute_pass && !icb_slot_is_render(slot->opcode))
            return NVMTL_ICB_ERR_MIXED_QUEUE;
    }

    /* Track currently programmed hardware state so redundant transitions are elided */
    int cur_has_pipeline = inherited_state->has_pipeline ? 1 : 0;
    nvmtl_icb_pipeline_ref cur_pipeline = inherited_state->pipeline;

    uint32_t cur_vbuf_mask = inherited_state->vertex_buf_mask;
    uint32_t cur_fbuf_mask = inherited_state->fragment_buf_mask;
    uint32_t cur_kbuf_mask = inherited_state->kernel_buf_mask;
    nvmtl_icb_buffer_bind cur_vbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind cur_fbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    nvmtl_icb_buffer_bind cur_kbufs[NVMTL_ICB_MAX_BUFFER_BINDS];
    memcpy(cur_vbufs, inherited_state->vertex_buffers, sizeof(cur_vbufs));
    memcpy(cur_fbufs, inherited_state->fragment_buffers, sizeof(cur_fbufs));
    memcpy(cur_kbufs, inherited_state->kernel_buffers, sizeof(cur_kbufs));

    int cur_has_prim = 0;
    uint32_t cur_prim = 0u;
    int cur_has_index_type = 0;
    uint32_t cur_index_type = 0u;
    int cur_has_tg = 0;
    uint32_t cur_tg[3] = { 0u, 0u, 0u };
    uint32_t active_emitted = 0u;

    nvmtl_icb_emit_stats st;
    memset(&st, 0, sizeof(st));
    st.slots_processed = count;

    nvmtl_icb_status rc = NVMTL_ICB_OK;

    for (uint32_t i = 0u; i < count; i++) {
        const nvmtl_icb_cmd_slot *slot = &icb->slots[start + i];
        if (slot->opcode == NVMTL_ICB_SLOT_EMPTY) {
            st.empty_slots_skipped++;
            continue;
        }

        /* Optional inter-dispatch barrier on MEC when non-concurrent execution is requested */
        if (is_compute_pass && inherited_state->emit_compute_barriers && active_emitted > 0u) {
            rc = pm4_emit_compute_barrier(pm4_out);
            if (rc != NVMTL_ICB_OK) goto fail;
            st.barriers_emitted++;
        }

        /* Pipeline state emission (only if not inherited and changed) */
        if (!icb->desc.inherit_pipeline_state && slot->has_pipeline) {
            if (!cur_has_pipeline || !icb_pipelines_equal(&cur_pipeline, &slot->pipeline, is_compute_pass)) {
                if (is_compute_pass) {
                    uint64_t pgm = slot->pipeline.cs_isa_va >> 8;
                    uint32_t vals[2] = { (uint32_t)(pgm & 0xFFFFFFFFull), (uint32_t)(pgm >> 32) };
                    rc = pm4_emit_sh_reg_seq(pm4_out, NVMTL_ICB_R_COMPUTE_PGM_LO, vals, 2u);
                    if (rc != NVMTL_ICB_OK) goto fail;
                } else {
                    uint64_t vs_pgm = slot->pipeline.vs_isa_va >> 8;
                    uint32_t vs_vals[2] = { (uint32_t)(vs_pgm & 0xFFFFFFFFull), (uint32_t)(vs_pgm >> 32) };
                    rc = pm4_emit_sh_reg_seq(pm4_out, NVMTL_ICB_R_SPI_SHADER_PGM_LO_ES, vs_vals, 2u);
                    if (rc != NVMTL_ICB_OK) goto fail;

                    if (slot->pipeline.ps_isa_va != 0ull) {
                        uint64_t ps_pgm = slot->pipeline.ps_isa_va >> 8;
                        uint32_t ps_vals[2] = { (uint32_t)(ps_pgm & 0xFFFFFFFFull), (uint32_t)(ps_pgm >> 32) };
                        rc = pm4_emit_sh_reg_seq(pm4_out, NVMTL_ICB_R_SPI_SHADER_PGM_LO_PS, ps_vals, 2u);
                        if (rc != NVMTL_ICB_OK) goto fail;
                    }
                }
                cur_pipeline = slot->pipeline;
                cur_has_pipeline = 1;
                st.pipeline_updates_emitted++;
            }
        }

        if (is_compute_pass) {
            /* Kernel buffer bindings */
            if (!icb->desc.inherit_buffers && slot->kernel_buf_mask != 0u) {
                rc = pm4_emit_buffer_table(pm4_out, NVMTL_ICB_R_COMPUTE_USER_DATA_0,
                                           slot->kernel_buf_mask, slot->kernel_buffers,
                                           &cur_kbuf_mask, cur_kbufs, &st.buffer_updates_emitted);
                if (rc != NVMTL_ICB_OK) goto fail;
            }

            /* Threadgroup dimensions COMPUTE_NUM_THREAD_X/Y/Z */
            if (!cur_has_tg || cur_tg[0] != slot->tg_x || cur_tg[1] != slot->tg_y || cur_tg[2] != slot->tg_z) {
                uint32_t tgs[3] = { slot->tg_x, slot->tg_y, slot->tg_z };
                rc = pm4_emit_sh_reg_seq(pm4_out, NVMTL_ICB_R_COMPUTE_NUM_THREAD_X, tgs, 3u);
                if (rc != NVMTL_ICB_OK) goto fail;
                cur_tg[0] = slot->tg_x;
                cur_tg[1] = slot->tg_y;
                cur_tg[2] = slot->tg_z;
                cur_has_tg = 1;
            }

            uint32_t initiator = NVMTL_ICB_INIT_COMPUTE_SHADER_EN |
                                 NVMTL_ICB_INIT_FORCE_START_AT_000 |
                                 NVMTL_ICB_INIT_CS_W32_EN;
            if (slot->opcode == NVMTL_ICB_SLOT_DISPATCH_THREADS)
                initiator |= NVMTL_ICB_INIT_PARTIAL_TG_EN;

            if (slot->opcode == NVMTL_ICB_SLOT_DISPATCH_INDIRECT) {
                uint64_t eff_va = 0ull;
                if (!icb_va_add_checked(slot->indirect_args_va, (uint64_t)slot->indirect_args_offset, 4ull, &eff_va)) {
                    rc = NVMTL_ICB_ERR_ALIGN;
                    goto fail;
                }
                if (pm4_out->capacity_dwords - pm4_out->count_dwords < 4u) {
                    rc = NVMTL_ICB_ERR_OVERFLOW;
                    goto fail;
                }
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_DISPATCH_INDIRECT_HDR);
                (void)pm4_push(pm4_out, (uint32_t)(eff_va & 0xFFFFFFFFull));
                (void)pm4_push(pm4_out, (uint32_t)(eff_va >> 32));
                (void)pm4_push(pm4_out, initiator);
                st.dispatches_indirect_emitted++;
            } else {
                if (pm4_out->capacity_dwords - pm4_out->count_dwords < 5u) {
                    rc = NVMTL_ICB_ERR_OVERFLOW;
                    goto fail;
                }
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_DISPATCH_DIRECT_HDR);
                (void)pm4_push(pm4_out, slot->grid_x);
                (void)pm4_push(pm4_out, slot->grid_y);
                (void)pm4_push(pm4_out, slot->grid_z);
                (void)pm4_push(pm4_out, initiator);
                st.dispatches_direct_emitted++;
            }
        } else {
            /* Graphics draw slot */
            if (!icb->desc.inherit_buffers) {
                if (slot->vertex_buf_mask != 0u) {
                    rc = pm4_emit_buffer_table(pm4_out, NVMTL_ICB_R_SPI_SHADER_USER_DATA_GS0,
                                               slot->vertex_buf_mask, slot->vertex_buffers,
                                               &cur_vbuf_mask, cur_vbufs, &st.buffer_updates_emitted);
                    if (rc != NVMTL_ICB_OK) goto fail;
                }
                if (slot->fragment_buf_mask != 0u) {
                    rc = pm4_emit_buffer_table(pm4_out, NVMTL_ICB_R_SPI_SHADER_USER_DATA_PS0,
                                               slot->fragment_buf_mask, slot->fragment_buffers,
                                               &cur_fbuf_mask, cur_fbufs, &st.buffer_updates_emitted);
                    if (rc != NVMTL_ICB_OK) goto fail;
                }
            }

            if (!cur_has_prim || cur_prim != slot->prim_type) {
                rc = pm4_emit_ucfg_reg_idx(pm4_out, NVMTL_ICB_R_VGT_PRIMITIVE_TYPE,
                                           NVMTL_ICB_UCFG_IDX_PRIM_TYPE, slot->prim_type);
                if (rc != NVMTL_ICB_OK) goto fail;
                cur_prim = slot->prim_type;
                cur_has_prim = 1;
            }

            uint32_t indx_off = (slot->opcode == NVMTL_ICB_SLOT_DRAW_INDEXED)
                                    ? (uint32_t)slot->base_vertex
                                    : slot->first_vertex;
            rc = pm4_emit_ucfg_reg(pm4_out, NVMTL_ICB_R_GE_INDX_OFFSET, indx_off);
            if (rc != NVMTL_ICB_OK) goto fail;

            rc = pm4_emit_ucfg_reg(pm4_out, NVMTL_ICB_R_VGT_INSTANCE_BASE_ID, slot->base_instance);
            if (rc != NVMTL_ICB_OK) goto fail;

            if (slot->opcode == NVMTL_ICB_SLOT_DRAW) {
                if (pm4_out->capacity_dwords - pm4_out->count_dwords < 5u) {
                    rc = NVMTL_ICB_ERR_OVERFLOW;
                    goto fail;
                }
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_NUM_INSTANCES, 1u));
                (void)pm4_push(pm4_out, slot->instance_count);
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_DRAW_INDEX_AUTO, 2u));
                (void)pm4_push(pm4_out, slot->vertex_or_index_count);
                (void)pm4_push(pm4_out, NVMTL_ICB_DI_SRC_SEL_AUTO_INDEX);
                st.draws_emitted++;
            } else {
                uint32_t hw_idx_type = (slot->index_type == NVMTL_ICB_INDEX_UINT32)
                                           ? NVMTL_ICB_VGT_INDEX_32
                                           : NVMTL_ICB_VGT_INDEX_16;
                if (!cur_has_index_type || cur_index_type != slot->index_type) {
                    rc = pm4_emit_ucfg_reg_idx(pm4_out, NVMTL_ICB_R_VGT_INDEX_TYPE,
                                               NVMTL_ICB_UCFG_IDX_INDEX_TYPE, hw_idx_type);
                    if (rc != NVMTL_ICB_OK) goto fail;
                    cur_index_type = slot->index_type;
                    cur_has_index_type = 1;
                }
                uint64_t idx_align = (slot->index_type == NVMTL_ICB_INDEX_UINT32) ? 4ull : 2ull;
                uint64_t ibo_va = 0ull;
                if (!icb_va_add_checked(slot->index_buffer_va, slot->index_buffer_offset, idx_align, &ibo_va)) {
                    rc = NVMTL_ICB_ERR_ALIGN;
                    goto fail;
                }
                if (pm4_out->capacity_dwords - pm4_out->count_dwords < 8u) {
                    rc = NVMTL_ICB_ERR_OVERFLOW;
                    goto fail;
                }
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_NUM_INSTANCES, 1u));
                (void)pm4_push(pm4_out, slot->instance_count);
                (void)pm4_push(pm4_out, NVMTL_ICB_PKT3_HEADER(NVMTL_ICB_PKT3_OP_DRAW_INDEX_2, 5u));
                (void)pm4_push(pm4_out, slot->index_max_count);
                (void)pm4_push(pm4_out, (uint32_t)(ibo_va & 0xFFFFFFFFull));
                (void)pm4_push(pm4_out, (uint32_t)(ibo_va >> 32));
                (void)pm4_push(pm4_out, slot->vertex_or_index_count);
                (void)pm4_push(pm4_out, NVMTL_ICB_DI_SRC_SEL_DMA);
                st.draws_indexed_emitted++;
            }
        }
        active_emitted++;
    }

    st.dwords_emitted = pm4_out->count_dwords - saved_count;
    if (stats_out) *stats_out = st;
    return NVMTL_ICB_OK;

fail:
    pm4_out->count_dwords = saved_count;
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
    return rc;
}
