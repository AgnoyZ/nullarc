/*
 * air_nir_internal.h - the private seam between the AIR text front end and the NIR -> ACO compiler.
 *
 * Not installed and not part of the ABI: air_nir_abi.h is the boundary the backend sees. This header exists so the
 * front end (air_nir_frontend.c) can hand a built module to the lowering chain (air_nir_compiler.c) without either
 * file including the other's private types. It is the only header in this directory that names Mesa types.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef AIR_NIR_INTERNAL_H
#define AIR_NIR_INTERNAL_H

#include <stddef.h>
#include <stdbool.h>

#include "nir.h"
#include "ac_shader_args.h"

#include "air_nir_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AIR_NIR_MAX_ARGS 64
/* USER_DATA is 16 words on this hardware (src/nmplugin/nvmtl_pm4_compute.h). A buffer argument is a 64-bit
 * address, so eight of them fill it exactly; the scalar count is bounded by what is left after the buffers the
 * module actually declares, checked at registration. */
#define AIR_NIR_MAX_USER_DATA 16
#define AIR_NIR_MAX_BUFFERS 8
#define AIR_NIR_MAX_SCALARS 8
/* Phase 4B overflow argument-table ABI. A module whose direct USER_DATA layout would exceed the 16-word packet
 * (or the 8-buffer / 8-scalar direct bounds) places every buffer BDA and scalar in an 8-byte-aligned table BO and
 * passes its 64-bit GPUVA in USER_DATA[0:1]. These are the bounds of that mode. */
#define AIR_NIR_MAX_ARG_BUFFERS 31
#define AIR_NIR_MAX_ARG_SCALARS 32
#define AIR_NIR_ARG_BUFFER_MAX_BYTES 1024
#define AIR_NIR_ARG_BUFFER_ALIGN 8

/* How one !air.kernel argument reaches the shader. The values are the AIR metadata's own vocabulary, so a
 * diagnostic can name what it saw. */
typedef enum {
   AIR_ARG_BUFFER = 0,        /* air.buffer, address_space 1 or 2: a 64-bit buffer device address */
   AIR_ARG_SCALAR,            /* a by-value scalar with no AIR key: one USER_DATA word */
   AIR_ARG_THREADGROUP,       /* air.buffer, address_space 3: a 32-bit LDS base */
   AIR_ARG_THREAD_POS,        /* air.thread_position_in_threadgroup */
   AIR_ARG_THREADS_PER_TG,    /* air.threads_per_threadgroup */
   AIR_ARG_TG_POS,            /* air.threadgroup_position_in_grid */
   AIR_ARG_THREAD_POS_GRID,   /* air.thread_position_in_grid */
   AIR_ARG_THREAD_IDX_IN_TG,  /* air.thread_index_in_threadgroup */
   AIR_ARG_THREAD_IDX_IN_SG,  /* air.thread_index_in_simdgroup */
   AIR_ARG_SG_IDX_IN_TG,      /* air.simdgroup_index_in_threadgroup */
   AIR_ARG_THREADS_PER_SG,    /* air.threads_per_simdgroup */
   AIR_ARG_SGS_PER_TG,        /* air.simdgroups_per_threadgroup */
   AIR_ARG_NUM_TGS_IN_GRID,   /* air.threadgroups_per_grid */
   AIR_ARG_THREADS_PER_GRID,  /* air.threads_per_grid */
   AIR_ARG_TEXTURE_2D,        /* air.texture (2D sampled or storage image; Phase 7 opt-in) */
   AIR_ARG_SAMPLER,           /* air.sampler (Phase 7 opt-in) */
   AIR_ARG_TEXTURE_ARRAY_REF, /* air.texture array_ref<texture2d[_array]<...>> (Phase 13 offline coverage; a
                               * 64-bit buffer address holding texture handle pointers; runtime fail-closed) */
   AIR_ARG_VERTEX_ID,         /* air.vertex_id (Phase 9 graphics VS) */
   AIR_ARG_INSTANCE_ID,       /* air.instance_id (Phase 9 graphics VS) */
   AIR_ARG_FRAG_POSITION,     /* air.position input in !air.fragment -> frag_coord */
   AIR_ARG_FRAG_INPUT,        /* air.fragment_input varying -> VARYING_SLOT_VARi */
   AIR_ARG_FRONT_FACING,      /* air.front_facing -> load_front_face */
   AIR_ARG_SAMPLE_MASK_IN,    /* air.sample_mask_in -> load_sample_mask_in */
   AIR_ARG_VERTEX_INPUT,      /* air.vertex_input (Phase 12): VS stage_in via a 16-byte descriptor table */
   AIR_ARG_UNSUPPORTED,       /* a recognised AIR argument kind this front end does not implement */
   AIR_ARG_TEXTURE_UNUSED,    /* Phase 14: texture/sampler descriptor marked !"air.arg_unused" (no binding slot) */
   AIR_ARG_FRAG_COLOR_IN,     /* Phase 14: !air.fragment air.render_target input (framebuffer fetch; offline zero) */
   AIR_ARG_PATCH_ID,          /* Phase 17: post-tessellation VS air.patch_id (1 USER_DATA word) */
   AIR_ARG_POSITION_IN_PATCH, /* Phase 17: post-tessellation VS air.position_in_patch (2 USER_DATA words, float2) */
   AIR_ARG_POINT_COORD,       /* Phase 18: fragment air.point_coord -> PT_SPRITE_TEX PS input slot (float2) */
   AIR_ARG_BASE_INSTANCE,     /* Phase 18: uint air.base_instance -> VS {base_vertex, base_instance} pair or PS word */
} air_arg_kind;

