/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_abi.h - Stage 3 Phase 5: the narrow, versioned C ABI of libnullarc_air_nir.dylib.
 *
 * This header is the ONLY contract between the standalone AIR -> NIR -> ACO compiler dylib and the driver's
 * opt-in loader (src/nmplugin/nvmtl_air_nir_loader.{h,c}). It names no Mesa type, includes no Mesa header and
 * has no dependency on the plugin, so it can be included by tools/stage3_air_nir_poc/ (the producer) and
 * src/nmplugin/ (the consumer) without either side growing a dependency on the other's internals.
 *
 * The ABI is versioned. The dylib reports its version through nullarc_air_nir_abi_version(); the loader refuses
 * any version other than NULLARC_AIR_NIR_ABI_VERSION and falls back to the existing SPIR-V/RADV path. A struct
 * layout change is a version bump, never a silent reinterpretation.
 *
 * Exported symbols (and ONLY these symbols, enforced by -exported_symbols_list at link time):
 *
 *   Compute ABI v1 (unchanged, 100% backward compatible):
 *     nullarc_air_nir_abi_version            Compute ABI version query (returns 1)
 *     nullarc_air_nir_compile                AIR !air.kernel -> GFX11 Wave32 CS ISA + RSRC + arg layout
 *     nullarc_air_nir_result_free            release an owned compute compile result (ISA bytes)
 *
 *   Graphics ABI v2 (strictly additive, opt-in):
 *     nullarc_air_nir_graphics_abi_version   Graphics ABI version query (returns 2)
 *     nullarc_air_nir_compile_graphics       AIR !air.vertex / !air.fragment -> GFX11 Wave32 VS/PS ISA + metadata
 *     nullarc_air_nir_free_graphics_result   release an owned graphics compile result (ISA bytes)
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_AIR_NIR_ABI_H
#define NVMTL_AIR_NIR_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ABI version ------------------------------------------------------------------------------------------------
 *
 * A single integer, bumped for any change to a struct layout or function signature. The loader compares for exact
 * equality; there is no "compatible enough" negotiation. */
#define NULLARC_AIR_NIR_ABI_VERSION 1u
#define NULLARC_AIR_NIR_ABI_VERSION_MAJOR 1u
#define NULLARC_AIR_NIR_ABI_VERSION_MINOR 0u

/* Status codes: 0 is success, every failure is negative. */
enum {
    NULLARC_AIR_NIR_OK = 0,
    NULLARC_AIR_NIR_ERR_ARG = -1,          /* null pointer, bad stage, wave_size != 32, zero workgroup dimension */
    NULLARC_AIR_NIR_ERR_PARSE = -2,        /* the text is not LLVM IR this front end accepts */
    NULLARC_AIR_NIR_ERR_UNSUPPORTED = -3,  /* a construct the front end recognises but does not implement */
    NULLARC_AIR_NIR_ERR_NO_KERNEL = -4,    /* no compute entry point, or it has no definition */
    NULLARC_AIR_NIR_ERR_NIR = -5,          /* NIR validation (G1) rejected the built/lowered NIR */
    NULLARC_AIR_NIR_ERR_ACO = -6,          /* ACO refused, or wrote a diagnostic (the zero-diagnostics gate) */
    NULLARC_AIR_NIR_ERR_NOMEM = -7,        /* allocation failed */
};

/* ---- compile request -------------------------------------------------------------------------------------------- */

/* Opt-in compute compile flags for nullarc_air_nir_opts.flags (strictly additive over v1 ABI; 0 = pure-buffer
 * fail-closed default, preserving 100% binary compatibility with existing v1 callers). */
#define NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES (1u << 0)

typedef struct {
    uint32_t struct_size;  /* caller sets sizeof(nullarc_air_nir_opts); checked by the dylib */
    uint32_t stage;        /* 1 = compute (the only value this ABI accepts) */
    uint32_t wave_size;    /* must be 32: this path is Wave32 only */
    uint32_t tg[3];        /* workgroup size; every dimension must be non-zero */
    uint32_t flags;        /* 0 (default pure-buffer) or NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES */
} nullarc_air_nir_opts;

