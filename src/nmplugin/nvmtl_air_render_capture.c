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
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render_ext.h"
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
    const uint32_t version = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_VERSION);
    const int extended = version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR;
    if (version != NVMTL_AIR_NVSC_VERSION_LEGACY && !extended) {
        rp_err(err, err_len, "graphics NVSC version unsupported");
        return NVMTL_AIR_RENDER_ERR_NVSC_VERSION;
    }
    const uint32_t stage = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_STAGE);
    const uint32_t kind = rp_get32(nvsc + NVMTL_AIR_NVSC_OFF_NATIVE_KIND);
    if (stage != NVMTL_AIR_NVSC_STAGE_VERTEX && stage != NVMTL_AIR_NVSC_STAGE_FRAGMENT) {
        rp_err(err, err_len, "graphics NVSC stage is neither vertex nor fragment");
        return NVMTL_AIR_RENDER_ERR_NVSC_STAGE;
    }
    if (stage != expected_stage || (extended && stage != NVMTL_AIR_NVSC_STAGE_FRAGMENT)) {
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
            text_len64 + isa_len64 + (extended ? NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES : 0u) != nvsc_len) {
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
    info->nvsc_version = version;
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
    const int scalable_vs = stage == NVMTL_AIR_NVSC_STAGE_VERTEX && info->num_outputs >= 3u;
    info->scalable_vs = scalable_vs;
    const int direct_vs = !scalable_vs && stage == NVMTL_AIR_NVSC_STAGE_VERTEX &&
                          info->n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS;
    const int attribute_vs = stage == NVMTL_AIR_NVSC_STAGE_VERTEX && info->num_inputs != 0u;
    const int gpupass = stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT && strcmp(entry, "GPUPass") == 0;
    const int compositor = stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT &&
        nvmtl_air_nvsc_is_quartzcore_compositor((const char *)text_ptr, (size_t)text_len64);
    nvmtl_air_nvsc_compositor_t meta = {0};
    if (extended && (!compositor || !nvmtl_air_nvsc_parse_compositor_ext(nvsc, nvsc_len, &meta) ||
        !nvmtl_air_nvsc_compositor_required(&meta))) {
        rp_err(err, err_len, "invalid NVSC compositor extension or fragment stage");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    if (stage == NVMTL_AIR_NVSC_STAGE_FRAGMENT) {
        info->color_attachment_count = extended ? meta.color_attachment_count : 1u;
        info->color_attachment_formats = info->spi_shader_col_format;
        info->color_attachment_write_mask = info->cb_shader_mask;
        info->compositor_blend_compat_flags = meta.blend_compat_flags;
        info->compositor_write_mask_compat_flags = meta.write_mask_compat_flags;
    }
    if (info->n_buffers > NVMTL_AIR_NVSC_MAX_BUFFERS || info->n_arg_slots > NVMTL_AIR_NVSC_MAX_SLOTS ||
        info->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || info->arg_buffer_bytes != 0u ||
        info->n_scalars != 0u || (info->n_buffers > 1u && !scalable_vs && !direct_vs && !gpupass && !compositor) ||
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
    const uint32_t sampled = info->sample_mode != 0u || (compositor && info->has_textures);
    const uint32_t max_textures = gpupass ? 2u : 1u;
    if (info->desc_table_sgpr_offset != (sampled ? 2u * info->n_buffers : NVMTL_AIR_NIR_GFX_SGPR_NONE) ||
        info->has_discard != 0u || info->has_textures != sampled ||
        info->n_textures > NVMTL_AIR_RENDER_MAX_TEXTURES || info->n_samplers > NVMTL_AIR_RENDER_MAX_SAMPLERS ||
        (compositor && (gpupass || info->sample_mode)) ||
        (!compositor && (info->n_textures < sampled || info->n_textures > max_textures * sampled ||
                        info->n_samplers != sampled)) ||
        (gpupass && (info->sample_mode != NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE || info->n_buffers > 6u)) ||
        (sampled && (stage != NVMTL_AIR_RENDER_STAGE_FRAGMENT ||
                     (!gpupass && !compositor && info->n_buffers != 0u) ||
                     (!extended && info->num_inputs != 1u) || info->user_sgprs != 2u * (info->n_buffers + 1u)))) {
        rp_err(err, err_len, "graphics NVSC declares an unsupported descriptor table, discard or texture");
        return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
    }
    nvmtl_air_nir_gfx_binding_map map = {0};
    if (compositor || scalable_vs) {
        char *text = malloc((size_t)text_len64 + 1u);
        if (!text) return NVMTL_AIR_RENDER_ERR_NOMEM;
        memcpy(text, text_ptr, (size_t)text_len64);
        text[text_len64] = 0;
        const int valid = nvmtl_air_nir_parse_graphics_bindings(text, stage, info->n_buffers,
            info->n_textures, info->n_samplers, &map, NULL, 0u);
        free(text);
        if (!valid || map.buffer_unused_mask || map.n_tex_slots != info->n_textures + info->n_samplers) {
            rp_err(err, err_len, "compositor AIR descriptor bindings disagree with NVSC");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
        for (uint32_t i = 0; i < map.n_tex_slots; i++) {
            const nvmtl_air_nir_tex_slot *slot = &map.tex_slots[i];
            if (slot->access_write || slot->table_byte_off != i * 32u ||
                (slot->kind != NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D &&
                 slot->kind != NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY &&
                 slot->kind != NVMTL_AIR_NIR_TEX_KIND_SAMPLER) ||
                slot->metal_index >= NVMTL_AIR_RENDER_MAX_TEXTURES) {
                rp_err(err, err_len, "compositor AIR descriptor slot %u is unsupported", i);
                return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
            }
            uint32_t *mask = slot->kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER ? &info->sampler_mask : &info->texture_mask;
            *mask |= 1u << slot->metal_index;
            info->descriptor_index[i] = (uint8_t)slot->metal_index;
            info->descriptor_kind[i] = (uint8_t)slot->kind;
        }
        info->is_compositor = compositor;
    } else if (sampled) {
        info->texture_mask = (1u << info->n_textures) - 1u;
        info->sampler_mask = 1u;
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
    if (scalable_vs) {
        const uint32_t point_size = 0x00010000u, misc = 0x01200000u;
        if (info->num_outputs > 16u || info->num_inputs > NVMTL_AIR_RENDER_MAX_ATTRIBUTES ||
            !info->vs_param_exports || info->vs_param_exports >= info->num_outputs ||
            !info->vs_has_attr_ring || info->attr_ring_sgpr_offset != 2u * info->n_buffers ||
            info->user_sgprs != info->attr_ring_sgpr_offset + 4u + 2u * attribute_vs ||
            info->spi_vs_out_config != (info->vs_param_exports - 1u) * 2u ||
            (info->spi_shader_pos_format & 0xFu) != 4u || (info->spi_shader_pos_format >> 4u) > 4u ||
            (info->pa_cl_vs_out_cntl & ~(point_size | misc)) ||
            ((info->pa_cl_vs_out_cntl & point_size) && (info->pa_cl_vs_out_cntl & misc) != misc) ||
            info->spi_ps_input_cntl_count || info->scratch_bytes_per_wave > (1u << 20u)) {
            rp_err(err, err_len, "invalid scalable vertex layout");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
    } else if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        if ((info->spi_shader_pos_format & 0xFu) == 0u ||
            (attribute_vs && (info->num_inputs > NVMTL_AIR_RENDER_MAX_ATTRIBUTES ||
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
    } else if (extended) {
        if (info->num_inputs > NVMTL_G1_MAX_PS_INPUT_CNTL ||
            info->spi_ps_input_cntl_count != info->num_inputs ||
            info->scratch_bytes_per_wave > (1u << 20u) ||
            info->attr_ring_sgpr_offset != NVMTL_AIR_NIR_GFX_SGPR_NONE ||
            info->vs_param_exports || info->vs_has_attr_ring ||
            info->user_sgprs != 2u * (info->n_buffers + sampled)) {
            rp_err(err, err_len, "invalid compositor fragment layout");
            return NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT;
        }
    } else {
        if (info->num_outputs != 1u || info->num_inputs > 1u ||
            (info->scratch_bytes_per_wave != 0u && ((!gpupass && !compositor) ||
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
        const uint32_t want_size = scalable_vs ? 16u : direct_vs ? nvmtl_air_render_direct_vs_buffer_size(i) :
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
                          attribute_vs && !scalable_vs ? NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_PARAM : 0u) ||
                (direct_vs && info->buffer_binding[i] != i) ||
                (attribute_vs && !scalable_vs && info->buffer_binding[i] != NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_BINDING) ||
                (gpupass && info->buffer_binding[i] != gpupass_map.buffer_binding[i]) ||
                ((scalable_vs || compositor) && info->buffer_binding[i] != map.buffer_binding[i]) ||
                (compositor && map.buffer_span[i] &&
                 (map.buffer_span[i] != info->buffer_type_size[i] ||
                  map.buffer_align[i] != info->buffer_type_align[i])) ||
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
    const nullarc_air_nir_arg_slot *table_slot = attribute_vs ? &slots[info->n_buffers] : NULL;
    if (table_slot && (table_slot->kind != NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE ||
                       table_slot->index != 0u || table_slot->offset != 2u * info->n_buffers + 4u ||
                       table_slot->size != 2u)) {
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
    nvmtl_air_nir_gfx_layout_compositor_info derived = {0};
    const int layout_rc = extended
        ? nvmtl_air_nir_gfx_layout_validate_compositor(&gfx, &derived, lerr, sizeof lerr)
        : nvmtl_air_nir_gfx_layout_validate(&gfx, NULL, NULL, lerr, sizeof lerr);
    if (layout_rc || (extended && (meta.flags != derived.flags ||
        meta.color_attachment_count != derived.color_attachment_count ||
        meta.color_attachment_formats != derived.color_attachment_formats ||
        meta.color_attachment_write_mask != derived.color_attachment_write_mask ||
        meta.texture_count != derived.texture_count || meta.sampler_count != derived.sampler_count ||
        meta.texture_binding_mask != info->texture_mask || meta.sampler_binding_mask != info->sampler_mask ||
        meta.blend_compat_flags != derived.blend_compat_flags ||
        meta.write_mask_compat_flags != derived.write_mask_compat_flags))) {
        free(isa);
        rp_err(err, err_len, "graphics NVSC layout gate refused: %s",
               lerr[0] ? lerr : "compositor extension disagrees with the shader layout");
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
    const nvmtl_air_render_color_state_t colors[NVMTL_AIR_RENDER_MAX_TARGETS] = {
        color ? *color : (nvmtl_air_render_color_state_t){ .target_mask = 0xFu },
    };
    return nvmtl_air_render_pipeline_create_with_targets(vs_nvsc, vs_nvsc_len, ps_nvsc, ps_nvsc_len,
        color ? 1u : 0u, NULL, color ? colors : NULL, out, err, err_len);
}

int nvmtl_air_render_pipeline_create_with_targets(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
    const uint8_t *ps_nvsc, size_t ps_nvsc_len, uint32_t mask,
    const uint32_t formats[NVMTL_AIR_RENDER_MAX_TARGETS],
    const nvmtl_air_render_color_state_t colors[NVMTL_AIR_RENDER_MAX_TARGETS],
    nvmtl_air_render_pipeline_t **out, char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!vs_nvsc || !ps_nvsc || !out) {
        rp_err(err, err_len, "null graphics NVSC input or output");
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
                              info.ps.user_sgprs == (info.ps.has_textures ? 2u : 0u) &&
                              (!info.ps.has_textures || info.ps.is_compositor || info.vs.num_inputs != 0u) &&
                              info.ps.spi_ps_input_ena == 0x00000002u &&
                              info.ps.spi_ps_input_addr == 0x00000002u &&
                              info.ps.spi_ps_in_control == 0x00008001u &&
                              info.ps.spi_baryc_cntl == 0x00020000u);
    const int direct_iface = (info.vs.n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS &&
                              vs_exports == 1u && ps_inputs == 1u &&
                              (info.ps.has_textures || info.ps.is_compositor ||
                               (info.ps.n_buffers == 1u && info.ps.buffer_binding[0] == 0u)));
    const int compositor_iface = info.ps.is_compositor && ps_inputs <= vs_exports;
    const int scalable_iface = info.vs.scalable_vs && ps_inputs == vs_exports;
    if (!legacy_iface && !interp_iface && !direct_iface && !compositor_iface && !scalable_iface) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "graphics VS/PS stage interface or binding combination is unsupported");
        return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
    }
    if ((info.ps.is_gpupass && !direct_iface) ||
        info.ps.n_scalars != 0u || (info.ps.n_buffers > 1u && !info.ps.is_gpupass && !info.ps.is_compositor)) {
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
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        const uint32_t shader_mask = (info.ps.cb_shader_mask >> (4u * i)) & 0xFu;
        if (!shader_mask) continue;
        info.target_mask |= 1u << i;
        const nvmtl_air_render_color_state_t state = colors ? colors[i] :
            (nvmtl_air_render_color_state_t){ .target_mask = shader_mask };
        if (state.target_mask > 0xFu ||
            (formats && !nvmtl_air_render_target_bpp(formats[i])) ||
            (info.ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR && state.blend_control &&
             (!(info.ps.compositor_blend_compat_flags & NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK) ||
              (state.target_mask & ~shader_mask)))) {
            free(vs_isa);
            free(ps_isa);
            rp_err(err, err_len, "invalid color format, write mask or blend state at index %u", i);
            return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
        }
        info.colors[i] = state;
        info.colors[i].target_mask &= shader_mask;
        if (formats) info.target_formats[i] = formats[i];
    }
    if ((formats || colors || mask) && mask != info.target_mask) {
        free(vs_isa);
        free(ps_isa);
        rp_err(err, err_len, "pipeline color attachment mask 0x%x differs from shader mask 0x%x",
            mask, info.target_mask);
        return NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE;
    }
    info.color_write_mask = info.colors[0].target_mask;
    info.blend_control = info.colors[0].blend_control;
    info.blend_opt = info.colors[0].blend_opt;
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
    rp_resource_t *resources;
    uint32_t resource_count, resource_capacity;
    rp_binding_t vbinds[NVMTL_AIR_RENDER_MAX_BINDINGS];
    rp_binding_t fbinds[NVMTL_AIR_RENDER_MAX_BINDINGS];
    rp_binding_t attribute_binds[NVMTL_AIR_RENDER_MAX_ATTRIBUTES];
    uint32_t attribute_mask, legacy_attribute_mask;
    nvmtl_air_render_attribute_layout_t layouts[NVMTL_AIR_RENDER_MAX_ATTRIBUTES];
    nvmtl_air_render_texture_t textures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    nvmtl_air_render_texture_t vertex_textures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    rp_sampler_bindings_t vertex_samplers;
    rp_sampler_bindings_t fragment_samplers;
    int pass_begin;
    int ended;
    uint32_t target_mask, target_width, target_height;
    nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS];
    int      has_viewport;
    float    viewport[6];
    int      has_scissor;
    uint32_t scissor[4];
    float    blend_color[4];
    nvmtl_air_render_raster_state_t raster;
    uint32_t pass_count, pass_start;
    uint32_t draw_count, draw_capacity;
    struct {
        nvmtl_air_render_draw_record_t draw;
        rp_pipeline_t *pipeline;
    } *records;
};

static rp_resource_t *rp_resource_find(const nvmtl_air_render_capture_t *c, uint64_t id)
{
    for (uint32_t i = 0; i < c->resource_count; i++)
        if (c->resources[i].id == id) return &c->resources[i];
    return NULL;
}

static int rp_resource_live(const rp_resource_t *r)
{
    return r && r->used && (r->app_live || r->refs > 0u);
}

static uint32_t rp_attribute_size(uint32_t format, uint32_t *align)
{
    *align = 4u;
    switch (format) {
    case NVMTL_AIR_RENDER_VERTEX_FLOAT:
    case NVMTL_AIR_RENDER_VERTEX_INT:
    case NVMTL_AIR_RENDER_VERTEX_UINT: return 4u;
    case NVMTL_AIR_RENDER_VERTEX_FLOAT2: return 8u;
    case NVMTL_AIR_RENDER_VERTEX_FLOAT3: return 12u;
    case NVMTL_AIR_RENDER_VERTEX_FLOAT4: return 16u;
    case NVMTL_AIR_RENDER_VERTEX_UCHAR4_NORMALIZED: *align = 1u; return 4u;
    case NVMTL_AIR_RENDER_VERTEX_HALF2:
    case NVMTL_AIR_RENDER_VERTEX_USHORT2_NORMALIZED: *align = 2u; return 4u;
    case NVMTL_AIR_RENDER_VERTEX_HALF4:
    case NVMTL_AIR_RENDER_VERTEX_USHORT4_NORMALIZED: *align = 2u; return 8u;
    default: return 0u;
    }
}

int nvmtl_air_render_attribute_layout_valid(const nvmtl_air_render_attribute_layout_t *layout)
{
    if (!layout || layout->slot >= NVMTL_AIR_RENDER_MAX_VERTEX_SLOTS ||
        layout->stride > NVMTL_AIR_RENDER_ATTRIBUTE_MAX_STRIDE ||
        layout->offset >= NVMTL_AIR_RENDER_ATTRIBUTE_MAX_STRIDE ||
        layout->step_function > NVMTL_AIR_RENDER_STEP_PER_INSTANCE) return 0;
    uint32_t align;
    const uint32_t size = rp_attribute_size(layout->format, &align);
    if (!size || ((layout->offset | layout->stride) & (align - 1u))) return 0;
    if (layout->step_function == NVMTL_AIR_RENDER_STEP_CONSTANT) return 1;
    return layout->step_rate &&
           (layout->step_function != NVMTL_AIR_RENDER_STEP_PER_VERTEX || layout->step_rate == 1u) &&
           layout->stride >= size && layout->offset <= layout->stride - size;
}

static int rp_attribute_span_valid(uint64_t base, uint64_t offset, uint64_t length,
                                   uint64_t required, uint32_t align)
{
    if (base == 0u || ((base | offset) & (align - 1u)) || length > UINT64_MAX - base ||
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
    for (uint32_t i = 0; i < c->draw_count; i++)
        rp_pipeline_release(c->records[i].pipeline);
    rp_pipeline_release(c->pipeline);
    free(c->records);
    free(c->resources);
    free(c);
}

int nvmtl_air_render_capture_resource_add(nvmtl_air_render_capture_t *c,
                                          uint64_t id, uint64_t base, uint64_t length)
{
    if (!c || !id || !base || !length || length > UINT64_MAX - base)
        return NVMTL_AIR_RENDER_ERR_ARG;
    rp_resource_t *r = rp_resource_find(c, id);
    if (r) {
        if (!rp_resource_live(r)) return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        if (r->base != base || r->length != length) return NVMTL_AIR_RENDER_ERR_RESOURCE;
        r->app_live = 1u;
        return NVMTL_AIR_RENDER_OK;
    }
    if (c->resource_count == c->resource_capacity) {
        if (c->resource_capacity == NVMTL_AIR_RENDER_MAX_RESOURCES)
            return NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT;
        uint32_t next = c->resource_capacity ? c->resource_capacity * 2u : 32u;
        if (next > NVMTL_AIR_RENDER_MAX_RESOURCES) next = NVMTL_AIR_RENDER_MAX_RESOURCES;
        rp_resource_t *items = realloc(c->resources, next * sizeof *items);
        if (!items) return NVMTL_AIR_RENDER_ERR_NOMEM;
        c->resources = items;
        c->resource_capacity = next;
    }
    c->resources[c->resource_count++] = (rp_resource_t){
        .id = id, .base = base, .length = length, .used = 1u, .app_live = 1u,
    };
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_resource_release(nvmtl_air_render_capture_t *c,
                                              uint64_t id)
{
    if (!c || !id) return NVMTL_AIR_RENDER_ERR_ARG;
    rp_resource_t *r = rp_resource_find(c, id);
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
    const rp_resource_t *r = rp_resource_find(c, id);
    if (!r) return NVMTL_AIR_RENDER_ERR_RESOURCE;
    *out_refs = r->refs;
    return NVMTL_AIR_RENDER_OK;
}

static int rp_unbind(rp_binding_t *binds, nvmtl_air_render_capture_t *c, uint32_t index,
                     char *err, size_t err_len);

static void rp_reset_pass(nvmtl_air_render_capture_t *c)
{
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_BINDINGS; i++) {
        rp_unbind(c->vbinds, c, i, NULL, 0u);
        rp_unbind(c->fbinds, c, i, NULL, 0u);
    }
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++)
        rp_unbind(c->attribute_binds, c, i, NULL, 0u);
    rp_pipeline_release(c->pipeline);
    c->pipeline = NULL;
    c->attribute_mask = c->legacy_attribute_mask = 0u;
    c->has_viewport = c->has_scissor = 0;
    c->raster = (nvmtl_air_render_raster_state_t){0};
    memset(c->layouts, 0, sizeof c->layouts);
    memset(c->textures, 0, sizeof c->textures);
    memset(c->vertex_textures, 0, sizeof c->vertex_textures);
    memset(&c->vertex_samplers, 0, sizeof c->vertex_samplers);
    memset(&c->fragment_samplers, 0, sizeof c->fragment_samplers);
    memset(c->blend_color, 0, sizeof c->blend_color);
}

int nvmtl_air_render_capture_begin_pass(nvmtl_air_render_capture_t *c,
                                        uint64_t target_resource_id,
                                        uint32_t width, uint32_t height, uint32_t pitch,
                                        uint32_t format, uint32_t load_action,
                                        uint32_t store_action, const float clear_color[4],
                                        char *err, size_t err_len)
{
    if (load_action == NVMTL_AIR_RENDER_LOAD_CLEAR && !clear_color)
        return NVMTL_AIR_RENDER_ERR_ARG;
    nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS] = {{
        .resource_id = target_resource_id, .pitch = pitch, .format = format,
        .load_action = load_action, .store_action = store_action,
    }};
    if (clear_color) memcpy(targets[0].clear_color, clear_color, sizeof targets[0].clear_color);
    return nvmtl_air_render_capture_begin_pass_targets(c, 1u, targets, width, height, err, err_len);
}

static int rp_overlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size)
{
    return a >= b ? a - b < b_size : b - a < a_size;
}

static int rp_targets_match(const nvmtl_air_render_pipeline_info_t *p, uint32_t mask,
                            const nvmtl_air_render_target_t *targets, char *err, size_t err_len)
{
    if (mask != p->target_mask) {
        rp_err(err, err_len, "pass color attachment mask 0x%x differs from pipeline mask 0x%x",
               mask, p->target_mask);
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (p->ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR &&
            (mask & (1u << i)) && p->target_formats[i] && p->target_formats[i] != targets[i].format) {
            rp_err(err, err_len, "color attachment %u pixel format differs from the pipeline", i);
            return NVMTL_AIR_RENDER_ERR_TARGET_FORMAT;
        }
    }
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_begin_pass_targets(nvmtl_air_render_capture_t *c,
    uint32_t mask, const nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS],
    uint32_t width, uint32_t height, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !targets || !mask || mask >> NVMTL_AIR_RENDER_MAX_TARGETS)
        return NVMTL_AIR_RENDER_ERR_ARG;
    if (c->pass_begin && !c->ended) {
        rp_err(err, err_len, "endEncoding is required before beginning another strict render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_STATE;
    }
    if (c->pass_count == NVMTL_AIR_RENDER_MAX_PASSES) return NVMTL_AIR_RENDER_ERR_CAPTURE_FULL;
    if (!width || !height || width > NVMTL_G1_SURF_MAX_DIM || height > NVMTL_G1_SURF_MAX_DIM)
        return NVMTL_AIR_RENDER_ERR_TARGET_DIM;
    nvmtl_air_render_target_t validated[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    rp_resource_t *resources[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(mask & (1u << i))) continue;
        nvmtl_air_render_target_t t = targets[i];
        const uint32_t bpp = nvmtl_air_render_target_bpp(t.format);
        if (!bpp) return NVMTL_AIR_RENDER_ERR_TARGET_FORMAT;
        if (!rp_pitch_valid(width, t.pitch, bpp)) return NVMTL_AIR_RENDER_ERR_TARGET_PITCH;
        if (t.load_action > NVMTL_AIR_RENDER_LOAD_CLEAR || t.store_action > NVMTL_AIR_RENDER_STORE_STORE)
            return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
        if (t.load_action == NVMTL_AIR_RENDER_LOAD_CLEAR)
            for (uint32_t k = 0u; k < 4u; k++)
                if (!isfinite(t.clear_color[k])) return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
        rp_resource_t *r = rp_resource_find(c, t.resource_id);
        if (!rp_resource_live(r)) return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        const uint64_t span = (uint64_t)t.pitch * height;
        if (r->base % NVMTL_G1_SURF_VA_ALIGN || r->length < span)
            return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
        for (uint32_t j = 0u; j < i; j++)
            if (resources[j] && (r->id == resources[j]->id ||
                rp_overlap(r->base, span, validated[j].base, (uint64_t)validated[j].pitch * height))) {
                rp_err(err, err_len, "color attachments %u and %u overlap", j, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE;
            }
        t.base = r->base;
        t.length = r->length;
        resources[i] = r;
        validated[i] = t;
    }
    if (!c->ended && c->pipeline) {
        const int rc = rp_targets_match(&c->pipeline->info, mask, validated, err, err_len);
        if (rc) return rc;
    }
    if (c->ended) rp_reset_pass(c);
    c->pass_start = c->draw_count;
    c->pass_count++;
    c->ended = 0;
    c->target_mask = mask;
    c->target_width = width;
    c->target_height = height;
    memcpy(c->targets, validated, sizeof c->targets);
    c->pass_begin = 1;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++)
        if (resources[i]) resources[i]->refs++;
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
    if (c->pass_begin) {
        const int rc = rp_targets_match(&p->info, c->target_mask, c->targets, err, err_len);
        if (rc) return rc;
    }
    if (c->pipeline == p) return NVMTL_AIR_RENDER_OK;
    if (c->pipeline && c->draw_count > c->pass_start) {
        rp_err(err, err_len, "switching render pipeline after a recorded draw is not supported");
        return NVMTL_AIR_RENDER_ERR_ORDER;
    }
    rp_pipeline_retain(p);
    if (c->pipeline) rp_pipeline_release(c->pipeline);
    c->pipeline = p;
    return NVMTL_AIR_RENDER_OK;
}

static int rp_bind(rp_binding_t *binds, nvmtl_air_render_capture_t *c, uint32_t index,
                   uint64_t resource_id, uint64_t offset, uint64_t length,
                   char *err, size_t err_len)
{
    if (index >= NVMTL_AIR_RENDER_MAX_BINDINGS) {
        rp_err(err, err_len, "binding index %u is out of range", index);
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    }
    rp_resource_t *r = rp_resource_find(c, resource_id);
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
        rp_resource_t *old = rp_resource_find(c, b->resource_id);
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
        return rp_bind(c->vbinds, c, index, resource_id, offset, length, err, err_len);
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT)
        return rp_bind(c->fbinds, c, index, resource_id, offset, length, err, err_len);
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
    const nvmtl_air_render_attribute_layout_t layout = {
        .slot = location, .stride = stride,
        .format = location == 0u ? NVMTL_AIR_RENDER_VERTEX_FLOAT4 : NVMTL_AIR_RENDER_VERTEX_FLOAT2,
        .step_function = NVMTL_AIR_RENDER_STEP_PER_VERTEX, .step_rate = 1u,
    };
    if (!nvmtl_air_render_attribute_layout_valid(&layout)) {
        rp_err(err, err_len, "vertex attribute %u stride %u is invalid", location, stride);
        return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
    }
    const int rc = rp_bind(c->attribute_binds, c, location, resource_id, offset, 0u, err, err_len);
    if (rc == NVMTL_AIR_RENDER_OK) {
        c->layouts[location] = layout;
        c->attribute_mask |= 1u << location;
        c->legacy_attribute_mask |= 1u << location;
    }
    return rc;
}

int nvmtl_air_render_capture_set_vertex_layouts(nvmtl_air_render_capture_t *c, uint32_t mask,
    const nvmtl_air_render_attribute_layout_t layouts[NVMTL_AIR_RENDER_MAX_ATTRIBUTES])
{
    if (!c || !layouts) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    if (mask >> NVMTL_AIR_RENDER_MAX_ATTRIBUTES) return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++) {
        if ((mask & (1u << i)) && !nvmtl_air_render_attribute_layout_valid(&layouts[i]))
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
    }
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++)
        rp_unbind(c->attribute_binds, c, i, NULL, 0u);
    c->legacy_attribute_mask = 0u;
    c->attribute_mask = mask;
    memcpy(c->layouts, layouts, sizeof c->layouts);
    return NVMTL_AIR_RENDER_OK;
}

static int rp_unbind(rp_binding_t *binds, nvmtl_air_render_capture_t *c, uint32_t index,
                     char *err, size_t err_len)
{
    if (index >= NVMTL_AIR_RENDER_MAX_BINDINGS) {
        rp_err(err, err_len, "binding index %u is out of range", index);
        return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    }
    rp_binding_t *b = &binds[index];
    if (b->bound) {
        rp_resource_t *r = rp_resource_find(c, b->resource_id);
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
        return rp_unbind(c->vbinds, c, index, err, err_len);
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT)
        return rp_unbind(c->fbinds, c, index, err, err_len);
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

static int rp_raster_valid(const nvmtl_air_render_raster_state_t *state)
{
    return state->cull_mode <= 2u && state->winding <= 1u && state->fill_mode <= 1u;
}

int nvmtl_air_render_capture_set_raster(nvmtl_air_render_capture_t *c,
    const nvmtl_air_render_raster_state_t *state)
{
    if (!c || !state || !rp_raster_valid(state)) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    c->raster = *state;
    return NVMTL_AIR_RENDER_OK;
}

static int rp_texture_format(const nvmtl_air_render_texture_t *tex, nvmtl_g1_pixel_format *format)
{
    if (tex->type == NVMTL_G1_TEX_2D)
        return tex->layers == 1u && rp_format_g1(tex->format, format);
    if (tex->type != NVMTL_G1_TEX_1D_ARRAY || tex->height != 1u ||
        tex->layers < 3u || tex->layers > 2048u || tex->format != NVMTL_AIR_RENDER_FMT_R32_FLOAT)
        return 0;
    *format = NVMTL_G1_FMT_R32_FLOAT;
    return 1;
}

int nvmtl_air_render_capture_bind_stage_texture(nvmtl_air_render_capture_t *c, uint32_t stage,
    uint32_t index, uint64_t id, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t format, nvmtl_g1_tex_type type, uint32_t layers)
{
    if (!c || (stage != NVMTL_AIR_RENDER_STAGE_VERTEX && stage != NVMTL_AIR_RENDER_STAGE_FRAGMENT))
        return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    if (index >= NVMTL_AIR_RENDER_MAX_TEXTURES) return NVMTL_AIR_RENDER_ERR_BIND_INDEX;
    nvmtl_air_render_texture_t tex = {0};
    if (id) {
        nvmtl_g1_pixel_format gfmt;
        const rp_resource_t *r = rp_resource_find(c, id);
        if (!rp_resource_live(r))
            return NVMTL_AIR_RENDER_ERR_RESOURCE;
        tex = (nvmtl_air_render_texture_t){id, r->base, r->length, width, height, pitch, format, layers, type};
        if (!rp_texture_format(&tex, &gfmt)) return NVMTL_AIR_RENDER_ERR_RESOURCE;
        const uint32_t bpp = nvmtl_g1_format_bpp(gfmt);
        const uint64_t span = (uint64_t)pitch * height * layers;
        if (!width || !height || width > NVMTL_G1_SURF_MAX_DIM || height > NVMTL_G1_SURF_MAX_DIM ||
            !rp_pitch_valid(width, pitch, bpp) || (r->base & (NVMTL_G1_SURF_VA_ALIGN - 1u)) ||
            (type == NVMTL_G1_TEX_1D_ARRAY && pitch != (((uint64_t)width * bpp + 255u) & ~255ull)) ||
            span > r->length)
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
            const nvmtl_air_render_target_t *t = &c->targets[i];
            if ((c->target_mask & (1u << i)) && (id == t->resource_id ||
                rp_overlap(r->base, span, t->base, (uint64_t)t->pitch * c->target_height)))
                return NVMTL_AIR_RENDER_ERR_RESOURCE;
        }
    }
    nvmtl_air_render_texture_t *textures = stage == NVMTL_AIR_RENDER_STAGE_VERTEX ? c->vertex_textures : c->textures;
    textures[index] = tex;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_bind_texture(nvmtl_air_render_capture_t *c,
                                        uint32_t index, uint64_t id, uint32_t width,
                                        uint32_t height, uint32_t pitch, uint32_t format,
                                        nvmtl_g1_tex_type type, uint32_t layers)
{
    return nvmtl_air_render_capture_bind_stage_texture(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
        index, id, width, height, pitch, format, type, layers);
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
            bindings->desc[index] = (nvmtl_g1_sampler_desc){0};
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
        rp_err(err, err_len, "only triangle and triangle strip draws are supported");
        return NVMTL_AIR_RENDER_ERR_DRAW_TYPE;
    }
    if (vertex_count < 3u || vertex_start > UINT32_MAX - vertex_count) {
        rp_err(err, err_len, "draw requires at least three vertices and a bounded vertex range");
        return NVMTL_AIR_RENDER_ERR_DRAW_RANGE;
    }
    if (!instance_count || base_instance > UINT32_MAX - (instance_count - 1u)) {
        rp_err(err, err_len, "draw requires a positive instance count and a bounded instance range");
        return NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE;
    }
    return NVMTL_AIR_RENDER_OK;
}

static int rp_packet(nvmtl_gfx11_ib *ib, uint32_t op, uint32_t reg,
                     const uint32_t *values, uint32_t count)
{
    if (count + 2u > ib->cap_dw - ib->ndw) return 0;
    ib->buf[ib->ndw++] = NVMTL_GFX11_PKT3_HDR(op, count + 1u);
    ib->buf[ib->ndw++] = reg;
    memcpy(ib->buf + ib->ndw, values, count * sizeof *values);
    ib->ndw += count;
    return 1;
}

static int rp_context(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t value)
{
    return rp_packet(ib, NVMTL_GFX11_PKT3_SET_CONTEXT_REG, NVMTL_GFX11_CTX_IDX(reg), &value, 1u);
}

/* GFX11 linear color surfaces with FP16_ABGR shader exports. The format
 * set matches the legacy G1 render target mapping. */
static int rp_emit_target(nvmtl_gfx11_ib *ib, uint32_t slot, uint32_t format,
    uint64_t va, uint32_t pitch, uint32_t height, uint32_t *downconvert, uint32_t *epsilon)
{
    uint32_t cb_format = NVMTL_G1_V_028C70_COLOR_8_8_8_8;
    uint32_t number = NVMTL_G1_V_028C70_NUMBER_UNORM;
    uint32_t swap = NVMTL_V_028C70_SWAP_STD;
    *downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8;
    *epsilon = NVMTL_G1_V_028758_8BIT_FORMAT_0_5;
    const uint32_t bpp = nvmtl_air_render_target_bpp(format);
    if (!bpp) return 0;
    switch (format) {
    case NVMTL_AIR_RENDER_FMT_BGR10A2_UNORM:
    case NVMTL_AIR_RENDER_FMT_RGB10A2_UNORM:
        cb_format = NVMTL_G1_V_028C70_COLOR_2_10_10_10;
        swap = format == NVMTL_AIR_RENDER_FMT_BGR10A2_UNORM ? NVMTL_V_028C70_SWAP_ALT : NVMTL_V_028C70_SWAP_STD;
        *downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_2_10_10_10;
        *epsilon = NVMTL_G1_V_028758_10BIT_FORMAT_0_5;
        break;
    case NVMTL_AIR_RENDER_FMT_RGBA16_FLOAT:
        cb_format = NVMTL_G1_V_028C70_COLOR_16_16_16_16;
        number = NVMTL_G1_V_028C70_NUMBER_FLOAT;
        *downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_NO_CONV;
        *epsilon = 0u;
        break;
    case NVMTL_AIR_RENDER_FMT_BGRA8_SRGB:
    case NVMTL_AIR_RENDER_FMT_RGBA8_SRGB:
        number = NVMTL_G1_V_028C70_NUMBER_SRGB;
        *epsilon = 0u;
        swap = format == NVMTL_AIR_RENDER_FMT_BGRA8_SRGB ? NVMTL_V_028C70_SWAP_ALT : NVMTL_V_028C70_SWAP_STD;
        break;
    case NVMTL_AIR_RENDER_FMT_BGRA8_UNORM:
        swap = NVMTL_V_028C70_SWAP_ALT;
        break;
    }
    const uint32_t info = NVMTL_S_028C70_FORMAT_GFX11(cb_format) | NVMTL_S_028C70_NUMBER_TYPE(number) |
        NVMTL_S_028C70_COMP_SWAP(swap) | NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
        NVMTL_S_028C70_BLEND_CLAMP(number != NVMTL_G1_V_028C70_NUMBER_FLOAT);
    const uint32_t view[] = {0u, info, 0u, 0u};
    return rp_packet(ib, NVMTL_GFX11_PKT3_SET_CONTEXT_REG,
                     NVMTL_GFX11_CTX_IDX(NVMTL_G2_CB_COLOR_VIEW(slot)), view, 4u) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_BASE(slot), (uint32_t)(va >> 8u)) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_BASE_EXT(slot), NVMTL_S_028E40_BASE_256B((uint32_t)(va >> 40u))) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_ATTRIB2(slot), NVMTL_S_028EC0_MIP0_HEIGHT(height - 1u) |
                                                         NVMTL_S_028EC0_MIP0_WIDTH(pitch / bpp - 1u)) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_ATTRIB3(slot), NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_DCC_BASE(slot), 0u) &&
           rp_context(ib, NVMTL_G2_CB_COLOR_DCC_BASE_EXT(slot), 0u);
}

