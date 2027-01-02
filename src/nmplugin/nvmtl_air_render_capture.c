/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_render_capture.c - Item 325 strict NVSC constant VS/PS render
 * pipeline validation and offline pre-submission draw capture. Pure C11; no
 * Vulkan, LLVM, translator, dynamic loader, subprocess, device or environment
 * access. Uses the pure-C G1 render classifier/PM4 encoder/IB packet-walk gate
 * with capture-only placeholder placement addresses. Never submitted.
 */
#include "nvmtl_air_render_capture.h"

#include "nvmtl_air_nir_gfx_layout.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_pm4_gfx11_render.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RENDER_PIPELINE_MAGIC 0x52495033u /* "RIP3" */

static void rp_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static uint32_t rp_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rp_get64(const uint8_t *p)
{
    uint64_t v = 0u;
    for (unsigned i = 0; i < 8u; i++) v |= (uint64_t)p[i] << (8u * i);
    return v;
}

static uint64_t rp_fnv1a64(const uint8_t *data, size_t len)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int rp_bare_name(const char *s)
{
    if (!s || !s[0]) return 0;
    const unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
        return 0;
    for (size_t i = 1; s[i]; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

static int rp_format_g1(uint64_t fmt, nvmtl_g1_pixel_format *out)
{
    if (!out) return 0;
    /* Packed FP16 color exports lose RGBA16Unorm precision. XR formats need
     * extended-range encoding (and BGRA10_XR a different 64-bit layout). */
    switch (fmt) {
    case NVMTL_AIR_RENDER_FMT_BGRA8_UNORM: *out = NVMTL_G1_FMT_BGRA8_UNORM; return 1;
    case NVMTL_AIR_RENDER_FMT_BGRA8_SRGB:  *out = NVMTL_G1_FMT_BGRA8_SRGB;  return 1;
    case NVMTL_AIR_RENDER_FMT_RGBA8_UNORM: *out = NVMTL_G1_FMT_RGBA8_UNORM; return 1;
    case NVMTL_AIR_RENDER_FMT_RGBA8_SRGB:  *out = NVMTL_G1_FMT_RGBA8_SRGB;  return 1;
    case NVMTL_AIR_RENDER_FMT_RGB10A2_UNORM: *out = NVMTL_G1_FMT_RGB10A2_UNORM; return 1;
    case NVMTL_AIR_RENDER_FMT_BGR10A2_UNORM: *out = NVMTL_G1_FMT_BGR10A2_UNORM; return 1;
    case NVMTL_AIR_RENDER_FMT_RGBA16_FLOAT:  *out = NVMTL_G1_FMT_RGBA16_FLOAT; return 1;
    default: return 0;
    }
}

uint32_t nvmtl_air_render_target_bpp(uint64_t format)
{
    nvmtl_g1_pixel_format gfmt;
    return rp_format_g1(format, &gfmt) ? nvmtl_g1_format_bpp(gfmt) : 0u;
}

static int rp_pitch_valid(uint32_t width, uint32_t pitch, uint32_t bpp)
{
    return bpp && pitch % NVMTL_G1_SURF_PITCH_ALIGN == 0u &&
        pitch >= (uint64_t)width * bpp && pitch / bpp <= NVMTL_G1_SURF_MAX_DIM;
}

/* ---- NVSC graphics stage parser ---- */

struct nvmtl_air_render_pipeline {
    uint32_t magic;
    uint32_t refs;
    uint8_t *vs_isa;
    uint8_t *ps_isa;
    uint32_t vs_isa_bytes;
    uint32_t ps_isa_bytes;
    nvmtl_air_render_pipeline_info_t info;
    nullarc_air_nir_arg_slot vs_slots[NVMTL_AIR_NVSC_MAX_SLOTS];
    nullarc_air_nir_arg_slot ps_slots[NVMTL_AIR_NVSC_MAX_SLOTS];
};
typedef struct nvmtl_air_render_pipeline rp_pipeline_t;

static void rp_pipeline_retain(nvmtl_air_render_pipeline_t *p)
{
    if (p && p->magic == RENDER_PIPELINE_MAGIC) p->refs++;
}

static void rp_pipeline_release(nvmtl_air_render_pipeline_t *p)
{
    if (!p || p->magic != RENDER_PIPELINE_MAGIC) return;
    if (p->refs > 0u) p->refs--;
    if (p->refs == 0u) {
        p->magic = 0u;
        free(p->vs_isa);
        free(p->ps_isa);
        p->vs_isa = NULL;
        p->ps_isa = NULL;
        free(p);
    }
}

static int rp_parse_stage(const uint8_t *nvsc, size_t nvsc_len,
                          uint32_t expected_stage,
                          nvmtl_air_render_stage_info_t *info,
                          uint8_t **isa_out,
                          nullarc_air_nir_arg_slot slots[NVMTL_AIR_NVSC_MAX_SLOTS],
                          char *err, size_t err_len)
{
    if (isa_out) *isa_out = NULL;
    if (!nvsc || !info || !isa_out || !slots) {
        rp_err(err, err_len, "null graphics NVSC input or output");
        return NVMTL_AIR_RENDER_ERR_ARG;
    }
    memset(info, 0, sizeof *info);
    memset(slots, 0, NVMTL_AIR_NVSC_MAX_SLOTS * sizeof *slots);
    if (nvsc_len < NVMTL_AIR_NVSC_HEADER_BYTES || nvsc_len > 64u * 1024u * 1024u) {
        rp_err(err, err_len, "graphics NVSC size is outside bounds");
        return NVMTL_AIR_RENDER_ERR_NVSC_SIZE;
    }
    if (memcmp(nvsc + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u) != 0) {
        rp_err(err, err_len, "graphics NVSC magic mismatch");
        return NVMTL_AIR_RENDER_ERR_NVSC_MAGIC;
    }
    if (rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_VERSION) != NVMTL_AIR_NVSC_VERSION) {
        rp_err(err, err_len, "graphics NVSC version unsupported");
        return NVMTL_AIR_RENDER_ERR_NVSC_VERSION;
    }
    const uint32_t stage = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_STAGE);
    const uint32_t kind = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_NATIVE_KIND);
    if (stage != NVMTL_AIR_NVSC_STAGE_VERTEX && stage != NVMTL_AIR_NVSC_STAGE_FRAGMENT) {
        rp_err(err, err_len, "graphics NVSC stage is neither vertex nor fragment");
        return NVMTL_AIR_RENDER_ERR_NVSC_STAGE;
    }
    if (stage != expected_stage) {
        rp_err(err, err_len, "graphics NVSC stage mismatch");
        return NVMTL_AIR_RENDER_ERR_NVSC_STAGE;
    }
    if (kind != NVMTL_AIR_NVSC_NATIVE_GRAPHICS) {
        rp_err(err, err_len, "graphics NVSC native kind mismatch");
        return NVMTL_AIR_RENDER_ERR_NVSC_KIND;
    }
    if (rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS) != 0u) {
        rp_err(err, err_len, "graphics NVSC native status is not OK");
        return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
    }
    const uint32_t entry_len = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_ENTRY_LEN);
    const uint64_t isa_len64 = rp_get64(nvsc + NVMTL_AIR_NVSC_OFF_ISA_LEN);
    const uint64_t text_len64 = rp_get64(nvsc + NVMTL_AIR_NVSC_OFF_TEXT_LEN);
    if (entry_len == 0u || entry_len > NVMTL_AIR_RENDER_MAX_ENTRY ||
        isa_len64 < 4u || isa_len64 > 0xFFFFFFFFu || (isa_len64 & 3u) != 0u ||
        text_len64 == 0u || text_len64 > NVMTL_AIR_RENDER_MAX_TEXT_BYTES) {
        rp_err(err, err_len, "graphics NVSC entry/ISA/text lengths are invalid");
        return NVMTL_AIR_RENDER_ERR_NVSC_SIZE;
    }
    if ((uint64_t)NVMTL_AIR_NVSC_HEADER_BYTES + entry_len +
            text_len64 + isa_len64 != (uint64_t)nvsc_len) {
        rp_err(err, err_len, "graphics NVSC trailing sizes do not match the container");
        return NVMTL_AIR_RENDER_ERR_NVSC_SIZE;
    }
    const uint8_t *entry_ptr = nvsc + NVMTL_AIR_NVSC_HEADER_BYTES;
    const uint8_t *text_ptr = entry_ptr + entry_len;
    const uint8_t *isa_ptr = text_ptr + (size_t)text_len64;
    const size_t isa_len = (size_t)isa_len64;
    for (size_t i = 0; i < entry_len; i++) {
        if (entry_ptr[i] == 0u || entry_ptr[i] < 0x21u || entry_ptr[i] > 0x7eu) {
            rp_err(err, err_len, "graphics NVSC entry name has an unsafe byte");
            return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
        }
    }
    for (size_t i = 0; i < (size_t)text_len64; i++) {
        if (text_ptr[i] == 0u) {
            rp_err(err, err_len, "graphics NVSC text contains a NUL byte");
            return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
        }
    }
    char entry[NVMTL_AIR_RENDER_MAX_ENTRY + 1u] = {0};
    memcpy(entry, entry_ptr, entry_len);
    entry[entry_len] = 0;
    if (!rp_bare_name(entry)) {
        rp_err(err, err_len, "graphics NVSC entry name is not a bare identifier");
        return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
    }

    info->stage = stage;
    info->native_kind = kind;
    memcpy(info->entry_name, entry, sizeof entry);
    info->isa_bytes = (uint32_t)isa_len;
    info->instructions = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS);
    info->vgprs = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_VGPRS);
    info->sgprs = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SGPRS);
    info->rsrc1 = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC1);
    info->rsrc2 = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC2);
    info->rsrc3 = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC3);
    info->rsrc4 = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC4);
    info->wave_size = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_WAVE_SIZE);
    info->exec_size = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_EXEC_SIZE);
    info->scratch_bytes_per_wave = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE);
    info->user_sgprs = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT);
    info->arg_abi = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_ARG_ABI);
    info->arg_buffer_bytes = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES);
    info->n_buffers = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_BUFFERS);
    info->n_scalars = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_SCALARS);
    info->n_arg_slots = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS);
    info->layout_valid = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID);
    const uint32_t feature_flags = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS);
    info->spi_vs_out_config = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG);
    info->spi_shader_pos_format = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT);
    info->pa_cl_vs_out_cntl = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_PA_CL_VS_OUT_CNTL);
    info->vs_param_exports = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS);
    info->spi_ps_input_ena = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA);
    info->spi_ps_input_addr = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR);
    info->spi_ps_in_control = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL);
    info->spi_shader_col_format = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT);
    info->cb_shader_mask = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK);
    info->spi_baryc_cntl = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL);
    info->db_shader_control = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL);
    info->spi_ps_input_cntl_count = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT);
    info->desc_table_sgpr_offset = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR);
    info->attr_ring_sgpr_offset = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR);
    const uint32_t num_outputs = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS);

    info->num_inputs = (feature_flags >> NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT) &
                       NVMTL_AIR_NVSC_GFX_NUM_INPUTS_MASK;
    info->n_textures = (feature_flags >> NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT) &
                       NVMTL_AIR_NVSC_GFX_N_TEXTURES_MASK;
    info->n_samplers = (feature_flags >> NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT) &
                       NVMTL_AIR_NVSC_GFX_N_SAMPLERS_MASK;
    info->has_discard = (feature_flags & NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD) ? 1u : 0u;
    info->has_textures = (feature_flags & NVMTL_AIR_NVSC_GFX_FEATURE_HAS_TEXTURES) ? 1u : 0u;
    info->vs_has_attr_ring =
        (feature_flags & NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING) ? 1u : 0u;
    info->num_outputs = num_outputs;

    if (rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT) != 1u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_PARAM_COUNT) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG0) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG1) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG2) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_RESERVED0) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_LDS_BYTES) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_RESERVED1) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_RESERVED2) != 0u ||
        rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_GFX_RESERVED3) != 0u) {
        rp_err(err, err_len, "graphics NVSC compute/reserved fields are nonzero or summary missing");
        return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
    }
    if (info->layout_valid != 1u) {
        rp_err(err, err_len, "graphics NVSC layout was not validated by strict compile");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    if (info->wave_size != 32u) {
        rp_err(err, err_len, "graphics NVSC stage is not Wave32");
        return NVMTL_AIR_RENDER_ERR_NVSC_ISA;
    }
    const int direct_vs = stage == NVMTL_AIR_NVSC_STAGE_VERTEX &&
                          info->n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS;
    const int attribute_vs = stage == NVMTL_AIR_NVSC_STAGE_VERTEX && info->num_inputs != 0u;
    const int gpupass = stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT && strcmp(entry, "GPUPass") == 0;
    if (info->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || info->arg_buffer_bytes != 0u ||
        info->n_scalars != 0u || (info->n_buffers > 1u && !direct_vs && !gpupass) ||
        info->n_arg_slots != info->n_buffers + (uint32_t)attribute_vs) {
        rp_err(err, err_len, "graphics NVSC ABI is not the guarded direct layout");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    if (info->instructions == 0u ||
        (uint64_t)info->instructions > (uint64_t)isa_len / 4u ||
        isa_len < 4u || rp_get32(isa_ptr + isa_len - 4u) != NVMTL_AIR_NIR_GFX_S_ENDPGM) {
        rp_err(err, err_len, "graphics NVSC ISA failed the s_endpgm/instruction-size gate");
        return NVMTL_AIR_RENDER_ERR_NVSC_ISA;
    }
    info->sample_mode = nvmtl_air_nvsc_sample_mode((const char *)text_ptr, (size_t)text_len64);
    const uint32_t sampled = info->sample_mode != 0u;
    const uint32_t max_textures = gpupass ? 2u : 1u;
    if (info->desc_table_sgpr_offset != (sampled ? 2u * info->n_buffers : NVMTL_AIR_NIR_GFX_SGPR_NONE) ||
        info->has_discard != 0u || info->has_textures != sampled ||
        info->n_textures < sampled || info->n_textures > max_textures * sampled ||
        info->n_samplers != sampled ||
        (gpupass && (info->sample_mode != NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE || info->n_buffers > 6u)) ||
        (sampled && (stage != NVMTL_AIR_RENDER_STAGE_FRAGMENT || (!gpupass && info->n_buffers != 0u) ||
                     info->num_inputs != 1u || info->user_sgprs != 2u * (info->n_buffers + 1u)))) {
        rp_err(err, err_len,
               "graphics NVSC declares an unsupported descriptor table, discard or texture");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    nvmtl_air_nir_gfx_binding_map gpupass_map;
    if (gpupass) {
        char *text = malloc((size_t)text_len64 + 1u);
        if (!text) return NVMTL_AIR_RENDER_ERR_NOMEM;
        memcpy(text, text_ptr, (size_t)text_len64);
        text[text_len64] = 0;
        const int valid = nvmtl_air_nir_is_guarded_gpupass(text) &&
            nvmtl_air_nir_parse_graphics_bindings(text, stage, info->n_buffers,
                info->n_textures, info->n_samplers, &gpupass_map, NULL, 0u);
        free(text);
        if (!valid || !gpupass_map.has_tex_slots || gpupass_map.buffer_unused_mask ||
            gpupass_map.n_tex_slots != info->n_textures + 1u) {
            rp_err(err, err_len, "GPUPass AIR binding metadata disagrees with NVSC");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
        for (uint32_t i = 0; i < gpupass_map.n_tex_slots; i++) {
            const nvmtl_air_nir_tex_slot *slot = &gpupass_map.tex_slots[i];
            const uint32_t want_kind = i == info->n_textures ? NVMTL_AIR_NIR_TEX_KIND_SAMPLER :
                i == 0u ? NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D : NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY;
            const uint32_t want_index = want_kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY;
            if (slot->kind != want_kind || slot->metal_index != want_index ||
                slot->table_byte_off != i * 32u || slot->access_write) {
                rp_err(err, err_len, "GPUPass AIR descriptor slot %u is invalid", i);
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
        }
        info->is_gpupass = 1u;
    }
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        if ((info->spi_shader_pos_format & 0xFu) == 0u ||
            (attribute_vs && (info->num_inputs != NVMTL_AIR_RENDER_ATTRIBUTE_COUNT ||
                              info->n_buffers != 1u || info->vs_param_exports != 1u ||
                              info->spi_shader_pos_format != 4u)) ||
            info->spi_ps_input_cntl_count != 0u ||
            info->num_outputs < 1u || info->num_outputs > 2u ||
            info->vs_param_exports > 1u) {
            rp_err(err, err_len, "graphics NVSC vertex stage interface metadata is invalid");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
        if (info->vs_param_exports == 0u) {
            if (direct_vs || info->vs_has_attr_ring != 0u ||
                info->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE ||
                info->num_outputs != 1u || info->scratch_bytes_per_wave != 0u) {
                rp_err(err, err_len, "graphics NVSC constant/vertex-buffer vertex stage declares stray varying metadata");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
            if (info->n_buffers == 1u) {
                if (info->user_sgprs != 2u || info->n_arg_slots != 1u) {
                    rp_err(err, err_len, "graphics NVSC vertex buffer USER_DATA layout is invalid");
                    return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
                }
            } else if (info->user_sgprs != 0u) {
                rp_err(err, err_len, "graphics NVSC constant vertex stage has USER_DATA without a buffer");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
        } else {
            const uint32_t ring_offset = 2u * info->n_buffers;
            if (info->vs_has_attr_ring != 1u || info->attr_ring_sgpr_offset != ring_offset ||
                info->num_outputs != 2u || (!direct_vs && info->n_buffers != 1u) ||
                info->user_sgprs != ring_offset + (attribute_vs ? 6u : 4u) ||
                (direct_vs && (info->scratch_bytes_per_wave > NVMTL_AIR_RENDER_DIRECT_VS_MAX_SCRATCH ||
                               info->scratch_bytes_per_wave % 256u != 0u)) ||
                (attribute_vs && (info->scratch_bytes_per_wave > NVMTL_AIR_RENDER_ATTRIBUTE_VS_MAX_SCRATCH ||
                                  info->scratch_bytes_per_wave % 256u != 0u)) ||
                info->spi_vs_out_config != 0u || info->pa_cl_vs_out_cntl != 0u) {
                rp_err(err, err_len,
                       "graphics NVSC interpolated vertex stage attribute-ring/export/USER_DATA layout is invalid");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
        }
    } else {
        if (info->num_outputs != 1u || info->num_inputs > 1u ||
            (info->scratch_bytes_per_wave != 0u && (!gpupass ||
             info->scratch_bytes_per_wave > 1024u || info->scratch_bytes_per_wave % 256u != 0u)) ||
            info->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE ||
            info->spi_shader_col_format != 4u || info->cb_shader_mask != 0xFu ||
            info->vs_param_exports != 0u || info->vs_has_attr_ring != 0u) {
            rp_err(err, err_len, "graphics NVSC fragment stage is not the guarded RT0 interpolated/constant subset");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
        if (info->num_inputs == 0u) {
            if (info->spi_ps_input_cntl_count != 0u) {
                rp_err(err, err_len, "graphics NVSC constant fragment stage declares input slots");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
            if (info->n_buffers == 1u) {
                if (info->user_sgprs != 2u || info->n_arg_slots != 1u) {
                    rp_err(err, err_len, "graphics NVSC fragment buffer USER_DATA layout is invalid");
                    return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
                }
            } else if (info->user_sgprs != 0u) {
                rp_err(err, err_len, "graphics NVSC fragment stage has USER_DATA without a buffer");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
        } else {
            if (info->spi_ps_input_cntl_count != 1u ||
                info->user_sgprs != 2u * (info->n_buffers + sampled) ||
                info->spi_ps_input_ena != 0x00000002u ||
                info->spi_ps_input_addr != 0x00000002u ||
                info->spi_ps_in_control != 0x00008001u ||
                info->spi_baryc_cntl != 0x00020000u) {
                rp_err(err, err_len,
                       "graphics NVSC fragment interpolated input SPI/barycentric slot metadata is not perspective-center slot 0");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
        }
    }

    for (uint32_t i = 0; i < NVMTL_AIR_NVSC_MAX_BUFFERS; i++) {
        info->buffer_binding[i] = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING + i * 4u);
        info->buffer_access[i] = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS + i * 4u);
        info->buffer_type_size[i] = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE + i * 4u);
        info->buffer_type_align[i] = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN + i * 4u);
        info->buffer_flags[i] = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS + i * 4u);
        const uint32_t bparam = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM + i * 4u);
        const uint32_t want_size = direct_vs ? nvmtl_air_render_direct_vs_buffer_size(i) :
                                   attribute_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_SIZE :
                                   (info->vs_param_exports == 1u ? 32u : 16u);
        const uint32_t want_align = direct_vs ? nvmtl_air_render_direct_vs_buffer_align(i) :
                                    attribute_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_ALIGN : 16u;
        if (i >= info->n_buffers) {
            if ((bparam | info->buffer_binding[i] | info->buffer_access[i] |
                 info->buffer_type_size[i] | info->buffer_type_align[i] |
                 info->buffer_flags[i]) != 0u) {
                rp_err(err, err_len, "graphics NVSC unused buffer entries must be zero");
                return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
            }
        } else {
            if (bparam != (gpupass ? gpupass_map.buffer_param[i] : direct_vs ? i :
                          attribute_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_PARAM : 0u) ||
                (direct_vs && info->buffer_binding[i] != i) ||
                (attribute_vs && info->buffer_binding[i] != NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_BINDING) ||
                (gpupass && info->buffer_binding[i] != gpupass_map.buffer_binding[i]) ||
                info->buffer_binding[i] >= NULLARC_AIR_NIR_MAX_BUFFERS ||
                info->buffer_access[i] != NVMTL_AIR_NVSC_ACCESS_READ ||
                info->buffer_type_size[i] != (gpupass ? gpupass_map.buffer_span[i] : want_size) ||
                info->buffer_type_align[i] != (gpupass ? gpupass_map.buffer_align[i] : want_align) ||
                info->buffer_flags[i] != NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED) {
                rp_err(err, err_len, "graphics NVSC buffer binding metadata is invalid");
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
            for (uint32_t j = 0; j < i; j++)
                if (info->buffer_binding[j] == info->buffer_binding[i]) {
                    rp_err(err, err_len, "graphics NVSC buffer bindings are duplicated");
                    return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
                }
        }
    }
    for (uint32_t i = 0; i < NVMTL_AIR_NVSC_MAX_SCALARS; i++) {
        const uint32_t a = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_PARAM + i * 4u);
        const uint32_t b = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_BINDING + i * 4u);
        const uint32_t c = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_BYTES + i * 4u);
        if ((a | b | c) != 0u) {
            rp_err(err, err_len, "graphics NVSC scalar entries must be zero");
            return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
        }
    }
    for (uint32_t k = 0; k < NVMTL_AIR_NVSC_MAX_SLOTS; k++) {
        const uint8_t *sp = nvsc + NVMTL_AIR_NVSC_OFF_ARG_SLOTS +
                            (size_t)k * NVMTL_AIR_NVSC_ARG_SLOT_BYTES;
        const uint32_t sk = rp_get32(sp + 0u);
        const uint32_t si = rp_get32(sp + 4u);
        const uint32_t so = rp_get32(sp + 8u);
        const uint32_t ss = rp_get32(sp + 12u);
        if (k >= info->n_arg_slots) {
            if ((sk | si | so | ss) != 0u) {
                rp_err(err, err_len, "graphics NVSC unused arg slot entries must be zero");
                return NVMTL_AIR_RENDER_ERR_NVSC_FIELD;
            }
            continue;
        }
        slots[k].kind = sk;
        slots[k].index = si;
        slots[k].offset = so;
        slots[k].size = ss;
        info->arg_slot_kind[k] = sk;
        info->arg_slot_index[k] = si;
        info->arg_slot_offset[k] = so;
        info->arg_slot_size[k] = ss;
    }
    for (uint32_t i = 0; i < info->n_buffers; i++) {
        if (slots[i].kind != NULLARC_AIR_NIR_SLOT_BUFFER || slots[i].index != i ||
            slots[i].offset != 2u * i || slots[i].size != 2u) {
            rp_err(err, err_len, "graphics NVSC buffer argument slot is not the direct 2-word slot");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
    }
    if (attribute_vs && (slots[1].kind != NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE ||
                         slots[1].index != 0u || slots[1].offset != 6u || slots[1].size != 2u)) {
        rp_err(err, err_len, "graphics NVSC vertex input table slot is invalid");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }

    uint8_t *isa = (uint8_t *)malloc(isa_len);
    if (!isa) {
        rp_err(err, err_len, "out of memory copying graphics stage ISA");
        return NVMTL_AIR_RENDER_ERR_NOMEM;
    }
    memcpy(isa, isa_ptr, isa_len);

    /* Re-run the shared GFX11 graphics binding layout contract on a
     * reconstructed result; this checks stage invariants, ISA rules, USER_DATA
     * coverage and arg-slot packing without touching any loader/compiler. */
    nullarc_air_nir_graphics_result_t gfx;
    memset(&gfx, 0, sizeof gfx);
    gfx.struct_size = (uint32_t)sizeof gfx;
    gfx.abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    gfx.stage = stage;
    gfx.reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    gfx.isa = isa;
    gfx.isa_bytes = isa_len;
    gfx.instructions = info->instructions;
    gfx.vgprs = info->vgprs;
    gfx.sgprs = info->sgprs;
    gfx.lds_bytes = 0u;
    gfx.wave_size = info->wave_size;
    gfx.exec_size = info->exec_size;
    gfx.scratch_bytes_per_wave = info->scratch_bytes_per_wave;
    gfx.rsrc1 = info->rsrc1;
    gfx.rsrc2 = info->rsrc2;
    gfx.rsrc3 = info->rsrc3;
    gfx.rsrc4 = info->rsrc4;
    gfx.num_inputs = info->num_inputs;
    gfx.num_outputs = info->num_outputs;
    gfx.has_discard = info->has_discard;
    gfx.has_textures = info->has_textures;
    gfx.n_textures = info->n_textures;
    gfx.n_samplers = info->n_samplers;
    gfx.spi_vs_out_config = info->spi_vs_out_config;
    gfx.spi_shader_pos_format = info->spi_shader_pos_format;
    gfx.pa_cl_vs_out_cntl = info->pa_cl_vs_out_cntl;
    gfx.vs_param_exports = info->vs_param_exports;
    gfx.vs_has_attr_ring = info->vs_has_attr_ring;
    gfx.spi_ps_input_ena = info->spi_ps_input_ena;
    gfx.spi_ps_input_addr = info->spi_ps_input_addr;
    gfx.spi_ps_in_control = info->spi_ps_in_control;
    gfx.spi_shader_col_format = info->spi_shader_col_format;
    gfx.cb_shader_mask = info->cb_shader_mask;
    gfx.spi_baryc_cntl = info->spi_baryc_cntl;
    gfx.db_shader_control = info->db_shader_control;
    gfx.spi_ps_input_cntl_count = info->spi_ps_input_cntl_count;
    gfx.user_sgprs = info->user_sgprs;
    gfx.desc_table_sgpr_offset = info->desc_table_sgpr_offset;
    gfx.attr_ring_sgpr_offset = info->attr_ring_sgpr_offset;
    gfx.arg_abi = info->arg_abi;
    gfx.arg_buffer_bytes = info->arg_buffer_bytes;
    gfx.n_buffers = info->n_buffers;
    gfx.n_scalars = info->n_scalars;
    gfx.n_arg_slots = info->n_arg_slots;
    for (uint32_t k = 0; k < info->n_arg_slots && k < NULLARC_AIR_NIR_MAX_SLOTS; k++)
        gfx.arg_slots[k] = slots[k];
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    if (nvmtl_air_nir_gfx_layout_validate(&gfx, NULL, NULL, lerr, sizeof lerr) != 0) {
        free(isa);
        rp_err(err, err_len, "graphics NVSC layout gate refused: %s",
               lerr[0] ? lerr : "graphics layout invalid");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    info->isa_fnv1a64 = rp_fnv1a64(isa, isa_len);
    *isa_out = isa;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_pipeline_create(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
                                     const uint8_t *ps_nvsc, size_t ps_nvsc_len,
                                     nvmtl_air_render_pipeline_t **out,
                                     char *err, size_t err_len)
{
    return nvmtl_air_render_pipeline_create_with_color(vs_nvsc, vs_nvsc_len, ps_nvsc, ps_nvsc_len,
                                                       NULL, out, err, err_len);
}

int nvmtl_air_render_pipeline_create_with_color(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
                                                const uint8_t *ps_nvsc, size_t ps_nvsc_len,
                                                const nvmtl_air_render_color_state_t *color,
                                                nvmtl_air_render_pipeline_t **out,
                                                char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!vs_nvsc || !ps_nvsc || !out) {
        rp_err(err, err_len, "null graphics NVSC input or output");
        return NVMTL_AIR_RENDER_ERR_ARG;
    }
    if (color && color->target_mask > 0xFu) {
        rp_err(err, err_len, "invalid color write mask");
        return NVMTL_AIR_RENDER_ERR_ARG;
    }
    nvmtl_air_render_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    nullarc_air_nir_arg_slot vs_slots[NVMTL_AIR_NVSC_MAX_SLOTS];
    nullarc_air_nir_arg_slot ps_slots[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint8_t *vs_isa = NULL, *ps_isa = NULL;
    for (uint32_t stage = NVMTL_AIR_NVSC_STAGE_VERTEX; stage <= NVMTL_AIR_NVSC_STAGE_FRAGMENT; stage++) {
        const int vertex = stage == NVMTL_AIR_NVSC_STAGE_VERTEX;
        nvmtl_air_render_stage_info_t *s = vertex ? &info.vs : &info.ps;
        char detail[160] = {0};
        const int rc = rp_parse_stage(vertex ? vs_nvsc : ps_nvsc, vertex ? vs_nvsc_len : ps_nvsc_len,
            stage, s, vertex ? &vs_isa : &ps_isa, vertex ? vs_slots : ps_slots, detail, sizeof detail);
        if (rc != NVMTL_AIR_RENDER_OK) {
            free(vs_isa);
            rp_err(err, err_len, "stage=%s ABI=%u buffers=%u textures=%u samplers=%u slots=%u: %s",
                vertex ? "vertex" : "fragment", s->arg_abi, s->n_buffers, s->n_textures,
                s->n_samplers, s->n_arg_slots, detail[0] ? detail : nvmtl_air_render_status_str(rc));
            return rc;
        }
    }
    if (info.vs.stage != NVMTL_AIR_RENDER_STAGE_VERTEX ||
        info.ps.stage != NVMTL_AIR_RENDER_STAGE_FRAGMENT) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "graphics pipeline stages are not a VS/PS pair");
        return NVMTL_AIR_RENDER_ERR_PIPELINE_STAGE;
    }
    /* Stage interface: either the legacy constant/vertex-buffer VS (position
     * only) paired with the constant PS (zero interpolated inputs), or the
     * Item 327 interpolated-color VS (one VAR0 export) paired with the
     * perspective-center interpolated PS (one input slot). Any other
     * mismatch fails closed. */
    const uint32_t vs_exports = info.vs.vs_param_exports;
    const uint32_t ps_inputs = info.ps.spi_ps_input_cntl_count;
    const int legacy_iface = (vs_exports == 0u && ps_inputs == 0u &&
                              info.vs.num_outputs == 1u &&
                              info.vs.vs_has_attr_ring == 0u &&
                              info.ps.num_inputs == 0u);
    const int interp_iface = (vs_exports == 1u && ps_inputs == 1u &&
                              info.ps.num_inputs == info.vs.vs_param_exports &&
                              info.vs.num_outputs == 2u &&
                              info.vs.vs_has_attr_ring == 1u &&
                              info.vs.attr_ring_sgpr_offset == 2u &&
                              info.vs.user_sgprs == (info.vs.num_inputs ? 8u : 6u) &&
                              info.vs.n_buffers == 1u &&
                              info.ps.num_inputs == 1u &&
                              info.ps.n_buffers == 0u &&
                              info.ps.n_arg_slots == 0u &&
                              info.ps.user_sgprs == (info.ps.sample_mode ? 2u : 0u) &&
                              (!info.ps.sample_mode || info.vs.num_inputs != 0u) &&
                              info.ps.spi_ps_input_ena == 0x00000002u &&
                              info.ps.spi_ps_input_addr == 0x00000002u &&
                              info.ps.spi_ps_in_control == 0x00008001u &&
                              info.ps.spi_baryc_cntl == 0x00020000u);
    const int direct_iface = (info.vs.n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS &&
                              vs_exports == 1u && ps_inputs == 1u &&
                              (info.ps.sample_mode ||
                               (info.ps.n_buffers == 1u && info.ps.buffer_binding[0] == 0u)));
    if (!legacy_iface && !interp_iface && !direct_iface) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "graphics VS/PS stage interface or binding combination is unsupported");
        return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
    }
    if ((info.ps.is_gpupass && !direct_iface) ||
        info.ps.n_scalars != 0u || (info.ps.n_buffers > 1u && !info.ps.is_gpupass)) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "graphics VS/PS stage interface or binding combination is unsupported");
        return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
    }
    info.has_vertex_buffer = info.vs.n_buffers != 0u;
    info.vertex_buffer_binding = info.has_vertex_buffer ? info.vs.buffer_binding[0] : 0u;
    info.vertex_buffer_type_size = info.has_vertex_buffer ? info.vs.buffer_type_size[0] : 0u;
    info.vertex_buffer_type_align = info.has_vertex_buffer ? info.vs.buffer_type_align[0] : 0u;
    info.has_fragment_buffer = info.ps.n_buffers;
    info.fragment_buffer_binding = info.has_fragment_buffer ? info.ps.buffer_binding[0] : 0u;
    info.fragment_buffer_type_size = info.has_fragment_buffer ? info.ps.buffer_type_size[0] : 0u;
    info.fragment_buffer_type_align = info.has_fragment_buffer ? info.ps.buffer_type_align[0] : 0u;
    info.color_write_mask = color ? color->target_mask : 0xFu;
    if (color) {
        info.blend_control = color->blend_control;
        info.blend_opt = color->blend_opt;
    }
    if ((info.has_vertex_buffer &&
         info.vertex_buffer_binding >= NULLARC_AIR_NIR_MAX_BUFFERS) ||
        (info.has_fragment_buffer &&
         info.fragment_buffer_binding >= NULLARC_AIR_NIR_MAX_BUFFERS)) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "graphics stage buffer binding index is out of range");
        return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
    }

    rp_pipeline_t *p = (rp_pipeline_t *)calloc(1u, sizeof *p);
    if (!p) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "out of memory allocating graphics pipeline");
        return NVMTL_AIR_RENDER_ERR_NOMEM;
    }
    p->magic = RENDER_PIPELINE_MAGIC;
    p->refs = 1u;
    p->vs_isa = vs_isa;
    p->ps_isa = ps_isa;
    p->vs_isa_bytes = info.vs.isa_bytes;
    p->ps_isa_bytes = info.ps.isa_bytes;
    p->info = info;
    memcpy(p->vs_slots, vs_slots, sizeof vs_slots);
    memcpy(p->ps_slots, ps_slots, sizeof ps_slots);
    *out = p;
    return NVMTL_AIR_RENDER_OK;
}