typedef enum {
   AIR_INTERP_PERSP_CENTER = 0,
   AIR_INTERP_LINEAR_CENTER,
   AIR_INTERP_FLAT,
} air_interp_mode;

#define AIR_NIR_MAX_STAGE_OUTPUTS 32

/* Phase 14: declared AIR function constants recorded from !air.function_constants. The front end parses the
 * metadata into this table, resolves optional offline specializations (NULLARC_AIR_FC_SPEC), materialises
 * optional unspecialized constants as zero (Metal §5.8: is_function_constant_defined -> false) and keeps
 * unspecialized required constants fail-closed on any load or is_function_constant_defined query. */
#define AIR_NIR_MAX_FC 512

typedef struct {
   char global_name[128];
   char type_name[32];
   char display_name[64];
   long location;
   unsigned size;
   bool required;
   bool specialized;
   bool is_defined;           /* specialized OR optional-unspecialized (false for optional unless specialized) */
   uint8_t value[32];
} air_fc_meta;

typedef enum {
   AIR_OUT_POSITION = 0,      /* VS [[position]] -> VARYING_SLOT_POS */
   AIR_OUT_VARYING,           /* VS user varying -> VARYING_SLOT_VAR0 + varying_idx */
   AIR_OUT_COLOR0,            /* PS [[color(0..7)]] -> FRAG_RESULT_DATA0..7 */
   AIR_OUT_POINT_SIZE,        /* VS [[point_size]] -> VARYING_SLOT_PSIZ */
   AIR_OUT_DEPTH,             /* PS [[depth(any)]] -> FRAG_RESULT_DEPTH (MRTZ export) */
   AIR_OUT_SAMPLE_MASK,       /* PS [[sample_mask]] -> FRAG_RESULT_SAMPLE_MASK (MRTZ export) */
   AIR_OUT_CLIP_DISTANCE,     /* VS [[clip_distance]] -> VARYING_SLOT_CLIP_DIST0/1 component */
   AIR_OUT_LAYER,             /* VS [[render_target_array_index]] -> VARYING_SLOT_LAYER */
   AIR_OUT_VIEWPORT,          /* VS [[viewport_array_index]] -> VARYING_SLOT_VIEWPORT */
   AIR_OUT_UNSUPPORTED,
} air_out_kind;

typedef struct {
   air_out_kind kind;
   unsigned varying_idx;      /* 0..15 for AIR_OUT_VARYING */
   unsigned rt_index;         /* 0 for AIR_OUT_COLOR0 */
   unsigned clip_index;       /* 0..7 for AIR_OUT_CLIP_DISTANCE */
   unsigned components;       /* 1..4 */
   unsigned bits;             /* 16 or 32 */
   char type_name[64];
   char arg_name[64];
} air_out_meta;

typedef enum {
   AIR_TEX_ACCESS_READ = 0,   /* sampled / read-only texture (SAMPLED_IMAGE) */
   AIR_TEX_ACCESS_WRITE,      /* storage write / read-write texture (STORAGE_IMAGE) */
} air_tex_access_kind;

typedef struct {
   unsigned index;
   air_arg_kind kind;
   unsigned address_space;
   unsigned arg_type_size;
   /* A threadgroup buffer's byte offset into this workgroup's LDS allocation. Its "pointer value" in the front
    * end is exactly this offset, because the pipeline models addrspace(3) as nir_address_format_32bit_offset. */
   unsigned shared_off;
   /* Overflow argument-table byte offset (Phase 4B): valid for AIR_ARG_BUFFER and AIR_ARG_SCALAR when the
    * shader uses the indirect argument-table ABI, 0 otherwise. */
   unsigned arg_buf_off;
   /* Phase 7 2D texture/sampler metadata: access mode and descriptor binding slot. */
   air_tex_access_kind tex_access;
   unsigned tex_location;
   /* Phase 9 graphics fragment input metadata: varying slot & interpolation mode. */
   unsigned varying_idx;
   air_interp_mode interp_mode;
   /* Phase 12 vertex input metadata: Metal attribute location (0..31). */
   unsigned input_location;
   /* Phase 14: AIR argument-buffer descriptor metadata (addrspace(1)/(2) struct containing texture/sampler/
    * buffer descriptor fields). The struct itself stays a plain buffer BDA; these counters make the lowering and
    * deterministic diagnostics explicit. */
   bool is_arg_unused;        /* !"air.arg_unused" on the descriptor node */
   bool is_argument_buffer;
   unsigned num_tex_descriptors;
   unsigned num_sampler_descriptors;
   unsigned num_buffer_descriptors;
   char type_name[64];
   char arg_name[64];
} air_arg_meta;