static int rp_emit_targets(nvmtl_gfx11_ib *ib, const nvmtl_air_render_draw_record_t *rec,
                           const nvmtl_air_render_placement_t *placement)
{
    uint32_t mask = 0u, downconvert = 0u, epsilon = 0u;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(rec->target_mask & (1u << i))) continue;
        const uint32_t shift = 4u * i;
        const nvmtl_air_render_color_state_t *state = &rec->pipeline.colors[i];
        const nvmtl_air_render_target_t *target = &rec->targets[i];
        uint32_t dc, eps;
        if (!rp_emit_target(ib, i, target->format, placement->target_vas[i], target->pitch,
                            rec->target_height, &dc, &eps) ||
            !rp_context(ib, NVMTL_G2_CB_BLEND_CONTROL(i), state->blend_control) ||
            !rp_context(ib, NVMTL_G2_SX_MRT_BLEND_OPT(i), state->blend_opt)) return 0;
        mask |= state->target_mask << shift;
        downconvert |= dc << shift;
        epsilon |= eps << shift;
    }
    uint32_t blend_color[4];
    memcpy(blend_color, rec->blend_color, sizeof blend_color);
    return rp_context(ib, NVMTL_R_028238_CB_TARGET_MASK, mask) &&
           rp_context(ib, NVMTL_R_02823C_CB_SHADER_MASK, rec->pipeline.ps.cb_shader_mask) &&
           rp_context(ib, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, rec->pipeline.ps.spi_shader_col_format) &&
           rp_context(ib, NVMTL_R_028754_SX_PS_DOWNCONVERT, downconvert) &&
           rp_context(ib, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, epsilon) &&
           rp_packet(ib, NVMTL_GFX11_PKT3_SET_CONTEXT_REG, NVMTL_GFX11_CTX_IDX(NVMTL_G1_R_028414_CB_BLEND_RED), blend_color, 4u);
}

