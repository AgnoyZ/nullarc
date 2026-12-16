/*
 * air_nir_abi.h - the narrow C ABI between the native compute backend and the AIR -> NIR -> ACO front end.
 *
 * docs/AIR-TO-NIR-FEASIBILITY.md §7.5 specifies this boundary: the Native Compute Backend owns the descriptor
 * table, argument marshalling, the PM4 command stream and submission, while ACO owns only the ISA. Nothing in this
 * header names a Mesa type, so a caller can link it without a Mesa include path and the backend never grows a
 * dependency on NIR/ACO internals.
 *
 * Phase 1 scope: compute only, wave32 only, one entry point per module.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef AIR_NIR_ABI_H
#define AIR_NIR_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes. Every entry point returns one of these; 0 is success and every failure is negative, so a caller
 * that only checks "< 0" cannot mistake a diagnostic for success. */
enum {
   AIR_NIR_OK = 0,
   AIR_NIR_ERR_ARG = -1,          /* null pointer, bad stage, wave_size != 32, zero workgroup dimension */
   AIR_NIR_ERR_PARSE = -2,        /* the text is not LLVM IR this front end accepts */
   AIR_NIR_ERR_UNSUPPORTED = -3,  /* a construct the front end recognises but does not implement (fail closed) */
   AIR_NIR_ERR_NO_KERNEL = -4,    /* no !air.kernel entry, or the entry point has no definition */
   AIR_NIR_ERR_NIR = -5,          /* nir_validate_shader rejected the NIR this front end built */
   AIR_NIR_ERR_ACO = -6,          /* aco_compile_shader refused, or wrote a diagnostic (the zero-diagnostics gate) */
   AIR_NIR_ERR_NOMEM = -7,
};

/* One compile request. `stage` is 1 for compute; the field exists so a later graphics phase can extend the ABI
 * without changing the signature. */
typedef struct {
   uint32_t stage;      /* 1 = compute (the only value Phase 1 accepts) */
   uint32_t wave_size;  /* must be 32: Apple NN kernels are wave32 and gfx1103 is validated at 32 */
   uint32_t tg[3];      /* workgroup size; must match the AIR metadata's threads_per_threadgroup */
   uint32_t flags;      /* reserved, must be 0 */
} air_nir_opts;

/* The four statistics §7.5 requires, followed by the fields the PM4 encoder actually needs. The first four are
 * kept in the specified order and meaning so a caller written against §7.5 works unchanged. */
typedef struct {
   uint32_t instructions;   /* real ISA dwords, excluding ACO's 5 end-of-code markers */
   uint32_t vgprs;
   uint32_t sgprs;
   uint32_t lds_bytes;

   /* --- extension: the COMPUTE_PGM_RSRC words and ABI words the encoder writes --- */
   uint32_t user_sgpr;      /* COMPUTE_PGM_RSRC2.USER_SGPR: the user-data words the dispatch must supply */
   uint32_t scratch_bytes_per_wave; /* non-zero means COMPUTE_PGM_RSRC2.SCRATCH_EN must be set */
   uint32_t rsrc1;
   uint32_t rsrc2;
   uint32_t rsrc3;
   uint32_t wave_size;      /* the wave size ACO actually compiled for (the Wave32 gate) */
   uint32_t exec_size;      /* ACO's exec_size, the INST_PREF_SIZE input */
   uint32_t has_barrier;    /* the ISA contains s_barrier */
   uint32_t has_lds;        /* the ISA contains a ds_* instruction */
   uint32_t has_global_mem; /* the ISA contains global_load/global_store */
   uint32_t has_store;      /* the ISA contains any store (global or ds) */
} air_nir_stats;

/* A compiled module: NIR plus the metadata the compiler needs. Opaque on purpose. */
typedef struct air_nir_shader air_nir_shader;

/*
 * Parse AIR LLVM IR text and build NIR for its !air.kernel entry point.
 *
 * On success *out owns the NIR and must be released with air_nir_free(). On failure *out is NULL and, when err is
 * non-NULL, err holds a single-line reason naming the construct that failed. The function never falls back to a
 * default: an AIR intrinsic or an LLVM instruction this front end does not implement is an error, not a skip.
 */
int air_nir_compile_text(const char *ll, const air_nir_opts *opts, air_nir_shader **out,
                         char *err, size_t err_len);

/*
 * Lower the NIR through the Phase 1 pass chain and compile it with ACO at wave_size 32 / GFX11.
 *
 * The ACO call is made with stderr captured; any byte ACO writes is a failure (docs/STAGE3-AIR-NIR-POC.md §4.3:
 * a release Mesa reports an unhandled instruction by printing and returning, then emits wrong ISA with exit 0).
 *
 * On success *isa points at a malloc'd dword array (*isa_len bytes, always a multiple of 4) that the caller frees
 * with free(). `stats` may be NULL.
 */
int air_nir_to_isa(air_nir_shader *sh, void **isa, size_t *isa_len, air_nir_stats *stats,
                   char *err, size_t err_len);

/* Release a module. NULL is accepted. */
void air_nir_free(air_nir_shader *sh);

/* Run nir_validate_shader on the built NIR and on the NIR after each lowering step, stopping at the first
 * failure. Returns AIR_NIR_OK or AIR_NIR_ERR_NIR, and fills `err` with the stage name that failed. This exists so
 * G1 is a gate the harness can run rather than a claim in a document. */
int air_nir_validate(air_nir_shader *sh, char *err, size_t err_len);

/* The number of lowering steps air_nir_to_isa runs, and their names, so a report can print the exact chain that
 * was measured instead of describing it. */
unsigned air_nir_num_passes(void);
const char *air_nir_pass_name(unsigned index);

#ifdef __cplusplus
}
#endif

#endif /* AIR_NIR_ABI_H */