/* ---- argument layout metadata -----------------------------------------------------------------------------------
 *
 * The compiler exposes the dispatch argument layout so a PM4 encoder never re-derives it:
 *
 *   NULLARC_AIR_NIR_LAYOUT_DIRECT (0):
 *     Direct USER_DATA layout for <= 16 words. Buffers occupy two words each in metadata buffer order, starting
 *     at USER_DATA[0]; scalars occupy one word each in metadata scalar order after the buffers.
 *     For every slot of this kind: offset is the USER_DATA word index, size is the slot width in words
 *     (2 for a buffer device address, 1 for a scalar).
 *
 *   NULLARC_AIR_NIR_LAYOUT_ARG_TABLE (1):
 *     Overflow (> 16 words / > 8 buffers / > 8 scalars) argument-table layout. USER_DATA[0:1] is the 64-bit
 *     GPUVA of an 8-byte-aligned argument-table buffer object (user_sgpr_count == 2); the table itself carries
 *     each buffer device address (8 bytes) and scalar word (4 bytes) at the metadata-order offsets below.
 *     For every slot of this kind: offset is the byte offset in the argument-table BO, size is the slot width in
 *     bytes (8 for a buffer device address, 4 for a scalar). arg_buffer_bytes is the padded table size.
 */
#define NULLARC_AIR_NIR_MAX_BUFFERS       31u
#define NULLARC_AIR_NIR_MAX_SCALARS       32u
#define NULLARC_AIR_NIR_MAX_SLOTS         64u
#define NULLARC_AIR_NIR_ARG_BUFFER_ALIGN  8u
#define NULLARC_AIR_NIR_ARG_BUFFER_MAX    1024u
#define NULLARC_AIR_NIR_MAX_USER_DATA     16u
#define NULLARC_AIR_NIR_DIAG_MAX          256u

#define NULLARC_AIR_NIR_LAYOUT_DIRECT     0u
#define NULLARC_AIR_NIR_LAYOUT_ARG_TABLE  1u

#define NULLARC_AIR_NIR_SLOT_BUFFER       0u
#define NULLARC_AIR_NIR_SLOT_SCALAR       1u
#define NULLARC_AIR_NIR_SLOT_DESC_TABLE   2u  /* opt-in 2D texture/sampler Set-0 T#/S# table GPUVA (2 USER_DATA words) */
#define NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE 3u /* VS vertex-input descriptor table GPUVA (2 USER_DATA words) */
#define NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_ENTRIES 32u
typedef struct {
    uint64_t buffer_va;
    uint32_t stride;
    uint32_t offset;
} nullarc_air_nir_vertex_input_desc;
#define NULLARC_AIR_NIR_VERTEX_INPUT_DESC_BYTES 16u
#define NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_BYTES +    (NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_ENTRIES * NULLARC_AIR_NIR_VERTEX_INPUT_DESC_BYTES)
/* Phase 18: air.base_instance graphics sysval USER_DATA slot (additive; no struct layout change).
 * VS size 2 = { base_vertex, base_instance } pair (matches the driver's appended VS pair order);
 * PS size 1 = base_instance word after the optional Set-0 table. index is always 0. */
#define NULLARC_AIR_NIR_SLOT_BASE_INSTANCE 4u

typedef struct {
    uint32_t kind;    /* NULLARC_AIR_NIR_SLOT_BUFFER or NULLARC_AIR_NIR_SLOT_SCALAR */
    uint32_t index;   /* the N-th buffer or M-th scalar in metadata order */
    uint32_t offset;  /* direct: USER_DATA word offset; arg table: byte offset in the table BO */
    uint32_t size;    /* direct: words (2 / 1); arg table: bytes (8 / 4) */
} nullarc_air_nir_arg_slot;

/* ---- compile result --------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t struct_size;  /* set by the dylib to sizeof(nullarc_air_nir_result) */
    uint32_t abi_version;  /* NULLARC_AIR_NIR_ABI_VERSION the dylib was built with */

    /* Owned by the result; release with nullarc_air_nir_result_free(). The ISA ends in s_endpgm and contains no
     * ACO end-of-code markers; isa_bytes is always a non-zero multiple of 4 on success. */
    uint8_t *isa;
    size_t   isa_bytes;

    /* Compiler statistics the PM4 encoder writes. */
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t lds_bytes;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t wave_size;
    uint32_t exec_size;
    uint32_t scratch_bytes_per_wave;  /* non-zero => RSRC2.SCRATCH_EN and a scratch BO are required */

    /* Dispatch argument ABI: user-data / argument-table layout. */
    uint32_t user_sgpr_count;         /* COMPUTE_PGM_RSRC2.USER_SGPR: USER_DATA words the dispatch supplies */
    uint32_t arg_abi;                 /* NULLARC_AIR_NIR_LAYOUT_DIRECT or _ARG_TABLE */
    uint32_t arg_buffer_bytes;        /* padded table BO size; 0 in direct mode */
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    nullarc_air_nir_arg_slot arg_slots[NULLARC_AIR_NIR_MAX_SLOTS];

    /* Single-line diagnostic; always null-terminated. Empty on success. */
    char diagnostic[NULLARC_AIR_NIR_DIAG_MAX];
} nullarc_air_nir_result;