/* The G1 preamble sets up one clear draw. Reuse its shaders and draw state to
 * clear each additional attachment through CB0 before binding the MRT set. */
static int rp_repeat_clears(nvmtl_gfx11_ib *ib, const nvmtl_air_render_draw_record_t *rec,
    const nvmtl_air_render_placement_t *placement, uint32_t first, uint32_t *count)
{
    size_t draw = 0u;
    while (draw < ib->ndw && ((ib->buf[draw] >> 8u) & 0xFFu) != NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
        const uint32_t h = ib->buf[draw];
        draw += ((h >> 8u) & 0xFFu) == NVMTL_GFX11_PKT3_NOP && ((h >> 16u) & 0x3FFFu) == 0x3FFFu
            ? 1u : ((h >> 16u) & 0x3FFFu) + 2u;
    }
    if (draw + 3u > ib->ndw) return 0;
    uint32_t storage[NVMTL_AIR_RENDER_MAX_TARGETS * 80u];
    nvmtl_gfx11_ib clears;
    nvmtl_gfx11_ib_init(&clears, storage, sizeof storage / sizeof storage[0]);
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (i == first || !(rec->target_mask & (1u << i)) ||
            rec->targets[i].load_action != NVMTL_AIR_RENDER_LOAD_CLEAR) continue;
        const nvmtl_air_render_target_t *target = &rec->targets[i];
        const uint64_t va = placement->clear_ps_ubo_vas[i];
        const uint32_t ubo[] = {(uint32_t)va, (uint32_t)(va >> 32u)};
        uint32_t dc, eps;
        if (!rp_attribute_span_valid(va, 0u, sizeof target->clear_color, sizeof target->clear_color, 16u) ||
            nvmtl_gfx11_emit_cb_flush(&clears) != NVMTL_GFX11_RENDER_OK ||
            !rp_emit_target(&clears, 0u, target->format, placement->target_vas[i], target->pitch,
                            rec->target_height, &dc, &eps) ||
            !rp_context(&clears, NVMTL_R_028754_SX_PS_DOWNCONVERT, dc) ||
            !rp_context(&clears, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, eps) ||
            !rp_packet(&clears, NVMTL_GFX11_PKT3_SET_SH_REG, NVMTL_GFX11_SH_IDX(NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0), ubo, 2u) ||
            clears.cap_dw - clears.ndw < 3u) return 0;
        memcpy(clears.buf + clears.ndw, ib->buf + draw, 3u * sizeof *ib->buf);
        clears.ndw += 3u;
        (*count)++;
    }
    if (nvmtl_gfx11_emit_cb_flush(&clears) != NVMTL_GFX11_RENDER_OK) return 0;
    if (clears.ndw > ib->cap_dw - ib->ndw) return 0;
    draw += 3u;
    memmove(ib->buf + draw + clears.ndw, ib->buf + draw, (ib->ndw - draw) * sizeof *ib->buf);
    memcpy(ib->buf + draw, clears.buf, clears.ndw * sizeof *ib->buf);
    ib->ndw += clears.ndw;
    return 1;
}

