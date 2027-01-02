/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_render_capture.h - Item 325/326: strict native NVSC VS/PS render
 * pipeline validation and offline pre-submission draw capture.
 *
 * Pure C11 over the NVSC v2 graphics container emitted by the strict compile
 * adapter, the shared GFX11 graphics binding layout contract and the existing
 * pure-C G1 render pass classifier/PM4 encoder/IB validator. The guarded subset
 * is one single-sample linear 2D color attachment per pass, triangle draws,
 * and guarded Wave32 vertex and fragment shaders.
 * The direct vertex layout can bind two arrays and a matrix. It validates ABI, ISA, stage
 * interfaces, bindings, resource lifetime, bounds and ordering and records the
 * emitted PM4 package offline only. It never submits GPU work, never calls
 * Vulkan/RADV/dlopen/LLVM, and every GPU placement address it hands to the PM4
 * layout gate is a capture-only placeholder. Strict commit refuses submission
 * and reports an error instead of claiming success. No GPU pixel result is
 * claimed; any triangle homogeneous/winding/coverage verification lives in an
 * independent CPU reference over decoded VS semantics. The legacy constant
 * VS output is degenerate (pipeline preparation only), while the guarded
 * vertex-buffer VS can express a non-zero-area triangle.
 */
#ifndef NVMTL_AIR_RENDER_CAPTURE_H
#define NVMTL_AIR_RENDER_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_nir_abi.h"
#include "nvmtl_native_render_g1_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_RENDER_MAX_BINDINGS    32u
#define NVMTL_AIR_RENDER_MAX_PASSES      16u
#define NVMTL_AIR_RENDER_MAX_DRAWS       128u /* per pass */
#define NVMTL_AIR_RENDER_MAX_TEXTURES    16u /* per stage */
#define NVMTL_AIR_RENDER_MAX_SAMPLERS   16u
#define NVMTL_AIR_RENDER_MAX_PM4_DWORDS  4096u
#define NVMTL_AIR_RENDER_MAX_INDEX_BYTES (16u * 1024u * 1024u)
#define NVMTL_AIR_RENDER_MAX_ENTRY       NVMTL_AIR_NVSC_MAX_ENTRY
#define NVMTL_AIR_RENDER_MAX_TEXT_BYTES  131071u /* Track G20-D2: matches gateway max text */
#define NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS 3u
#define NVMTL_AIR_RENDER_MAX_TARGETS NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS
#define NVMTL_AIR_RENDER_MAX_VS_BUFFERS NVMTL_AIR_NVSC_MAX_BUFFERS
#define NVMTL_AIR_RENDER_DIRECT_VS_MAX_SCRATCH 4096u
#define NVMTL_AIR_RENDER_ATTRIBUTE_VS_MAX_SCRATCH 4096u
#define NVMTL_AIR_RENDER_ATTRIBUTE_COUNT 2u /* legacy shader ABI, also used by the compiler */
#define NVMTL_AIR_RENDER_MAX_ATTRIBUTES 16u
#define NVMTL_AIR_RENDER_MAX_VERTEX_SLOTS 31u /* at most 16 layouts referenced by 16 attributes */
#define NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_PARAM 2u
#define NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_BINDING 1u
#define NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_SIZE 64u
#define NVMTL_AIR_RENDER_ATTRIBUTE_MATRIX_ALIGN 16u
#define NVMTL_AIR_RENDER_ATTRIBUTE_MAX_STRIDE 2048u
#define NVMTL_AIR_RENDER_MAX_RESOURCES (NVMTL_AIR_RENDER_MAX_PASSES * \
    (NVMTL_AIR_RENDER_MAX_TARGETS + NVMTL_AIR_RENDER_MAX_DRAWS * (1u + NVMTL_AIR_RENDER_MAX_BINDINGS * 2u + \
                                      NVMTL_AIR_RENDER_MAX_TEXTURES * 2u)))