/* ABI export visibility: hidden by default in the dylib build, explicitly default for the three entry points. */
#if defined(__GNUC__) || defined(__clang__)
#  if defined(NULLARC_AIR_NIR_BUILDING_DYLIB)
#    define NULLARC_AIR_NIR_API __attribute__((visibility("default")))
#  else
#    define NULLARC_AIR_NIR_API
#  endif
#else
#  define NULLARC_AIR_NIR_API
#endif

/* Return the ABI version this dylib was built with. Always equals NULLARC_AIR_NIR_ABI_VERSION for a matching
 * dylib; a loader must call this before calling anything else and refuse a mismatch. */
NULLARC_AIR_NIR_API uint32_t nullarc_air_nir_abi_version(void);

/*
 * Compile AIR LLVM IR text to GFX11 Wave32 ISA and its dispatch metadata.
 *
 * Validate and lower the AIR text through the NIR front end, run the NIR validation gate, compile with ACO at
 * Wave32 / GFX11, and fill `out`. On success returns NULLARC_AIR_NIR_OK; on failure returns a negative status,
 * leaves out->isa NULL / out->isa_bytes 0, and writes a single-line reason into out->diagnostic.
 *
 * `out` must point at caller-owned storage; its prior contents are ignored. On success the caller owns
 * out->isa and must release it with nullarc_air_nir_result_free(out). The function fail-closes: a construct the
 * front end does not implement, a validation failure, an ACO diagnostic, or a non-s_endpgm ISA is an error, never
 * a silently different shader.
 */
NULLARC_AIR_NIR_API int nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts,
                                                nullarc_air_nir_result *out);

/* Release the owned buffers in `out` and zero it. Safe on a NULL pointer or an already-freed / zeroed result. */
NULLARC_AIR_NIR_API void nullarc_air_nir_result_free(nullarc_air_nir_result *out);

/* ---- Graphics ABI v2 (strictly additive; Compute ABI v1 above is 100% unchanged) --------------------------------
 *
 * Opt-in GFX11 Wave32 graphics shader compilation for !air.vertex (NGG-VS) and !air.fragment (PS).
 * A loader that supports both v1 compute and v2 graphics probes the v2 symbols lazily via dlsym() only when
 * graphics compilation is requested, so older v1-only dylibs continue to work for compute while failing closed
 * cleanly for graphics. */
#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION       2u
#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION_MAJOR 2u
#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION_MINOR 0u

#define NULLARC_AIR_NIR_STAGE_COMPUTE  1u
#define NULLARC_AIR_NIR_STAGE_VERTEX   2u  /* !air.vertex   -> GFX11 Wave32 NGG-VS (HW GS/ES) */
#define NULLARC_AIR_NIR_STAGE_FRAGMENT 3u  /* !air.fragment -> GFX11 Wave32 PS */

/* Opt-in request flags for nullarc_air_nir_compile_graphics(). */
#define NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES (1u << 0)

#define NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL   32u
#define NULLARC_AIR_NIR_GFX_SGPR_NONE           0xFFFFFFFFu

/* Structured fail-closed reason codes so callers distinguish unsupported fallbacks from compile errors. */
typedef enum {
    NULLARC_AIR_NIR_GFX_REASON_OK = 0,
    NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG = 1,
    NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE = 2,
    NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE = 3,
    NULLARC_AIR_NIR_GFX_REASON_NO_ENTRY = 4,
    NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR = 5,
    NULLARC_AIR_NIR_GFX_REASON_NIR_ERROR = 6,
    NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR = 7,
    NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE = 8,
    NULLARC_AIR_NIR_GFX_REASON_NOMEM = 9,
    NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE = 10,
    NULLARC_AIR_NIR_GFX_REASON_NOT_SELECTED = 11,
} nullarc_air_nir_graphics_reason_t;