/* G1 prepares an opaque pass with an optional clear draw. Place the captured
 * state immediately before the application draw so the clear can write RGBA. */
static int rp_apply_draw_state(nvmtl_gfx11_ib *ib, const nvmtl_air_render_draw_record_t *rec,
                               const nvmtl_air_render_placement_t *placement)
{
    const nvmtl_air_render_pipeline_info_t *p = &rec->pipeline;
    if (p->color_write_mask > 0xFu) return 0;
    if (!rp_raster_valid(&rec->raster)) return 0;
    const uint32_t line = rec->raster.fill_mode;
    const uint32_t ptype = line ? NVMTL_G2_V_028814_X_DRAW_LINES : NVMTL_G2_V_028814_X_DRAW_TRIANGLES;
    const uint32_t raster = rec->raster.cull_mode |
        NVMTL_G2_S_028814_FACE(rec->raster.winding) /* G1 has positive viewport Y scale. */ |
        NVMTL_G2_S_028814_POLY_MODE(line) |
        NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(ptype) |
        NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(ptype) |
        NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(line);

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
    const int extended = p->ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR;
    const size_t words = extended ? 0u : p->blend_control ? sizeof state / sizeof state[0] : 3u;
    const uint32_t dynamic[] = {
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u),
        NVMTL_GFX11_CTX_IDX(NVMTL_R_028814_PA_SU_SC_MODE_CNTL), raster,
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u),
        (NVMTL_R_030968_VGT_INSTANCE_BASE_ID - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u, rec->base_instance,
    };
    const size_t dyn_words = sizeof dynamic / sizeof dynamic[0];
    uint32_t ps_ud[2u + NVMTL_G1_EXEC_MAX_USER_SGPRS] = {0};
    size_t ps_words = 0u;
    if (p->ps.is_compositor && p->ps.user_sgprs) {
        const uint32_t n = p->ps.user_sgprs;
        if (!n || n > NVMTL_G1_EXEC_MAX_USER_SGPRS || n != 2u * (rec->fragment_buffer_count + p->ps.has_textures))
            return 0;
        ps_words = n + 2u;
        ps_ud[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, n + 1u);
        ps_ud[1] = NVMTL_GFX11_SH_IDX(NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0);
        for (uint32_t i = 0; i < rec->fragment_buffer_count; i++) {
            ps_ud[2u + i * 2u] = (uint32_t)placement->fragment_va[i];
            ps_ud[3u + i * 2u] = (uint32_t)(placement->fragment_va[i] >> 32u);
        }
        if (p->ps.has_textures) {
            ps_ud[n] = (uint32_t)placement->sample_table_va;
            ps_ud[n + 1u] = (uint32_t)(placement->sample_table_va >> 32u);
        }
    }
    uint32_t extra[384];
    nvmtl_gfx11_ib extra_ib;
    nvmtl_gfx11_ib_init(&extra_ib, extra, sizeof extra / sizeof extra[0]);
    if (extended && !rp_emit_targets(&extra_ib, rec, placement)) return 0;
    if (p->vs.scalable_vs) {
        uint32_t ud[NVMTL_AIR_NIR_GFX_MAX_USER_SGPRS] = {0};
        for (uint32_t i = 0u; i < rec->vertex_buffer_count; i++) {
            ud[2u * i] = (uint32_t)placement->vertex_va[i];
            ud[2u * i + 1u] = (uint32_t)(placement->vertex_va[i] >> 32u);
        }
        if (nvmtl_g1_exec_build_attr_ring_vdesc(placement->attr_ring_va, placement->attr_ring_bytes,
                p->vs.vs_param_exports, ud + p->vs.attr_ring_sgpr_offset) != NVMTL_G1_EXEC_OK) return 0;
        if (p->vs.num_inputs) {
            const uint32_t offset = p->vs.attr_ring_sgpr_offset + 4u;
            ud[offset] = (uint32_t)placement->table_va;
            ud[offset + 1u] = (uint32_t)(placement->table_va >> 32u);
        }
        if (!rp_packet(&extra_ib, NVMTL_GFX11_PKT3_SET_SH_REG,
                       NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0), ud, p->vs.user_sgprs)) return 0;
    }
    const size_t inserted = words + dyn_words + ps_words + extra_ib.ndw;
    if (inserted > ib->cap_dw - ib->ndw) return 0;

    size_t draw = ib->ndw;
    for (size_t pos = 0u; pos < ib->ndw;) {
        const uint32_t hdr = ib->buf[pos];
        const unsigned op = (hdr >> 8) & 0xffu;
        const unsigned count = (hdr >> 16) & 0x3fffu;
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) draw = pos;
        pos += (op == NVMTL_GFX11_PKT3_NOP && count == 0x3fffu) ? 1u : count + 2u;
    }
    if (draw == ib->ndw) return 0;
    memmove(ib->buf + draw + inserted, ib->buf + draw, (ib->ndw - draw) * sizeof state[0]);
    memcpy(ib->buf + draw, state, words * sizeof state[0]);
    memcpy(ib->buf + draw + words, dynamic, sizeof dynamic);
    memcpy(ib->buf + draw + words + dyn_words, ps_ud, ps_words * sizeof ps_ud[0]);
    memcpy(ib->buf + draw + words + dyn_words + ps_words, extra, extra_ib.ndw * sizeof *extra);
    ib->ndw += inserted;
    return nvmtl_g1_exec_validate_ib(ib->buf, ib->ndw, 1, 0, NULL) == NVMTL_G1_EXEC_OK;
}

