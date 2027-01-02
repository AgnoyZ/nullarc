/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_gfx_layout.c - Wave 10 (W10-NM3, Item 233): GFX11 graphics binding layout + invariant contract.
 * Pure C11, no allocation, no I/O, no device.
 */
#include "nvmtl_air_nir_gfx_layout.h"

#include <stdio.h>
#include <string.h>

static void gl_set_err(char *err, size_t err_len, const char *msg)
{
    if (!err || !err_len)
        return;
    if (!msg)
        msg = "";
    size_t n = strlen(msg);
    if (n >= err_len)
        n = err_len - 1u;
    memcpy(err, msg, n);
    err[n] = 0;
}

static int gl_fail(char *err, size_t err_len, const char *msg)
{
    gl_set_err(err, err_len, msg);
    return -1;
}

static int gl_spi_ps_input_valid(uint32_t v)
{
    if ((v & NVMTL_AIR_NIR_GFX_SPI_PS_BARYC_STIPPLE_MASK) == 0u)
        return 0;
    if ((v & NVMTL_AIR_NIR_GFX_SPI_PS_POS_W_FLOAT_ENA) != 0u &&
        (v & NVMTL_AIR_NIR_GFX_SPI_PS_PERSP_ANY_MASK) == 0u)
        return 0;
    return 1;
}

static int gl_check_ps_color_outputs(const nullarc_air_nir_graphics_result_t *r,
                                     char *err, size_t err_len)
{
    uint32_t active_targets = 0u;
    for (uint32_t rt = 0u; rt < 8u; rt++) {
        const uint32_t shift = rt * 4u;
        const uint32_t format = (r->spi_shader_col_format >> shift) & 0xFu;
        const uint32_t mask = (r->cb_shader_mask >> shift) & 0xFu;
        if ((format == 0u) != (mask == 0u))
            return gl_fail(err, err_len,
                           "PS SPI_SHADER_COL_FORMAT and CB_SHADER_MASK target nibbles disagree");
        if (format > 9u)
            return gl_fail(err, err_len, "PS SPI_SHADER_COL_FORMAT contains an invalid target encoding");
        if (format != 0u)
            active_targets++;
    }
    if (active_targets == 0u)
        return gl_fail(err, err_len, "PS SPI_SHADER_COL_FORMAT and CB_SHADER_MASK are zero");
    return 0;
}

int nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t *out_ge_pc_alloc)
{
    if (!out_ge_pc_alloc)
        return -1;
    const uint32_t late_alloc = (vs_rsrc4 >> 16) & 0x7Fu;
    if (late_alloc != 0u) {
        *out_ge_pc_alloc = NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_OVERSUB_EN |
                           NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_NUM_PC_LINES_255;
    } else {
        *out_ge_pc_alloc = 0u;
    }
    return 0;
}

int nvmtl_air_nir_gfx_layout_check_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t ge_pc_alloc,
                                               char *err, size_t err_len)
{
    uint32_t want = 0u;
    if (nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(vs_rsrc4, &want) != 0)
        return gl_fail(err, err_len, "VS GE_PC_ALLOC derivation failed");
    if (ge_pc_alloc != want) {
        char buf[160];
        snprintf(buf, sizeof buf,
                 "VS GE_PC_ALLOC 0x%08X disagrees with RSRC4.LATE_ALLOC_GS derivation (expected 0x%08X)",
                 ge_pc_alloc, want);
        return gl_fail(err, err_len, buf);
    }
    return 0;
}

