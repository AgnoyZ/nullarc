/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_strict_compile.c - Item 318: production strict LLVM-free AIR
 * compile adapter over the gateway text loader and the existing native
 * AIR -> NIR -> ACO compiler interfaces. Pure C11; no legacy translator or external
 * decoder-tool fallback.
 */
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_render_capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NV_ISAC_SC_ENDPGM 0xBFB00000u
#define NV_ISAC_SC_HEADER_BYTES NVMTL_AIR_NVSC_HEADER_BYTES

_Static_assert(NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES == NVMTL_AIR_RENDER_MAX_TEXT_BYTES,
               "NVSC text writer and render reader must agree on the maximum size");

static void sc_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void sc_put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static int sc_isa_ok(const uint8_t *isa, size_t bytes)
{
    if (!isa || bytes < 4u || (bytes & 3u) != 0u) return 0;
    uint32_t last = 0u;
    memcpy(&last, isa + bytes - 4u, 4u);
    return last == NV_ISAC_SC_ENDPGM;
}

static int sc_graphics_isa_ok(const nullarc_air_nir_graphics_result_t *g)
{
    return g && g->reason == NULLARC_AIR_NIR_GFX_REASON_OK && g->wave_size == 32u &&
           sc_isa_ok(g->isa, g->isa_bytes);
}

static int sc_compute_isa_ok(const nvmtl_air_nir_compiled *c)
{
    return c && c->wave_size == 32u && c->layout_valid == 1u &&
           sc_isa_ok(c->isa, c->isa_bytes);
}

static int sc_fail_native(nvmtl_air_strict_compile_result_t *result,
                          int status, const char *message)
{
    snprintf(result->native_error, sizeof result->native_error, "%s", message);
    result->native_status = status;
    nvmtl_air_nir_compiled_free(&result->compute);
    result->status = status;
    return status;
}

/* Cross-check the gateway's guarded compute summary against the real native
 * compiled ABI layout before any NVSC blob is emitted. A disagreement fails
 * closed so the capture path can never validate against stale metadata. */
static int sc_validate_compute_layout(const nvmtl_air_gateway_compute_t *sum,
                                      const nvmtl_air_nir_compiled *c,
                                      char *err, size_t err_len)
{
    if (!sum || sum->present != 1u) {
        snprintf(err, err_len, "strict compute result has no guarded compute summary");
        return 0;
    }
    if (!c || c->layout_valid != 1u || c->wave_size != 32u ||
        c->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || c->has_textures != 0u ||
        c->has_argbuf != 0u || c->has_tex3d_or_cube != 0u ||
        c->lds_bytes != 0u || c->scratch_bytes_per_wave != 0u) {
        snprintf(err, err_len,
                 "strict compute requires a direct-ABI, texture-free, LDS-free, scratch-free native layout");
        return 0;
    }
    if (sum->n_buffers != c->n_buffers || sum->n_scalars != c->n_scalars ||
        c->n_arg_slots != c->n_buffers + c->n_scalars ||
        c->n_buffers > NVMTL_AIR_GATEWAY_MAX_BUFFERS ||
        c->n_scalars > NVMTL_AIR_GATEWAY_MAX_SCALARS ||
        c->n_arg_slots > NVMTL_AIR_NVSC_MAX_SLOTS) {
        snprintf(err, err_len,
                 "strict compute guarded summary disagrees with compiled buffer/scalar counts");
        return 0;
    }
    if (c->user_sgpr_count == 0u ||
        c->user_sgpr_count != c->n_buffers * 2u + c->n_scalars) {
        snprintf(err, err_len, "strict compute direct USER_DATA layout disagrees with compiled counts");
        return 0;
    }
    for (uint32_t i = 0; i < sum->n_buffers; i++) {
        if (sum->buffer_binding[i] != c->buffer_binding[i] ||
            sum->buffer_type_size[i] != c->buffer_type_size[i] ||
            sum->buffer_type_align[i] != c->buffer_type_align[i] ||
            sum->buffer_type_size[i] != 4u || sum->buffer_type_align[i] != 4u) {
            snprintf(err, err_len,
                     "strict compute guarded buffer %u metadata disagrees with compiled binding map", i);
            return 0;
        }
    }
    for (uint32_t i = 0; i < sum->n_scalars; i++) {
        if (sum->scalar_binding[i] != c->scalar_binding[i] ||
            sum->scalar_bytes[i] != c->scalar_bytes[i] ||
            sum->scalar_bytes[i] != 4u) {
            snprintf(err, err_len,
                     "strict compute guarded scalar %u metadata disagrees with compiled binding map", i);
            return 0;
        }
    }
    uint32_t seen_b = 0u, seen_s = 0u, used_words = 0u;
    for (uint32_t k = 0; k < c->n_arg_slots; k++) {
        const nullarc_air_nir_arg_slot *s = &c->arg_slots[k];
        const uint32_t want = s->kind == NULLARC_AIR_NIR_SLOT_BUFFER ? 2u : 1u;
        if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
            if (s->index >= c->n_buffers || (seen_b & (1u << s->index))) {
                snprintf(err, err_len, "strict compute compiled buffer slot map is invalid");
                return 0;
            }
            seen_b |= 1u << s->index;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
            if (s->index >= c->n_scalars || (seen_s & (1u << s->index))) {
                snprintf(err, err_len, "strict compute compiled scalar slot map is invalid");
                return 0;
            }
            seen_s |= 1u << s->index;
        } else {
            snprintf(err, err_len, "strict compute compiled slot kind is unsupported");
            return 0;
        }
        if (s->size != want || s->offset + s->size > c->user_sgpr_count ||
            (used_words & (((1u << s->size) - 1u) << s->offset))) {
            snprintf(err, err_len, "strict compute compiled USER_DATA slots are invalid or overlap");
            return 0;
        }
        used_words |= ((1u << s->size) - 1u) << s->offset;
    }
    const uint32_t all_b = c->n_buffers ? ((1u << c->n_buffers) - 1u) : 0u;
    const uint32_t all_s = c->n_scalars ? ((1u << c->n_scalars) - 1u) : 0u;
    if (seen_b != all_b || seen_s != all_s ||
        used_words != ((1u << c->user_sgpr_count) - 1u)) {
        snprintf(err, err_len, "strict compute compiled USER_DATA layout has holes or missing arguments");
        return 0;
    }
    if (sum->mode == NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS) {
        if (sum->n_scalars != 0u || sum->has_thread_position > 1u) {
            snprintf(err, err_len, "strict compute BUFFER_OPS summary is inconsistent");
            return 0;
        }
    } else if (sum->has_thread_position != 0u) {
        snprintf(err, err_len, "strict compute classic summary unexpectedly declares thread_position_in_grid");
        return 0;
    }
    return 1;
}