int nvmtl_air_render_draw_has_native_layout(const nvmtl_air_render_draw_record_t *rec)
{
    /* The current strict compiler's table reads raw float4/float2 by vertex ID.
     * Constant inputs can use a zero table stride. Conversion and instance
     * stepping require a matching shader ABI. Unreferenced slots are harmless. */
    if (!rec || rec->pipeline.vs.num_inputs > NVMTL_AIR_RENDER_ATTRIBUTE_COUNT) return 0;
    for (uint32_t i = 0; i < rec->pipeline.vs.num_inputs; i++) {
        const nvmtl_air_render_attribute_layout_t *layout = &rec->vertex_layouts[i];
        const uint32_t format = i == 0u ? NVMTL_AIR_RENDER_VERTEX_FLOAT4 : NVMTL_AIR_RENDER_VERTEX_FLOAT2;
        if (!(rec->vertex_attribute_mask & (1u << i)) || layout->format != format ||
            layout->step_function == NVMTL_AIR_RENDER_STEP_PER_INSTANCE) return 0;
    }
    return 1;
}

#define RP_CAPTURE_INDEX_VA 0x40000000ull
#define RP_INDEX_PACKET_DWORDS 12u

static int rp_index_packets(const nvmtl_air_render_draw_record_t *rec, uint64_t va,
                            uint32_t packets[RP_INDEX_PACKET_DWORDS])
{
    if (rec->index_type > 1u || rec->vertex_count < 3u) return 0;
    const uint32_t elem = 2u << rec->index_type;
    const uint64_t bytes = (uint64_t)rec->vertex_count * elem;
    if (bytes != rec->index_buffer.required || bytes > NVMTL_AIR_RENDER_MAX_INDEX_BYTES ||
        !rp_attribute_span_valid(va, 0u, bytes, bytes, elem)) return 0;
    const uint32_t state[RP_INDEX_PACKET_DWORDS] = {
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u),
        (2u << 28) | ((NVMTL_EXT_R_03090C_VGT_INDEX_TYPE - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u),
        rec->index_type,
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u),
        (NVMTL_R_030928_GE_INDX_OFFSET - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u, (uint32_t)rec->base_vertex,
        NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDEX_2, 5u),
        rec->vertex_count, (uint32_t)va, (uint32_t)(va >> 32u), rec->vertex_count,
        NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA,
    };
    memcpy(packets, state, sizeof state);
    return 1;
}

/* G1 validates the full pass with DRAW_INDEX_AUTO. The strict path only
 * substitutes the final application draw, keeping the clear and flushes. */
static int rp_emit_indexed_draw(nvmtl_gfx11_ib *ib, const nvmtl_air_render_draw_record_t *rec,
                                uint64_t va)
{
    uint32_t packets[RP_INDEX_PACKET_DWORDS];
    if (!rp_index_packets(rec, va, packets) || RP_INDEX_PACKET_DWORDS - 3u > ib->cap_dw - ib->ndw)
        return 0;
    size_t draw = ib->ndw;
    for (size_t pos = 0; pos < ib->ndw;) {
        const unsigned op = (ib->buf[pos] >> 8) & 0xffu;
        const unsigned count = (ib->buf[pos] >> 16) & 0x3fffu;
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) draw = pos;
        pos += (op == NVMTL_GFX11_PKT3_NOP && count == 0x3fffu) ? 1u : count + 2u;
    }
    if (draw == ib->ndw) return 0;
    memmove(ib->buf + draw + RP_INDEX_PACKET_DWORDS, ib->buf + draw + 3u,
            (ib->ndw - draw - 3u) * sizeof *ib->buf);
    memcpy(ib->buf + draw, packets, sizeof packets);
    ib->ndw += RP_INDEX_PACKET_DWORDS - 3u;
    return 1;
}

