/*
 * NullArc Item 338 test-only external frontend boundary double.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Used ONLY when no real Mesa-built libnullarc_air_nir.dylib is supplied to
 * the Item 338 ObjC runner. It implements the narrow Compute ABI v1 and
 * Graphics ABI v2 boundaries for the hand-authored item319_add_one compute
 * and item326 VBO-VS/constant-PS render fixtures. It is never part of the
 * production plugin or the independent production image.
 */
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STUB_API __attribute__((visibility("default")))

STUB_API uint32_t nullarc_air_nir_abi_version(void)
{
    return NULLARC_AIR_NIR_ABI_VERSION;
}

STUB_API int nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts,
                                     nullarc_air_nir_result *out)
{
    if (!out) return NULLARC_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_ABI_VERSION;
    if (!ll || !opts || opts->struct_size != (uint32_t)sizeof *opts ||
        opts->stage != 1u || opts->wave_size != 32u ||
        !opts->tg[0] || !opts->tg[1] || !opts->tg[2])
        return NULLARC_AIR_NIR_ERR_ARG;
    if ((opts->flags & ~NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES) != 0u)
        return NULLARC_AIR_NIR_ERR_ARG;
    if (strstr(ll, "!air.kernel") == NULL ||
        strstr(ll, "getelementptr inbounds i32, ptr addrspace(1)") == NULL ||
        strstr(ll, "load i32") == NULL ||
        strstr(ll, "store i32 ") == NULL ||
        strstr(ll, "define void @item319_add_one(") == NULL) {
        snprintf(out->diagnostic, sizeof out->diagnostic,
                 "item338 test frontend double refused unsupported compute AIR text");
        return NULLARC_AIR_NIR_ERR_PARSE;
    }
    const uint32_t insn = 0xBFB00000u; /* s_endpgm */
    out->isa = (uint8_t *)malloc(sizeof insn);
    if (!out->isa) return NULLARC_AIR_NIR_ERR_NOMEM;
    memcpy(out->isa, &insn, sizeof insn);
    out->isa_bytes = sizeof insn;
    out->instructions = 1u;
    out->vgprs = 16u;
    out->sgprs = 108u;
    out->lds_bytes = 0u;
    out->rsrc1 = 0x202C0001u;
    out->rsrc2 = 0x00000084u;
    out->rsrc3 = 0x00000030u;
    out->wave_size = 32u;
    out->exec_size = 32u;
    out->scratch_bytes_per_wave = 0u;
    out->user_sgpr_count = 2u;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->arg_buffer_bytes = 0u;
    out->n_buffers = 1u;
    out->n_scalars = 0u;
    out->n_arg_slots = 1u;
    out->arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
    out->arg_slots[0].index = 0u;
    out->arg_slots[0].offset = 0u;
    out->arg_slots[0].size = 2u;
    out->diagnostic[0] = 0;
    return NULLARC_AIR_NIR_OK;
}

STUB_API void nullarc_air_nir_result_free(nullarc_air_nir_result *out)
{
    if (!out) return;
    free(out->isa);
    memset(out, 0, sizeof *out);
}

STUB_API uint32_t nullarc_air_nir_graphics_abi_version(void)
{
    return NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
}