static int sc_gpupass_layout_valid(const nullarc_air_nir_graphics_result_t *g,
                                   const nvmtl_air_nir_gfx_binding_map *bm)
{
    const uint32_t desc = 2u * g->n_buffers;
    if (g->n_buffers > 6u || g->num_inputs != 1u || g->num_outputs != 1u ||
        g->user_sgprs != desc + 2u || g->desc_table_sgpr_offset != desc ||
        bm->buffer_unused_mask || g->n_samplers != 1u ||
        (g->n_textures != 1u && g->n_textures != 2u) || !bm->has_tex_slots ||
        bm->n_tex_slots != g->n_textures + 1u || g->scratch_bytes_per_wave > 1024u)
        return 0;

    for (uint32_t i = 0; i < g->n_buffers; i++) {
        const nullarc_air_nir_arg_slot *slot = &g->arg_slots[i];
        if (slot->kind != NULLARC_AIR_NIR_SLOT_BUFFER || slot->index != i ||
            slot->offset != 2u * i || slot->size != 2u ||
            !bm->buffer_span[i] || !bm->buffer_align[i])
            return 0;
    }
    for (uint32_t i = 0; i < bm->n_tex_slots; i++) {
        const nvmtl_air_nir_tex_slot *slot = &bm->tex_slots[i];
        const uint32_t kind = i == g->n_textures ? NVMTL_AIR_NIR_TEX_KIND_SAMPLER :
                              i == 0u ? NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D :
                                        NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY;
        if (slot->kind != kind || slot->metal_index != (kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY) ||
            slot->table_byte_off != i * 32u || slot->access_write)
            return 0;
    }
    return 1;
}

/* Track G20-D1: scalable static-init QuartzCore compositor vertex layout.
 * The GFX11 ABI places the n_buffers direct buffer BDAs at USER_DATA[0..2n),
 * the 4-word NGG-VS attribute ring at [2n..2n+4), and (when the shader reads
 * vertex attributes) the 2-word vertex-input table at [2n+4..2n+6). Outputs
 * are the packed vertex-output struct (1..16 fields). */
#define SC_SCALABLE_VS_MAX_OUTPUTS 16u
#define SC_SCALABLE_VS_MAX_INPUTS  32u
#define SC_SCALABLE_VS_MAX_SCRATCH (1u << 20)
#define SC_SCALABLE_VS_PA_CL_USE_POINT_SIZE   0x00010000u
#define SC_SCALABLE_VS_PA_CL_MISC_VEC_ENA     0x00200000u
#define SC_SCALABLE_VS_PA_CL_MISC_SIDE_BUS    0x01000000u

static int sc_is_scalable_vs_result(const nullarc_air_nir_graphics_result_t *g)
{
    if (!g || g->stage != NULLARC_AIR_NIR_STAGE_VERTEX || g->num_outputs > SC_SCALABLE_VS_MAX_OUTPUTS ||
        g->num_inputs > SC_SCALABLE_VS_MAX_INPUTS || g->vs_has_attr_ring != 1u)
        return 0;
    uint32_t outputs = g->num_outputs;
    return outputs >= 3u && g->attr_ring_sgpr_offset == 2u * g->n_buffers &&
           g->user_sgprs == 2u * g->n_buffers + 4u + (g->num_inputs ? 2u : 0u);
}

static int sc_scalable_vs_layout_valid(const nullarc_air_nir_graphics_result_t *g,
                                       const nvmtl_air_nir_gfx_binding_map *bm)
{
    if (!g || !bm || !sc_is_scalable_vs_result(g) ||
        g->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || g->arg_buffer_bytes != 0u ||
        g->wave_size != 32u || g->has_discard != 0u || g->has_textures != 0u ||
        g->n_scalars != 0u || g->lds_bytes != 0u || g->n_textures != 0u || g->n_samplers != 0u ||
        g->desc_table_sgpr_offset != NULLARC_AIR_NIR_GFX_SGPR_NONE ||
        g->n_buffers > NVMTL_AIR_NIR_GFX_MAX_BUFFERS ||
        g->n_arg_slots != g->n_buffers + (g->num_inputs ? 1u : 0u) ||
        g->vs_param_exports == 0u || g->vs_param_exports > 32u ||
        g->scratch_bytes_per_wave > SC_SCALABLE_VS_MAX_SCRATCH ||
        (g->scratch_bytes_per_wave % 256u) != 0u)
        return 0;
    const uint32_t psiz = SC_SCALABLE_VS_PA_CL_USE_POINT_SIZE |
                          SC_SCALABLE_VS_PA_CL_MISC_VEC_ENA |
                          SC_SCALABLE_VS_PA_CL_MISC_SIDE_BUS;
    if ((g->pa_cl_vs_out_cntl & ~psiz) != 0u) return 0;
    if ((g->pa_cl_vs_out_cntl & SC_SCALABLE_VS_PA_CL_USE_POINT_SIZE) != 0u &&
        (g->pa_cl_vs_out_cntl & (SC_SCALABLE_VS_PA_CL_MISC_VEC_ENA |
                                 SC_SCALABLE_VS_PA_CL_MISC_SIDE_BUS)) !=
        (SC_SCALABLE_VS_PA_CL_MISC_VEC_ENA | SC_SCALABLE_VS_PA_CL_MISC_SIDE_BUS))
        return 0;
    if ((g->spi_shader_pos_format & 0xFu) != 4u ||
        ((g->spi_shader_pos_format >> 4) & 0xFu) > 4u ||
        (g->spi_shader_pos_format & ~0xFFu) != 0u)
        return 0;
    if ((g->spi_vs_out_config & ~0x7Fu) != 0u ||
        (g->spi_vs_out_config & 1u) != 0u ||
        ((g->spi_vs_out_config >> 1) & 0x3Fu) != g->vs_param_exports - 1u)
        return 0;
    if (!bm->has_buffer_bindings || bm->n_buffers != g->n_buffers ||
        bm->buffer_unused_mask != 0u)
        return 0;
    for (uint32_t i = 0u; i < g->n_buffers; i++) {
        const nullarc_air_nir_arg_slot *s = &g->arg_slots[i];
        if (s->kind != NULLARC_AIR_NIR_SLOT_BUFFER || s->index != i ||
            s->offset != 2u * i || s->size != 2u)
            return 0;
    }
    if (g->num_inputs) {
        const nullarc_air_nir_arg_slot *t = &g->arg_slots[g->n_buffers];
        if (t->kind != NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE || t->index != 0u ||
            t->offset != 2u * g->n_buffers + 4u || t->size != 2u)
            return 0;
    }
    return nvmtl_air_nir_gfx_layout_validate_sparse_buffers(bm->buffer_binding, g->n_buffers,
                                                             NULL, NULL, 0) == 0;
}