static int rp_encode_compositor_table(nvmtl_air_render_draw_record_t *rec,
                                      const nvmtl_air_render_placement_t *placement)
{
    const nvmtl_air_render_stage_info_t *ps = &rec->pipeline.ps;
    const uint32_t count = ps->n_textures + ps->n_samplers;
    if (count > sizeof rec->sample_table / 32u ||
        (ps->sampler_mask & rec->fragment_sampler_mask) != ps->sampler_mask ||
        !rp_attribute_span_valid(placement->sample_table_va, 0u, sizeof rec->sample_table,
                                 sizeof rec->sample_table, 64u)) return 0;
    memset(rec->sample_table, 0, sizeof rec->sample_table);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t index = ps->descriptor_index[i];
        const uint32_t kind = ps->descriptor_kind[i];
        uint32_t *words = rec->sample_table + i * 8u;
        if (index >= NVMTL_AIR_RENDER_MAX_TEXTURES) return 0;
        if (kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) {
            if (nvmtl_g1_exec_encode_sampler_desc(&rec->fragment_samplers[index], words) != NVMTL_G1_EXEC_OK)
                return 0;
            continue;
        }
        const nvmtl_air_render_texture_t *tex = &rec->textures[index];
        nvmtl_g1_pixel_format format;
        const uint64_t va = placement->sampled_texture_va[index];
        if (tex->height > NVMTL_G1_SURF_MAX_DIM || tex->pitch > NVMTL_G1_SURF_MAX_DIM * 8u ||
            tex->layers > 2048u) return 0;
        const uint64_t span = (uint64_t)tex->pitch * tex->height * tex->layers;
        if (!tex->resource_id || !rp_texture_format(tex, &format) ||
            (kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D ? tex->type != NVMTL_G1_TEX_2D :
             kind != NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY || tex->type != NVMTL_G1_TEX_1D_ARRAY))
            return 0;
        for (uint32_t j = 0u; j < NVMTL_AIR_RENDER_MAX_TARGETS; j++) {
            const nvmtl_air_render_target_t *t = &rec->targets[j];
            if ((rec->target_mask & (1u << j)) && (tex->resource_id == t->resource_id ||
                rp_overlap(va, span, placement->target_vas[j], (uint64_t)t->pitch * rec->target_height)))
                return 0;
        }
        const nvmtl_g1_surface_desc surface = {
            .vmid_b_va = va, .alloc_bytes = tex->length, .width = tex->width, .height = tex->height,
            .row_pitch_bytes = tex->pitch, .mip_count = 1u, .array_length = tex->layers,
            .sample_count = 1u, .format = format, .tiling = NVMTL_G1_TILING_LINEAR_BUFFER, .tex_type = tex->type,
        };
        if (nvmtl_g1_exec_encode_tex_desc(&surface, words) != NVMTL_G1_EXEC_OK) return 0;
    }
    return 1;
}