void nvmtl_air_render_pipeline_destroy(nvmtl_air_render_pipeline_t *p)
{
    rp_pipeline_release(p);
}

int nvmtl_air_render_pipeline_info(const nvmtl_air_render_pipeline_t *p,
                                   nvmtl_air_render_pipeline_info_t *out)
{
    if (!p || p->magic != RENDER_PIPELINE_MAGIC || !out)
        return NVMTL_AIR_RENDER_ERR_ARG;
    *out = p->info;
    return NVMTL_AIR_RENDER_OK;
}

/* ---- Offline render capture ---- */

typedef struct {
    int      used;
    uint64_t id;
    uint64_t base;
    uint64_t length;
    uint32_t app_live;
    uint32_t refs;
} rp_resource_t;

typedef struct {
    int      bound;
    uint64_t resource_id;
    uint64_t offset;
    uint64_t length;
    uint64_t base;
} rp_binding_t;

typedef struct {
    nvmtl_g1_sampler_desc desc[NVMTL_AIR_RENDER_MAX_SAMPLERS];
    uint32_t bound;
} rp_sampler_bindings_t;

_Static_assert(sizeof(nullarc_air_nir_vertex_input_desc) == NULLARC_AIR_NIR_VERTEX_INPUT_DESC_BYTES &&
               offsetof(nullarc_air_nir_vertex_input_desc, stride) == 8u &&
               offsetof(nullarc_air_nir_vertex_input_desc, offset) == 12u,
               "vertex input table must match the compiler's fetch ABI");