struct air_nir_shader {
   nir_shader *nir;
   struct ac_shader_args args;

   uint32_t stage;            /* AIR_NIR_STAGE_{COMPUTE,VERTEX,FRAGMENT} */
   unsigned workgroup_size[3];
   unsigned num_user_sgprs;

   /* The USER_DATA layout, in metadata order: each buffer argument is one 2-word AC_ARG, each scalar argument
    * one 1-word AC_ARG, then the system values. The handles live here rather than being recomputed so the
    * front end and the report cannot disagree about which word is which. */
   /* USER_DATA is 16 words (NVMTL_PM4_MAX_USER_DATA), so at most 8 two-word buffer addresses fit. Phase 1 capped
    * this at 3, which was a Phase 1 scope choice rather than an ABI limit and refused 990 of the 1196 real
    * buffer-only modules in the cache for no hardware reason. The bound is now the encoder's own. */
   struct ac_arg buffer_arg[AIR_NIR_MAX_ARG_BUFFERS];
   struct ac_arg scalar_arg[AIR_NIR_MAX_ARG_SCALARS];
   unsigned num_buffers;
   unsigned num_scalars;
   /* Phase 4B indirect argument-table ABI. uses_arg_buffer is false for every module whose direct USER_DATA
    * layout fits the 16-word packet; the direct layout is then byte-for-byte the Phase 0-4A one. */
   bool uses_arg_buffer;
   struct ac_arg arg_buf_arg;                 /* USER_DATA[0:1]: the 64-bit table GPUVA */
   unsigned arg_buffer_bytes;                 /* table size, padded to 8 bytes */
   air_nir_arg_slot arg_buffer_slots[AIR_NIR_MAX_ARGS];
   unsigned num_arg_buffer_slots;
   /* Which workgroup-id components (X/Y/Z) the module reads. 2-D and 3-D kernels need workgroup_ids[1]
    * (TGID_Y) and workgroup_ids[2] (TGID_Z) registered and enabled in RSRC2; a single boolean under-covered
    * them and left the hardware Y/Z ids as undef. */
   bool has_wg_id[3];
   bool has_tg_size;
   bool has_num_workgroups;
   /* Phase 7: Set-0 descriptor table base (USER_DATA SGPR pair when textures/samplers are present). */
   bool has_textures;
   bool has_cube;                     /* Phase 13: at least one cube sampler_dim tex instruction to coordinate-lower */
   unsigned num_textures;
   unsigned num_samplers;
   struct ac_arg desc_table_arg;
   unsigned shared_size;
   unsigned scratch_size;

   air_arg_meta arg_meta[AIR_NIR_MAX_ARGS];
   unsigned num_arg_meta;