/* Cross-check the guarded graphics result against the GFX11 ABI before writing NVSC. */
static int sc_validate_graphics_layout(const nullarc_air_nir_graphics_result_t *g,
                                       uint32_t stage, const char *text,
                                       char *err, size_t err_len,
                                       nvmtl_air_nir_gfx_binding_map *bm_out)
{
    if (!g || !text || !bm_out) {
        snprintf(err, err_len, "strict graphics validation has null inputs");
        return 0;
    }
    if (g->stage != stage ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        snprintf(err, err_len, "strict graphics stage disagrees with the native result");
        return 0;
    }
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    if (nvmtl_air_nir_gfx_layout_validate(g, NULL, NULL, lerr, sizeof lerr) != 0) {
        snprintf(err, err_len, "strict graphics layout refused: %s",
                 lerr[0] ? lerr : "graphics binding layout contract failed");
        return 0;
    }
    const uint32_t sampled = nvmtl_air_nvsc_sample_mode(text, strlen(text)) != 0u;
    const int compositor = nvmtl_air_nvsc_is_quartzcore_compositor(text, strlen(text));
    const int gpupass = stage == NULLARC_AIR_NIR_STAGE_FRAGMENT && nvmtl_air_nir_is_guarded_gpupass(text);
    if (g->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || g->arg_buffer_bytes != 0u ||
        g->wave_size != 32u || g->has_discard != 0u ||
        (!compositor && g->has_textures != sampled) ||
        g->n_scalars != 0u || g->lds_bytes != 0u ||
        (!gpupass && !compositor && (g->n_textures != sampled || g->n_samplers != sampled ||
                      g->desc_table_sgpr_offset != (sampled ? 0u : NULLARC_AIR_NIR_GFX_SGPR_NONE) ||
                      (sampled && (stage != NULLARC_AIR_NIR_STAGE_FRAGMENT || g->n_buffers != 0u ||
                                   g->num_inputs != 1u || g->num_outputs != 1u || g->user_sgprs != 2u))))) {
        snprintf(err, err_len,
                 "strict graphics result disagrees with the guarded direct ABI "
                 "(abi=%u arg_bytes=%u wave=%u discard=%u textures=%u sampled=%u "
                 "scalars=%u lds=%u desc=%u gpupass=%d)",
                 g->arg_abi, g->arg_buffer_bytes, g->wave_size, g->has_discard, g->has_textures,
                 sampled, g->n_scalars, g->lds_bytes, g->desc_table_sgpr_offset, gpupass);
        return 0;
    }
    nvmtl_air_nir_gfx_binding_map bm;
    memset(&bm, 0, sizeof bm);
    char berr[160];
    berr[0] = 0;
    if (!nvmtl_air_nir_parse_graphics_bindings(text, stage, g->n_buffers,
                                               g->n_textures, g->n_samplers,
                                               &bm, berr, sizeof berr)) {
        snprintf(err, err_len, "strict graphics binding metadata refused: %s",
                 berr[0] ? berr : "unparseable stage argument metadata");
        return 0;
    }
    const int attribute_vs = stage == NULLARC_AIR_NIR_STAGE_VERTEX && g->num_inputs != 0u;
    if (!bm.has_buffer_bindings || bm.n_buffers != g->n_buffers ||
        g->n_arg_slots != g->n_buffers + (uint32_t)attribute_vs) {
        snprintf(err, err_len, "strict graphics binding map disagrees with the compiled layout");
        return 0;
    }
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX && sc_is_scalable_vs_result(g)) {
        if (!sc_scalable_vs_layout_valid(g, &bm)) {
            snprintf(err, err_len,
                     "strict scalable vertex layout exceeds the bounded compositor vertex ABI");
            return 0;
        }
        *bm_out = bm;
        return 1;
    }
    if (gpupass && !sc_gpupass_layout_valid(g, &bm)) {
        snprintf(err, err_len, "strict GPUPass requires direct buffers followed by a read-only T0/[T1]/S0 table");
        return 0;
    }
    if (compositor) {
        uint32_t active_rts = 0u;
        if (stage != NULLARC_AIR_NIR_STAGE_FRAGMENT ||
            g->n_buffers > NVMTL_AIR_NVSC_MAX_BUFFERS ||
            g->n_arg_slots != g->n_buffers ||
            g->n_arg_slots > NVMTL_AIR_NVSC_MAX_SLOTS ||
            g->n_textures > NVMTL_AIR_NVSC_MAX_COMPOSITOR_TEXTURES ||
            g->n_samplers > NVMTL_AIR_NVSC_MAX_COMPOSITOR_SAMPLERS ||
            g->n_textures + g->n_samplers > NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS ||
            g->num_outputs == 0u || g->num_outputs > NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS ||
            g->num_inputs > 32u || g->spi_ps_input_cntl_count != g->num_inputs ||
            g->scratch_bytes_per_wave > (1u << 20) ||
            bm.n_buffers != g->n_buffers ||
            ((g->n_textures || g->n_samplers) &&
             (!bm.has_tex_slots || bm.n_tex_slots != g->n_textures + g->n_samplers)) ||
            (g->n_textures == 0u && g->n_samplers == 0u && bm.has_tex_slots &&
             bm.n_tex_slots != 0u)) {
            snprintf(err, err_len, "strict QuartzCore compositor layout exceeds the bounded NVSC graphics ABI");
            return 0;
        }
        for (uint32_t rt = 0u; rt < NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS; rt++) {
            const uint32_t cf = (g->spi_shader_col_format >> (rt * 4u)) & 0xFu;
            const uint32_t cm = (g->cb_shader_mask >> (rt * 4u)) & 0xFu;
            if (cf == 0u && cm == 0u) continue;
            if (cf != 4u || cm == 0u) {
                snprintf(err, err_len, "strict QuartzCore compositor render-target format is unsupported");
                return 0;
            }
            active_rts++;
        }
        if (active_rts != g->num_outputs) {
            snprintf(err, err_len, "strict QuartzCore compositor MRT count disagrees with shader exports");
            return 0;
        }
        for (uint32_t i = 0u; i < g->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *slot = &g->arg_slots[i];
            if (slot->kind != NULLARC_AIR_NIR_SLOT_BUFFER || slot->index >= g->n_buffers ||
                slot->size != 2u || slot->offset > g->user_sgprs ||
                slot->size > g->user_sgprs - slot->offset) {
                snprintf(err, err_len, "strict QuartzCore compositor buffer slot is invalid");
                return 0;
            }
        }
        nvmtl_air_nir_gfx_layout_compositor_info cinfo;
        char cerr[NULLARC_AIR_NIR_DIAG_MAX];
        cerr[0] = 0;
        if (nvmtl_air_nir_gfx_layout_validate_compositor(g, &cinfo, cerr, sizeof cerr) != 0) {
            snprintf(err, err_len, "strict QuartzCore compositor layout refused: %s",
                     cerr[0] ? cerr : "NVSC v2 compositor contract failed");
            return 0;
        }
        *bm_out = bm;
        return 1;
    }
    if (sampled && !gpupass && (!bm.has_tex_slots || bm.n_tex_slots != 2u ||
        bm.tex_slots[0].kind != NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D ||
        bm.tex_slots[0].metal_index != 0u || bm.tex_slots[0].table_byte_off != 0u ||
        bm.tex_slots[0].access_write || bm.tex_slots[1].kind != NVMTL_AIR_NIR_TEX_KIND_SAMPLER ||
        bm.tex_slots[1].metal_index != 0u || bm.tex_slots[1].table_byte_off != 32u ||
        bm.tex_slots[1].access_write)) {
        snprintf(err, err_len, "strict sample requires one T0/S0 descriptor pair");
        return 0;
    }
    for (uint32_t i = 0; i < g->n_buffers; i++) {
        if (bm.buffer_binding[i] >= 32u) {
            snprintf(err, err_len, "strict graphics buffer %u Metal binding index is out of range", i);
            return 0;
        }
    }
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        const int direct = g->n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS;
        if (g->num_outputs < 1u || g->num_outputs > 2u ||
            (g->n_buffers > 1u && !direct) || (g->spi_shader_pos_format & 0xFu) == 0u ||
            g->pa_cl_vs_out_cntl != 0u) {
            snprintf(err, err_len,
                     "strict graphics vertex stage requires the constant-position, float4 vertex-buffer or interpolated vertex-color subset");
            return 0;
        }
        if (g->vs_param_exports > 1u) {
            snprintf(err, err_len,
                     "strict graphics vertex stage exports more than the single guarded varying");
            return 0;
        }
        if (attribute_vs) {
            const nullarc_air_nir_arg_slot *matrix = &g->arg_slots[0];
            const nullarc_air_nir_arg_slot *table = &g->arg_slots[1];
            if (g->num_inputs != NVMTL_AIR_RENDER_ATTRIBUTE_COUNT || g->num_outputs != 2u ||
                g->n_buffers != 1u || bm.buffer_binding[0] != NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_BINDING ||
                bm.buffer_unused_mask != 0u || g->vs_param_exports != 1u ||
                g->spi_vs_out_config != 0u || g->spi_shader_pos_format != 4u ||
                g->vs_has_attr_ring != 1u || g->attr_ring_sgpr_offset != 2u ||
                g->user_sgprs != 8u ||
                g->scratch_bytes_per_wave > NVMTL_AIR_RENDER_ATTRIBUTE_VS_MAX_SCRATCH ||
                g->scratch_bytes_per_wave % 256u != 0u ||
                matrix->kind != NULLARC_AIR_NIR_SLOT_BUFFER || matrix->index != 0u ||
                matrix->offset != 0u || matrix->size != 2u ||
                table->kind != NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE || table->index != 0u ||
                table->offset != 6u || table->size != 2u) {
                snprintf(err, err_len, "strict graphics vertex attribute table ABI is invalid");
                return 0;
            }
        } else if (g->vs_param_exports == 1u) {
            const uint32_t ring_offset = 2u * g->n_buffers;
            if (g->vs_has_attr_ring != 1u || g->attr_ring_sgpr_offset != ring_offset ||
                g->num_outputs != 2u || (!direct && g->n_buffers != 1u) ||
                g->user_sgprs != ring_offset + 4u || g->spi_vs_out_config != 0u ||
                (direct && (g->scratch_bytes_per_wave > NVMTL_AIR_RENDER_DIRECT_VS_MAX_SCRATCH ||
                            g->scratch_bytes_per_wave % 256u != 0u || bm.buffer_unused_mask != 0u))) {
                snprintf(err, err_len,
                         "strict graphics interpolated vertex stage ABI/attribute-ring/varying export metadata is invalid");
                return 0;
            }
            for (uint32_t i = 0; i < g->n_buffers; i++) {
                const nullarc_air_nir_arg_slot *slot = &g->arg_slots[i];
                if (slot->kind != NULLARC_AIR_NIR_SLOT_BUFFER || slot->index != i ||
                    slot->offset != 2u * i || slot->size != 2u ||
                    (direct && bm.buffer_binding[i] != i)) {
                    snprintf(err, err_len, "strict graphics vertex buffer %u has an invalid direct slot", i);
                    return 0;
                }
            }
        } else {
            if (direct || g->vs_has_attr_ring != 0u ||
                g->attr_ring_sgpr_offset != NULLARC_AIR_NIR_GFX_SGPR_NONE ||
                g->num_outputs != 1u || g->scratch_bytes_per_wave != 0u) {
                snprintf(err, err_len,
                         "strict graphics vertex stage declares an attribute ring without a varying export");
                return 0;
            }
            if (g->n_buffers == 1u) {
                if (g->user_sgprs != 2u || g->n_arg_slots != 1u ||
                    g->arg_slots[0].kind != NULLARC_AIR_NIR_SLOT_BUFFER ||
                    g->arg_slots[0].index != 0u || g->arg_slots[0].offset != 0u ||
                    g->arg_slots[0].size != 2u) {
                    snprintf(err, err_len,
                             "strict graphics vertex buffer ABI is not the direct 2-word slot");
                    return 0;
                }
            } else if (g->user_sgprs != 0u || g->n_arg_slots != 0u) {
                snprintf(err, err_len,
                         "strict graphics constant vertex stage has USER_DATA without an argument");
                return 0;
            }
        }
    } else {
        uint32_t active_rts = 0u;
        int col_fmt_ok = 1;
        for (uint32_t rt = 0u; rt < 8u; rt++) {
            const uint32_t cf = (g->spi_shader_col_format >> (rt * 4u)) & 0xFu;
            const uint32_t cm = (g->cb_shader_mask >> (rt * 4u)) & 0xFu;
            if (cf == 0u && cm == 0u) continue;
            if (cf != 4u || cm != 0xFu) {
                col_fmt_ok = 0;
                break;
            }
            active_rts++;
        }
        const int allow_agg_scratch = (g->n_buffers == 0u && g->num_inputs == 0u &&
                                       g->scratch_bytes_per_wave <= 1024u);
        if (g->num_outputs == 0u || g->num_outputs > 2u ||
            !col_fmt_ok || active_rts != g->num_outputs ||
            g->num_inputs > 1u ||
            (g->scratch_bytes_per_wave != 0u && !allow_agg_scratch && !gpupass) ||
            g->attr_ring_sgpr_offset != NULLARC_AIR_NIR_GFX_SGPR_NONE ||
            (!gpupass && g->n_buffers > 1u) || g->n_arg_slots != g->n_buffers) {
            snprintf(err, err_len,
                     "strict graphics fragment stage requires 1-2 FP16_ABGR render targets with zero or one guarded interpolated input/buffer");
            return 0;
        }
        if (g->num_inputs == 1u) {
            if (g->spi_ps_input_cntl_count != 1u || g->spi_ps_input_cntl[0] != 0u ||
                g->spi_ps_input_ena != 0x00000002u ||
                g->spi_ps_input_addr != 0x00000002u ||
                g->spi_ps_in_control != 0x00008001u ||
                g->spi_baryc_cntl != 0x00020000u) {
                snprintf(err, err_len,
                         "strict graphics interpolated fragment input SPI/barycentric slot metadata is not perspective-center slot 0");
                return 0;
            }
        } else {
            if (g->spi_ps_input_cntl_count != 0u) {
                snprintf(err, err_len,
                         "strict graphics constant fragment stage declares interpolated input slots");
                return 0;
            }
        }
        if (!gpupass && g->n_buffers == 1u) {
            if (g->user_sgprs != 2u || g->n_arg_slots != 1u ||
                g->arg_slots[0].kind != NULLARC_AIR_NIR_SLOT_BUFFER ||
                g->arg_slots[0].index != 0u || g->arg_slots[0].offset != 0u ||
                g->arg_slots[0].size != 2u) {
                snprintf(err, err_len, "strict graphics fragment buffer ABI is not the direct 2-word slot");
                return 0;
            }
        } else if (!gpupass && (g->user_sgprs != (sampled ? 2u : 0u) || g->n_arg_slots != 0u)) {
            snprintf(err, err_len, "strict graphics fragment stage has USER_DATA without a buffer");
            return 0;
        }
    }
    *bm_out = bm;
    return 1;
}