struct nvmtl_air_render_capture {
    rp_pipeline_t *pipeline;
    rp_resource_t resources[NVMTL_AIR_RENDER_MAX_RESOURCES];
    rp_binding_t vbinds[NVMTL_AIR_RENDER_MAX_BINDINGS];
    rp_binding_t fbinds[NVMTL_AIR_RENDER_MAX_BINDINGS];
    rp_binding_t attribute_binds[NVMTL_AIR_RENDER_ATTRIBUTE_COUNT];
    uint32_t attribute_strides[NVMTL_AIR_RENDER_ATTRIBUTE_COUNT];
    nvmtl_air_render_texture_t textures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    rp_sampler_bindings_t vertex_samplers;
    rp_sampler_bindings_t fragment_samplers;
    int pass_begin;
    int ended;
    uint64_t target_rid;
    uint64_t target_base;
    uint64_t target_length;
    uint32_t target_width;
    uint32_t target_height;
    uint32_t target_pitch;
    uint32_t target_format;
    uint32_t target_load_action;
    uint32_t target_store_action;
    float    target_clear[4];
    int      has_viewport;
    float    viewport[6];
    int      has_scissor;
    uint32_t scissor[4];
    float    blend_color[4];
    uint32_t draw_count;
    nvmtl_air_render_draw_record_t records[NVMTL_AIR_RENDER_MAX_DRAWS];
    rp_pipeline_t *record_pipelines[NVMTL_AIR_RENDER_MAX_DRAWS];
};