/* Raw Metal vertex formats and vertex step functions. */
enum {
    NVMTL_AIR_RENDER_VERTEX_UCHAR4_NORMALIZED = 9,
    NVMTL_AIR_RENDER_VERTEX_USHORT2_NORMALIZED = 19,
    NVMTL_AIR_RENDER_VERTEX_USHORT4_NORMALIZED = 21,
    NVMTL_AIR_RENDER_VERTEX_HALF2 = 25,
    NVMTL_AIR_RENDER_VERTEX_HALF4 = 27,
    NVMTL_AIR_RENDER_VERTEX_FLOAT = 28,
    NVMTL_AIR_RENDER_VERTEX_FLOAT2 = 29,
    NVMTL_AIR_RENDER_VERTEX_FLOAT3 = 30,
    NVMTL_AIR_RENDER_VERTEX_FLOAT4 = 31,
    NVMTL_AIR_RENDER_VERTEX_INT = 32,
    NVMTL_AIR_RENDER_VERTEX_UINT = 36,
    NVMTL_AIR_RENDER_STEP_CONSTANT = 0,
    NVMTL_AIR_RENDER_STEP_PER_VERTEX = 1,
    NVMTL_AIR_RENDER_STEP_PER_INSTANCE = 2,
};

typedef struct {
    uint32_t slot, offset, stride, format, step_function, step_rate;
} nvmtl_air_render_attribute_layout_t;

typedef struct {
    uint32_t cull_mode, winding, fill_mode;
} nvmtl_air_render_raster_state_t;

/* The final direct VS buffer is a fixed-size matrix. */
static inline uint32_t nvmtl_air_render_direct_vs_buffer_size(uint32_t slot)
{
    return slot == 2u ? 64u : 8u;
}

static inline uint32_t nvmtl_air_render_direct_vs_buffer_align(uint32_t slot)
{
    return slot == 2u ? 16u : 4u;
}

/* Capture-only, 256-byte-aligned placeholder placement addresses used to
 * exercise the real G1 classifier/PM4 encoder/IB packet-walk gate offline.
 * They are never submitted to any device. */
#define NVMTL_AIR_RENDER_CAPTURE_ISA_VA_VS  0x10000000ull
#define NVMTL_AIR_RENDER_CAPTURE_ISA_VA_PS  0x10010000ull
#define NVMTL_AIR_RENDER_CAPTURE_TARGET_VA  0x10020000ull
#define NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA     0xFFFF800000010000ull
#define NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES  0x00010000u
#define NVMTL_AIR_RENDER_CAPTURE_CLEAR_VS_VA      0x10030000ull
#define NVMTL_AIR_RENDER_CAPTURE_CLEAR_PS_VA      0x10031000ull
#define NVMTL_AIR_RENDER_CAPTURE_SCRATCH_VA       0x10040000ull
#define NVMTL_AIR_RENDER_CAPTURE_SCRATCH_BYTES    0x00010000u
#define NVMTL_AIR_RENDER_CAPTURE_VERTEX_INPUT_TABLE_VA 0x10050000ull

/* Stage identifiers match the NVSC stage encoding. */
#define NVMTL_AIR_RENDER_SAMPLE_TABLE_BYTES \
    ((NVMTL_AIR_RENDER_MAX_TEXTURES + NVMTL_AIR_RENDER_MAX_SAMPLERS) * 32u)

#define NVMTL_AIR_RENDER_STAGE_VERTEX    NVMTL_AIR_NVSC_STAGE_VERTEX
#define NVMTL_AIR_RENDER_STAGE_FRAGMENT  NVMTL_AIR_NVSC_STAGE_FRAGMENT

/* Pixel format raw values match MTLPixelFormat. */
#define NVMTL_AIR_RENDER_FMT_BGRA8_UNORM   80u
#define NVMTL_AIR_RENDER_FMT_BGRA8_SRGB    81u
#define NVMTL_AIR_RENDER_FMT_RGBA8_UNORM   70u
#define NVMTL_AIR_RENDER_FMT_RGBA8_SRGB    71u
#define NVMTL_AIR_RENDER_FMT_RGB10A2_UNORM 90u
#define NVMTL_AIR_RENDER_FMT_BGR10A2_UNORM 94u
#define NVMTL_AIR_RENDER_FMT_RGBA16_FLOAT  115u
#define NVMTL_AIR_RENDER_FMT_R32_FLOAT    55u