typedef struct {
    uint32_t struct_size;  /* caller sets sizeof(nullarc_air_nir_graphics_opts_t); checked by the dylib */
    uint32_t stage;        /* NULLARC_AIR_NIR_STAGE_VERTEX (2) or NULLARC_AIR_NIR_STAGE_FRAGMENT (3) */
    uint32_t wave_size;    /* must be 32 (GFX11 Wave32 interlock) */
    uint32_t flags;        /* 0 or NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES */
} nullarc_air_nir_graphics_opts_t;

typedef struct {
    uint32_t struct_size;  /* set by the dylib to sizeof(nullarc_air_nir_graphics_result_t) */
    uint32_t abi_version;  /* NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION (2u) */

    uint32_t stage;        /* NULLARC_AIR_NIR_STAGE_VERTEX (2) or NULLARC_AIR_NIR_STAGE_FRAGMENT (3) */
    uint32_t reason;       /* nullarc_air_nir_graphics_reason_t */

    /* Owned by the result; release with nullarc_air_nir_free_graphics_result(). The ISA ends in s_endpgm and
     * contains no ACO end-of-code markers; isa_bytes is always a non-zero multiple of 4 on success. */
    uint8_t *isa;
    size_t   isa_bytes;

    /* Common GFX11 shader statistics and program resource registers. */
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t lds_bytes;
    uint32_t wave_size;              /* must be 32 */
    uint32_t exec_size;              /* ACO exec_size (INST_PREF_SIZE input) */
    uint32_t scratch_bytes_per_wave; /* non-zero => RSRC2.SCRATCH_EN + scratch BO required */
    uint32_t rsrc1;                  /* SPI_SHADER_PGM_RSRC1_{GS,PS} */
    uint32_t rsrc2;                  /* SPI_SHADER_PGM_RSRC2_{GS,PS} */
    uint32_t rsrc3;                  /* SPI_SHADER_PGM_RSRC3_{GS,PS} */
    uint32_t rsrc4;                  /* SPI_SHADER_PGM_RSRC4_{GS,PS} */

    /* Stage I/O counts and capability flags. */
    uint32_t num_inputs;             /* VS: vertex inputs; PS: interpolated varying inputs */
    uint32_t num_outputs;            /* VS: position + varyings (+ point_size); PS: color targets */
    uint32_t has_discard;            /* PS: 1 if shader executes air.discard_fragment / nir_demote */
    uint32_t has_textures;           /* 1 if shader uses Set-0 T#/S# descriptor table */
    uint32_t n_textures;             /* number of 2D texture bindings */
    uint32_t n_samplers;             /* number of sampler bindings */

    /* Vertex (GFX11 NGG-VS) register metadata (zero for PS). */
    uint32_t spi_vs_out_config;      /* SPI_VS_OUT_CONFIG (VS_EXPORT_COUNT | NO_PC_EXPORT) */
    uint32_t spi_shader_pos_format;  /* SPI_SHADER_POS_FORMAT */
    uint32_t pa_cl_vs_out_cntl;      /* PA_CL_VS_OUT_CNTL */
    uint32_t vs_param_exports;       /* exported varying count (VARYING_SLOT_VAR0..N) */
    uint32_t vs_has_attr_ring;       /* 1 when user SGPRs include the 4-dw GFX11 attribute-ring V# */

    /* Fragment (GFX11 PS) register metadata (zero for VS). */
    uint32_t spi_ps_input_ena;       /* SPI_PS_INPUT_ENA (always non-zero on GFX11) */
    uint32_t spi_ps_input_addr;      /* SPI_PS_INPUT_ADDR */
    uint32_t spi_ps_in_control;      /* SPI_PS_IN_CONTROL (NUM_INTERP | PS_W32_EN | PARAM_GEN) */
    uint32_t spi_shader_col_format;  /* SPI_SHADER_COL_FORMAT (e.g. FP16_ABGR for MRT0) */
    uint32_t cb_shader_mask;         /* CB_SHADER_MASK (0xF for MRT0) */
    uint32_t spi_baryc_cntl;         /* SPI_BARYC_CNTL */
    uint32_t db_shader_control;      /* DB_SHADER_CONTROL (KILL_ENABLE | Z_ORDER | CONSERVATIVE_Z_EXPORT) */
    uint32_t spi_ps_input_cntl_count;/* count of valid entries in spi_ps_input_cntl[] (<= 32) */
    uint32_t spi_ps_input_cntl[NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL]; /* SPI_PS_INPUT_CNTL_0..31 */

    /* User SGPR layout (word offsets relative to SPI_SHADER_USER_DATA_{GS,PS}_0). */
    uint32_t user_sgprs;             /* total user SGPR dwords (SPI_SHADER_PGM_RSRC2.USER_SGPR) */
    uint32_t desc_table_sgpr_offset; /* USER_DATA offset of 2-dw Set-0 T#/S# table ptr, or GFX_SGPR_NONE */
    uint32_t attr_ring_sgpr_offset;  /* VS: USER_DATA offset of 4-dw attribute-ring V#, or GFX_SGPR_NONE */
    uint32_t arg_abi;                /* NULLARC_AIR_NIR_LAYOUT_DIRECT or _ARG_TABLE */
    uint32_t arg_buffer_bytes;       /* padded overflow argument-table BO size; 0 in direct mode */
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    nullarc_air_nir_arg_slot arg_slots[NULLARC_AIR_NIR_MAX_SLOTS];

    /* Single-line diagnostic; always null-terminated. Empty on success. */
    char diagnostic[NULLARC_AIR_NIR_DIAG_MAX];
} nullarc_air_nir_graphics_result_t;