static int sc_validate_fc_specs(const nullarc_air_nir_fc_spec_t *specs, uint32_t count)
{
    if (count > NULLARC_AIR_NIR_MAX_FC_SPECS || (count != 0u && !specs))
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        const nullarc_air_nir_fc_spec_t *spec = &specs[i];
        const uint32_t expected = nvmtl_air_nir_fc_type_bytes(spec->data_type);
        if (spec->reserved != 0u || spec->data_type == 0u || expected == 0u ||
            spec->byte_size != expected)
            return 0;
        for (uint32_t j = 0; j < i; j++)
            if (specs[j].index == spec->index) return 0;
    }
    return 1;
}

int nvmtl_air_strict_compile_expected_fc(const uint8_t *air, size_t air_size,
                                         uint32_t stage, const char *entry_name,
                                         const char *cache_dir, uint32_t options,
                                         const nullarc_air_nir_fc_spec_t *fc_specs,
                                         uint32_t fc_spec_count, const char *fc_spec_str,
                                         nvmtl_air_strict_compile_result_t *result)
{
    if (!result) return NVMTL_AIR_GATEWAY_ERR_ARG;
    memset(result, 0, sizeof *result);
    if (!air || !entry_name) {
        result->status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->text.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->text.diag.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        return result->status;
    }
    if (!sc_validate_fc_specs(fc_specs, fc_spec_count)) {
        result->status = NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        result->native_status = result->status;
        snprintf(result->native_error, sizeof result->native_error,
                 "strict compile function constant table is invalid");
        return result->status;
    }

    /* 1. Guarded LLVM-free gateway text (cold/warm isolated cache). */
    int rc = nvmtl_air_strict_air_to_text_expected(air, air_size, stage, entry_name,
                                                   cache_dir, options, &result->text);
    if (rc != NVMTL_AIR_GATEWAY_OK) {
        result->status = rc;
        return rc;
    }

    /* 2. Existing native AIR -> NIR -> ACO compiler interface; never the legacy
     * translator. The loader's default gates still apply; missing/disabled
     * compiler fails closed here. */
    if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
        result->native_kind = NVMTL_AIR_STRICT_NATIVE_COMPUTE;
        nvmtl_air_nir_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.stage = 1u;
        opts.wave_size = 32u;
        opts.tg[0] = 64u;
        opts.tg[1] = 1u;
        opts.tg[2] = 1u;
        opts.flags = 0u;
        nvmtl_air_nir_strict_selection_push();
        const int nrc = nvmtl_air_nir_compile_ex(
            result->text.gw.text, &opts, fc_specs, fc_spec_count, fc_spec_str, &result->compute,
            result->native_error, sizeof result->native_error);
        nvmtl_air_nir_strict_selection_pop();
        result->native_status = nrc;
        if (nrc != NVMTL_AIR_NIR_OK || !sc_compute_isa_ok(&result->compute)) {
            if (nrc == NVMTL_AIR_NIR_OK) {
                result->status = sc_fail_native(result, NVMTL_AIR_NIR_ERR_COMPILE,
                    "native compute result failed ISA/layout sanity gate");
                return result->status;
            }
            nvmtl_air_nir_compiled_free(&result->compute);
            result->status = result->native_status != 0 ? result->native_status
                                                        : NVMTL_AIR_NIR_ERR_COMPILE;
            return result->status;
        }
        char layout_err[NULLARC_AIR_NIR_DIAG_MAX];
        layout_err[0] = 0;
        if (!sc_validate_compute_layout(&result->text.gw.compute, &result->compute,
                                        layout_err, sizeof layout_err)) {
            (void)sc_fail_native(result, NVMTL_AIR_NIR_ERR_LAYOUT,
                                 layout_err[0] ? layout_err
                                               : "strict compute layout disagrees with guarded summary");
            return result->status;
        }
        result->status = NVMTL_AIR_GATEWAY_OK;
        return NVMTL_AIR_GATEWAY_OK;
    }

    if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
        stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
        result->native_kind = NVMTL_AIR_STRICT_NATIVE_GRAPHICS;
        nvmtl_air_nir_graphics_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.stage = stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                         ? NULLARC_AIR_NIR_STAGE_VERTEX
                         : NULLARC_AIR_NIR_STAGE_FRAGMENT;
        opts.wave_size = 32u;
        if (nvmtl_air_nvsc_has_static_init(result->text.gw.text, result->text.gw.text_len)) {
            const int typed = nvmtl_air_nir_fc_enabled() &&
                (!fc_spec_str || fc_spec_str[0] == 0) &&
                nvmtl_air_gateway_specialize_fragment_fc(air, air_size, fc_specs,
                    fc_spec_count, &result->text.gw) == NVMTL_AIR_GATEWAY_OK;
            if (!typed) {
                return sc_fail_native(result, NVMTL_AIR_NIR_ERR_UNSUPPORTED,
                                      "strict fragment function constants are missing required values or do not match AIR metadata");
            }
            /* The specialization is already reflected in canonical code and bindings. */
            fc_specs = NULL;
            fc_spec_count = 0u;
            fc_spec_str = NULL;
        }
        if (nvmtl_air_nvsc_sample_mode(result->text.gw.text, result->text.gw.text_len)) {
            if (fc_spec_count != 0u || (fc_spec_str && fc_spec_str[0] != 0)) {
                result->native_status = NVMTL_AIR_NIR_ERR_UNSUPPORTED;
                result->status = result->native_status;
                snprintf(result->native_error, sizeof result->native_error,
                         "strict sample does not support function constants");
                return result->status;
            }
            opts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
        }
        if (nvmtl_air_nvsc_is_quartzcore_compositor(result->text.gw.text,
                                                    result->text.gw.text_len))
            opts.flags |= NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
        nvmtl_air_nir_strict_selection_push();
        const int nrc = nvmtl_air_nir_compile_graphics_ex(
            result->text.gw.text, &opts, fc_specs, fc_spec_count, fc_spec_str, &result->graphics,
            result->native_error, sizeof result->native_error);
        nvmtl_air_nir_strict_selection_pop();
        result->native_status = nrc;
        if (nrc != NULLARC_AIR_NIR_OK || !sc_graphics_isa_ok(&result->graphics)) {
            if (nrc == NULLARC_AIR_NIR_OK) {
                result->native_error[0] = 0;
                snprintf(result->native_error, sizeof result->native_error,
                         "native graphics result failed ISA/reason sanity gate");
                result->native_status = NVMTL_AIR_NIR_ERR_COMPILE;
            }
            nvmtl_air_nir_graphics_result_free(&result->graphics);
            result->status = result->native_status != 0 ? result->native_status
                                                        : NVMTL_AIR_NIR_ERR_COMPILE;
            return result->status;
        }
        {
            char gerr[NULLARC_AIR_NIR_DIAG_MAX];
            gerr[0] = 0;
            nvmtl_air_nir_gfx_binding_map gbm;
            if (!sc_validate_graphics_layout(&result->graphics,
                                             stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                                                 ? NULLARC_AIR_NIR_STAGE_VERTEX
                                                 : NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                             result->text.gw.text, gerr, sizeof gerr, &gbm)) {
                nvmtl_air_nir_graphics_result_free(&result->graphics);
                result->native_error[0] = 0;
                snprintf(result->native_error, sizeof result->native_error, "%s",
                         gerr[0] ? gerr : "strict graphics layout disagrees with the guarded subset");
                result->native_status = NVMTL_AIR_NIR_ERR_LAYOUT;
                result->status = NVMTL_AIR_NIR_ERR_LAYOUT;
                return result->status;
            }
        }
        result->status = NVMTL_AIR_GATEWAY_OK;
        return NVMTL_AIR_GATEWAY_OK;
    }

    result->status = NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
    return result->status;
}