int nvmtl_air_render_encode_draw(nvmtl_air_render_draw_record_t *rec,
                                  const nvmtl_air_render_placement_t *placement,
                                  char *err, size_t err_len)
{
    if (!rec || !placement) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!nvmtl_air_render_draw_has_native_layout(rec)) {
        rp_err(err, err_len, "vertex attribute format or stepping requires a matching native shader ABI");
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }
    const int args = rp_validate_draw_args(rec->primitive_type, rec->vertex_start,
        rec->vertex_count, rec->instance_count, rec->base_instance, err, err_len);
    if (args != NVMTL_AIR_RENDER_OK) return args;
    const uint32_t mask = rec->target_mask;
    if (!mask || mask >> NVMTL_AIR_RENDER_MAX_TARGETS || mask != rec->pipeline.target_mask)
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    uint32_t first = NVMTL_AIR_RENDER_MAX_TARGETS;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(mask & (1u << i))) continue;
        if (first == NVMTL_AIR_RENDER_MAX_TARGETS ||
            (rec->targets[first].load_action != NVMTL_AIR_RENDER_LOAD_CLEAR &&
             rec->targets[i].load_action == NVMTL_AIR_RENDER_LOAD_CLEAR)) first = i;
        if (rec->pipeline.ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR) {
            const nvmtl_air_render_target_t *t = &rec->targets[i];
            const uint64_t va = placement->target_vas[i];
            const uint64_t span = (uint64_t)t->pitch * rec->target_height;
            if (!rec->target_height || rec->target_height > NVMTL_G1_SURF_MAX_DIM ||
                !rp_pitch_valid(rec->target_width, t->pitch, nvmtl_air_render_target_bpp(t->format)) ||
                !rp_attribute_span_valid(va, 0u, t->length, span, NVMTL_G1_SURF_VA_ALIGN))
                return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
            for (uint32_t j = 0u; j < i; j++)
                if ((mask & (1u << j)) && rp_overlap(va, span, placement->target_vas[j],
                    (uint64_t)rec->targets[j].pitch * rec->target_height)) return NVMTL_AIR_RENDER_ERR_RESOURCE;
        }
    }
    const nvmtl_air_render_target_t *target = &rec->targets[first];
    nvmtl_g1_pixel_format gfmt;
    if (!rp_format_g1(target->format, &gfmt)) return NVMTL_AIR_RENDER_ERR_TARGET_FORMAT;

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
    ca->surface.vmid_b_va = placement->target_vas[first] ? placement->target_vas[first] : placement->target_va;
    ca->surface.vmid_a_va = 0ull;
    ca->surface.alloc_bytes = (uint64_t)target->pitch * (uint64_t)rec->target_height;
    ca->surface.width = rt_w;
    ca->surface.height = rt_h;
    ca->surface.row_pitch_bytes = target->pitch;
    ca->surface.mip_level = 0u;
    ca->surface.slice = 0u;
    ca->surface.mip_count = 1u;
    ca->surface.array_length = 1u;
    ca->surface.sample_count = 1u;
    ca->surface.format = gfmt;
    ca->surface.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    ca->surface.tex_type = NVMTL_G1_TEX_2D;
    ca->surface.last_owner = NVMTL_G1_OWNER_UNKNOWN;
    ca->load_action = (nvmtl_g1_load_action)target->load_action;
    ca->store_action = (nvmtl_g1_store_action)target->store_action;
    ca->has_resolve_texture = 0;
    memcpy(ca->clear_color, target->clear_color, sizeof ca->clear_color);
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
    const int compositor_table = rec->pipeline.ps.is_compositor && rec->pipeline.ps.has_textures;
    const uint32_t texture_count = compositor_table ? 0u : rec->pipeline.ps.n_textures;
    if (compositor_table && !rp_encode_compositor_table(rec, placement)) {
        rp_err(err, err_len, "compositor texture/sampler descriptor table is invalid");
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }
    if (texture_count > 2u || rec->fragment_buffer_count > NVMTL_AIR_NVSC_MAX_BUFFERS)
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    for (uint32_t i = 0; i < texture_count; i++) {
        const nvmtl_air_render_texture_t *tex = &rec->textures[i];
        nvmtl_g1_pixel_format format;
        if (!tex->resource_id || tex->resource_id == rec->target_resource_id ||
            placement->sampled_texture_va[i] == placement->target_va || !rp_texture_format(tex, &format) ||
            (i == 0u ? tex->type != NVMTL_G1_TEX_2D :
             (tex->type != NVMTL_G1_TEX_1D_ARRAY || tex->layers < 3u))) {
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
    if (!rec->pipeline.vs.scalable_vs && rec->vertex_buffer_count == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS) {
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
    shaders.custom_vs.user_sgpr_count = rec->pipeline.vs.scalable_vs ? 0u : rec->pipeline.vs.user_sgprs;
    shaders.custom_vs.scratch_bytes_per_wave = rec->pipeline.vs.scratch_bytes_per_wave;
    if (rec->pipeline.vs.num_inputs != 0u && !rec->pipeline.vs.scalable_vs)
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
    shaders.custom_ps.spi_shader_col_format = rec->pipeline.ps.is_compositor ? 4u : rec->pipeline.ps.spi_shader_col_format;
    shaders.custom_ps.cb_shader_mask = rec->pipeline.ps.is_compositor ? 0xFu : rec->pipeline.ps.cb_shader_mask;
    shaders.custom_ps.spi_baryc_cntl = rec->pipeline.ps.spi_baryc_cntl;
    shaders.custom_ps.db_shader_control = rec->pipeline.ps.db_shader_control;
    shaders.custom_ps.n_ps_input_cntl = rec->pipeline.ps.spi_ps_input_cntl_count;
    for (uint32_t k = 0; k < rec->pipeline.ps.spi_ps_input_cntl_count &&
                         k < NVMTL_G1_MAX_PS_INPUT_CNTL; k++)
        shaders.custom_ps.ps_input_cntl[k] = k; /* Packed perspective interpolants use matching export offsets. */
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
    input.clear_ps_ubo_va = placement->clear_ps_ubo_vas[first]
        ? placement->clear_ps_ubo_vas[first] : placement->clear_ps_ubo_va;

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

    uint32_t extra_clears = 0u;
    if ((eres.emitted_clear_quad && rec->pipeline.ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR &&
         !rp_repeat_clears(&ib, rec, placement, first, &extra_clears)) ||
        !rp_apply_draw_state(&ib, rec, placement)) {
        rp_err(err, err_len, "native render package refused captured render state");
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }
    if (rec->indexed && !rp_emit_indexed_draw(&ib, rec, placement->index_va)) {
        rp_err(err, err_len, "native render package refused index buffer placement");
        return NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    }
    rec->pm4_dwords = (uint32_t)ib.ndw;
    rec->pm4_first = rec->pm4_ib[0];
    rec->pm4_last = rec->pm4_ib[rec->pm4_dwords - 1u];
    rec->g1_fallback_mask = 0u;
    rec->g1_ib_dwords = rec->pm4_dwords;
    rec->g1_draws_emitted = eres.draws_emitted + extra_clears;
    rec->g1_emitted_attr_ring = (uint32_t)eres.emitted_attr_ring;
    rec->g1_emitted_clear_quad = (uint32_t)eres.emitted_clear_quad;
    rec->g1_barrier_count = eres.barriers.count;

    return NVMTL_AIR_RENDER_OK;
}

static uint64_t rp_attribute_required(const nvmtl_air_render_attribute_layout_t *layout,
                                      uint32_t vertex_end, uint32_t instance_count,
                                      uint32_t base_instance, uint32_t *align)
{
    uint32_t last = 0u;
    if (layout->step_function == NVMTL_AIR_RENDER_STEP_PER_VERTEX)
        last = vertex_end - 1u;
    else if (layout->step_function == NVMTL_AIR_RENDER_STEP_PER_INSTANCE)
        last = (instance_count - 1u) / layout->step_rate + base_instance;
    return (uint64_t)last * layout->stride + rp_attribute_size(layout->format, align);
}

static int rp_capture_draw(nvmtl_air_render_capture_t *c, uint32_t primitive_type,
    uint32_t vertex_start, uint32_t vertex_count, uint32_t instance_count, uint32_t base_instance,
    const nvmtl_air_render_vertex_buffer_t *index_buffer, uint32_t index_type, int32_t base_vertex,
    uint32_t indexed_vertex_end, char *err, size_t err_len)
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
        rp_err(err, err_len, "draw requires an active color render pass");
        return NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    }
    if (c->draw_count - c->pass_start >= NVMTL_AIR_RENDER_MAX_DRAWS) {
        rp_err(err, err_len, "render capture draw table is full");
        return NVMTL_AIR_RENDER_ERR_CAPTURE_FULL;
    }
    const int args = rp_validate_draw_args(primitive_type, vertex_start, vertex_count,
        instance_count, base_instance, err, err_len);
    if (args != NVMTL_AIR_RENDER_OK) return args;
    const uint32_t vertex_end = index_buffer ? indexed_vertex_end : vertex_start + vertex_count;
    rp_resource_t *target_resources[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    uint32_t primary = 0u;
    while (!(c->target_mask & (1u << primary))) primary++;
    const nvmtl_air_render_target_t *target = &c->targets[primary];
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(c->target_mask & (1u << i))) continue;
        const nvmtl_air_render_target_t *t = &c->targets[i];
        rp_resource_t *r = rp_resource_find(c, t->resource_id);
        if (!rp_resource_live(r) || !r->refs || r->base != t->base || r->length != t->length)
            return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        target_resources[i] = r;
    }

    nvmtl_air_render_draw_record_t rec;
    memset(&rec, 0, sizeof rec);
    rec.primitive_type = primitive_type;
    rec.pass_index = c->pass_count - 1u;
    rec.draw_in_pass = c->draw_count - c->pass_start;
    rec.raster = c->raster;
    rec.vertex_start = vertex_start;
    rec.vertex_count = vertex_count;
    rec.vertex_end = vertex_end;
    if (index_buffer) {
        rec.indexed = 1u;
        rec.index_type = index_type;
        rec.base_vertex = base_vertex;
        rec.index_buffer = *index_buffer;
    }
    rec.instance_count = instance_count;
    rec.base_instance = base_instance;
    rec.target_mask = c->target_mask;
    memcpy(rec.targets, c->targets, sizeof rec.targets);
    rec.target_format = target->format;
    rec.target_width = c->target_width;
    rec.target_height = c->target_height;
    rec.target_pitch = target->pitch;
    rec.load_action = target->load_action;
    rec.store_action = target->store_action;
    memcpy(rec.clear_color, target->clear_color, sizeof rec.clear_color);
    rec.target_resource_id = target->resource_id;
    rec.target_base = target->base;
    rec.target_length = target->length;
    rec.target_required = (uint64_t)target->pitch * c->target_height;
    rec.has_viewport = (uint32_t)c->has_viewport;
    if (c->has_viewport) memcpy(rec.viewport, c->viewport, sizeof rec.viewport);
    rec.has_scissor = (uint32_t)c->has_scissor;
    if (c->has_scissor) memcpy(rec.scissor, c->scissor, sizeof rec.scissor);
    memcpy(rec.blend_color, c->blend_color, sizeof rec.blend_color);
    rec.pipeline = p->info;

    rec.vertex_buffer_count = p->info.vs.n_buffers;
    rp_resource_t *vertex_resources[NVMTL_AIR_RENDER_MAX_VS_BUFFERS];
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++) {
        const uint32_t bidx = p->info.vs.buffer_binding[i];
        const uint32_t align = p->info.vs.buffer_type_align[i];
        const uint32_t elements = ((!p->info.vs.scalable_vs && i == 2u) || p->info.vs.num_inputs != 0u) ? 1u : vertex_end;
        const uint64_t required = (uint64_t)p->info.vs.buffer_type_size[i] * elements;
        if (bidx >= NVMTL_AIR_RENDER_MAX_BINDINGS || !c->vbinds[bidx].bound) {
            rp_err(err, err_len, "required vertex buffer (Metal binding %u) is unbound", bidx);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        const rp_binding_t *vb = &c->vbinds[bidx];
        rp_resource_t *vr = rp_resource_find(c, vb->resource_id);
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

    const uint32_t required_attributes = (1u << p->info.vs.num_inputs) - 1u;
    if ((c->attribute_mask & required_attributes) != required_attributes) {
        rp_err(err, err_len, "required vertex attribute is unbound");
        return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
    }
    rp_resource_t *attribute_resources[NVMTL_AIR_RENDER_MAX_ATTRIBUTES] = {0};
    rec.vertex_attribute_mask = c->attribute_mask;
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++) {
        if (!(c->attribute_mask & (1u << i))) continue;
        const nvmtl_air_render_attribute_layout_t *layout = &c->layouts[i];
        const int legacy = (c->legacy_attribute_mask & (1u << i)) != 0u;
        const rp_binding_t *binding = legacy ? &c->attribute_binds[i] : &c->vbinds[layout->slot];
        if (!binding->bound) {
            rp_err(err, err_len, "required vertex attribute %u buffer is unbound", i);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
        rp_resource_t *resource = rp_resource_find(c, binding->resource_id);
        if (!rp_resource_live(resource) || binding->base != resource->base || binding->length != resource->length) {
            rp_err(err, err_len, "vertex attribute %u backing resource is not live", i);
            return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
        }
        uint32_t align;
        const uint64_t required = rp_attribute_required(layout, vertex_end, instance_count, base_instance, &align);
        if (binding->offset > UINT32_MAX - layout->offset) return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        const uint64_t offset = binding->offset + layout->offset;
        if (!rp_attribute_span_valid(binding->base, offset, binding->length, required, align)) {
            rp_err(err, err_len, "vertex attribute %u fetch exceeds the bound address range or alignment", i);
            return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        }
        attribute_resources[i] = resource;
        rec.vertex_layouts[i] = *layout;
        rec.vertex_attributes[i] = (nvmtl_air_render_vertex_buffer_t){
            i, binding->resource_id, binding->base, offset, binding->length, required
        };
        rec.vertex_input_table[i] = (nullarc_air_nir_vertex_input_desc){
            binding->base, layout->step_function == NVMTL_AIR_RENDER_STEP_CONSTANT ? 0u : layout->stride,
            (uint32_t)offset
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
        rp_resource_t *r = rp_resource_find(c, b->resource_id);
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

    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++) {
        if ((p->info.ps.texture_mask & (1u << i)) && !c->textures[i].resource_id) {
            rp_err(err, err_len, "required fragment texture T%u is unbound", i);
            return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
        }
    }
    rp_resource_t *sampled[2][NVMTL_AIR_RENDER_MAX_TEXTURES] = {{0}};
    for (uint32_t stage = 0; stage < 2u; stage++) {
        const nvmtl_air_render_texture_t *textures = stage ? c->textures : c->vertex_textures;
        nvmtl_air_render_texture_t *recorded = stage ? rec.textures : rec.vertex_textures;
        for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++) {
            const nvmtl_air_render_texture_t *tex = &textures[i];
            if (!tex->resource_id) continue;
            sampled[stage][i] = rp_resource_find(c, tex->resource_id);
            if (!rp_resource_live(sampled[stage][i]) || sampled[stage][i]->base != tex->base ||
                sampled[stage][i]->length != tex->length) return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
            recorded[i] = *tex;
        }
    }
    rec.fragment_sampler_mask = c->fragment_samplers.bound;
    rec.vertex_sampler_mask = c->vertex_samplers.bound;
    memcpy(rec.fragment_samplers, c->fragment_samplers.desc, sizeof rec.fragment_samplers);
    memcpy(rec.vertex_samplers, c->vertex_samplers.desc, sizeof rec.vertex_samplers);
    if ((p->info.ps.sampler_mask & c->fragment_samplers.bound) != p->info.ps.sampler_mask &&
        p->info.ps.is_compositor) {
        rp_err(err, err_len, "required fragment sampler is unbound");
        return NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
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
        .index_va = RP_CAPTURE_INDEX_VA,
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
    for (uint32_t i = 2u; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++)
        placement.sampled_texture_va[i] = 0x50000000ull + (uint64_t)i * 0x100000000ull;
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++)
        placement.vertex_va[i] = rec.vertex_buffers[i].base + rec.vertex_buffers[i].offset;
    for (uint32_t i = 0; i < rec.fragment_buffer_count; i++)
        placement.fragment_va[i] = rec.fragment_base[i] + rec.fragment_offset[i];
    uint32_t scratch = p->info.vs.scratch_bytes_per_wave;
    if (scratch < p->info.ps.scratch_bytes_per_wave) scratch = p->info.ps.scratch_bytes_per_wave;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(rec.target_mask & (1u << i))) continue;
        placement.target_vas[i] = p->info.ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR
            ? 0x10010000000ull + (uint64_t)i * 0x100000000ull : placement.target_va;
        if (rec.targets[i].load_action == NVMTL_AIR_RENDER_LOAD_CLEAR) {
            if (scratch < 2304u) scratch = 2304u;
            placement.clear_ps_ubo_vas[i] = 0x10070000ull + 16u * i;
        }
    }
    if (scratch) {
        placement.scratch_va = NVMTL_AIR_RENDER_CAPTURE_SCRATCH_VA;
        placement.scratch_bytes = scratch > NVMTL_AIR_RENDER_CAPTURE_SCRATCH_BYTES
            ? scratch : NVMTL_AIR_RENDER_CAPTURE_SCRATCH_BYTES;
    }
    if (rec.pipeline.vs.num_inputs) rec.vertex_input_table_va = placement.table_va;
    if (nvmtl_air_render_draw_has_native_layout(&rec)) {
        const int encoded = nvmtl_air_render_encode_draw(&rec, &placement, err, err_len);
        if (encoded != NVMTL_AIR_RENDER_OK) return encoded;
    }

    if (c->draw_count == c->draw_capacity) {
        const uint32_t next = c->draw_capacity ? c->draw_capacity * 2u : 4u;
        void *items = realloc(c->records, next * sizeof *c->records);
        if (!items) return NVMTL_AIR_RENDER_ERR_NOMEM;
        c->records = items;
        c->draw_capacity = next;
    }

    /* Pin the draw resources and pipeline for the command lifetime. */
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++)
        if (target_resources[i]) target_resources[i]->refs++;
    if (index_buffer) rp_resource_find(c, index_buffer->resource_id)->refs++;
    for (uint32_t stage = 0; stage < 2u; stage++)
        for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++)
            if (sampled[stage][i]) sampled[stage][i]->refs++;
    for (uint32_t i = 0; i < rec.vertex_buffer_count; i++)
        vertex_resources[i]->refs++;
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++)
        if (attribute_resources[i]) attribute_resources[i]->refs++;
    for (uint32_t i = 0; i < rec.fragment_buffer_count; i++)
        fragment_resources[i]->refs++;
    rp_pipeline_retain(p);
    const uint32_t at = c->draw_count;
    c->records[at].draw = rec;
    c->records[at].pipeline = p;
    c->draw_count++;
    return NVMTL_AIR_RENDER_OK;
}

int nvmtl_air_render_capture_draw(nvmtl_air_render_capture_t *c,
                                  uint32_t primitive_type, uint32_t vertex_start,
                                  uint32_t vertex_count, uint32_t instance_count,
                                  uint32_t base_instance, char *err, size_t err_len)
{
    if (base_instance) {
        rp_err(err, err_len, "non-indexed strict draw requires a zero base instance");
        return NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE;
    }
    return rp_capture_draw(c, primitive_type, vertex_start, vertex_count, instance_count,
                           base_instance, NULL, 0u, 0, 0u, err, err_len);
}