/* Return the Graphics ABI version this dylib was built with (NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION == 2u). */
NULLARC_AIR_NIR_API uint32_t nullarc_air_nir_graphics_abi_version(void);

/*
 * Compile AIR LLVM IR text (!air.vertex or !air.fragment) to GFX11 Wave32 ISA and full GFX11 graphics register
 * metadata. Runs G1 NIR validation and G2 ACO Wave32 zero-diagnostics compilation.
 *
 * Returns NULLARC_AIR_NIR_OK on success (out->reason == NULLARC_AIR_NIR_GFX_REASON_OK); on failure returns a
 * negative NULLARC_AIR_NIR_ERR_* status, populates out->reason and out->diagnostic, and leaves out->isa NULL.
 */
NULLARC_AIR_NIR_API int nullarc_air_nir_compile_graphics(const char *ll,
                                                         const nullarc_air_nir_graphics_opts_t *opts,
                                                         nullarc_air_nir_graphics_result_t *out);

/* Release the owned buffers in `out` and zero it. Safe on a NULL pointer or an already-freed / zeroed result. */
NULLARC_AIR_NIR_API void nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *out);

/* ---- Phase 15 additive Function Constant specialization & opt-in extended options ------------------------------
 *
 * Strictly additive over Compute ABI v1 and Graphics ABI v2 while preserving the exact 6 exported dylib symbols
 * and 100% binary compatibility for existing callers:
 *   - Callers passing plain nullarc_air_nir_opts (struct_size == sizeof(nullarc_air_nir_opts)) or
 *     nullarc_air_nir_graphics_opts_t work identically on both older and Phase 15 dylibs.
 *   - Callers passing Phase 15 FC specializations construct nullarc_air_nir_opts_ex or
 *     nullarc_air_nir_graphics_opts_ex_t with base.struct_size == sizeof(*ex) and pass &ex.base to
 *     nullarc_air_nir_compile() / nullarc_air_nir_compile_graphics(). Older dylibs reject the unknown struct_size
 *     cleanly with NULLARC_AIR_NIR_ERR_ARG (fail-closed fallback to SPIR-V/RADV). */

#define NULLARC_AIR_NIR_MAX_FC_SPECS        128u
#define NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES  32u