static int gl_check_isa(const nullarc_air_nir_graphics_result_t *r, uint32_t stage,
                        char *err, size_t err_len)
{
    if (!r->isa || r->isa_bytes < 4u || (r->isa_bytes & 3u) != 0u)
        return gl_fail(err, err_len, "graphics ISA is missing, too short or not 4-byte aligned");
    const uint32_t *words = (const uint32_t *)(const void *)r->isa;
    const size_t ndw = r->isa_bytes / 4u;
    if (words[ndw - 1u] != NVMTL_AIR_NIR_GFX_S_ENDPGM)
        return gl_fail(err, err_len, "graphics ISA does not end in s_endpgm");
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        if (r->isa_bytes < 8u)
            return gl_fail(err, err_len, "VS ISA is too short for the NGG-VS s[0:1] prefix");
        /* Invariant 1 is defined for the live-verified fixed NGG-VS binding form (one UBO BDA at
         * USER_DATA_GS[0:1], attribute ring at [2:5]): its prologue starts with the s[0:1] ring_offsets copy
         * (0xBE8E010C). Wider layouts (multi-buffer / inline scalar / vertex-input descriptor table) legitimately
         * allocate ring-offset copies into different SGPRs, so the exact first dword no longer applies; the G2
         * runtime's own validate_vs() keeps the strict check for the fixed live form. */
        int has_vertex_input_table = 0;
        int has_base_instance_slot = 0;
        for (uint32_t i = 0; i < r->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
            if (r->arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE)
                has_vertex_input_table = 1;
            if (r->arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE)
                has_base_instance_slot = 1;
        }
        const int classic_ngg = !has_vertex_input_table && !has_base_instance_slot && !r->has_textures &&
                                r->n_buffers <= 1u && r->n_scalars == 0u && r->vs_param_exports > 0u &&
                                r->attr_ring_sgpr_offset == 2u;
        if (classic_ngg && words[0] != NVMTL_AIR_NIR_GFX_NGG_VS_SGPR_PREFIX_DW0)
            return gl_fail(err, err_len, "NGG-VS ISA missing s[0:1] ring_offsets prefix (0xBE8E010C)");
    } else {
        for (size_t i = 0; i < ndw; i++) {
            if (words[i] == NVMTL_AIR_NIR_GFX_UNCONDITIONAL_DISCARD_DW)
                return gl_fail(err, err_len, "PS ISA contains unconditional discard (exec_lo = 0)");
        }
    }
    return 0;
}