STUB_API int nullarc_air_nir_compile_graphics(const char *ll,
                                              const nullarc_air_nir_graphics_opts_t *opts,
                                              nullarc_air_nir_graphics_result_t *out)
{
    if (!out) return NULLARC_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    if (!ll || !opts || opts->struct_size != (uint32_t)sizeof *opts ||
        opts->wave_size != 32u || opts->flags != 0u ||
        (opts->stage != NULLARC_AIR_NIR_STAGE_VERTEX &&
         opts->stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
        snprintf(out->diagnostic, sizeof out->diagnostic, "item338 double invalid graphics request");
        return NULLARC_AIR_NIR_ERR_ARG;
    }
    const int is_vs = opts->stage == NULLARC_AIR_NIR_STAGE_VERTEX;
    if (is_vs) {
        if (strstr(ll, "!air.vertex") == NULL ||
            strstr(ll, "define <4 x float> @item326_vs_vbo(ptr addrspace(1) %0, i32 %1)") == NULL ||
            strstr(ll, "air.vertex_id") == NULL ||
            strstr(ll, "air.position") == NULL ||
            strstr(ll, "getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64 %2") == NULL ||
            strstr(ll, "load <4 x float>, ptr addrspace(1) %3, align 16") == NULL ||
            strstr(ll, "ret <4 x float> %4") == NULL) {
            out->reason = NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR;
            snprintf(out->diagnostic, sizeof out->diagnostic,
                     "item338 double refused unsupported vertex AIR text");
            return NULLARC_AIR_NIR_ERR_NO_KERNEL;
        }
    } else {
        if (strstr(ll, "!air.fragment") == NULL ||
            strstr(ll, "define <4 x float> @item326_ps_const()") == NULL ||
            strstr(ll, "air.render_target") == NULL) {
            out->reason = NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR;
            snprintf(out->diagnostic, sizeof out->diagnostic,
                     "item338 double refused unsupported fragment AIR text");
            return NULLARC_AIR_NIR_ERR_NO_KERNEL;
        }
    }
    const uint32_t insn[2] = { 0xBF800000u, 0xBFB00000u }; /* s_nop 0; s_endpgm */
    out->isa = (uint8_t *)malloc(sizeof insn);
    if (!out->isa) {
        out->reason = NULLARC_AIR_NIR_GFX_REASON_NOMEM;
        return NULLARC_AIR_NIR_ERR_NOMEM;
    }
    memcpy(out->isa, insn, sizeof insn);
    out->isa_bytes = sizeof insn;
    out->instructions = 2u;
    out->vgprs = 16u;
    out->sgprs = 108u;
    out->lds_bytes = 0u;
    out->wave_size = 32u;
    out->exec_size = 32u;
    out->scratch_bytes_per_wave = 0u;
    out->stage = opts->stage;
    out->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    out->num_inputs = 0u;
    out->num_outputs = 1u;
    out->has_discard = 0u;
    out->has_textures = 0u;
    out->n_textures = 0u;
    out->n_samplers = 0u;
    out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->arg_buffer_bytes = 0u;
    if (is_vs) {
        out->rsrc1 = 0x082C0001u;
        out->rsrc2 = 0x00000004u;
        out->rsrc3 = 0x003FFFFFu;
        out->rsrc4 = 0x01800001u;
        out->spi_vs_out_config = 0u;
        out->spi_shader_pos_format = 4u;
        out->pa_cl_vs_out_cntl = 0u;
        out->vs_param_exports = 0u;
        out->vs_has_attr_ring = 0u;
        out->user_sgprs = 2u;
        out->n_buffers = 1u;
        out->n_scalars = 0u;
        out->n_arg_slots = 1u;
        out->arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
        out->arg_slots[0].index = 0u;
        out->arg_slots[0].offset = 0u;
        out->arg_slots[0].size = 2u;
    } else {
        out->rsrc1 = 0x002C0001u;
        out->rsrc2 = 0x00000000u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00020000u;
        out->spi_ps_input_ena = 0x00000002u;
        out->spi_ps_input_addr = 0x00000002u;
        out->spi_ps_in_control = 0x00008000u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0x0000000Fu;
        out->spi_baryc_cntl = 0x00020000u;
        out->db_shader_control = 0x00000010u;
        out->spi_ps_input_cntl_count = 0u;
        out->user_sgprs = 0u;
        out->n_buffers = 0u;
        out->n_scalars = 0u;
        out->n_arg_slots = 0u;
    }
    out->diagnostic[0] = 0;
    return NULLARC_AIR_NIR_OK;
}

STUB_API void nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *out)
{
    if (!out) return;
    free(out->isa);
    memset(out, 0, sizeof *out);
}