/* Load/store/primitive values match Metal's raw enums. */
#define NVMTL_AIR_RENDER_LOAD_DONT_CARE    0u
#define NVMTL_AIR_RENDER_LOAD_LOAD         1u
#define NVMTL_AIR_RENDER_LOAD_CLEAR        2u
#define NVMTL_AIR_RENDER_STORE_DONT_CARE   0u
#define NVMTL_AIR_RENDER_STORE_STORE       1u
#define NVMTL_AIR_RENDER_PRIM_TRIANGLE     3u
#define NVMTL_AIR_RENDER_PRIM_TRIANGLE_STRIP 4u

typedef enum {
    NVMTL_AIR_RENDER_OK = 0,
    NVMTL_AIR_RENDER_ERR_ARG = -1,
    NVMTL_AIR_RENDER_ERR_NOMEM = -2,
    NVMTL_AIR_RENDER_ERR_NVSC_MAGIC = -10,
    NVMTL_AIR_RENDER_ERR_NVSC_VERSION = -11,
    NVMTL_AIR_RENDER_ERR_NVSC_STAGE = -12,
    NVMTL_AIR_RENDER_ERR_NVSC_KIND = -13,
    NVMTL_AIR_RENDER_ERR_NVSC_SIZE = -14,
    NVMTL_AIR_RENDER_ERR_NVSC_FIELD = -15,
    NVMTL_AIR_RENDER_ERR_NVSC_ISA = -16,
    NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT = -17,
    NVMTL_AIR_RENDER_ERR_NVSC_SUMMARY = -18,
    NVMTL_AIR_RENDER_ERR_PIPELINE = -20,
    NVMTL_AIR_RENDER_ERR_NO_PIPELINE = -21,
    NVMTL_AIR_RENDER_ERR_PIPELINE_STAGE = -22,
    NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE = -23,
    NVMTL_AIR_RENDER_ERR_RESOURCE = -30,
    NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME = -31,
    NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT = -32,
    NVMTL_AIR_RENDER_ERR_BIND_INDEX = -40,
    NVMTL_AIR_RENDER_ERR_BIND_UNBOUND = -41,
    NVMTL_AIR_RENDER_ERR_BIND_ALIGN = -42,
    NVMTL_AIR_RENDER_ERR_BIND_BOUNDS = -43,
    NVMTL_AIR_RENDER_ERR_BIND_LIFETIME = -44,
    NVMTL_AIR_RENDER_ERR_PASS_INVALID = -50,
    NVMTL_AIR_RENDER_ERR_PASS_STATE = -51,
    NVMTL_AIR_RENDER_ERR_TARGET_FORMAT = -52,
    NVMTL_AIR_RENDER_ERR_TARGET_DIM = -53,
    NVMTL_AIR_RENDER_ERR_TARGET_PITCH = -54,
    NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS = -55,
    NVMTL_AIR_RENDER_ERR_VIEWPORT = -60,
    NVMTL_AIR_RENDER_ERR_SCISSOR = -61,
    NVMTL_AIR_RENDER_ERR_ORDER = -70,
    NVMTL_AIR_RENDER_ERR_ENDED = -71,
    NVMTL_AIR_RENDER_ERR_DRAW_TYPE = -80,
    NVMTL_AIR_RENDER_ERR_DRAW_RANGE = -81,
    NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE = -82,
    NVMTL_AIR_RENDER_ERR_DRAW_PREP = -83,
    NVMTL_AIR_RENDER_ERR_DRAW_LIMIT = -84,
    NVMTL_AIR_RENDER_ERR_CAPTURE_FULL = -90,
    NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY = -91,
    NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID = -92
} nvmtl_air_render_status_t;