int nvmtl_air_render_capture_draw_indexed(nvmtl_air_render_capture_t *c, uint32_t primitive_type,
    uint32_t index_count, uint32_t index_type, uint64_t index_resource_id, uint64_t offset,
    const void *index_bytes, size_t byte_count, uint32_t instance_count, int32_t base_vertex,
    uint32_t base_instance, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !index_resource_id || !index_bytes || index_type > 1u) return NVMTL_AIR_RENDER_ERR_ARG;
    if (!c->pass_begin || c->ended) return NVMTL_AIR_RENDER_ERR_ORDER;
    const rp_resource_t *resource = rp_resource_find(c, index_resource_id);
    if (!rp_resource_live(resource)) return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
    const uint32_t elem = 2u << index_type;
    const uint64_t bytes = (uint64_t)index_count * elem;
    if (offset & (elem - 1u)) return NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
    if (bytes > NVMTL_AIR_RENDER_MAX_INDEX_BYTES || byte_count != bytes ||
        offset > resource->length || bytes > resource->length - offset)
        return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
    const int args = rp_validate_draw_args(primitive_type, 0u, index_count, instance_count, base_instance, err, err_len);
    if (args != NVMTL_AIR_RENDER_OK) return args;
    uint32_t vertex_end = 0u;
    const uint8_t *data = index_bytes;
    for (uint32_t i = 0; i < index_count; i++, data += elem) {
        const uint32_t index = elem == 4u ? rp_get32(data) : (uint32_t)data[0] | ((uint32_t)data[1] << 8u);
        const int64_t vertex = (int64_t)index + base_vertex;
        if (vertex < 0 || vertex >= UINT32_MAX) return NVMTL_AIR_RENDER_ERR_DRAW_RANGE;
        if (vertex_end <= (uint32_t)vertex) vertex_end = (uint32_t)vertex + 1u;
    }
    const nvmtl_air_render_vertex_buffer_t range = {
        .resource_id = index_resource_id, .base = resource->base, .offset = offset,
        .length = resource->length, .required = bytes,
    };
    return rp_capture_draw(c, primitive_type, 0u, index_count, instance_count, base_instance,
                           &range, index_type, base_vertex, vertex_end, err, err_len);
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

static int rp_validate_record_ib(const nvmtl_air_render_draw_record_t *r, nvmtl_g1_exec_validate_info *info)
{
    if (!r->indexed)
        return nvmtl_g1_exec_validate_ib(r->pm4_ib, r->pm4_dwords, 1, 0, info) == NVMTL_G1_EXEC_OK;
    /* Check the complete DMA sequence before restoring the auto draw for the
     * common G1 pass validator. The DMA VA is always the synthetic offline VA. */
    uint32_t packets[RP_INDEX_PACKET_DWORDS];
    if (!rp_index_packets(r, RP_CAPTURE_INDEX_VA, packets)) return 0;
    const uint32_t *ib = r->pm4_ib;
    for (size_t pos = 0; pos < r->pm4_dwords;) {
        const unsigned op = (ib[pos] >> 8) & 0xffu;
        const unsigned count = (ib[pos] >> 16) & 0x3fffu;
        if (r->pm4_dwords - pos >= RP_INDEX_PACKET_DWORDS && !memcmp(ib + pos, packets, sizeof packets)) {
            uint32_t normalized[NVMTL_AIR_RENDER_MAX_PM4_DWORDS];
            memcpy(normalized, ib, pos * sizeof *ib);
            normalized[pos] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 2u);
            normalized[pos + 1u] = r->vertex_count;
            normalized[pos + 2u] = NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX;
            memcpy(normalized + pos + 3u, ib + pos + RP_INDEX_PACKET_DWORDS,
                   (r->pm4_dwords - pos - RP_INDEX_PACKET_DWORDS) * sizeof *ib);
            return nvmtl_g1_exec_validate_ib(normalized, r->pm4_dwords - RP_INDEX_PACKET_DWORDS + 3u,
                                             1, 0, info) == NVMTL_G1_EXEC_OK;
        }
        pos += (op == NVMTL_GFX11_PKT3_NOP && count == 0x3fffu) ? 1u : count + 2u;
    }
    return 0;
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
        const nvmtl_air_render_draw_record_t *r = &c->records[d].draw;
        const int args = rp_validate_draw_args(r->primitive_type, r->vertex_start,
            r->vertex_count, r->instance_count, r->base_instance, err, err_len);
        if (args != NVMTL_AIR_RENDER_OK) return args;
        const uint32_t vertex_end = r->vertex_end;
        if (!vertex_end || !rp_raster_valid(&r->raster) ||
            r->pass_index >= c->pass_count || r->draw_in_pass >= NVMTL_AIR_RENDER_MAX_DRAWS ||
            (!r->indexed && vertex_end != r->vertex_start + r->vertex_count))
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        if (r->indexed) {
            const nvmtl_air_render_vertex_buffer_t *idx = &r->index_buffer;
            const rp_resource_t *resource = rp_resource_find(c, idx->resource_id);
            if (!rp_resource_live(resource) || !resource->refs || idx->base != resource->base ||
                idx->length != resource->length) return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
            if (r->index_type > 1u || idx->required != (uint64_t)r->vertex_count * (2u << r->index_type) ||
                idx->required > NVMTL_AIR_RENDER_MAX_INDEX_BYTES || (idx->offset & ((2u << r->index_type) - 1u)) ||
                idx->offset > idx->length || idx->required > idx->length - idx->offset)
                return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
        }
        const rp_pipeline_t *p = c->records[d].pipeline;
        if (!p || p->magic != RENDER_PIPELINE_MAGIC || p->refs == 0u) {
            rp_err(err, err_len, "draw %u pipeline lifetime is not live", d);
            return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
        }
        if (!rp_pipeline_identity_equal(&r->pipeline, &p->info)) {
            rp_err(err, err_len, "draw %u pipeline identity changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        const int targets_rc = rp_targets_match(&p->info, r->target_mask, r->targets, err, err_len);
        if (targets_rc) return targets_rc;
        for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
            if (!(r->target_mask & (1u << i))) continue;
            const nvmtl_air_render_target_t *t = &r->targets[i];
            const rp_resource_t *tr = rp_resource_find(c, t->resource_id);
            if (!rp_resource_live(tr) || !tr->refs || tr->base != t->base || tr->length != t->length) {
                rp_err(err, err_len, "draw %u color attachment %u resource lifetime expired", d, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
            }
            if (t->length < (uint64_t)t->pitch * r->target_height) {
                rp_err(err, err_len, "draw %u color attachment %u exceeds its backing", d, i);
                return NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS;
            }
        }
        if (r->vertex_buffer_count != p->info.vs.n_buffers) {
            rp_err(err, err_len, "draw %u vertex buffer count changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < r->vertex_buffer_count; i++) {
            const nvmtl_air_render_vertex_buffer_t *buf = &r->vertex_buffers[i];
            const rp_resource_t *vr =
                rp_resource_find(c, buf->resource_id);
            if (!rp_resource_live(vr) || vr->refs == 0u ||
                vr->base != buf->base || vr->length != buf->length) {
                rp_err(err, err_len, "draw %u vertex buffer %u resource lifetime expired", d, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
            }
            const uint32_t align = p->info.vs.buffer_type_align[i];
            const uint32_t elements = ((!p->info.vs.scalable_vs && i == 2u) || p->info.vs.num_inputs != 0u) ? 1u : vertex_end;
            if (buf->binding != p->info.vs.buffer_binding[i] ||
                ((buf->base | buf->offset) & (align - 1u)) != 0u ||
                buf->required != (uint64_t)p->info.vs.buffer_type_size[i] * elements ||
                buf->offset > buf->length || buf->required > buf->length - buf->offset) {
                rp_err(err, err_len, "draw %u vertex buffer %u range or binding is invalid", d, i);
                return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            }
        }
        if (p->info.vs.num_inputs && r->vertex_input_table_va != rp_vertex_input_table_va(d)) {
            rp_err(err, err_len, "draw %u vertex input table address changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_ATTRIBUTES; i++) {
            if (!(r->vertex_attribute_mask & (1u << i))) continue;
            const nvmtl_air_render_attribute_layout_t *layout = &r->vertex_layouts[i];
            const nvmtl_air_render_vertex_buffer_t *buf = &r->vertex_attributes[i];
            const nullarc_air_nir_vertex_input_desc *desc = &r->vertex_input_table[i];
            const rp_resource_t *resource = rp_resource_find(c, buf->resource_id);
            if (!rp_resource_live(resource) || !resource->refs ||
                resource->base != buf->base || resource->length != buf->length) {
                rp_err(err, err_len, "draw %u vertex attribute %u resource lifetime expired", d, i);
                return NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
            }
            if (!nvmtl_air_render_attribute_layout_valid(layout)) return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
            uint32_t align;
            const uint64_t required = rp_attribute_required(layout, vertex_end, r->instance_count, r->base_instance, &align);
            const uint32_t stride = layout->step_function == NVMTL_AIR_RENDER_STEP_CONSTANT ? 0u : layout->stride;
            if (buf->binding != i || desc->buffer_va != buf->base || desc->offset != buf->offset ||
                desc->stride != stride || buf->required != required ||
                !rp_attribute_span_valid(buf->base, buf->offset, buf->length, required, align)) {
                rp_err(err, err_len, "draw %u vertex attribute %u descriptor or bounds are invalid", d, i);
                return NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            }
        }
        if (r->fragment_buffer_count != p->info.ps.n_buffers) {
            rp_err(err, err_len, "draw %u fragment buffer count changed", d);
            return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < r->fragment_buffer_count; i++) {
            const rp_resource_t *fr =
                rp_resource_find(c, r->fragment_resource_id[i]);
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
        for (uint32_t stage = 0; stage < 2u; stage++) {
            const nvmtl_air_render_texture_t *textures = stage ? r->textures : r->vertex_textures;
            for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++) {
                const nvmtl_air_render_texture_t *tex = &textures[i];
                if (!tex->resource_id) continue;
                const rp_resource_t *texture = rp_resource_find(c, tex->resource_id);
                if (!rp_resource_live(texture) || !texture->refs ||
                    texture->base != tex->base || texture->length != tex->length ||
                    (uint64_t)tex->pitch * tex->height * tex->layers > texture->length) {
                    rp_err(err, err_len, "draw %u texture T%u lifetime or bounds are invalid", d, i);
                    return NVMTL_AIR_RENDER_ERR_BIND_LIFETIME;
                }
            }
        }
        if (!nvmtl_air_render_draw_has_native_layout(r)) {
            if (r->pm4_dwords) return NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
            continue;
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
        if (!rp_validate_record_ib(r, &vinfo)) {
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

uint32_t nvmtl_air_render_capture_pass_count(const nvmtl_air_render_capture_t *c)
{
    return c ? c->pass_count : 0u;
}

int nvmtl_air_render_capture_draw_record(const nvmtl_air_render_capture_t *c,
                                         uint32_t index,
                                         nvmtl_air_render_draw_record_t *out)
{
    if (!c || !out || index >= c->draw_count)
        return NVMTL_AIR_RENDER_ERR_ARG;
    *out = c->records[index].draw;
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