static int gl_check_stage_invariants(const nullarc_air_nir_graphics_result_t *r, uint32_t stage,
                                     nvmtl_air_nir_gfx_layout_info *info,
                                     char *err, size_t err_len)
{
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        if (r->vs_param_exports > 32u)
            return gl_fail(err, err_len, "VS varying exports exceed 32");
        if (r->vs_param_exports > 0u) {
            if (!r->vs_has_attr_ring)
                return gl_fail(err, err_len, "VS exports varyings without GFX11 attribute ring");
            if (r->attr_ring_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
                return gl_fail(err, err_len, "VS attr_ring_sgpr_offset is missing for varying exports");
        } else if (r->vs_has_attr_ring || r->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE) {
            return gl_fail(err, err_len, "VS declares attribute ring without varying exports");
        }
        if (r->desc_table_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE && !r->has_textures)
            return gl_fail(err, err_len, "VS declares Set-0 descriptor table without textures");
        uint32_t ge = 0u;
        if (nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(r->rsrc4, &ge) != 0)
            return gl_fail(err, err_len, "VS GE_PC_ALLOC derivation from RSRC4 failed");
        if (info)
            info->ge_pc_alloc = ge;
        return 0;
    }

    /* Fragment shader hardware invariants (invariants 2 and 5 plus GFX11 output/discard parity). */
    if (!gl_spi_ps_input_valid(r->spi_ps_input_ena))
        return gl_fail(err, err_len, "PS SPI_PS_INPUT_ENA violates the Mesa GFX11 invariant");
    if (!gl_spi_ps_input_valid(r->spi_ps_input_addr))
        return gl_fail(err, err_len, "PS SPI_PS_INPUT_ADDR violates the Mesa GFX11 invariant");
    if ((r->spi_ps_in_control & NVMTL_AIR_NIR_GFX_SPI_PS_IN_CONTROL_W32) == 0u)
        return gl_fail(err, err_len, "PS SPI_PS_IN_CONTROL missing PS_W32_EN");
    if (gl_check_ps_color_outputs(r, err, err_len) != 0)
        return -1;
    if (r->spi_ps_input_cntl_count > NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL)
        return gl_fail(err, err_len, "PS SPI_PS_INPUT_CNTL count exceeds 32");
    /* SPI_BARYC_CNTL follows the shared GFX11 1x whitelist (nvmtl_gfx11_spi_baryc.h): SAMPLE (0x00020000) is
     * always valid; CENTER (0x00000000) is valid only when the PS enables POS_x/y/z/w_FLOAT_ENA (0x00000F00)
     * for interpolated inputs (a PS with no interpolated inputs keeps the safe {0, 0x00020000} policy).
     * CENTROID, reserved, POS_FLOAT_ULC (bit 20), FRONT_FACE_ALL_BITS (bit 24) and any other bit fail closed. */
    if (r->num_inputs > 0u) {
        const int addr_ok = (r->spi_baryc_cntl != NVMTL_GFX11_SPI_BARYC_CENTER) ||
                            ((r->spi_ps_input_addr & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u);
        if (!nvmtl_gfx11_spi_baryc_valid(r->spi_baryc_cntl, r->spi_ps_input_ena) || !addr_ok) {
            char buf[192];
            snprintf(buf, sizeof buf,
                     "PS SPI_BARYC_CNTL=0x%08x invalid for SPI_PS_INPUT_ENA=0x%08x "
                     "(allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA)",
                     r->spi_baryc_cntl, r->spi_ps_input_ena);
            return gl_fail(err, err_len, buf);
        }
    } else if (!nvmtl_gfx11_spi_baryc_valid_1x_raw(r->spi_baryc_cntl)) {
        char buf[192];
        snprintf(buf, sizeof buf,
                 "PS SPI_BARYC_CNTL=0x%08x invalid for SPI_PS_INPUT_ENA=0x%08x "
                 "(allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA)",
                 r->spi_baryc_cntl, r->spi_ps_input_ena);
        return gl_fail(err, err_len, buf);
    }
    if ((r->db_shader_control & NVMTL_AIR_NIR_GFX_DB_SHADER_Z_ORDER_MASK) !=
        NVMTL_AIR_NIR_GFX_DB_SHADER_Z_ORDER_EARLY_LATE)
        return gl_fail(err, err_len, "PS DB_SHADER_CONTROL Z_ORDER is not EARLY_Z_THEN_LATE_Z");
    if (r->has_discard > 1u)
        return gl_fail(err, err_len, "PS has_discard is not boolean");
    if (((r->db_shader_control & NVMTL_AIR_NIR_GFX_DB_SHADER_KILL_ENABLE) != 0u) !=
        (r->has_discard != 0u))
        return gl_fail(err, err_len, "PS DB_SHADER_CONTROL KILL_ENABLE disagrees with has_discard");
    if (r->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE)
        return gl_fail(err, err_len, "PS declares a VS attribute ring offset");
    return 0;
}

static int gl_mark_sgpr(uint32_t *mask, uint32_t offset, uint32_t words, uint32_t user_sgprs,
                        const char *what, char *err, size_t err_len)
{
    if (words == 0u || words > NVMTL_AIR_NIR_GFX_MAX_USER_SGPRS || offset >= user_sgprs ||
        offset + words > user_sgprs) {
        char buf[160];
        snprintf(buf, sizeof buf, "%s SGPR range [%u..%u) exceeds user_sgprs=%u", what, offset,
                 offset + words, user_sgprs);
        return gl_fail(err, err_len, buf);
    }
    const uint32_t bits = ((words == 32u) ? 0xFFFFFFFFu : ((1u << words) - 1u)) << offset;
    if ((*mask & bits) != 0u) {
        char buf[160];
        snprintf(buf, sizeof buf, "%s SGPR range [%u..%u) overlaps another USER_DATA slot", what, offset,
                 offset + words);
        return gl_fail(err, err_len, buf);
    }
    *mask |= bits;
    return 0;
}

static int gl_validate_direct(const nullarc_air_nir_graphics_result_t *r, uint32_t stage,
                              uint32_t max_buffers, uint32_t max_scalars,
                              nvmtl_air_nir_gfx_layout_info *info,
                              char *err, size_t err_len)
{
    uint32_t mask = 0u;
    uint64_t seen_b = 0u, seen_s = 0u;
    uint32_t seen_desc = 0u, seen_vi = 0u;
    uint32_t seen_bi = 0u;
    uint32_t n_seen_b = 0u;
    uint32_t buf_off[NVMTL_AIR_NIR_GFX_MAX_BUFFERS];
    uint32_t sc_off[NVMTL_AIR_NIR_GFX_MAX_SCALARS];
    for (uint32_t i = 0; i < NVMTL_AIR_NIR_GFX_MAX_BUFFERS; i++)
        buf_off[i] = NVMTL_AIR_NIR_GFX_SGPR_NONE;
    for (uint32_t i = 0; i < NVMTL_AIR_NIR_GFX_MAX_SCALARS; i++)
        sc_off[i] = NVMTL_AIR_NIR_GFX_SGPR_NONE;

    for (uint32_t i = 0; i < r->n_arg_slots; i++) {
        const nullarc_air_nir_arg_slot *s = &r->arg_slots[i];
        if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
            /* Wave 18B (Item 272): accept sparse Metal [[buffer(N)]] indices 0..30 (dense compiler slots
             * map to compact G2 BDA slots 0..n-1). The declared buffer count stays capped at max_buffers. */
            if (s->index >= NULLARC_AIR_NIR_MAX_BUFFERS || (seen_b & (1ull << s->index)) != 0u)
                return gl_fail(err, err_len, "direct buffer slot index is out of range or duplicated");
            if (n_seen_b >= max_buffers || n_seen_b >= NVMTL_AIR_NIR_GFX_MAX_BUFFERS)
                return gl_fail(err, err_len,
                               "direct buffer slot count exceeds the compact G2 BDA slot limit (max 8)");
            if (s->size != 2u)
                return gl_fail(err, err_len, "direct buffer BDA slot width must be 2 words");
            seen_b |= 1ull << s->index;
            buf_off[n_seen_b] = s->offset;
            n_seen_b++;
            if (gl_mark_sgpr(&mask, s->offset, 2u, r->user_sgprs, "buffer BDA", err, err_len) != 0)
                return -1;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
            if (s->index >= r->n_scalars || s->index >= max_scalars || (seen_s & (1ull << s->index)) != 0u)
                return gl_fail(err, err_len, "direct scalar slot index is out of range or duplicated");
            if (s->size != 1u && s->size != 2u)
                return gl_fail(err, err_len, "direct inline scalar slot width must be 1 or 2 words");
            seen_s |= 1ull << s->index;
            sc_off[s->index] = s->offset;
            if (gl_mark_sgpr(&mask, s->offset, s->size, r->user_sgprs, "inline scalar", err, err_len) != 0)
                return -1;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
            if (!r->has_textures || s->index != 0u || seen_desc != 0u)
                return gl_fail(err, err_len, "direct descriptor-table slot is unexpected or duplicated");
            if (s->size != 2u || s->offset != r->desc_table_sgpr_offset)
                return gl_fail(err, err_len, "direct descriptor-table slot width or offset disagrees with metadata");
            seen_desc = 1u;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE) {
            if (stage != NULLARC_AIR_NIR_STAGE_VERTEX || s->index != 0u || seen_vi != 0u)
                return gl_fail(err, err_len, "direct vertex-input table slot is unexpected or duplicated");
            if (s->size != 2u)
                return gl_fail(err, err_len, "direct vertex-input table slot width must be 2 words");
            if (gl_mark_sgpr(&mask, s->offset, 2u, r->user_sgprs, "vertex-input table", err, err_len) != 0)
                return -1;
            seen_vi = 1u;
            if (info)
                info->vertex_input_sgpr_offset = s->offset;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE) {
            if (s->index != 0u || seen_bi != 0u)
                return gl_fail(err, err_len, "direct base_instance slot is unexpected or duplicated");
            const uint32_t want_words = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 2u : 1u;
            if (s->size != want_words)
                return gl_fail(err, err_len,
                               "direct base_instance slot width disagrees with the stage (VS 2 / PS 1)");
            if (gl_mark_sgpr(&mask, s->offset, s->size, r->user_sgprs, "base_instance", err, err_len) != 0)
                return -1;
            seen_bi = 1u;
            if (info)
                info->base_instance_sgpr_offset = s->offset;
        } else {
            return gl_fail(err, err_len, "direct argument slot has an unknown kind");
        }
    }

    const int has_attr = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) && r->vs_has_attr_ring;
    if (has_attr) {
        if (r->attr_ring_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "VS attribute ring offset is missing");
        if (gl_mark_sgpr(&mask, r->attr_ring_sgpr_offset, 4u, r->user_sgprs, "VS attribute ring", err,
                         err_len) != 0)
            return -1;
        if (info)
            info->attr_ring_sgpr_offset = r->attr_ring_sgpr_offset;
    } else if (stage == NULLARC_AIR_NIR_STAGE_VERTEX &&
               r->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE) {
        return gl_fail(err, err_len, "VS attr_ring_sgpr_offset set without attribute ring");
    }

    /* The graphics result records the Set-0 descriptor table as a field (not an arg slot); mark its 2-word
     * USER_DATA range once here so overlap/hole checking covers it. */
    if (r->has_textures) {
        if (r->desc_table_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "has_textures requires desc_table_sgpr_offset");
        if (gl_mark_sgpr(&mask, r->desc_table_sgpr_offset, 2u, r->user_sgprs, "Set-0 descriptor table",
                         err, err_len) != 0)
            return -1;
        if (info)
            info->desc_table_sgpr_offset = r->desc_table_sgpr_offset;
    }

    const uint32_t full = (r->user_sgprs == 0u) ? 0u : ((1u << r->user_sgprs) - 1u);
    const uint64_t all_s = r->n_scalars ? ((1ull << r->n_scalars) - 1ull) : 0ull;
    if (mask != full || n_seen_b != r->n_buffers || seen_s != all_s)
        return gl_fail(err, err_len, "direct USER_DATA layout has SGPR holes or missing arguments");

    if (info) {
        info->sgpr_footprint = r->user_sgprs;
        info->n_buffer_slots = r->n_buffers;
        info->n_scalar_slots = r->n_scalars;
        for (uint32_t i = 0; i < r->n_buffers && i < NVMTL_AIR_NIR_GFX_MAX_BUFFERS; i++)
            info->buffer_sgpr_offset[i] = buf_off[i];
        for (uint32_t i = 0; i < r->n_scalars && i < NVMTL_AIR_NIR_GFX_MAX_SCALARS; i++)
            info->scalar_sgpr_offset[i] = sc_off[i];
    }
    return 0;
}