static rp_resource_t *rp_resource_find(rp_resource_t *res, uint64_t id)
{
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_RESOURCES; i++)
        if (res[i].used && res[i].id == id) return &res[i];
    return NULL;
}

static const rp_resource_t *rp_resource_find_const(const rp_resource_t *res, uint64_t id)
{
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_RESOURCES; i++)
        if (res[i].used && res[i].id == id) return &res[i];
    return NULL;
}

static int rp_resource_live(const rp_resource_t *r)
{
    return r && r->used && (r->app_live || r->refs > 0u);
}

static uint32_t rp_attribute_size(uint32_t location)
{
    return location == 0u ? 16u : 8u;
}

static int rp_attribute_stride_valid(uint32_t location, uint32_t stride)
{
    return stride >= rp_attribute_size(location) &&
           stride <= NVMTL_AIR_RENDER_ATTRIBUTE_MAX_STRIDE && (stride & 3u) == 0u;
}

static int rp_attribute_span_valid(uint64_t base, uint64_t offset, uint64_t length,
                                   uint64_t required)
{
    if (base == 0u || ((base | offset) & 3u) != 0u || length > UINT64_MAX - base ||
        offset > length || required == 0u || required > length - offset) return 0;
    const uint64_t upper = base >> 47u;
    return (upper == 0u || upper == 0x1ffffu) &&
           ((base + offset + required - 1u) >> 47u) == upper;
}

static uint64_t rp_vertex_input_table_va(uint32_t draw_index)
{
    return NVMTL_AIR_RENDER_CAPTURE_VERTEX_INPUT_TABLE_VA +
           (uint64_t)draw_index * NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_BYTES;
}

int nvmtl_air_render_capture_create(nvmtl_air_render_capture_t **out,
                                    char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!out) return NVMTL_AIR_RENDER_ERR_ARG;
    nvmtl_air_render_capture_t *c = (nvmtl_air_render_capture_t *)calloc(1u, sizeof *c);
    if (!c) {
        rp_err(err, err_len, "out of memory allocating render capture");
        return NVMTL_AIR_RENDER_ERR_NOMEM;
    }
    *out = c;
    return NVMTL_AIR_RENDER_OK;
}

void nvmtl_air_render_capture_destroy(nvmtl_air_render_capture_t *c)
{
    if (!c) return;
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_DRAWS; i++) {
        if (c->record_pipelines[i]) {
            rp_pipeline_release(c->record_pipelines[i]);
            c->record_pipelines[i] = NULL;
        }
    }
    if (c->pipeline) {
        rp_pipeline_release(c->pipeline);
        c->pipeline = NULL;
    }
    memset(c, 0, sizeof *c);
    free(c);
}

int nvmtl_air_render_capture_resource_add(nvmtl_air_render_capture_t *c,
                                          uint64_t id, uint64_t base, uint64_t length)
{
    if (!c || !id || !base || !length || length > UINT64_MAX - base)
        return NVMTL_AIR_RENDER_ERR_ARG;
    rp_resource_t *r = rp_resource_find(c->resources, id);
    if (r) {
        if (!rp_resource_live(r)) return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        if (r->base != base || r->length != length) return NVMTL_AIR_RENDER_ERR_RESOURCE;
        r->app_live = 1u;
        return NVMTL_AIR_RENDER_OK;
    }
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_RESOURCES; i++) {
        if (!c->resources[i].used) {
            memset(&c->resources[i], 0, sizeof c->resources[i]);
            c->resources[i].used = 1;
            c->resources[i].id = id;
            c->resources[i].base = base;
            c->resources[i].length = length;
            c->resources[i].app_live = 1u;
            c->resources[i].refs = 0u;
            return NVMTL_AIR_RENDER_OK;
        }
    }
    return NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT;
}