int nvmtl_air_strict_compile_expected(const uint8_t *air, size_t air_size,
                                      uint32_t stage, const char *entry_name,
                                      const char *cache_dir, uint32_t options,
                                      nvmtl_air_strict_compile_result_t *result)
{
    return nvmtl_air_strict_compile_expected_fc(air, air_size, stage, entry_name,
                                                cache_dir, options, NULL, 0u, NULL, result);
}

static void sc_put_arr32(uint8_t *base, size_t offset, const uint32_t *vals,
                         uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) sc_put32(base + offset + i * 4u, vals[i]);
}

/* Derive the Track G20-B NVSC compositor extension metadata from a validated
 * graphics result and its parsed binding map. Texture/sampler binding masks
 * are the Metal binding indices (bits 0..15), matching the NVSC v2 contract. */
static int sc_compositor_meta(const nullarc_air_nir_graphics_result_t *g,
                              const nvmtl_air_nir_gfx_binding_map *bm,
                              nvmtl_air_nvsc_compositor_t *meta,
                              char *err, size_t err_len)
{
    memset(meta, 0, sizeof *meta);
    nvmtl_air_nir_gfx_layout_compositor_info ci;
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    if (nvmtl_air_nir_gfx_layout_validate_compositor(g, &ci, lerr, sizeof lerr) != 0) {
        snprintf(err, err_len, "compositor metadata refused: %s",
                 lerr[0] ? lerr : "NVSC v2 compositor contract failed");
        return 0;
    }
    meta->flags = ci.flags;
    meta->color_attachment_count = ci.color_attachment_count;
    meta->color_attachment_formats = ci.color_attachment_formats;
    meta->color_attachment_write_mask = ci.color_attachment_write_mask;
    meta->texture_count = ci.texture_count;
    meta->sampler_count = ci.sampler_count;
    meta->blend_compat_flags = ci.blend_compat_flags;
    meta->write_mask_compat_flags = ci.write_mask_compat_flags;
    uint32_t tex_mask = 0u, samp_mask = 0u, n_tex = 0u, n_samp = 0u;
    if (bm) {
        for (uint32_t i = 0u; i < bm->n_tex_slots && i < NVMTL_AIR_NIR_MAX_TEX_SLOTS; i++) {
            const nvmtl_air_nir_tex_slot *slot = &bm->tex_slots[i];
            if (slot->metal_index >= NVMTL_AIR_NVSC_MAX_COMPOSITOR_TEXTURES) {
                snprintf(err, err_len, "compositor texture/sampler binding %u exceeds the NVSC v2 bound",
                         slot->metal_index);
                return 0;
            }
            if (slot->kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) {
                if (samp_mask & (1u << slot->metal_index)) {
                    snprintf(err, err_len, "compositor sampler binding %u is duplicated",
                             slot->metal_index);
                    return 0;
                }
                samp_mask |= 1u << slot->metal_index;
                n_samp++;
            } else {
                if (tex_mask & (1u << slot->metal_index)) {
                    snprintf(err, err_len, "compositor texture binding %u is duplicated",
                             slot->metal_index);
                    return 0;
                }
                tex_mask |= 1u << slot->metal_index;
                n_tex++;
            }
        }
    }
    if (n_tex != ci.texture_count || n_samp != ci.sampler_count) {
        snprintf(err, err_len, "compositor texture/sampler binding map disagrees with the layout counts");
        return 0;
    }
    meta->texture_binding_mask = tex_mask;
    meta->sampler_binding_mask = samp_mask;
    return 1;
}