static int gl_ranges_overlap(uint32_t a_off, uint32_t a_size, uint32_t b_off, uint32_t b_size)
{
    return a_off < b_off + b_size && b_off < a_off + a_size;
}

static int gl_validate_arg_table(const nullarc_air_nir_graphics_result_t *r, uint32_t stage,
                                 uint32_t max_buffers, uint32_t max_scalars,
                                 nvmtl_air_nir_gfx_layout_info *info,
                                 char *err, size_t err_len)
{
    if (r->arg_buffer_bytes == 0u || r->arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
        (r->arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u)
        return gl_fail(err, err_len, "argument-table BO size is zero, misaligned or exceeds 1024 bytes");
    if (r->user_sgprs < 2u)
        return gl_fail(err, err_len, "argument-table layout requires USER_DATA[0:1] for the table GPUVA");

    uint32_t ud_mask = 0x3u;   /* USER_DATA[0:1] = 8-byte-aligned argument-table GPUVA */
    uint64_t seen_b = 0u, seen_s = 0u;
    uint32_t seen_desc = 0u, seen_vi = 0u, seen_bi = 0u;

    /* Table byte ranges for overlap checking. */
    uint32_t tab_off[NULLARC_AIR_NIR_MAX_SLOTS];
    uint32_t tab_size[NULLARC_AIR_NIR_MAX_SLOTS];
    uint32_t ntab = 0u;

    for (uint32_t i = 0; i < r->n_arg_slots; i++) {
        const nullarc_air_nir_arg_slot *s = &r->arg_slots[i];
        if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
            if (s->index >= r->n_buffers || s->index >= max_buffers || (seen_b & (1ull << s->index)) != 0u)
                return gl_fail(err, err_len, "argument-table buffer slot index is out of range or duplicated");
            if (s->size != 8u || (s->offset & 7u) != 0u || s->offset + s->size > r->arg_buffer_bytes)
                return gl_fail(err, err_len, "argument-table buffer slot is misaligned or out of bounds");
            seen_b |= 1ull << s->index;
            for (uint32_t k = 0; k < ntab; k++) {
                if (gl_ranges_overlap(s->offset, s->size, tab_off[k], tab_size[k]))
                    return gl_fail(err, err_len, "argument-table buffer slot overlaps another entry");
            }
            tab_off[ntab] = s->offset;
            tab_size[ntab] = s->size;
            ntab++;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
            if (s->index >= r->n_scalars || s->index >= max_scalars || (seen_s & (1ull << s->index)) != 0u)
                return gl_fail(err, err_len, "argument-table scalar slot index is out of range or duplicated");
            if ((s->size != 4u && s->size != 8u) || (s->offset & 3u) != 0u ||
                s->offset + s->size > r->arg_buffer_bytes)
                return gl_fail(err, err_len, "argument-table scalar slot is misaligned or out of bounds");
            seen_s |= 1ull << s->index;
            for (uint32_t k = 0; k < ntab; k++) {
                if (gl_ranges_overlap(s->offset, s->size, tab_off[k], tab_size[k]))
                    return gl_fail(err, err_len, "argument-table scalar slot overlaps another entry");
            }
            tab_off[ntab] = s->offset;
            tab_size[ntab] = s->size;
            ntab++;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
            if (!r->has_textures || s->index != 0u || seen_desc != 0u)
                return gl_fail(err, err_len, "argument-table descriptor-table slot is unexpected or duplicated");
            if (s->size != 2u || s->offset != r->desc_table_sgpr_offset)
                return gl_fail(err, err_len, "argument-table descriptor-table slot disagrees with metadata");
            seen_desc = 1u;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE) {
            if (stage != NULLARC_AIR_NIR_STAGE_VERTEX || s->index != 0u || seen_vi != 0u)
                return gl_fail(err, err_len, "argument-table vertex-input slot is unexpected or duplicated");
            if (s->size != 2u)
                return gl_fail(err, err_len, "argument-table vertex-input slot width must be 2 words");
            if (gl_mark_sgpr(&ud_mask, s->offset, 2u, r->user_sgprs, "vertex-input table", err, err_len) != 0)
                return -1;
            seen_vi = 1u;
            if (info)
                info->vertex_input_sgpr_offset = s->offset;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE) {
            if (s->index != 0u || seen_bi != 0u)
                return gl_fail(err, err_len, "argument-table base_instance slot is unexpected or duplicated");
            const uint32_t want_words = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 2u : 1u;
            if (s->size != want_words)
                return gl_fail(err, err_len,
                               "argument-table base_instance slot width disagrees with the stage (VS 2 / PS 1)");
            if (gl_mark_sgpr(&ud_mask, s->offset, s->size, r->user_sgprs, "base_instance", err, err_len) != 0)
                return -1;
            seen_bi = 1u;
            if (info)
                info->base_instance_sgpr_offset = s->offset;
        } else {
            return gl_fail(err, err_len, "argument-table slot has an unknown kind");
        }
    }

    const int has_attr = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) && r->vs_has_attr_ring;
    if (has_attr) {
        if (r->attr_ring_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "VS attribute ring offset is missing");
        if (gl_mark_sgpr(&ud_mask, r->attr_ring_sgpr_offset, 4u, r->user_sgprs, "VS attribute ring", err,
                         err_len) != 0)
            return -1;
        if (info)
            info->attr_ring_sgpr_offset = r->attr_ring_sgpr_offset;
    } else if (stage == NULLARC_AIR_NIR_STAGE_VERTEX &&
               r->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE) {
        return gl_fail(err, err_len, "VS attr_ring_sgpr_offset set without attribute ring");
    }

    /* The Set-0 descriptor-table pointer lives in USER_DATA in argument-table mode too; mark its 2-word range
     * once here (the result records it as a field, not necessarily as an arg slot). */
    if (r->has_textures) {
        if (r->desc_table_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "has_textures requires desc_table_sgpr_offset");
        if (gl_mark_sgpr(&ud_mask, r->desc_table_sgpr_offset, 2u, r->user_sgprs, "Set-0 descriptor table",
                         err, err_len) != 0)
            return -1;
        if (info)
            info->desc_table_sgpr_offset = r->desc_table_sgpr_offset;
    }

    const uint32_t full = (1u << r->user_sgprs) - 1u;
    const uint64_t all_b = r->n_buffers ? ((1ull << r->n_buffers) - 1ull) : 0ull;
    const uint64_t all_s = r->n_scalars ? ((1ull << r->n_scalars) - 1ull) : 0ull;
    if (ud_mask != full || seen_b != all_b || seen_s != all_s)
        return gl_fail(err, err_len, "argument-table USER_DATA layout has SGPR holes or missing arguments");

    if (info) {
        info->sgpr_footprint = r->user_sgprs;
        info->n_buffer_slots = r->n_buffers;
        info->n_scalar_slots = r->n_scalars;
    }
    return 0;
}