   /* Phase 9 graphics VS/PS stage I/O metadata */
   air_out_meta out_meta[AIR_NIR_MAX_STAGE_OUTPUTS];
   unsigned num_out_meta;
   unsigned vs_num_params;          /* number of VARYING_SLOT_VAR* exported by VS */
   bool vs_needs_instance_id;
   bool vs_has_attr_ring;
   struct ac_arg attr_ring_arg;     /* VS USER_DATA: 4-dword GFX11 attribute-ring V# */
   /* Phase 14 VS special outputs: exported clip-distance mask (up to 8 clip distances), layer and viewport. */
   uint8_t vs_clipdist_mask;
   unsigned vs_clipdist_count;
   bool vs_has_layer;
   bool vs_has_viewport;
   /* Phase 12 VS vertex inputs: a 2-dw USER_DATA BDA to a 32-entry x 16-byte table indexed by
    * Metal attribute location. Each entry is { u64 buffer_va; u32 stride; u32 offset; }. */
   bool vs_has_vertex_inputs;
   unsigned vs_num_inputs;
   struct ac_arg vs_input_table_arg;
   /* Phase 17 post-tessellation VS inputs: AIR carries !"air.patch" on !air.vertex and passes the tessellator's
    * patch id (uint) and in-patch coordinate (float2) as ordinary by-value entry arguments. They are modelled
    * as explicit USER_DATA words (1 + 2) rather than dropped; the runtime loader keeps air.patch fail-closed. */
   bool vs_has_patch_id;
   bool vs_has_pos_in_patch;
   struct ac_arg patch_id_arg;      /* VS USER_DATA: 1 word (patch id) */
   struct ac_arg patch_pos_arg;     /* VS USER_DATA: 2 words (float2 in-patch coordinate) */
   /* Phase 18: air.base_instance graphics sysval. VS reserves a 2-word USER_DATA pair {base_vertex,
    * start_instance} so it matches the driver's existing appended VS pair and start_instance lands in the
    * second word; PS declares the single start_instance word (G2 runtime rejects it fail-closed for now). */
   bool has_base_instance;
   unsigned num_scalar_words;       /* scalar-equivalent USER_DATA words in the direct layout */
   unsigned ps_num_interp;          /* number of VARYING_SLOT_VAR* interpolated by PS (<= 32) */
   unsigned ps_num_mrt;             /* highest written color render target index + 1 (1..8) */
   uint32_t ps_mrt_mask;            /* bit i set when FRAG_RESULT_DATAi is written */
   uint32_t ps_input_ena;           /* SPI_PS_INPUT_ENA */
   uint32_t ps_input_addr;          /* SPI_PS_INPUT_ADDR */
   uint32_t ps_input_cntl[32];      /* SPI_PS_INPUT_CNTL_0..31 */
   uint32_t ps_spi_col_format;      /* per-MRT nibble: V_028714_SPI_SHADER_FP16_ABGR (4) at 4*i */
   uint32_t ps_cb_shader_mask;      /* CB_SHADER_MASK: 0xF nibble per written color target */
   uint32_t ps_color_mask;          /* ac_nir_lower_ps_early color_mask: 0xF nibble per written target */
   bool ps_has_discard;
   bool ps_has_depth_out;
   bool ps_has_sample_mask_out;
   bool ps_uses_frag_coord;
   bool ps_uses_front_face;
   bool ps_uses_sample_mask_in;
   bool ps_uses_point_coord;
   bool ps_uses_persp_center;
   bool ps_uses_linear_center;

   /* Phase 14: deterministic metadata summary counters (function constants & argument buffers). */
   bool has_function_constants;
   unsigned fc_declared;
   unsigned fc_specialized;
   unsigned fc_required;
   unsigned fc_optional;
   unsigned fc_unspecialized_required;
   unsigned fc_unspecialized_optional;
   bool has_argument_buffers;
   unsigned argbuf_args;
   unsigned argbuf_tex_descriptors;
   unsigned argbuf_sampler_descriptors;
   unsigned argbuf_buffer_descriptors;

   char entry_name[128];

   /* The pipeline mutates NIR in place, so it may only run once per module. air_nir_validate() runs it to prove
    * G1; air_nir_to_isa() then compiles the same already-lowered NIR. Re-running would re-lower lowered NIR and
    * re-tag SSA sources (nir_validate's SRC_TAG_SEEN). */
   bool lowered;
};

struct radeon_info;

/* The synthetic gfx1103 device the front end and the compiler share, so the nir_shader_compiler_options the
 * front end builds with are the ones the compiler assumes. Never opens a device. */
const struct radeon_info *air_nir_gpu_info(void);

/* How many components the AIR metadata says an argument has: "uint" is 1, "uint2" is 2, "uint3" is 3,
 * "ushort4" is 4. Returns 0 when the type name is absent or unrecognised. Shared with the compiler so the
 * RSRC2 TGID/TIDIG enables follow the same 2-D/3-D sysval width the front end lowers. */
unsigned air_nir_arg_type_components(const air_arg_meta *m);

/* Format a single-line diagnostic. Always null-terminates when err_len > 0. */
void air_nir_err(char *err, size_t err_len, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
   __attribute__((format(printf, 3, 4)))
#endif
   ;

/* The lowering chain, shared by air_nir_to_isa() and air_nir_validate() so the validated pipeline and the
 * compiled pipeline cannot drift apart. Runs every pass in order and calls `validate` after each one when it is
 * non-NULL; returns AIR_NIR_OK, or the first failure with the stage name in `err`.
 *
 * `upto` stops after that many passes (a count, not an index) so a caller can measure a prefix. `omit` is a
 * bitmask over the pass indices, so a caller can measure which passes are load-bearing.
 */
int air_nir_lower(air_nir_shader *sh, unsigned upto, unsigned omit,
                  void (*validate)(nir_shader *, const char *, void *), void *validate_data,
                  char *err, size_t err_len);

/* Phase 14: deterministic single-line metadata summary for scan/compiler diagnostics (never prints shader
 * text or symbol names; counts only). Always null-terminates when len > 0. */
void air_nir_metadata_summary(const air_nir_shader *sh, char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* AIR_NIR_INTERNAL_H */