typedef enum {
    NULLARC_AIR_NIR_FC_TYPE_NONE     = 0,
    NULLARC_AIR_NIR_FC_TYPE_BOOL     = 1,
    NULLARC_AIR_NIR_FC_TYPE_BOOL2    = 2,
    NULLARC_AIR_NIR_FC_TYPE_BOOL3    = 3,
    NULLARC_AIR_NIR_FC_TYPE_BOOL4    = 4,
    NULLARC_AIR_NIR_FC_TYPE_INT8     = 5,
    NULLARC_AIR_NIR_FC_TYPE_INT8X2   = 6,
    NULLARC_AIR_NIR_FC_TYPE_INT8X3   = 7,
    NULLARC_AIR_NIR_FC_TYPE_INT8X4   = 8,
    NULLARC_AIR_NIR_FC_TYPE_UINT8    = 9,
    NULLARC_AIR_NIR_FC_TYPE_UINT8X2  = 10,
    NULLARC_AIR_NIR_FC_TYPE_UINT8X3  = 11,
    NULLARC_AIR_NIR_FC_TYPE_UINT8X4  = 12,
    NULLARC_AIR_NIR_FC_TYPE_INT16    = 13,
    NULLARC_AIR_NIR_FC_TYPE_INT16X2  = 14,
    NULLARC_AIR_NIR_FC_TYPE_INT16X3  = 15,
    NULLARC_AIR_NIR_FC_TYPE_INT16X4  = 16,
    NULLARC_AIR_NIR_FC_TYPE_UINT16   = 17,
    NULLARC_AIR_NIR_FC_TYPE_UINT16X2 = 18,
    NULLARC_AIR_NIR_FC_TYPE_UINT16X3 = 19,
    NULLARC_AIR_NIR_FC_TYPE_UINT16X4 = 20,
    NULLARC_AIR_NIR_FC_TYPE_INT32    = 21,
    NULLARC_AIR_NIR_FC_TYPE_INT32X2  = 22,
    NULLARC_AIR_NIR_FC_TYPE_INT32X3  = 23,
    NULLARC_AIR_NIR_FC_TYPE_INT32X4  = 24,
    NULLARC_AIR_NIR_FC_TYPE_UINT32   = 25,
    NULLARC_AIR_NIR_FC_TYPE_UINT32X2 = 26,
    NULLARC_AIR_NIR_FC_TYPE_UINT32X3 = 27,
    NULLARC_AIR_NIR_FC_TYPE_UINT32X4 = 28,
    NULLARC_AIR_NIR_FC_TYPE_HALF     = 29,
    NULLARC_AIR_NIR_FC_TYPE_HALF2    = 30,
    NULLARC_AIR_NIR_FC_TYPE_HALF3    = 31,
    NULLARC_AIR_NIR_FC_TYPE_HALF4    = 32,
    NULLARC_AIR_NIR_FC_TYPE_FLOAT    = 33,
    NULLARC_AIR_NIR_FC_TYPE_FLOAT2   = 34,
    NULLARC_AIR_NIR_FC_TYPE_FLOAT3   = 35,
    NULLARC_AIR_NIR_FC_TYPE_FLOAT4   = 36,
    NULLARC_AIR_NIR_FC_TYPE_INT64    = 37,
    NULLARC_AIR_NIR_FC_TYPE_UINT64   = 38,
} nullarc_air_nir_fc_type_t;

typedef struct {
    uint32_t index;       /* Metal [[function_constant(index)]] location index */
    uint32_t data_type;   /* nullarc_air_nir_fc_type_t (0 = infer width from AIR metadata) */
    uint32_t byte_size;   /* raw payload length in bytes (1..NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES) */
    uint32_t reserved;    /* must be 0 */
    uint8_t  value[NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES]; /* little-endian raw constant payload */
} nullarc_air_nir_fc_spec_t;

/* Additive Phase 15 opt-in capability bits for extended options structs. */
#define NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC      (1u << 0)
#define NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF  (1u << 1)
#define NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D   (1u << 2)
#define NULLARC_AIR_NIR_EXT_FLAG_ALL           (NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC | \
                                                NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF | \
                                                NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D)

typedef struct {
    nullarc_air_nir_opts             base;          /* base.struct_size = sizeof(nullarc_air_nir_opts_ex) */
    uint32_t                         ext_flags;     /* bitmask of NULLARC_AIR_NIR_EXT_FLAG_* */
    uint32_t                         fc_spec_count; /* count of entries in fc_specs (<= NULLARC_AIR_NIR_MAX_FC_SPECS) */
    const nullarc_air_nir_fc_spec_t *fc_specs;      /* optional typed FC specialization table */
    const char                      *fc_spec_str;   /* optional "key=val;..." spec string (overrides env when set) */
} nullarc_air_nir_opts_ex;

typedef struct {
    nullarc_air_nir_graphics_opts_t  base;          /* base.struct_size = sizeof(nullarc_air_nir_graphics_opts_ex_t) */
    uint32_t                         ext_flags;     /* bitmask of NULLARC_AIR_NIR_EXT_FLAG_* */
    uint32_t                         fc_spec_count; /* count of entries in fc_specs (<= NULLARC_AIR_NIR_MAX_FC_SPECS) */
    const nullarc_air_nir_fc_spec_t *fc_specs;      /* optional typed FC specialization table */
    const char                      *fc_spec_str;   /* optional "key=val;..." spec string (overrides env when set) */
} nullarc_air_nir_graphics_opts_ex_t;

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_ABI_H */
