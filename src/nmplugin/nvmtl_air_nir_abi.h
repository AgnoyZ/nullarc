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
 *   nullarc_air_nir_abi_version   ABI version query
 *   nullarc_air_nir_compile       AIR LLVM IR text -> GFX11 Wave32 ISA + RSRC + argument layout metadata
 *   nullarc_air_nir_result_free   release an owned compile result (ISA bytes)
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

typedef struct {
    uint32_t struct_size;  /* caller sets sizeof(nullarc_air_nir_opts); checked by the dylib */
    uint32_t stage;        /* 1 = compute (the only value this ABI accepts) */
    uint32_t wave_size;    /* must be 32: this path is Wave32 only */
    uint32_t tg[3];        /* workgroup size; every dimension must be non-zero */
    uint32_t flags;        /* reserved, must be 0 */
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

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_ABI_H */