int nvmtl_air_render_capture_resource_release(nvmtl_air_render_capture_t *c,
                                              uint64_t id)
{
    if (!c || !id) return NVMTL_AIR_RENDER_ERR_ARG;
    rp_resource_t *r = rp_resource_find(c->resources, id);
    if (!r) return NVMTL_AIR_RENDER_ERR_RESOURCE;
    if (!r->app_live) return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
    r->app_live = 0u;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_resource_refs(const nvmtl_air_render_capture_t *c,
                                           uint64_t id, uint32_t *out_refs)
{
    if (out_refs) *out_refs = 0u;
    if (!c || !out_refs || !id) return NVMTL_AIR_RENDER_ERR_ARG;
    const rp_resource_t *r = rp_resource_find_const(c->resources, id);
    if (!r) return NVMTL_AIR_RENDER_ERR_RESOURCE;
    *out_refs = r->refs;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_begin_pass(nvmtl_air_render_capture_t *c,
                                        uint64_t target_resource_id,
                                        uint32_t width, uint32_t height, uint32_t pitch,
                                        uint32_t format, uint32_t load_action,
                                        uint32_t store_action, const float clear_color[4],
                                        char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !target_resource_id) {
        rp_err(err, err_len, "null render capture or target resource");
        return NVMTL_AIR_RENDER_ERR_ARG;
    }
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (c->pass_begin) {
        rp_err(err, err_len, "a strict render capture supports exactly one render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_STATE;
    }
    const uint32_t bpp = nvmtl_air_render_target_bpp(format);
    if (!bpp) {
        rp_err(err, err_len, "unsupported render target pixelFormat=%lu", (unsigned long)format);
        return NVMTL_AIR_RENDER_ERR_TARGET_FORMAT;
    }
    if (width == 0u || height == 0u || width > NVMTL_G1_SURF_MAX_DIM ||
        height > NVMTL_G1_SURF_MAX_DIM) {
        rp_err(err, err_len, "render target dimensions are outside the GFX11 2D limits");
        return NVMTL_AIR_RENDER_ERR_TARGET_DIM;
    }
    if (!rp_pitch_valid(width, pitch, bpp)) {
        rp_err(err, err_len, "render target pitch 0x%x is invalid for width %u", pitch, width);
        return NVMTL_AIR_RENDER_ERR_TARGET_PITCH;
    }
    if (load_action != NVMTL_AIR_RENDER_LOAD_DONT_CARE &&
        load_action != NVMTL_AIR_RENDER_LOAD_LOAD &&
        load_action != NVMTL_AIR_RENDER_LOAD_CLEAR) {
        rp_err(err, err_len, "render target load action is unsupported");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (store_action != NVMTL_AIR_RENDER_STORE_DONT_CARE &&
        store_action != NVMTL_AIR_RENDER_STORE_STORE) {
        rp_err(err, err_len, "render target store action is unsupported");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (load_action == NVMTL_AIR_RENDER_LOAD_CLEAR) {
        if (!clear_color) {
            rp_err(err, err_len, "render target clear color is missing");
            return NVMTL_AIR_RENDER_ERR_ARG;
        }
        for (uint32_t k = 0; k < 4u; k++) {
            if (!isfinite(clear_color[k])) {
                rp_err(err, err_len, "render target clear color is not finite");
                return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
            }
        }
    }
    rp_resource_t *tr = rp_resource_find(c->resources, target_resource_id);
    if (!tr || !rp_resource_live(tr)) {
        rp_err(err, err_len, "render target resource is not live");
        return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
    }
    const uint64_t required = (uint64_t)pitch * (uint64_t)height;
    if ((tr->base & (NVMTL_G1_SURF_VA_ALIGN - 1u)) != 0u ||
        tr->length < required) {
        rp_err(err, err_len, "render target backing base/length violates the linear surface contract");
        return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
    }
    c->target_rid = target_resource_id;
    c->target_base = tr->base;
    c->target_length = tr->length;
    c->target_width = width;
    c->target_height = height;
    c->target_pitch = pitch;
    c->target_format = format;
    c->target_load_action = load_action;
    c->target_store_action = store_action;
    if (clear_color) memcpy(c->target_clear, clear_color, sizeof c->target_clear);
    else memset(c->target_clear, 0, sizeof c->target_clear);
    c->pass_begin = 1;
    tr->refs++;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_set_pipeline(nvmtl_air_render_capture_t *c,
                                          nvmtl_air_render_pipeline_t *p,
                                          char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (!p || p->magic != RENDER_PIPELINE_MAGIC) {
        rp_err(err, err_len, "invalid strict graphics pipeline");
        return NVMTL_AIR_RENDER_ERR_PIPELINE;
    }
    if (c->pipeline == p) return NVMTL_AIR_RENDER_OK;
    if (c->pipeline && c->draw_count > 0u) {
        rp_err(err, err_len, "switching render pipeline after a recorded draw is not supported");
        return NVMTL_AIR_RENDER_ERR_ORDER;
    }
    rp_pipeline_retain(p);
    if (c->pipeline) rp_pipeline_release(c->pipeline);
    c->pipeline = p;
    return NVMTL_AIR_RENDER_OK;
}

static int rp_bind(rp_binding_t *binds, rp_resource_t *res, uint32_t index,
                   uint64_t resource_id, uint64_t offset, uint64_t length,
                   char *err, size_t err_len)
{
    if (index >= NVMTL_AIR_RENDER_MAX_BINDINGS) {
        rp_err(err, err_len, "binding index %u is out of range", index);
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    }
    rp_resource_t *r = rp_resource_find(res, resource_id);
    if (!r || !rp_resource_live(r)) {
        rp_err(err, err_len, "bound resource is not live");
        return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
    }
    if (length != 0u && length != r->length) {
        rp_err(err, err_len, "bound resource length disagrees with the registry");
        return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
    }
    if (offset >= r->length) {
        rp_err(err, err_len, "binding offset %llu exceeds resource length %llu",
               (unsigned long long)offset, (unsigned long long)r->length);
        return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
    }
    if ((offset & 3u) != 0u) {
        rp_err(err, err_len, "binding offset %llu is not 4-byte aligned",
               (unsigned long long)offset);
        return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
    }
    rp_binding_t *b = &binds[index];
    if (b->bound) {
        rp_resource_t *old = rp_resource_find(res, b->resource_id);
        if (old && old->refs > 0u) old->refs--;
    }
    b->bound = 1;
    b->resource_id = resource_id;
    b->offset = offset;
    b->length = r->length;
    b->base = r->base;
    r->refs++;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_bind_buffer(nvmtl_air_render_capture_t *c,
                                         uint32_t stage, uint32_t index,
                                         uint64_t resource_id, uint64_t offset,
                                         uint64_t length, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (stage == NVMTL_AIR_RENDER_STAGE_VERTEX)
        return rp_bind(c->vbinds, c->resources, index, resource_id, offset, length, err, err_len);
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT)
        return rp_bind(c->fbinds, c->resources, index, resource_id, offset, length, err, err_len);
    rp_err(err, err_len, "binding stage %u is neither vertex nor fragment", stage);
    return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
}

int nvmtl_air_render_capture_bind_vertex_attribute(nvmtl_air_render_capture_t *c,
                                                   uint32_t location, uint64_t resource_id,
                                                   uint32_t offset, uint32_t stride,
                                                   char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) return NVMTL_AIR_RENDER_ERR_ENDED;
    if (location >= NVMTL_AIR_RENDER_ATTRIBUTE_COUNT) {
        rp_err(err, err_len, "vertex attribute location %u is out of range", location);
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    }
    if (!rp_attribute_stride_valid(location, stride)) {
        rp_err(err, err_len, "vertex attribute %u stride %u is invalid", location, stride);
        return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
    }
    const int rc = rp_bind(c->attribute_binds, c->resources, location, resource_id,
                           offset, 0u, err, err_len);
    if (rc == NVMTL_AIR_RENDER_OK) c->attribute_strides[location] = stride;
    return rc;
}

static int rp_unbind(rp_binding_t *binds, rp_resource_t *res, uint32_t index,
                     char *err, size_t err_len)
{
    if (index >= NVMTL_AIR_RENDER_MAX_BINDINGS) {
        rp_err(err, err_len, "binding index %u is out of range", index);
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    }
    rp_binding_t *b = &binds[index];
    if (b->bound) {
        rp_resource_t *r = rp_resource_find(res, b->resource_id);
        if (r && r->refs > 0u) r->refs--;
        memset(b, 0, sizeof *b);
    }
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_unbind_buffer(nvmtl_air_render_capture_t *c,
                                           uint32_t stage, uint32_t index,
                                           char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (stage == NVMTL_AIR_RENDER_STAGE_VERTEX)
        return rp_unbind(c->vbinds, c->resources, index, err, err_len);
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT)
        return rp_unbind(c->fbinds, c->resources, index, err, err_len);
    rp_err(err, err_len, "binding stage %u is neither vertex nor fragment", stage);
    return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
}

int nvmtl_air_render_capture_set_viewport(nvmtl_air_render_capture_t *c,
                                          const float vp[6], char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !vp) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (!c->pass_begin) {
        rp_err(err, err_len, "viewport requires an active render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    for (uint32_t k = 0; k < 6u; k++) {
        if (!isfinite(vp[k])) {
            rp_err(err, err_len, "viewport contains a non-finite value");
            return NVMTL_AIR_RENDER_ERR_VIEWPORT;
        }
    }
    if (vp[0] < 0.0f || vp[1] < 0.0f || vp[2] <= 0.0f || vp[3] <= 0.0f ||
        (double)vp[0] + (double)vp[2] > (double)c->target_width ||
        (double)vp[1] + (double)vp[3] > (double)c->target_height) {
        rp_err(err, err_len, "viewport is outside the single render target bounds");
        return NVMTL_AIR_RENDER_ERR_VIEWPORT;
    }
    memcpy(c->viewport, vp, sizeof c->viewport);
    c->has_viewport = 1;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_set_scissor(nvmtl_air_render_capture_t *c,
                                         const uint32_t sc[4], char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !sc) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    if (!c->pass_begin) {
        rp_err(err, err_len, "scissor requires an active render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (sc[2] == 0u || sc[3] == 0u ||
        (uint64_t)sc[0] + (uint64_t)sc[2] > (uint64_t)c->target_width ||
        (uint64_t)sc[1] + (uint64_t)sc[3] > (uint64_t)c->target_height) {
        rp_err(err, err_len, "scissor rect is empty or outside the render target bounds");
        return NVMTL_AIR_RENDER_ERR_SCISSOR;
    }
    memcpy(c->scissor, sc, sizeof c->scissor);
    c->has_scissor = 1;
    return NVMTL_AIR_RENDER_OK;
}

const uint8_t *nvmtl_air_render_pipeline_isa(const nvmtl_air_render_pipeline_t *p,
                                             uint32_t stage, size_t *length)
{
    if (!length) return NULL;
    *length = 0u;
    if (!p || p->magic != RENDER_PIPELINE_MAGIC) return NULL;
    if (stage == NVMTL_AIR_RENDER_STAGE_VERTEX) {
        *length = p->vs_isa_bytes;
        return p->vs_isa;
    }
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT) {
        *length = p->ps_isa_bytes;
        return p->ps_isa;
    }
    return NULL;
}

int nvmtl_air_render_capture_set_blend_color(nvmtl_air_render_capture_t *c,
                                            const float rgba[4])
{
    if (!c || !rgba) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) return NVMTL_AIR_RENDER_ERR_ENDED;
    if (!c->pass_begin) return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    for (uint32_t i = 0u; i < 4u; i++)
        if (!isfinite(rgba[i])) return NVMTL_AIR_RENDER_ERR_ARG;
    memcpy(c->blend_color, rgba, sizeof c->blend_color);
    return NVMTL_AIR_RENDER_OK;
}

static int rp_texture_format(uint32_t index, const nvmtl_air_render_texture_t *tex,
                             nvmtl_g1_pixel_format *format)
{
    if (index == 0u)
        return tex->type == NVMTL_G1_TEX_2D && tex->layers == 1u && rp_format_g1(tex->format, format);
    if (tex->type != NVMTL_G1_TEX_1D_ARRAY || tex->height != 1u ||
        tex->layers < 3u || tex->layers > 2048u || tex->format != NVMTL_AIR_RENDER_FMT_R32_FLOAT)
        return 0;
    *format = NVMTL_G1_FMT_R32_FLOAT;
    return 1;
}

int nvmtl_air_render_capture_bind_texture(nvmtl_air_render_capture_t *c,
                                        uint32_t index, uint64_t id, uint32_t width,
                                        uint32_t height, uint32_t pitch, uint32_t format,
                                        nvmtl_g1_tex_type type, uint32_t layers)
{
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    if (index >= NVMTL_AIR_RENDER_MAX_TEXTURES) return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    nvmtl_air_render_texture_t tex = {0};
    if (id) {
        nvmtl_g1_pixel_format gfmt;
        const rp_resource_t *r = rp_resource_find_const(c->resources, id);
        if (!rp_resource_live(r) || id == c->target_rid)
            return NVMTL_AIR_RENDER_ERR_RESOURCE;
        tex = (nvmtl_air_render_texture_t){id, r->base, r->length, width, height, pitch, format, layers, type};
        if (!rp_texture_format(index, &tex, &gfmt)) return NVMTL_AIR_RENDER_ERR_RESOURCE;
        const uint32_t bpp = nvmtl_g1_format_bpp(gfmt);
        const uint64_t span = (uint64_t)pitch * height * layers;
        if (!width || !height ||
            width > NVMTL_G1_SURF_MAX_DIM || height > NVMTL_G1_SURF_MAX_DIM ||
            !rp_pitch_valid(width, pitch, bpp) || (r->base & (NVMTL_G1_SURF_VA_ALIGN - 1u)) ||
            (index == 1u && pitch != (((uint64_t)width * bpp + 255u) & ~255ull)) || span > r->length)
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        if (r->base >= c->target_base ? r->base - c->target_base < (uint64_t)c->target_pitch * c->target_height
                                     : c->target_base - r->base < span)
            return NVMTL_AIR_RENDER_ERR_RESOURCE;
    }
    c->textures[index] = tex;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_bind_samplers(nvmtl_air_render_capture_t *c, uint32_t stage,
                                          uint32_t first, uint32_t count,
                                          const nvmtl_g1_sampler_desc *const samplers[])
{
    if (!c || (count && !samplers) ||
        (stage != NVMTL_AIR_RENDER_STAGE_VERTEX && stage != NVMTL_AIR_RENDER_STAGE_FRAGMENT))
        return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    if (first > NVMTL_AIR_RENDER_MAX_SAMPLERS || count > NVMTL_AIR_RENDER_MAX_SAMPLERS - first)
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t words[4];
        if (samplers[i] && nvmtl_g1_exec_encode_sampler_desc(samplers[i], words) != NVMTL_G1_EXEC_OK)
            return NVMTL_AIR_RENDER_ERR_RESOURCE;
    }
    rp_sampler_bindings_t *bindings = stage == NVMTL_AIR_RENDER_STAGE_VERTEX ?
                                     &c->vertex_samplers : &c->fragment_samplers;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t index = first + i;
        if (samplers[i]) {
            bindings->desc[index] = *samplers[i];
            bindings->bound |= 1u << index;
        } else {
            bindings->bound &= ~(1u << index);
        }
    }
    return NVMTL_AIR_RENDER_OK;
}

static int rp_validate_draw_args(uint32_t primitive_type, uint32_t vertex_start,
                                 uint32_t vertex_count, uint32_t instance_count,
                                 uint32_t base_instance, char *err, size_t err_len)
{
    if (primitive_type != NVMTL_AIR_RENDER_PRIM_TRIANGLE &&
        primitive_type != NVMTL_AIR_RENDER_PRIM_TRIANGLE_STRIP) {
        rp_err(err, err_len, "only non-indexed triangle and triangle strip draws are supported");
        return NVMTL_AIR_RENDER_ERR_DRAW_TYPE;
    }
    if (vertex_count < 3u || vertex_start > UINT32_MAX - vertex_count) {
        rp_err(err, err_len, "draw requires at least three vertices and a bounded vertex range");
        return NVMTL_AIR_RENDER_ERR_DRAW_RANGE;
    }
    if (!instance_count || base_instance != 0u) {
        rp_err(err, err_len, "draw requires a positive instance count and a zero base instance");
        return NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE;
    }
    return NVMTL_AIR_RENDER_OK;
}

/* G1 prepares an opaque pass with an optional clear draw. Place the captured
 * state immediately before the application draw so the clear can write RGBA. */
static int rp_apply_draw_color(nvmtl_gfx11_ib *ib, const nvmtl_air_render_draw_record_t *rec)
{
    const nvmtl_air_render_pipeline_info_t *p = &rec->pipeline;
    if (p->color_write_mask > 0xFu) return 0;
    if (!p->blend_control && p->color_write_mask == 0xFu) return 1;

    uint32_t state[] = {
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u),
        NVMTL_GFX11_CTX_IDX(NVMTL_R_028238_CB_TARGET_MASK), p->color_write_mask,
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u),
        NVMTL_GFX11_CTX_IDX(NVMTL_R_028780_CB_BLEND0_CONTROL), p->blend_control,
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u),
        NVMTL_GFX11_CTX_IDX(NVMTL_R_028760_SX_MRT0_BLEND_OPT), p->blend_opt,
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 5u),
        NVMTL_GFX11_CTX_IDX(NVMTL_G1_R_028414_CB_BLEND_RED), 0u, 0u, 0u, 0u,
    };
    memcpy(state + 11u, rec->blend_color, sizeof rec->blend_color);
    const size_t words = p->blend_control ? sizeof state / sizeof state[0] : 3u;
    if (words > ib->cap_dw - ib->ndw) return 0;

    size_t draw = ib->ndw;
    for (size_t pos = 0u; pos < ib->ndw;) {
        const uint32_t hdr = ib->buf[pos];
        const unsigned op = (hdr >> 8) & 0xffu;
        const unsigned count = (hdr >> 16) & 0x3fffu;
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) draw = pos;
        pos += (op == NVMTL_GFX11_PKT3_NOP && count == 0x3fffu) ? 1u : count + 2u;
    }
    if (draw == ib->ndw) return 0;
    memmove(ib->buf + draw + words, ib->buf + draw, (ib->ndw - draw) * sizeof state[0]);
    memcpy(ib->buf + draw, state, words * sizeof state[0]);
    ib->ndw += words;
    return nvmtl_g1_exec_validate_ib(ib->buf, ib->ndw, 1, 0, NULL) == NVMTL_G1_EXEC_OK;
}