typedef struct {
    uint32_t stage;
    uint32_t native_kind;
    char     entry_name[NVMTL_AIR_RENDER_MAX_ENTRY + 1u];
    uint32_t isa_bytes;
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4;
    uint32_t wave_size;
    uint32_t exec_size;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgprs;
    uint32_t arg_abi;
    uint32_t arg_buffer_bytes;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    uint32_t layout_valid;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t has_discard;
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t spi_vs_out_config;
    uint32_t spi_shader_pos_format;
    uint32_t pa_cl_vs_out_cntl;
    uint32_t vs_param_exports;
    uint32_t vs_has_attr_ring;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t spi_ps_in_control;
    uint32_t spi_shader_col_format;
    uint32_t cb_shader_mask;
    uint32_t spi_baryc_cntl;
    uint32_t db_shader_control;
    uint32_t spi_ps_input_cntl_count;
    uint32_t desc_table_sgpr_offset;
    uint32_t sample_mode;
    uint32_t is_gpupass;
    uint32_t is_compositor;
    uint32_t nvsc_version;
    uint32_t scalable_vs;
    uint32_t color_attachment_count;
    uint32_t color_attachment_formats;
    uint32_t color_attachment_write_mask;
    uint32_t compositor_blend_compat_flags;
    uint32_t compositor_write_mask_compat_flags;
    uint32_t texture_mask, sampler_mask;
    uint8_t descriptor_index[NVMTL_AIR_RENDER_MAX_TEXTURES + NVMTL_AIR_RENDER_MAX_SAMPLERS];
    uint8_t descriptor_kind[NVMTL_AIR_RENDER_MAX_TEXTURES + NVMTL_AIR_RENDER_MAX_SAMPLERS];
    uint32_t attr_ring_sgpr_offset;
    uint32_t buffer_binding[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_access[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_type_size[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_type_align[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_flags[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t arg_slot_kind[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_index[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_offset[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_size[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint64_t isa_fnv1a64;
} nvmtl_air_render_stage_info_t;

/* Color registers translated from the validated Metal pipeline descriptor. */
typedef struct {
    uint32_t target_mask;
    uint32_t blend_control;
    uint32_t blend_opt;
} nvmtl_air_render_color_state_t;

typedef struct {
    nvmtl_air_render_stage_info_t vs;
    nvmtl_air_render_stage_info_t ps;
    uint32_t has_vertex_buffer;
    uint32_t vertex_buffer_binding;
    uint32_t vertex_buffer_type_size;
    uint32_t vertex_buffer_type_align;
    uint32_t has_fragment_buffer;
    uint32_t fragment_buffer_binding;
    uint32_t fragment_buffer_type_size;
    uint32_t fragment_buffer_type_align;
    uint32_t color_write_mask; /* GFX11 channel order */
    uint32_t target_mask; /* Active Metal attachment indices */
    uint32_t target_formats[NVMTL_AIR_RENDER_MAX_TARGETS];
    nvmtl_air_render_color_state_t colors[NVMTL_AIR_RENDER_MAX_TARGETS];
    uint32_t blend_control;
    uint32_t blend_opt;
} nvmtl_air_render_pipeline_info_t;

typedef struct {
    uint32_t binding;
    uint64_t resource_id;
    uint64_t base;
    uint64_t offset;
    uint64_t length;
    uint64_t required;
} nvmtl_air_render_vertex_buffer_t;

typedef struct nvmtl_air_render_pipeline nvmtl_air_render_pipeline_t;
typedef struct nvmtl_air_render_capture nvmtl_air_render_capture_t;

typedef struct {
    uint64_t resource_id, base, length;
    uint32_t width, height, pitch, format, layers;
    nvmtl_g1_tex_type type;
} nvmtl_air_render_texture_t;

/* Stage buffer GPU addresses include the binding offset. Attribute buffers
 * are addressed through the separately uploaded vertex table. */
typedef struct {
    uint64_t resource_id, base, length;
    uint32_t pitch, format, load_action, store_action;
    float clear_color[4];
} nvmtl_air_render_target_t;

typedef struct {
    uint64_t target_va, vs_isa_va, ps_isa_va, index_va;
    uint64_t vertex_va[NVMTL_AIR_RENDER_MAX_VS_BUFFERS], fragment_va[NVMTL_AIR_NVSC_MAX_BUFFERS], table_va;
    uint64_t sampled_texture_va[NVMTL_AIR_RENDER_MAX_TEXTURES], sample_table_va;
    uint64_t attr_ring_va, scratch_va;
    uint32_t attr_ring_bytes, scratch_bytes;
    uint64_t clear_vs_isa_va, clear_ps_isa_va, clear_vs_ubo_va, clear_ps_ubo_va;
    uint64_t target_vas[NVMTL_AIR_RENDER_MAX_TARGETS];
    uint64_t clear_ps_ubo_vas[NVMTL_AIR_RENDER_MAX_TARGETS];
} nvmtl_air_render_placement_t;

typedef struct {
    uint32_t primitive_type;
    uint32_t pass_index, draw_in_pass;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    uint32_t indexed, index_type;
    int32_t base_vertex;
    uint32_t vertex_end;
    nvmtl_air_render_vertex_buffer_t index_buffer;
    nvmtl_air_render_raster_state_t raster;
    uint32_t target_format;
    uint32_t target_width;
    uint32_t target_height;
    uint32_t target_pitch;
    uint32_t load_action;
    uint32_t store_action;
    float    clear_color[4];
    uint64_t target_resource_id;
    uint64_t target_base;
    uint64_t target_length;
    uint64_t target_required;
    uint32_t target_mask;
    nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS];
    uint32_t has_viewport;
    float    viewport[6];
    uint32_t has_scissor;
    uint32_t scissor[4];
    float    blend_color[4];
    uint32_t vertex_buffer_count;
    uint32_t vertex_binding;
    uint64_t vertex_resource_id;
    uint64_t vertex_base;
    uint64_t vertex_offset;
    uint64_t vertex_length;
    uint64_t vertex_required;
    nvmtl_air_render_vertex_buffer_t vertex_buffers[NVMTL_AIR_RENDER_MAX_VS_BUFFERS];
    uint32_t vertex_attribute_mask;
    nvmtl_air_render_attribute_layout_t vertex_layouts[NVMTL_AIR_RENDER_MAX_ATTRIBUTES];
    nvmtl_air_render_vertex_buffer_t vertex_attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES];
    uint64_t vertex_input_table_va;
    nullarc_air_nir_vertex_input_desc vertex_input_table[NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_ENTRIES];
    uint32_t fragment_buffer_count;
    uint32_t fragment_binding[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t fragment_resource_id[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t fragment_base[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t fragment_offset[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t fragment_length[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t fragment_required[NVMTL_AIR_NVSC_MAX_BUFFERS];
    nvmtl_air_render_texture_t textures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    nvmtl_air_render_texture_t vertex_textures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    uint32_t fragment_sampler_mask, vertex_sampler_mask;
    nvmtl_g1_sampler_desc fragment_samplers[NVMTL_AIR_RENDER_MAX_SAMPLERS];
    nvmtl_g1_sampler_desc vertex_samplers[NVMTL_AIR_RENDER_MAX_SAMPLERS];
    nvmtl_g1_sampler_desc sampler;
    uint32_t sample_table[NVMTL_AIR_RENDER_SAMPLE_TABLE_BYTES / sizeof(uint32_t)];
    nvmtl_air_render_pipeline_info_t pipeline;
    uint32_t pm4_dwords;
    uint32_t pm4_first;
    uint32_t pm4_last;
    uint32_t g1_fallback_mask;
    uint32_t g1_ib_dwords;
    uint32_t g1_draws_emitted;
    uint32_t g1_emitted_attr_ring;
    uint32_t g1_emitted_clear_quad;
    uint32_t g1_barrier_count;
    uint32_t pm4_ib[NVMTL_AIR_RENDER_MAX_PM4_DWORDS];
} nvmtl_air_render_draw_record_t;

int nvmtl_air_render_pipeline_create(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
                                     const uint8_t *ps_nvsc, size_t ps_nvsc_len,
                                     nvmtl_air_render_pipeline_t **out,
                                     char *err, size_t err_len);
int nvmtl_air_render_pipeline_create_with_color(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
                                                const uint8_t *ps_nvsc, size_t ps_nvsc_len,
                                                const nvmtl_air_render_color_state_t *color,
                                                nvmtl_air_render_pipeline_t **out,
                                                char *err, size_t err_len);
int nvmtl_air_render_pipeline_create_with_targets(const uint8_t *vs_nvsc, size_t vs_nvsc_len,
    const uint8_t *ps_nvsc, size_t ps_nvsc_len, uint32_t mask,
    const uint32_t formats[NVMTL_AIR_RENDER_MAX_TARGETS],
    const nvmtl_air_render_color_state_t colors[NVMTL_AIR_RENDER_MAX_TARGETS],
    nvmtl_air_render_pipeline_t **out, char *err, size_t err_len);
void nvmtl_air_render_pipeline_destroy(nvmtl_air_render_pipeline_t *p);
int nvmtl_air_render_pipeline_info(const nvmtl_air_render_pipeline_t *p,
                                   nvmtl_air_render_pipeline_info_t *out);
const uint8_t *nvmtl_air_render_pipeline_isa(const nvmtl_air_render_pipeline_t *p,
                                             uint32_t stage, size_t *length);
int nvmtl_air_render_draw_has_native_layout(const nvmtl_air_render_draw_record_t *rec);
int nvmtl_air_render_encode_draw(nvmtl_air_render_draw_record_t *rec,
                                  const nvmtl_air_render_placement_t *placement,
                                  char *err, size_t err_len);

int nvmtl_air_render_capture_create(nvmtl_air_render_capture_t **out,
                                    char *err, size_t err_len);
void nvmtl_air_render_capture_destroy(nvmtl_air_render_capture_t *c);

/* Resource lifetime registry: base is a caller-supplied nonzero capture token
 * (host pointer or synthetic test value), never a submitted GPU VA. */
int nvmtl_air_render_capture_resource_add(nvmtl_air_render_capture_t *c,
                                          uint64_t id, uint64_t base, uint64_t length);
int nvmtl_air_render_capture_resource_release(nvmtl_air_render_capture_t *c,
                                              uint64_t id);
int nvmtl_air_render_capture_resource_refs(const nvmtl_air_render_capture_t *c,
                                           uint64_t id, uint32_t *out_refs);

int nvmtl_air_render_capture_begin_pass(nvmtl_air_render_capture_t *c,
                                        uint64_t target_resource_id,
                                        uint32_t width, uint32_t height, uint32_t pitch,
                                        uint32_t format, uint32_t load_action,
                                        uint32_t store_action, const float clear_color[4],
                                        char *err, size_t err_len);
int nvmtl_air_render_capture_begin_pass_targets(nvmtl_air_render_capture_t *c,
    uint32_t mask, const nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS],
    uint32_t width, uint32_t height, char *err, size_t err_len);
int nvmtl_air_render_capture_set_pipeline(nvmtl_air_render_capture_t *c,
                                          nvmtl_air_render_pipeline_t *p,
                                          char *err, size_t err_len);
int nvmtl_air_render_capture_bind_buffer(nvmtl_air_render_capture_t *c,
                                         uint32_t stage, uint32_t index,
                                         uint64_t resource_id, uint64_t offset,
                                         uint64_t length, char *err, size_t err_len);
int nvmtl_air_render_capture_unbind_buffer(nvmtl_air_render_capture_t *c,
                                           uint32_t stage, uint32_t index,
                                           char *err, size_t err_len);
/* Bind attribute location 0 (float4) or 1 (float2) independently of Metal buffer slots.
 * The draw uses per-vertex stepping and captures the table and backing resources. */
int nvmtl_air_render_capture_bind_vertex_attribute(nvmtl_air_render_capture_t *c,
                                                   uint32_t location, uint64_t resource_id,
                                                   uint32_t offset, uint32_t stride,
                                                   char *err, size_t err_len);
int nvmtl_air_render_attribute_layout_valid(const nvmtl_air_render_attribute_layout_t *layout);
int nvmtl_air_render_capture_set_vertex_layouts(nvmtl_air_render_capture_t *c, uint32_t mask,
    const nvmtl_air_render_attribute_layout_t layouts[NVMTL_AIR_RENDER_MAX_ATTRIBUTES]);
uint32_t nvmtl_air_render_target_bpp(uint64_t format);
/* T0 is the 2D source; T1 is the optional 1D-array LUT. Zero ID unbinds a texture. */
int nvmtl_air_render_capture_bind_texture(nvmtl_air_render_capture_t *c,
                                        uint32_t index, uint64_t id, uint32_t width,
                                        uint32_t height, uint32_t pitch, uint32_t format,
                                        nvmtl_g1_tex_type type, uint32_t layers);
int nvmtl_air_render_capture_bind_stage_texture(nvmtl_air_render_capture_t *c, uint32_t stage,
    uint32_t index, uint64_t id, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t format, nvmtl_g1_tex_type type, uint32_t layers);
/* Copy a range of immutable sampler descriptors into one stage. NULL entries unbind slots. */
int nvmtl_air_render_capture_bind_samplers(nvmtl_air_render_capture_t *c, uint32_t stage,
                                          uint32_t first, uint32_t count,
                                          const nvmtl_g1_sampler_desc *const samplers[]);
int nvmtl_air_render_capture_set_viewport(nvmtl_air_render_capture_t *c,
                                          const float vp[6], char *err, size_t err_len);
int nvmtl_air_render_capture_set_scissor(nvmtl_air_render_capture_t *c,
                                         const uint32_t sc[4], char *err, size_t err_len);
int nvmtl_air_render_capture_set_blend_color(nvmtl_air_render_capture_t *c,
                                            const float rgba[4]);
int nvmtl_air_render_capture_set_raster(nvmtl_air_render_capture_t *c,
    const nvmtl_air_render_raster_state_t *state);
int nvmtl_air_render_capture_draw(nvmtl_air_render_capture_t *c,
                                  uint32_t primitive_type, uint32_t vertex_start,
                                  uint32_t vertex_count, uint32_t instance_count,
                                  uint32_t base_instance, char *err, size_t err_len);
/* index_bytes addresses a CPU-readable snapshot of the selected index range. */
int nvmtl_air_render_capture_draw_indexed(nvmtl_air_render_capture_t *c, uint32_t primitive_type,
    uint32_t index_count, uint32_t index_type, uint64_t index_resource_id, uint64_t offset,
    const void *index_bytes, size_t byte_count, uint32_t instance_count, int32_t base_vertex,
    uint32_t base_instance, char *err, size_t err_len);
int nvmtl_air_render_capture_end(nvmtl_air_render_capture_t *c,
                                 char *err, size_t err_len);
int nvmtl_air_render_capture_validate(const nvmtl_air_render_capture_t *c,
                                      char *err, size_t err_len);
uint32_t nvmtl_air_render_capture_draw_count(const nvmtl_air_render_capture_t *c);
uint32_t nvmtl_air_render_capture_pass_count(const nvmtl_air_render_capture_t *c);
int nvmtl_air_render_capture_draw_record(const nvmtl_air_render_capture_t *c,
                                         uint32_t index,
                                         nvmtl_air_render_draw_record_t *out);
const char *nvmtl_air_render_status_str(int status);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_RENDER_CAPTURE_H */