int nvmtl_air_nir_gfx_layout_validate(const nullarc_air_nir_graphics_result_t *r,
                                      const nvmtl_air_nir_gfx_layout_limits *limits,
                                      nvmtl_air_nir_gfx_layout_info *info,
                                      char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (info)
        memset(info, 0, sizeof *info);
    if (!r)
        return gl_fail(err, err_len, "null graphics result");
    const uint32_t stage = r->stage;
    if (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)
        return gl_fail(err, err_len, "graphics result stage is neither VERTEX (2) nor FRAGMENT (3)");
    const uint32_t max_buffers = (limits && limits->max_buffers) ? limits->max_buffers
                                                                 : NVMTL_AIR_NIR_GFX_MAX_BUFFERS;
    const uint32_t max_scalars = (limits && limits->max_scalars) ? limits->max_scalars
                                                                 : NVMTL_AIR_NIR_GFX_MAX_SCALARS;
    const uint32_t max_tex = (limits && limits->max_texture_slots) ? limits->max_texture_slots
                                                                   : NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS;
    if (max_buffers > NVMTL_AIR_NIR_GFX_MAX_BUFFERS ||
        max_scalars > NVMTL_AIR_NIR_GFX_MAX_SCALARS ||
        max_tex > NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS)
        return gl_fail(err, err_len, "graphics layout limits exceed the GFX11 contract limits");
    if (r->wave_size != 32u)
        return gl_fail(err, err_len, "graphics result is not Wave32");
    if (gl_check_isa(r, stage, err, err_len) != 0)
        return -1;
    const int scr_en = (r->rsrc2 & NVMTL_AIR_NIR_GFX_RSRC2_SCRATCH_EN) != 0u;
    if (scr_en != (r->scratch_bytes_per_wave != 0u))
        return gl_fail(err, err_len, "scratch metadata is inconsistent with RSRC2.SCRATCH_EN");
    if (scr_en && (r->scratch_bytes_per_wave & (NVMTL_AIR_NIR_GFX_SCRATCH_GRANULARITY - 1u)) != 0u)
        return gl_fail(err, err_len, "scratch_bytes_per_wave is not 256-byte granular");

    if (r->user_sgprs > NVMTL_AIR_NIR_GFX_MAX_USER_SGPRS)
        return gl_fail(err, err_len, "user_sgprs exceeds the hardware 16-SGPR limit");
    if (r->user_sgprs == 1u) {
        /* Phase 18: a PS shader whose only USER_DATA word is the air.base_instance slot is a valid direct
         * layout; every other one-word layout remains refused (the historical invalid shape). */
        int base_instance_only = 0;
        for (uint32_t i = 0; i < r->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
            const nullarc_air_nir_arg_slot *s = &r->arg_slots[i];
            if (s->kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE && s->index == 0u && s->size == 1u &&
                s->offset == 0u)
                base_instance_only = 1;
        }
        if (!base_instance_only)
            return gl_fail(err, err_len, "user_sgprs == 1 is not a valid graphics USER_DATA layout");
    }
    if (r->n_buffers > max_buffers)
        return gl_fail(err, err_len, "n_buffers exceeds the graphics binding contract limit (max 8)");
    if (r->n_scalars > max_scalars)
        return gl_fail(err, err_len, "n_scalars exceeds the graphics binding contract limit (max 8)");
    if (r->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS)
        return gl_fail(err, err_len, "n_arg_slots exceeds the ABI limit");
    if (r->has_textures > 1u)
        return gl_fail(err, err_len, "has_textures is not boolean");
    if (r->has_textures) {
        if (r->n_textures == 0u && r->n_samplers == 0u)
            return gl_fail(err, err_len, "has_textures is set with zero texture/sampler bindings");
        if (r->n_textures > max_tex || r->n_samplers > max_tex ||
            r->n_textures + r->n_samplers > max_tex)
            return gl_fail(err, err_len, "texture/sampler slot count exceeds the Set-0 table limit");
        if (r->desc_table_sgpr_offset == NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "has_textures requires a Set-0 desc_table_sgpr_offset");
    } else {
        if (r->n_textures != 0u || r->n_samplers != 0u)
            return gl_fail(err, err_len, "texture/sampler counts are non-zero without has_textures");
        if (r->desc_table_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE)
            return gl_fail(err, err_len, "desc_table_sgpr_offset is set without textures");
    }
    if (gl_check_stage_invariants(r, stage, info, err, err_len) != 0)
        return -1;

    int rc;
    if (r->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT)
        rc = gl_validate_direct(r, stage, max_buffers, max_scalars, info, err, err_len);
    else if (r->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        rc = gl_validate_arg_table(r, stage, max_buffers, max_scalars, info, err, err_len);
    else
        return gl_fail(err, err_len, "graphics result has an unknown arg_abi");
    if (rc != 0)
        return -1;
    if (info) {
        info->n_textures = r->n_textures;
        info->n_samplers = r->n_samplers;
    }
    return 0;
}

int nvmtl_air_nir_gfx_layout_validate_compositor(
    const nullarc_air_nir_graphics_result_t *r,
    nvmtl_air_nir_gfx_layout_compositor_info *info,
    char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (info)
        memset(info, 0, sizeof *info);
    if (!r)
        return gl_fail(err, err_len, "null compositor graphics result");
    if (r->stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)
        return gl_fail(err, err_len, "compositor NVSC contract requires a fragment stage");
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    if (nvmtl_air_nir_gfx_layout_validate(r, NULL, NULL, lerr, sizeof lerr) != 0)
        return gl_fail(err, err_len, lerr[0] ? lerr : "compositor graphics layout validation failed");
    uint32_t active = 0u, partial = 0u;
    for (uint32_t rt = 0u; rt < NVMTL_AIR_NIR_GFX_MAX_COLOR_ATTACHMENTS; rt++) {
        const uint32_t cf = (r->spi_shader_col_format >> (rt * 4u)) & 0xFu;
        const uint32_t cm = (r->cb_shader_mask >> (rt * 4u)) & 0xFu;
        if (cf == 0u && cm == 0u)
            continue;
        if (cf != 4u || cm == 0u)
            return gl_fail(err, err_len,
                           "compositor render-target format or write mask is unsupported");
        active++;
        if (cm != 0xFu)
            partial = 1u;
    }
    if (active == 0u || active > NVMTL_AIR_NIR_GFX_MAX_COLOR_ATTACHMENTS)
        return gl_fail(err, err_len, "compositor render-target count is outside 1..8");
    if (r->num_outputs != active)
        return gl_fail(err, err_len,
                       "compositor MRT count disagrees with shader output exports");
    if (r->n_textures > NVMTL_AIR_NIR_GFX_MAX_COMPOSITOR_TEXTURES ||
        r->n_samplers > NVMTL_AIR_NIR_GFX_MAX_COMPOSITOR_SAMPLERS ||
        r->n_textures + r->n_samplers > NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS)
        return gl_fail(err, err_len,
                       "compositor texture/sampler bindings exceed the NVSC v2 contract (16/16)");
    if (info) {
        info->flags = ((active > 1u) ? NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT : 0u) |
                      ((r->n_textures != 0u || r->n_samplers != 0u)
                           ? NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED : 0u) |
                      (partial ? NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK : 0u);
        info->color_attachment_count = active;
        info->color_attachment_formats = r->spi_shader_col_format;
        info->color_attachment_write_mask = r->cb_shader_mask;
        info->texture_count = r->n_textures;
        info->sampler_count = r->n_samplers;
        info->blend_compat_flags = NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED |
                                   NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK;
        info->write_mask_compat_flags = partial ? NVMTL_AIR_NVSC_COMP_MASK_FLAG_PARTIAL
                                                : NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL;
    }
    return 0;
}

int nvmtl_air_nir_gfx_layout_validate_sparse_buffers(const uint32_t *buffer_binding,
                                                     uint32_t n_buffers,
                                                     uint32_t *compact_slot,
                                                     char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (n_buffers > NVMTL_AIR_NIR_GFX_MAX_BUFFERS)
        return gl_fail(err, err_len,
                       "declared buffer bindings exceed the compact G2 BDA slot limit (max 8)");
    if (n_buffers > 0u && !buffer_binding)
        return gl_fail(err, err_len, "sparse buffer binding map is null");
    uint64_t seen = 0ull;
    for (uint32_t b = 0u; b < n_buffers; b++) {
        const uint32_t mi = buffer_binding[b];
        if (mi >= NULLARC_AIR_NIR_MAX_BUFFERS) /* Metal buffer indices 0..30 */
            return gl_fail(err, err_len, "sparse Metal buffer binding index exceeds 30");
        if ((seen & (1ull << mi)) != 0ull)
            return gl_fail(err, err_len, "duplicate sparse Metal buffer binding index");
        seen |= 1ull << mi;
        if (compact_slot)
            compact_slot[b] = b; /* dense compiler slot b -> compact G2 BDA slot b */
    }
    return 0;
}

int nvmtl_air_nir_gfx_layout_check_split_pws_fence(const uint32_t *ib, size_t ndw,
                                                   char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (!ib || ndw == 0u)
        return gl_fail(err, err_len, "empty PM4 IB for split PWS/fence invariant");
    int saw_pws_release = 0;
    int saw_pws_acquire_after_release = 0;
    int saw_fence = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == 0x10u && count_field == 0x3FFFu) ? 0u : (count_field + 1u);
        if (payload_dw > ndw - pos - 1u)
            return gl_fail(err, err_len, "truncated PM4 packet in split PWS/fence check");
        if (op == 0x49u) { /* PKT3_RELEASE_MEM */
            if (payload_dw < 7u)
                return gl_fail(err, err_len, "short RELEASE_MEM packet");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const int pws_en = ((w1 & (1u << 31)) != 0u);
            if (pws_en) {
                if (w2 != 0u || ib[pos + 3u] != 0u || ib[pos + 4u] != 0u || ib[pos + 5u] != 0u ||
                    ib[pos + 6u] != 0u || ib[pos + 7u] != 0u)
                    return gl_fail(err, err_len, "PWS RELEASE_MEM has non-zero w2..w7 (combined PWS + data/fence)");
                saw_pws_release = 1;
                saw_pws_acquire_after_release = 0;
            } else {
                const uint32_t data_sel = (w2 >> 29) & 0x7u;
                if (data_sel == 2u) { /* 64-bit EOP fence */
                    if (!saw_pws_release || !saw_pws_acquire_after_release)
                        return gl_fail(err, err_len,
                                       "64-bit fence RELEASE_MEM not preceded by PWS RELEASE_MEM + PWS ACQUIRE_MEM");
                    saw_fence = 1;
                }
            }
        } else if (op == 0x58u) { /* PKT3_ACQUIRE_MEM */
            if (payload_dw < 7u)
                return gl_fail(err, err_len, "short ACQUIRE_MEM packet");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const int is_pws = ((w1 & (1u << 17)) != 0u) && ((w6 & (1u << 31)) != 0u);
            if (is_pws && saw_pws_release)
                saw_pws_acquire_after_release = 1;
        }
        pos += 1u + (size_t)payload_dw;
    }
    if (!saw_pws_release)
        return gl_fail(err, err_len, "missing PWS RELEASE_MEM");
    if (!saw_pws_acquire_after_release)
        return gl_fail(err, err_len, "missing PWS ACQUIRE_MEM after PWS RELEASE_MEM");
    if (!saw_fence)
        return gl_fail(err, err_len, "missing separate 64-bit DATA_SEL fence RELEASE_MEM");
    return 0;
}