int nvmtl_air_render_encode_draw(nvmtl_air_render_draw_record_t *rec,
                                  const nvmtl_air_render_placement_t *placement,
                                  char *err, size_t err_len)
{
    if (!rec || !placement) return NVMTL_AIR_RENDER_ERR_ARG;
    const int args = rp_validate_draw_args(rec->primitive_type, rec->vertex_start,
        rec->vertex_count, rec->instance_count, rec->base_instance, err, err_len);
    if (args != NVMTL_AIR_RENDER_OK) return args;
    nvmtl_g1_pixel_format gfmt = NVMTL_G1_FMT_INVALID;
    if (!rp_format_g1(rec->target_format, &gfmt)) {
        rp_err(err, err_len, "unsupported render target pixelFormat=%lu", (unsigned long)rec->target_format);
        return NVMTL_AIR_RENDER_ERR_TARGET_FORMAT;
    }

    nvmtl_g1_gate_config gate;
    memset(&gate, 0, sizeof gate);
    gate.requested_mode = NVMTL_G1_BACKEND_NATIVE;
    gate.effective_mode = NVMTL_G1_BACKEND_NATIVE;
    gate.allow_g1b = 1;
    gate.process_allowed = 1;

    const uint32_t rt_w = rec->target_width;
    const uint32_t rt_h = rec->target_height;
    nvmtl_g1_render_pass_desc pass;
    memset(&pass, 0, sizeof pass);
    pass.color_attachment_count = 1u;
    nvmtl_g1_color_attachment_desc *ca = &pass.color[0];
    ca->surface.vmid_b_va = placement->target_va;
    ca->surface.vmid_a_va = 0ull;
    ca->surface.alloc_bytes = (uint64_t)rec->target_pitch * (uint64_t)rec->target_height;
    ca->surface.width = rt_w;
    ca->surface.height = rt_h;
    ca->surface.row_pitch_bytes = rec->target_pitch;
    ca->surface.mip_level = 0u;
    ca->surface.slice = 0u;
    ca->surface.mip_count = 1u;
    ca->surface.array_length = 1u;
    ca->surface.sample_count = 1u;
    ca->surface.format = gfmt;
    ca->surface.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    ca->surface.tex_type = NVMTL_G1_TEX_2D;
    ca->surface.last_owner = NVMTL_G1_OWNER_UNKNOWN;
    ca->load_action = (nvmtl_g1_load_action)rec->load_action;
    ca->store_action = (nvmtl_g1_store_action)rec->store_action;
    ca->has_resolve_texture = 0;
    memcpy(ca->clear_color, rec->clear_color, sizeof ca->clear_color);
    pass.has_depth_attachment = 0;
    pass.has_stencil_attachment = 0;
    pass.has_custom_sample_positions = 0;
    pass.render_target_width = rt_w;
    pass.render_target_height = rt_h;
    pass.render_target_array_length = 1u;
    pass.has_visibility_query = 0;
    pass.has_counter_sample = 0;
    pass.has_prior_radv_encoder_in_cb = 0;
    pass.has_following_radv_encoder_in_cb = 0;
    pass.has_shared_event_wait = 0;
    pass.has_shared_event_signal = 0;
    pass.draw_count = 1u;

    nvmtl_g1_draw_desc draw;
    memset(&draw, 0, sizeof draw);
    draw.pipeline.archetype = NVMTL_G1_SHADER_AIR_NIR_GFX;
    draw.pipeline.vs_isa_va = placement->vs_isa_va;
    draw.pipeline.ps_isa_va = placement->ps_isa_va;
    draw.pipeline.wave_size = 32u;
    draw.pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
    draw.pipeline.color_write_mask = 0xFu;
    draw.prim_type = rec->primitive_type == NVMTL_AIR_RENDER_PRIM_TRIANGLE_STRIP
        ? NVMTL_G1_PRIM_TRIANGLE_STRIP : NVMTL_G1_PRIM_TRIANGLE;
    draw.indexed = 0;
    draw.indirect = 0;
    draw.vertex_start = rec->vertex_start;
    draw.vertex_or_index_count = rec->vertex_count;
    draw.instance_count = rec->instance_count;
    draw.n_vertex_buffers = 0u;
    const uint32_t texture_count = rec->pipeline.ps.n_textures;
    if (texture_count > NVMTL_AIR_RENDER_MAX_TEXTURES || rec->fragment_buffer_count > NVMTL_AIR_NVSC_MAX_BUFFERS)
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    for (uint32_t i = 0; i < texture_count; i++) {
        const nvmtl_air_render_texture_t *tex = &rec->textures[i];
        nvmtl_g1_pixel_format format;
        if (!tex->resource_id || tex->resource_id == rec->target_resource_id ||
            placement->sampled_texture_va[i] == placement->target_va || !rp_texture_format(i, tex, &format)) {
            rp_err(err, err_len, "T%u requires a distinct supported texture (pixelFormat=%lu)", i,
                   (unsigned long)tex->format);
            return NVMTL_AIR_RENDER_ERR_RESOURCE;
        }
        draw.frag_textures[i] = (nvmtl_g1_surface_desc){
            .vmid_b_va = placement->sampled_texture_va[i], .alloc_bytes = tex->length,
            .width = tex->width, .height = tex->height, .row_pitch_bytes = tex->pitch,
            .mip_count = 1u, .array_length = tex->layers, .sample_count = 1u, .format = format,
            .tiling = NVMTL_G1_TILING_LINEAR_BUFFER, .tex_type = tex->type,
        };
    }
    if (texture_count) {
        draw.n_frag_textures = texture_count;
        draw.n_frag_samplers = 1u;
        draw.frag_samplers[0] = rec->sampler;
    }
    draw.has_viewport = rec->has_viewport ? 1 : 0;
    if (rec->has_viewport) {
        draw.viewport.origin_x = rec->viewport[0];
        draw.viewport.origin_y = rec->viewport[1];
        draw.viewport.width = rec->viewport[2];
        draw.viewport.height = rec->viewport[3];
        draw.viewport.znear = rec->viewport[4];
        draw.viewport.zfar = rec->viewport[5];
    }
    draw.has_scissor = rec->has_scissor ? 1 : 0;
    if (rec->has_scissor) {
        draw.scissor.x = rec->scissor[0];
        draw.scissor.y = rec->scissor[1];
        draw.scissor.width = rec->scissor[2];
        draw.scissor.height = rec->scissor[3];
    }
    pass.draws = &draw;

    nvmtl_g1_exec_draw_aux aux;
    memset(&aux, 0, sizeof aux);
    if (texture_count) {
        _Static_assert(sizeof aux.ps_direct_buffer_va == sizeof placement->fragment_va,
                       "strict PS buffer slots must agree with G1");
        aux.ps_direct_table = 1;
        aux.ps_direct_buffer_count = rec->fragment_buffer_count;
        aux.set0_table_va = placement->sample_table_va;
        memcpy(aux.ps_direct_buffer_va, placement->fragment_va, sizeof aux.ps_direct_buffer_va);
    } else if (rec->fragment_buffer_count) {
        aux.ps_ubo_va = placement->fragment_va[0];
    }
    if (rec->vertex_buffer_count == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS) {
        for (uint32_t i = 0; i < rec->vertex_buffer_count; i++)
            aux.vs_direct_buffer_va[i] = placement->vertex_va[i];
    } else if (rec->pipeline.has_vertex_buffer) {
        aux.vs_ubo_va = placement->vertex_va[0];
    }
    if (rec->pipeline.vs.num_inputs != 0u) {
        rec->vertex_input_table_va = placement->table_va;
        aux.vs_vertex_input_table_va = rec->vertex_input_table_va;
    }
    nvmtl_g1_exec_shader_set shaders;
    memset(&shaders, 0, sizeof shaders);
    nvmtl_g1_exec_init_phase9_quad_vs(&shaders.quad_vs,
                                      placement->clear_vs_isa_va);
    nvmtl_g1_exec_init_phase9_solid_ps(&shaders.solid_ps,
                                       placement->clear_ps_isa_va);
    shaders.custom_vs.isa_va = placement->vs_isa_va;
    shaders.custom_vs.wave_size = rec->pipeline.vs.wave_size;
    shaders.custom_vs.rsrc1 = rec->pipeline.vs.rsrc1;
    shaders.custom_vs.rsrc2 = rec->pipeline.vs.rsrc2;
    shaders.custom_vs.rsrc3 = rec->pipeline.vs.rsrc3;
    shaders.custom_vs.rsrc4 = rec->pipeline.vs.rsrc4;
    shaders.custom_vs.spi_vs_out_config = rec->pipeline.vs.spi_vs_out_config;
    shaders.custom_vs.spi_shader_pos_format = rec->pipeline.vs.spi_shader_pos_format;
    shaders.custom_vs.pa_cl_vs_out_cntl = rec->pipeline.vs.pa_cl_vs_out_cntl;
    shaders.custom_vs.vs_param_exports = rec->pipeline.vs.vs_param_exports;
    shaders.custom_vs.vs_has_attr_ring = rec->pipeline.vs.vs_has_attr_ring;
    shaders.custom_vs.user_sgpr_count = rec->pipeline.vs.user_sgprs;
    shaders.custom_vs.scratch_bytes_per_wave = rec->pipeline.vs.scratch_bytes_per_wave;
    if (rec->pipeline.vs.num_inputs != 0u)
        shaders.custom_vs.user_data_layout = NVMTL_G1_VS_USER_DATA_MATRIX_VERTEX_INPUT_TABLE;
    shaders.custom_ps.isa_va = placement->ps_isa_va;
    shaders.custom_ps.wave_size = rec->pipeline.ps.wave_size;
    shaders.custom_ps.rsrc1 = rec->pipeline.ps.rsrc1;
    shaders.custom_ps.rsrc2 = rec->pipeline.ps.rsrc2;
    shaders.custom_ps.rsrc3 = rec->pipeline.ps.rsrc3;
    shaders.custom_ps.rsrc4 = rec->pipeline.ps.rsrc4;
    shaders.custom_ps.spi_ps_input_ena = rec->pipeline.ps.spi_ps_input_ena;
    shaders.custom_ps.spi_ps_input_addr = rec->pipeline.ps.spi_ps_input_addr;
    shaders.custom_ps.spi_ps_in_control = rec->pipeline.ps.spi_ps_in_control;
    shaders.custom_ps.spi_shader_col_format = rec->pipeline.ps.spi_shader_col_format;
    shaders.custom_ps.cb_shader_mask = rec->pipeline.ps.cb_shader_mask;
    shaders.custom_ps.spi_baryc_cntl = rec->pipeline.ps.spi_baryc_cntl;
    shaders.custom_ps.db_shader_control = rec->pipeline.ps.db_shader_control;
    shaders.custom_ps.n_ps_input_cntl = rec->pipeline.ps.spi_ps_input_cntl_count;
    for (uint32_t k = 0; k < rec->pipeline.ps.spi_ps_input_cntl_count &&
                         k < NVMTL_G1_MAX_PS_INPUT_CNTL; k++)
        shaders.custom_ps.ps_input_cntl[k] = 0u; /* guarded slot 0: OFFSET 0, smooth perspective */
    shaders.custom_ps.has_discard = rec->pipeline.ps.has_discard;
    shaders.custom_ps.has_textures = rec->pipeline.ps.has_textures;
    shaders.custom_ps.user_sgpr_count = rec->pipeline.ps.user_sgprs;
    shaders.custom_ps.scratch_bytes_per_wave = rec->pipeline.ps.scratch_bytes_per_wave;

    nvmtl_g1_exec_pass_input input;
    memset(&input, 0, sizeof input);
    input.gate = &gate;
    input.pass = &pass;
    input.draw_aux = &aux;
    if (rec->pipeline.ps.sample_mode) {
        input.set0_cpu_buf = rec->sample_table;
        input.set0_cpu_cap = sizeof rec->sample_table;
    }
    input.shaders = &shaders;
    input.attr_ring_va = placement->attr_ring_va;
    input.attr_ring_bytes = placement->attr_ring_bytes;
    input.scratch_va = placement->scratch_va;
    input.scratch_bytes = placement->scratch_bytes;
    input.clear_vs_ubo_va = placement->clear_vs_ubo_va;
    input.clear_ps_ubo_va = placement->clear_ps_ubo_va;

    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, rec->pm4_ib, NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
    nvmtl_g1_exec_result eres;
    memset(&eres, 0, sizeof eres);
    const nvmtl_g1_exec_status est = nvmtl_g1_exec_encode_pass(&ib, &input, &eres);
    if (est != NVMTL_G1_EXEC_OK || ib.ndw == 0u ||
        ib.ndw > NVMTL_AIR_RENDER_MAX_PM4_DWORDS ||
        eres.status != NVMTL_G1_EXEC_OK ||
        eres.ib_dwords_written != (uint32_t)ib.ndw ||
        eres.verdict.fallback_mask != NVMTL_G1_FB_NONE ||
        !eres.verdict.eligible || !eres.verdict.execute_native ||
        eres.draws_emitted == 0u || eres.emitted_attr_ring != 1 ||
        eres.set0_bytes_written != (texture_count * 64u)) {
        rp_err(err, err_len,
               "native render package preparation refused: %s (mask=0x%llx draws=%u)",
               nvmtl_g1_exec_status_name(est),
               (unsigned long long)eres.verdict.fallback_mask, eres.draws_emitted);
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }

    if (!rp_apply_draw_color(&ib, rec)) {
        rp_err(err, err_len, "native render package refused captured color state");
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }
    rec->pm4_dwords = (uint32_t)ib.ndw;
    rec->pm4_first = rec->pm4_ib[0];
    rec->pm4_last = rec->pm4_ib[rec->pm4_dwords - 1u];
    rec->g1_fallback_mask = 0u;
    rec->g1_ib_dwords = rec->pm4_dwords;
    rec->g1_draws_emitted = eres.draws_emitted;
    rec->g1_emitted_attr_ring = (uint32_t)eres.emitted_attr_ring;
    rec->g1_emitted_clear_quad = (uint32_t)eres.emitted_clear_quad;
    rec->g1_barrier_count = eres.barriers.count;

    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_draw(nvmtl_air_render_capture_t *c,
                                  uint32_t primitive_type, uint32_t vertex_start,
                                  uint32_t vertex_count, uint32_t instance_count,
                                  uint32_t base_instance, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->ended) {
        rp_err(err, err_len, "render capture operation after endEncoding is refused");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    rp_pipeline_t *p = c->pipeline;
    if (!p || p->magic != RENDER_PIPELINE_MAGIC) {
        rp_err(err, err_len, "draw has no valid strict render pipeline state");
        return NVMTL_AIR_RENDER_ERR_NO_PIPELINE;
    }
    if (!c->pass_begin) {
        rp_err(err, err_len, "draw requires an active single-color-attachment render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (c->draw_count >= NVMTL_AIR_RENDER_MAX_DRAWS) {
        rp_err(err, err_len, "render capture draw table is full");
        return NVMTL_AIR_RENDER_ERR_CAPTURE_FULL;
    }
    const int args = rp_validate_draw_args(primitive_type, vertex_start, vertex_count,
        instance_count, base_instance, err, err_len);
    if (args != NVMTL_AIR_RENDER_OK) return args;
    const uint32_t vertex_end = vertex_start + vertex_count;
    rp_resource_t *tr = rp_resource_find(c->resources, c->target_rid);
    if (!rp_resource_live(tr) || tr->refs == 0u || tr->base != c->target_base ||
        tr->length != c->target_length) {
        rp_err(err, err_len, "render target resource lifetime is not live");
        return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
    }
    const uint64_t target_required = (uint64_t)c->target_pitch * (uint64_t)c->target_height;
    if (tr->length < target_required) {
        rp_err(err, err_len, "render target backing bounds are invalid");
        return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
    }

    nvmtl_air_render_draw_record_t rec;
    memset(&rec, 0, sizeof rec);
    rec.primitive_type = primitive_type;
    rec.vertex_start = vertex_start;
    rec.vertex_count = vertex_count;
    rec.instance_count = instance_count;
    rec.base_instance = base_instance;
    rec.target_format = c->target_format;
    rec.target_width = c->target_width;
    rec.target_height = c->target_height;
    rec.target_pitch = c->target_pitch;
    rec.load_action = c->target_load_action;
    rec.store_action = c->target_store_action;
    memcpy(rec.clear_color, c->target_clear, sizeof rec.clear_color);
    rec.target_resource_id = c->target_rid;
    rec.target_base = c->target_base;
    rec.target_length = c->target_length;
    rec.target_required = target_required;
    rec.has_viewport = (uint32_t)c->has_viewport;
    if (c->has_viewport) memcpy(rec.viewport, c->viewport, sizeof rec.viewport);
    rec.has_scissor = (uint32_t)c->has_scissor;
    if (c->has_scissor) memcpy(rec.scissor, c->scissor, sizeof rec.scissor);
    memcpy(rec.blend_color, c->blend_color, sizeof rec.blend_color);
    rec.pipeline = p->info;

    rec.vertex_buffer_count = p->info.vs.n_buffers;
    rp_resource_t *vertex_resources[NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS];
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++) {
        const uint32_t bidx = p->info.vs.buffer_binding[i];
        const uint32_t align = p->info.vs.buffer_type_align[i];
        const uint32_t elements = (i == 2u || p->info.vs.num_inputs != 0u) ? 1u : vertex_end;
        const uint64_t required = (uint64_t)p->info.vs.buffer_type_size[i] * elements;
        if (bidx >= NVMTL_AIR_RENDER_MAX_BINDINGS || !c->vbinds[bidx].bound) {
            rp_err(err, err_len, "required vertex buffer (Metal binding %u) is unbound", bidx);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        const rp_binding_t *vb = &c->vbinds[bidx];
        rp_resource_t *vr = rp_resource_find(c->resources, vb->resource_id);
        if (!rp_resource_live(vr) || vb->length != vr->length || vb->base != vr->base) {
            rp_err(err, err_len, "bound vertex buffer resource lifetime is not live");
            return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
        }
        if (align == 0u || (align & (align - 1u)) != 0u ||
            ((vb->base | vb->offset) & (uint64_t)(align - 1u)) != 0u) {
            rp_err(err, err_len, "vertex buffer %u base or offset is not aligned to %u", bidx, align);
            return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
        }
        if (vb->offset > vb->length || required > vb->length - vb->offset) {
            rp_err(err, err_len,
                   "vertex buffer range [%llu,+%llu) exceeds bound length %llu",
                   (unsigned long long)vb->offset, (unsigned long long)required,
                   (unsigned long long)vb->length);
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        }
        vertex_resources[i] = vr;
        nvmtl_air_render_vertex_buffer_t *buf = &rec.vertex_buffers[i];
        *buf = (nvmtl_air_render_vertex_buffer_t){
            bidx, vb->resource_id, vb->base, vb->offset, vb->length, required
        };
    }
    rec.vertex_binding = rec.vertex_buffers[0].binding;
    rec.vertex_resource_id = rec.vertex_buffers[0].resource_id;
    rec.vertex_base = rec.vertex_buffers[0].base;
    rec.vertex_offset = rec.vertex_buffers[0].offset;
    rec.vertex_length = rec.vertex_buffers[0].length;
    rec.vertex_required = rec.vertex_buffers[0].required;

    rp_resource_t *attribute_resources[NVMTL_AIR_RENDER_ATTRIBUTE_COUNT];
    for (uint32_t i = 0; i < p->info.vs.num_inputs; i++) {
        const rp_binding_t *binding = &c->attribute_binds[i];
        if (!binding->bound) {
            rp_err(err, err_len, "required vertex attribute %u is unbound", i);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        rp_resource_t *resource = rp_resource_find(c->resources, binding->resource_id);
        if (!rp_resource_live(resource) || binding->base != resource->base ||
            binding->length != resource->length) {
            rp_err(err, err_len, "vertex attribute %u backing resource is not live", i);
            return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
        }
        const uint32_t stride = c->attribute_strides[i];
        const uint64_t required = (uint64_t)(vertex_end - 1u) * stride + rp_attribute_size(i);
        if (!rp_attribute_stride_valid(i, stride) || ((binding->base | binding->offset) & 3u) != 0u) {
            rp_err(err, err_len, "vertex attribute %u has invalid stride or alignment", i);
            return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
        }
        if (!rp_attribute_span_valid(binding->base, binding->offset, binding->length, required)) {
            rp_err(err, err_len, "vertex attribute %u fetch exceeds the bound address range", i);
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        }
        attribute_resources[i] = resource;
        rec.vertex_attributes[i] = (nvmtl_air_render_vertex_buffer_t){
            i, binding->resource_id, binding->base, binding->offset, binding->length, required
        };
        rec.vertex_input_table[i] = (nullarc_air_nir_vertex_input_desc){
            binding->base, stride, (uint32_t)binding->offset
        };
    }

    /* The compiler orders its pointer pairs by dense argument slot. */
    rec.fragment_buffer_count = p->info.ps.n_buffers;
    rp_resource_t *fragment_resources[NVMTL_AIR_NVSC_MAX_BUFFERS];
    for (uint32_t i = 0; i < rec.fragment_buffer_count; i++) {
        const uint32_t bidx = p->info.ps.buffer_binding[i];
        const uint32_t align = p->info.ps.buffer_type_align[i];
        const uint64_t required = p->info.ps.buffer_type_size[i];
        if (bidx >= NVMTL_AIR_RENDER_MAX_BINDINGS || !c->fbinds[bidx].bound) {
            rp_err(err, err_len, "required fragment buffer (Metal binding %u) is unbound", bidx);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        const rp_binding_t *b = &c->fbinds[bidx];
        rp_resource_t *r = rp_resource_find(c->resources, b->resource_id);
        if (!rp_resource_live(r) || b->length != r->length || b->base != r->base) {
            rp_err(err, err_len, "bound fragment buffer resource lifetime is not live");
            return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
        }
        if (align == 0u || ((b->base | b->offset) & (uint64_t)(align - 1u)) != 0u) {
            rp_err(err, err_len, "fragment buffer offset %llu is not aligned to %u",
                   (unsigned long long)b->offset, align);
            return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
        }
        if (b->offset > b->length || required > b->length - b->offset) {
            rp_err(err, err_len,
                   "fragment buffer range [%llu,+%llu) exceeds bound length %llu",
                   (unsigned long long)b->offset, (unsigned long long)required,
                   (unsigned long long)b->length);
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        }
        fragment_resources[i] = r;
        rec.fragment_binding[i] = bidx;
        rec.fragment_resource_id[i] = b->resource_id;
        rec.fragment_base[i] = b->base;
        rec.fragment_offset[i] = b->offset;
        rec.fragment_length[i] = b->length;
        rec.fragment_required[i] = required;
    }

    rp_resource_t *sampled[NVMTL_AIR_RENDER_MAX_TEXTURES];
    for (uint32_t i = 0; i < p->info.ps.n_textures; i++) {
        const nvmtl_air_render_texture_t *tex = &c->textures[i];
        if (!tex->resource_id) {
            rp_err(err, err_len, "required fragment texture T%u is unbound", i);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        sampled[i] = rp_resource_find(c->resources, tex->resource_id);
        if (!rp_resource_live(sampled[i]) || sampled[i]->base != tex->base || sampled[i]->length != tex->length)
            return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
        rec.textures[i] = *tex;
    }
    if (p->info.ps.sample_mode) {
        if (p->info.ps.sample_mode == NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE && !(c->fragment_samplers.bound & 1u)) {
            rp_err(err, err_len, "required fragment sampler S0 is unbound");
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        if (p->info.ps.sample_mode == NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE) {
            rec.sampler = (nvmtl_g1_sampler_desc){
                .min_filter = NVMTL_G1_FILTER_LINEAR, .mag_filter = NVMTL_G1_FILTER_LINEAR,
                .address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE, .address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE,
                .max_anisotropy = 1u, .unnormalized_coords = 1,
            };
        } else {
            rec.sampler = c->fragment_samplers.desc[0];
        }
    }

    /* Offline capture uses synthetic placement. The native bridge supplies BO VAs. */
    nvmtl_air_render_placement_t placement = {
        .target_va = NVMTL_AIR_RENDER_CAPTURE_TARGET_VA,
        .sampled_texture_va = {0x20000000ull, 0x30000000ull},
        .sample_table_va = 0x10060000ull,
        .vs_isa_va = NVMTL_AIR_RENDER_CAPTURE_ISA_VA_VS,
        .ps_isa_va = NVMTL_AIR_RENDER_CAPTURE_ISA_VA_PS,
        .table_va = rp_vertex_input_table_va(c->draw_count),
        .attr_ring_va = NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA,
        .attr_ring_bytes = NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES,
        .clear_vs_isa_va = NVMTL_AIR_RENDER_CAPTURE_CLEAR_VS_VA,
        .clear_ps_isa_va = NVMTL_AIR_RENDER_CAPTURE_CLEAR_PS_VA,
    };
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++)
        placement.vertex_va[i] = rec.vertex_buffers[i].base + rec.vertex_buffers[i].offset;
    for (uint32_t i = 0; i < rec.fragment_buffer_count; i++)
        placement.fragment_va[i] = rec.fragment_base[i] + rec.fragment_offset[i];
    if (rec.load_action == NVMTL_AIR_RENDER_LOAD_CLEAR ||
        p->info.vs.scratch_bytes_per_wave || p->info.ps.scratch_bytes_per_wave) {
        placement.scratch_va = NVMTL_AIR_RENDER_CAPTURE_SCRATCH_VA;
        placement.scratch_bytes = NVMTL_AIR_RENDER_CAPTURE_SCRATCH_BYTES;
    }
    const int encoded = nvmtl_air_render_encode_draw(&rec, &placement, err, err_len);
    if (encoded != NVMTL_AIR_RENDER_OK) return encoded;

    /* Pin the draw resources and pipeline for the command lifetime. */
    tr->refs++;
    for (uint32_t i = 0; i < p->info.ps.n_textures; i++)
        sampled[i]->refs++;
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++)
        vertex_resources[i]->refs++;
    for (uint32_t i = 0; i < p->info.vs.num_inputs; i++)
        attribute_resources[i]->refs++;
    for (uint32_t i = 0; i < rec.fragment_buffer_count; i++)
        fragment_resources[i]->refs++;
    rp_pipeline_retain(p);
    const uint32_t at = c->draw_count;
    c->records[at] = rec;
    c->record_pipelines[at] = p;
    c->draw_count++;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_end(nvmtl_air_render_capture_t *c,
                                 char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin) {
        rp_err(err, err_len, "render pass was never begun");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (c->ended) {
        rp_err(err, err_len, "render pass was already ended");
        return NVMTL_AIR_RENDER_ERR_ENDED;
    }
    c->ended = 1;
    return NVMTL_AIR_RENDER_OK;
}

static int rp_pipeline_identity_equal(const nvmtl_air_render_pipeline_info_t *a,
                                      const nvmtl_air_render_pipeline_info_t *b)
{
    return a->vs.isa_fnv1a64 == b->vs.isa_fnv1a64 &&
           a->ps.isa_fnv1a64 == b->ps.isa_fnv1a64 &&
           a->vs.isa_bytes == b->vs.isa_bytes &&
           a->ps.isa_bytes == b->ps.isa_bytes &&
           a->vs.num_inputs == b->vs.num_inputs &&
           a->vs.num_outputs == b->vs.num_outputs &&
           a->vs.vs_param_exports == b->vs.vs_param_exports &&
           a->vs.vs_has_attr_ring == b->vs.vs_has_attr_ring &&
           a->vs.scratch_bytes_per_wave == b->vs.scratch_bytes_per_wave &&
           a->ps.num_inputs == b->ps.num_inputs &&
           a->ps.sample_mode == b->ps.sample_mode &&
           a->ps.n_textures == b->ps.n_textures &&
           a->ps.spi_ps_input_cntl_count == b->ps.spi_ps_input_cntl_count &&
           a->ps.spi_ps_input_ena == b->ps.spi_ps_input_ena &&
           a->ps.spi_ps_input_addr == b->ps.spi_ps_input_addr &&
           a->ps.spi_ps_in_control == b->ps.spi_ps_in_control &&
           a->ps.spi_baryc_cntl == b->ps.spi_baryc_cntl &&
           a->has_vertex_buffer == b->has_vertex_buffer &&
           a->vs.n_buffers == b->vs.n_buffers &&
           memcmp(a->vs.buffer_binding, b->vs.buffer_binding, sizeof a->vs.buffer_binding) == 0 &&
           memcmp(a->vs.buffer_type_size, b->vs.buffer_type_size, sizeof a->vs.buffer_type_size) == 0 &&
           memcmp(a->vs.buffer_type_align, b->vs.buffer_type_align, sizeof a->vs.buffer_type_align) == 0 &&
           a->vertex_buffer_binding == b->vertex_buffer_binding &&
           a->vertex_buffer_type_size == b->vertex_buffer_type_size &&
           a->vertex_buffer_type_align == b->vertex_buffer_type_align &&
           a->has_fragment_buffer == b->has_fragment_buffer &&
           a->ps.n_buffers == b->ps.n_buffers &&
           memcmp(a->ps.buffer_binding, b->ps.buffer_binding, sizeof a->ps.buffer_binding) == 0 &&
           memcmp(a->ps.buffer_type_size, b->ps.buffer_type_size, sizeof a->ps.buffer_type_size) == 0 &&
           memcmp(a->ps.buffer_type_align, b->ps.buffer_type_align, sizeof a->ps.buffer_type_align) == 0 &&
           a->fragment_buffer_binding == b->fragment_buffer_binding &&
           a->fragment_buffer_type_size == b->fragment_buffer_type_size &&
           a->fragment_buffer_type_align == b->fragment_buffer_type_align &&
           strcmp(a->vs.entry_name, b->vs.entry_name) == 0 &&
           strcmp(a->ps.entry_name, b->ps.entry_name) == 0;
}

int nvmtl_air_render_capture_validate(const nvmtl_air_render_capture_t *c,
                                      char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->draw_count == 0u) {
        rp_err(err, err_len, "strict render capture has no draw to validate");
        return NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY;
    }
    if (!c->ended) {
        rp_err(err, err_len, "strict render pass was not ended before validation");
        return NVMTL_AIR_RENDER_ERR_ORDER;
    }
    for (uint32_t d = 0; d < c->draw_count; d++) {
        const nvmtl_air_render_draw_record_t *r = &c->records[d];
        const int args = rp_validate_draw_args(r->primitive_type, r->vertex_start,
            r->vertex_count, r->instance_count, r->base_instance, err, err_len);
        if (args != NVMTL_AIR_RENDER_OK) return args;
        const uint32_t vertex_end = r->vertex_start + r->vertex_count;
        const rp_pipeline_t *p = c->record_pipelines[d];
        if (!p || p->magic != RENDER_PIPELINE_MAGIC || p->refs == 0u) {
            rp_err(err, err_len, "draw %u pipeline lifetime is not live", d);
            return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        }
        if (!rp_pipeline_identity_equal(&r->pipeline, &p->info)) {
            rp_err(err, err_len, "draw %u pipeline identity changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        const rp_resource_t *tr = rp_resource_find_const(c->resources, r->target_resource_id);
        if (!rp_resource_live(tr) || tr->refs == 0u ||
            tr->base != r->target_base || tr->length != r->target_length) {
            rp_err(err, err_len, "draw %u render target resource lifetime expired", d);
            return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        }
        if (r->target_length < r->target_required) {
            rp_err(err, err_len, "draw %u render target bounds are invalid", d);
            return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
        }
        if (r->vertex_buffer_count != p->info.vs.n_buffers) {
            rp_err(err, err_len, "draw %u vertex buffer count changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < r->vertex_buffer_count; i++) {
            const nvmtl_air_render_vertex_buffer_t *buf = &r->vertex_buffers[i];
            const rp_resource_t *vr =
                rp_resource_find_const(c->resources, buf->resource_id);
            if (!rp_resource_live(vr) || vr->refs == 0u ||
                vr->base != buf->base || vr->length != buf->length) {
                rp_err(err, err_len, "draw %u vertex buffer %u resource lifetime expired", d, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
            }
            const uint32_t align = p->info.vs.buffer_type_align[i];
            const uint32_t elements = (i == 2u || p->info.vs.num_inputs != 0u) ? 1u : vertex_end;
            if (buf->binding != p->info.vs.buffer_binding[i] ||
                ((buf->base | buf->offset) & (align - 1u)) != 0u ||
                buf->required != (uint64_t)p->info.vs.buffer_type_size[i] * elements ||
                buf->offset > buf->length || buf->required > buf->length - buf->offset) {
                rp_err(err, err_len, "draw %u vertex buffer %u range or binding is invalid", d, i);
                return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            }
        }
        if (p->info.vs.num_inputs != 0u) {
            if (r->vertex_input_table_va != rp_vertex_input_table_va(d)) {
                rp_err(err, err_len, "draw %u vertex input table address changed", d);
                return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
            }
            for (uint32_t i = 0; i < p->info.vs.num_inputs; i++) {
                const nvmtl_air_render_vertex_buffer_t *buf = &r->vertex_attributes[i];
                const nullarc_air_nir_vertex_input_desc *desc = &r->vertex_input_table[i];
                const rp_resource_t *resource = rp_resource_find_const(c->resources, buf->resource_id);
                if (!rp_resource_live(resource) || resource->refs == 0u ||
                    resource->base != buf->base || resource->length != buf->length) {
                    rp_err(err, err_len, "draw %u vertex attribute %u resource lifetime expired", d, i);
                    return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
                }
                const uint64_t required = (uint64_t)(vertex_end - 1u) * desc->stride + rp_attribute_size(i);
                if (buf->binding != i || desc->buffer_va != buf->base || desc->offset != buf->offset ||
                    !rp_attribute_stride_valid(i, desc->stride) || buf->required != required ||
                    !rp_attribute_span_valid(buf->base, buf->offset, buf->length, required)) {
                    rp_err(err, err_len, "draw %u vertex attribute %u descriptor or bounds are invalid", d, i);
                    return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
                }
            }
        }
        if (r->fragment_buffer_count != p->info.ps.n_buffers) {
            rp_err(err, err_len, "draw %u fragment buffer count changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < r->fragment_buffer_count; i++) {
            const rp_resource_t *fr =
                rp_resource_find_const(c->resources, r->fragment_resource_id[i]);
            if (!rp_resource_live(fr) || fr->refs == 0u ||
                fr->base != r->fragment_base[i] || fr->length != r->fragment_length[i]) {
                rp_err(err, err_len, "draw %u fragment buffer %u resource lifetime expired", d, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
            }
            const uint32_t align = p->info.ps.buffer_type_align[i];
            if (r->fragment_binding[i] != p->info.ps.buffer_binding[i] ||
                ((r->fragment_base[i] | r->fragment_offset[i]) & (align - 1u)) != 0u ||
                r->fragment_required[i] != p->info.ps.buffer_type_size[i] ||
                r->fragment_offset[i] > r->fragment_length[i] ||
                r->fragment_required[i] > r->fragment_length[i] - r->fragment_offset[i]) {
                rp_err(err, err_len, "draw %u fragment buffer %u bounds are invalid", d, i);
                return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            }
        }
        for (uint32_t i = 0; i < p->info.ps.n_textures; i++) {
            const nvmtl_air_render_texture_t *tex = &r->textures[i];
            const rp_resource_t *texture = rp_resource_find_const(c->resources, tex->resource_id);
            if (!rp_resource_live(texture) || !texture->refs ||
                texture->base != tex->base || texture->length != tex->length ||
                (uint64_t)tex->pitch * tex->height * tex->layers > texture->length) {
                rp_err(err, err_len, "draw %u texture T%u lifetime or bounds are invalid", d, i);
                return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
            }
        }
        if (r->pm4_dwords == 0u || r->pm4_dwords > NVMTL_AIR_RENDER_MAX_PM4_DWORDS ||
            r->pm4_first != r->pm4_ib[0] ||
            r->pm4_last != r->pm4_ib[r->pm4_dwords - 1u] ||
            r->g1_fallback_mask != 0u || r->g1_draws_emitted == 0u) {
            rp_err(err, err_len, "draw %u PM4 capture is incomplete", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        nvmtl_g1_exec_validate_info vinfo;
        memset(&vinfo, 0, sizeof vinfo);
        if (nvmtl_g1_exec_validate_ib(r->pm4_ib, r->pm4_dwords, 1, 0, &vinfo) !=
            NVMTL_G1_EXEC_OK) {
            rp_err(err, err_len, "draw %u PM4 packet-walk gate refused: %s", d,
                   vinfo.error_reason ? vinfo.error_reason : "invalid render IB");
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        if (!vinfo.base.saw_draw || !vinfo.base.saw_cb0 || !vinfo.base.saw_ngg_gs ||
            !vinfo.base.saw_ps || !vinfo.saw_vs_wave32 || !vinfo.saw_ps_wave32) {
            rp_err(err, err_len, "draw %u PM4 gate lacks a complete VS/PS/CB0 draw package", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
    }
    return NVMTL_AIR_RENDER_OK;
}

uint32_t nvmtl_air_render_capture_draw_count(const nvmtl_air_render_capture_t *c)
{
    return c ? c->draw_count : 0u;
}

int nvmtl_air_render_capture_draw_record(const nvmtl_air_render_capture_t *c,
                                         uint32_t index,
                                         nvmtl_air_render_draw_record_t *out)
{
    if (!c || !out || index >= c->draw_count)
        return NVMTL_AIR_RENDER_ERR_ARG;
    *out = c->records[index];
    return NVMTL_AIR_RENDER_OK;
}

const char *nvmtl_air_render_status_str(int status)
{
    switch (status) {
    case NVMTL_AIR_RENDER_OK: return "ok";
    case NVMTL_AIR_RENDER_ERR_ARG: return "invalid argument";
    case NVMTL_AIR_RENDER_ERR_NOMEM: return "out of memory";
    case NVMTL_AIR_RENDER_ERR_NVSC_MAGIC: return "nvsc magic mismatch";
    case NVMTL_AIR_RENDER_ERR_NVSC_VERSION: return "nvsc version unsupported";
    case NVMTL_AIR_RENDER_ERR_NVSC_STAGE: return "nvsc graphics stage invalid";
    case NVMTL_AIR_RENDER_ERR_NVSC_KIND: return "nvsc kind not graphics";
    case NVMTL_AIR_RENDER_ERR_NVSC_SIZE: return "nvsc size invalid";
    case NVMTL_AIR_RENDER_ERR_NVSC_FIELD: return "nvsc field invalid";
    case NVMTL_AIR_RENDER_ERR_NVSC_ISA: return "nvsc isa invalid";
    case NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT: return "nvsc layout invalid";
    case NVMTL_AIR_RENDER_ERR_NVSC_SUMMARY: return "nvsc summary invalid";
    case NVMTL_AIR_RENDER_ERR_PIPELINE: return "invalid pipeline";
    case NVMTL_AIR_RENDER_ERR_NO_PIPELINE: return "no pipeline set";
    case NVMTL_AIR_RENDER_ERR_PIPELINE_STAGE: return "pipeline stages invalid";
    case NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE: return "unsupported stage interface or binding combination";
    case NVMTL_AIR_RENDER_ERR_RESOURCE: return "resource mismatch";
    case NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME: return "resource lifetime invalid";
    case NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT: return "resource table full";
    case NVMTL_AIR_RENDER_ERR_BIND_INDEX: return "binding index out of range";
    case NVMTL_AIR_RENDER_ERR_BIND_UNBOUND: return "required buffer unbound";
    case NVMTL_AIR_RENDER_ERR_BIND_ALIGN: return "binding offset misaligned";
    case NVMTL_AIR_RENDER_ERR_BIND_BOUNDS: return "binding range invalid";
    case NVMTL_AIR_RENDER_ERR_BIND_LIFETIME: return "binding resource lifetime invalid";
    case NVMTL_AIR_RENDER_ERR_PASS_INVALID: return "render pass invalid";
    case NVMTL_AIR_RENDER_ERR_PASS_STATE: return "render pass order invalid";
    case NVMTL_AIR_RENDER_ERR_TARGET_FORMAT: return "render target format unsupported";
    case NVMTL_AIR_RENDER_ERR_TARGET_DIM: return "render target dimensions invalid";
    case NVMTL_AIR_RENDER_ERR_TARGET_PITCH: return "render target pitch invalid";
    case NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS: return "render target bounds exceeded";
    case NVMTL_AIR_RENDER_ERR_VIEWPORT: return "viewport invalid";
    case NVMTL_AIR_RENDER_ERR_SCISSOR: return "scissor invalid";
    case NVMTL_AIR_RENDER_ERR_ORDER: return "render operation order invalid";
    case NVMTL_AIR_RENDER_ERR_ENDED: return "operation after endEncoding is refused";
    case NVMTL_AIR_RENDER_ERR_DRAW_TYPE: return "unsupported primitive type";
    case NVMTL_AIR_RENDER_ERR_DRAW_RANGE: return "draw vertex range invalid";
    case NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE: return "draw instance parameters invalid";
    case NVMTL_AIR_RENDER_ERR_DRAW_PREP: return "native render package preparation refused";
    case NVMTL_AIR_RENDER_ERR_DRAW_LIMIT: return "draw limit exceeded";
    case NVMTL_AIR_RENDER_ERR_CAPTURE_FULL: return "capture full";
    case NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY: return "capture empty";
    case NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID: return "capture invalid";
    default: return "unknown";
    }
}