int nvmtl_air_strict_compile_serialize(const nvmtl_air_strict_compile_result_t *result,
                                       uint8_t **out_bytes, size_t *out_len)
{
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!result || !out_bytes || !out_len || result->status != NVMTL_AIR_GATEWAY_OK ||
        !result->text.gw.text || result->text.gw.text_len == 0u)
        return -1;

    const uint8_t *isa = NULL;
    size_t isa_len = 0u;
    uint32_t rsrc1 = 0u, rsrc2 = 0u, rsrc3 = 0u, rsrc4 = 0u, instructions = 0u;
    uint32_t arg_abi = 0u, user_sgprs = 0u, outputs = 0u;
    uint32_t wave_size = 0u, exec_size = 0u, vgprs = 0u, sgprs = 0u;
    uint32_t lds_bytes = 0u, scratch = 0u, arg_buffer_bytes = 0u;
    uint32_t n_buffers = 0u, n_scalars = 0u, n_arg_slots = 0u, layout_valid = 0u;
    uint32_t tg[3] = { 0u, 0u, 0u };
    nvmtl_air_nir_gfx_binding_map gbm;
    if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
        const nvmtl_air_gateway_compute_t *sum = &result->text.gw.compute;
        if (sum->present != 1u ||
            result->compute.n_buffers > NVMTL_AIR_NVSC_MAX_BUFFERS ||
            result->compute.n_scalars > NVMTL_AIR_NVSC_MAX_SCALARS ||
            result->compute.n_arg_slots > NVMTL_AIR_NVSC_MAX_SLOTS)
            return -1;
        isa = result->compute.isa;
        isa_len = result->compute.isa_bytes;
        rsrc1 = result->compute.rsrc1;
        rsrc2 = result->compute.rsrc2;
        rsrc3 = result->compute.rsrc3;
        rsrc4 = 0u;
        instructions = result->compute.instructions;
        arg_abi = result->compute.arg_abi;
        user_sgprs = result->compute.user_sgpr_count;
        outputs = 0u;
        wave_size = result->compute.wave_size;
        exec_size = result->compute.exec_size;
        vgprs = result->compute.vgprs;
        sgprs = result->compute.sgprs;
        lds_bytes = result->compute.lds_bytes;
        scratch = result->compute.scratch_bytes_per_wave;
        arg_buffer_bytes = result->compute.arg_buffer_bytes;
        n_buffers = result->compute.n_buffers;
        n_scalars = result->compute.n_scalars;
        n_arg_slots = result->compute.n_arg_slots;
        layout_valid = result->compute.layout_valid;
        tg[0] = result->compute.tg[0];
        tg[1] = result->compute.tg[1];
        tg[2] = result->compute.tg[2];
    } else if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS) {
        const uint32_t stage = result->text.stage;
        char err[NULLARC_AIR_NIR_DIAG_MAX];
        if ((stage != NVMTL_AIR_GATEWAY_STAGE_VERTEX && stage != NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) ||
            !sc_validate_graphics_layout(&result->graphics,
                                         stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                                             ? NULLARC_AIR_NIR_STAGE_VERTEX
                                             : NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                         result->text.gw.text, err, sizeof err, &gbm))
            return -1;
        isa = result->graphics.isa;
        isa_len = result->graphics.isa_bytes;
        rsrc1 = result->graphics.rsrc1;
        rsrc2 = result->graphics.rsrc2;
        rsrc3 = result->graphics.rsrc3;
        rsrc4 = result->graphics.rsrc4;
        instructions = result->graphics.instructions;
        arg_abi = result->graphics.arg_abi;
        user_sgprs = result->graphics.user_sgprs;
        outputs = result->graphics.num_outputs;
        wave_size = result->graphics.wave_size;
        exec_size = result->graphics.exec_size;
        vgprs = result->graphics.vgprs;
        sgprs = result->graphics.sgprs;
        lds_bytes = 0u;
        scratch = result->graphics.scratch_bytes_per_wave;
        arg_buffer_bytes = 0u;
        n_buffers = result->graphics.n_buffers;
        n_scalars = result->graphics.n_scalars;
        n_arg_slots = result->graphics.n_arg_slots;
        layout_valid = 1u;
    } else {
        return -1;
    }
    if (!isa || isa_len == 0u) return -1;

    nvmtl_air_nvsc_compositor_t compositor_meta;
    memset(&compositor_meta, 0, sizeof compositor_meta);
    uint32_t container_version = NVMTL_AIR_NVSC_VERSION;
    int compositor_ext = 0;
    if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS &&
        result->text.stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
        nvmtl_air_nvsc_is_quartzcore_compositor(result->text.gw.text,
                                                result->text.gw.text_len)) {
        char cerr[NULLARC_AIR_NIR_DIAG_MAX];
        cerr[0] = 0;
        if (!sc_compositor_meta(&result->graphics, &gbm, &compositor_meta,
                                cerr, sizeof cerr))
            return -1;
        if (nvmtl_air_nvsc_compositor_required(&compositor_meta)) {
            compositor_ext = 1;
            container_version = NVMTL_AIR_NVSC_VERSION_COMPOSITOR;
        }
    }

    const size_t entry_len = strlen(result->text.entry_name);
    const size_t text_len = result->text.gw.text_len;
    if (entry_len == 0u || entry_len > NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME) return -1;
    if (text_len > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES || isa_len > 0xFFFFFFFFu) return -1;
    const size_t ext_bytes = compositor_ext ? NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES : 0u;
    if (entry_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES ||
        text_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES - entry_len ||
        isa_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES - entry_len - text_len ||
        ext_bytes > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES - entry_len - text_len - isa_len)
        return -1;
    const size_t total = NV_ISAC_SC_HEADER_BYTES + entry_len + text_len + isa_len + ext_bytes;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;
    memset(buf, 0, NV_ISAC_SC_HEADER_BYTES);
    memcpy(buf + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_VERSION, container_version);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_STAGE, result->text.stage);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, result->native_kind);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS, (uint32_t)result->native_status);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    sc_put64(buf + NVMTL_AIR_NVSC_OFF_ISA_LEN, (uint64_t)isa_len);
    sc_put64(buf + NVMTL_AIR_NVSC_OFF_TEXT_LEN, (uint64_t)text_len);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_RSRC1, rsrc1);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_RSRC2, rsrc2);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_RSRC3, rsrc3);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_RSRC4, rsrc4);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, instructions);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_ARG_ABI, arg_abi);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, wave_size);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_EXEC_SIZE, exec_size);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_VGPRS, vgprs);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_SGPRS, sgprs);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_LDS_BYTES, lds_bytes);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, scratch);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, user_sgprs);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES, arg_buffer_bytes);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_N_BUFFERS, n_buffers);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_N_SCALARS, n_scalars);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, n_arg_slots);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, layout_valid);
    uint32_t feature_flags = 0u;
    if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS) {
        const nullarc_air_nir_graphics_result_t *g = &result->graphics;
        if (g->has_discard) feature_flags |= NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD;
        if (g->has_textures) feature_flags |= NVMTL_AIR_NVSC_GFX_FEATURE_HAS_TEXTURES;
        if (g->vs_has_attr_ring) feature_flags |= NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING;
        feature_flags |= (g->num_inputs & NVMTL_AIR_NVSC_GFX_NUM_INPUTS_MASK)
                         << NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT;
        feature_flags |= (g->n_textures & NVMTL_AIR_NVSC_GFX_N_TEXTURES_MASK)
                         << NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT;
        feature_flags |= (g->n_samplers & NVMTL_AIR_NVSC_GFX_N_SAMPLERS_MASK)
                         << NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT;
    }
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, feature_flags);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_RESERVED0, 0u);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_TG0, tg[0]);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_TG1, tg[1]);
    sc_put32(buf + NVMTL_AIR_NVSC_OFF_TG2, tg[2]);
    if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
        const nvmtl_air_gateway_compute_t *sum = &result->text.gw.compute;
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_PARAM_COUNT, sum->param_count);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, sum->has_thread_position);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM, sum->thread_position_param_index);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE, sum->mode);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_PARAM, sum->buffer_param_index,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, sum->buffer_binding,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, sum->buffer_access,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, sum->buffer_type_size,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, sum->buffer_type_align,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, sum->buffer_flags,
                     NVMTL_AIR_NVSC_MAX_BUFFERS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_SCALAR_PARAM, sum->scalar_param_index,
                     NVMTL_AIR_NVSC_MAX_SCALARS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_SCALAR_BINDING, sum->scalar_binding,
                     NVMTL_AIR_NVSC_MAX_SCALARS);
        sc_put_arr32(buf, NVMTL_AIR_NVSC_OFF_SCALAR_BYTES, sum->scalar_bytes,
                     NVMTL_AIR_NVSC_MAX_SCALARS);
    } else if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS) {
        const nullarc_air_nir_graphics_result_t *g = &result->graphics;
        const int scalable_vs = sc_is_scalable_vs_result(g);
        const int direct_vs = !scalable_vs && g->stage == NULLARC_AIR_NIR_STAGE_VERTEX &&
                              g->n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS;
        const int attribute_vs = !scalable_vs && g->stage == NULLARC_AIR_NIR_STAGE_VERTEX &&
                                 g->num_inputs != 0u;
        const int gpupass = g->stage == NULLARC_AIR_NIR_STAGE_FRAGMENT &&
                            nvmtl_air_nir_is_guarded_gpupass(result->text.gw.text);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_PARAM_COUNT, 0u);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, 0u);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM, 0u);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE, 0u);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
        for (uint32_t i = 0; i < NVMTL_AIR_NVSC_MAX_BUFFERS && i < g->n_buffers; i++) {
            sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING + i * 4u,
                     gbm.buffer_binding[i]);
            /* Guarded buffer descriptors: float4 (16/16) for the legacy VS/PS
             * shapes, interleaved float4x2 (32/16) for the interpolated VS. */
            const uint32_t bsize = gpupass ? gbm.buffer_span[i] :
                                  direct_vs ? nvmtl_air_render_direct_vs_buffer_size(i) :
                                  attribute_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_SIZE :
                                  scalable_vs ? 16u :
                                  (g->vs_param_exports == 1u ? 32u : 16u);
            const uint32_t align = gpupass ? gbm.buffer_align[i] :
                                   direct_vs ? nvmtl_air_render_direct_vs_buffer_align(i) :
                                   attribute_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_ALIGN :
                                   scalable_vs ? 16u : 16u;
            if (gpupass || direct_vs) sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM + i * 4u,
                                               gpupass ? gbm.buffer_param[i] : i);
            if (attribute_vs) sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM,
                                       NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_PARAM);
            sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS + i * 4u,
                     NVMTL_AIR_NVSC_ACCESS_READ);
            sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE + i * 4u, bsize);
            sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN + i * 4u, align);
            sc_put32(buf + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS + i * 4u,
                     NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
        }
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG, g->spi_vs_out_config);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, g->spi_shader_pos_format);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_PA_CL_VS_OUT_CNTL, g->pa_cl_vs_out_cntl);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS, g->vs_param_exports);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, g->spi_ps_input_ena);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, g->spi_ps_input_addr);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, g->spi_ps_in_control);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, g->spi_shader_col_format);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, g->cb_shader_mask);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, g->spi_baryc_cntl);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL, g->db_shader_control);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT,
                 g->spi_ps_input_cntl_count);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, g->desc_table_sgpr_offset);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, g->attr_ring_sgpr_offset);
        sc_put32(buf + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, g->num_outputs);
    }
    {
        const nullarc_air_nir_arg_slot *aslots =
            (result->native_kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE)
                ? result->compute.arg_slots : result->graphics.arg_slots;
        for (uint32_t k = 0; k < n_arg_slots && k < NVMTL_AIR_NVSC_MAX_SLOTS; k++) {
            const size_t off = NVMTL_AIR_NVSC_OFF_ARG_SLOTS +
                               (size_t)k * NVMTL_AIR_NVSC_ARG_SLOT_BYTES;
            sc_put32(buf + off + 0u, aslots[k].kind);
            sc_put32(buf + off + 4u, aslots[k].index);
            sc_put32(buf + off + 8u, aslots[k].offset);
            sc_put32(buf + off + 12u, aslots[k].size);
        }
    }
    size_t off = NV_ISAC_SC_HEADER_BYTES;
    memcpy(buf + off, result->text.entry_name, entry_len);
    off += entry_len;
    memcpy(buf + off, result->text.gw.text, text_len);
    off += text_len;
    memcpy(buf + off, isa, isa_len);
    off += isa_len;
    if (compositor_ext) {
        if (!nvmtl_air_nvsc_compositor_ext_encode(buf + off, &compositor_meta)) {
            free(buf);
            return -1;
        }
        off += NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES;
    }
    if (off != total) {
        free(buf);
        return -1;
    }
    (void)user_sgprs;
    (void)outputs;
    *out_bytes = buf;
    *out_len = total;
    return 0;
}

void nvmtl_air_strict_compile_result_free(nvmtl_air_strict_compile_result_t *result)
{
    if (!result) return;
    nvmtl_air_strict_result_free(&result->text);
    nvmtl_air_nir_compiled_free(&result->compute);
    nvmtl_air_nir_graphics_result_free(&result->graphics);
    memset(result, 0, sizeof *result);
}
