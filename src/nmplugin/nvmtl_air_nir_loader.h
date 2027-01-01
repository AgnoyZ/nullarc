/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_loader.h - Stage 3 Phase 5: the strict opt-in loader for libnullarc_air_nir.dylib and the PM4
 * layout helpers that carry a compiled AIR shader into the native compute path.
 *
 * OPT-IN CONTRACT
 *
 *   Default (NVMTL_AIR_COMPILER unset or "spirv"): the loader is disabled. It never calls dlopen, never allocates
 *   compiler state and changes no behaviour; the existing SPIR-V/RADV path is untouched.
 *
 *   Only when NVMTL_COMPUTE_BACKEND=native AND NVMTL_AIR_COMPILER=nir on a process that is not in the hard
 *   exclusion set (WindowServer, render/graphics/video processes) does the loader resolve a dylib. The path is
 *   /Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib by default and may be overridden with NVMTL_AIR_NIR_DYLIB
 *   for offline/staging tests.
 *
 * FAIL CLOSED
 *
 *   Missing dylib, dlopen failure, missing ABI symbol, ABI version mismatch, unsupported AIR construct, texture
 *   or indirect dispatch, rejected NIR/ACO diagnostics, or any invalid compile result all return a negative
 *   status and increment the fallback counter. The caller then runs the existing SPIR-V/RADV path unchanged.
 *
 * TELEMETRY
 *
 *   attempts               compile calls made while the opt-in was active
 *   hits                   successful AIR -> NIR -> ACO compilations
 *   fallbacks              compile calls that failed closed (missing dylib, ABI mismatch, unsupported, compile error, ...)
 *   dlopen_ok              successful dlopen() AND ABI-version verification (0 until a usable dylib is loaded)
 *   compile_failures       actual compiler/ABI-sanity errors (excludes intentional unsupported-feature refusals)
 *   unsupported_fallbacks  intentional fail-closed capability refusals (textures/samplers, indirect, unsupported AIR)
 *
 * PM4 WIRING
 *
 *   nvmtl_air_nir_build_user_data() writes either the direct <=16-word USER_DATA layout or the overflow
 *   argument-table pointer (USER_DATA[0:1], user_sgpr=2). nvmtl_air_nir_fill_arg_table() fills the overflow table
 *   BO. nvmtl_air_nir_prepare_dispatch() builds the Stage 1C dispatch (including the GFX11 scratch fields that
 *   the encoder turns into R_00B840/R_00B844 + COMPUTE_TMPRING_SIZE) and validates it with the encoder's own
 *   fail-closed rules. nvmtl_native_air_emit_ib() / nvmtl_native_compute.c emits the PM4 IB and runs the CP
 *   packet-walk gate.
 */
#ifndef NVMTL_AIR_NIR_LOADER_H
#define NVMTL_AIR_NIR_LOADER_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_fc_encode.h"
#include "nvmtl_air_nir_gfx_layout.h"
#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_NIR_DEFAULT_DYLIB \
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib"
#define NVMTL_AIR_NIR_BUNDLE_DYLIB "@loader_path/../../../nvmtl/libnullarc_air_nir.dylib"
#define NVMTL_AIR_NIR_LEGACY_DYLIB "/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib"
#define NVMTL_AIR_NIR_ENV_COMPILER  "NVMTL_AIR_COMPILER"
#define NVMTL_AIR_NIR_ENV_TEX       "NVMTL_AIR_COMPILER_TEX"
#define NVMTL_AIR_NIR_ENV_PHASE15   "NVMTL_AIR_COMPILER_PHASE15"
#define NVMTL_AIR_NIR_ENV_FC        "NVMTL_AIR_COMPILER_FC"
#define NVMTL_AIR_NIR_ENV_ARGBUF    "NVMTL_AIR_COMPILER_ARGBUF"
#define NVMTL_AIR_NIR_ENV_TEX3D     "NVMTL_AIR_COMPILER_TEX3D"
/* Wave 16 Phase 18: explicit opt-in admission of texture2d_array / depth2d graphics modules into the G2
 * native render path and the graphics binding-map parser. Default OFF (unset or any value != exact "1");
 * NVMTL_AIR_COMPILER_TEX=1 is honoured as the existing texture opt-in token too. Everything else stays
 * fail-closed. */
#define NVMTL_AIR_NIR_ENV_GFX_TEX_EXT "NVMTL_AIR_COMPILER_GFX_TEX_EXT"
#define NVMTL_AIR_NIR_ENV_DYLIB     "NVMTL_AIR_NIR_DYLIB"
#define NVMTL_AIR_NIR_COMPILER_NIR  "nir"
#define NVMTL_AIR_NIR_ENV_GFX_COMPILER "NVMTL_AIR_GRAPHICS_COMPILER"
/* Wave 9A W9-NATIVE: explicit opt-in for the Native Render G2 AIR -> NIR Graphics ABI v2 bridge.
 * Default OFF (unset or any value != exact "1"). Independent of NVMTL_AIR_GRAPHICS_COMPILER so the G2
 * bridge can be opted in on its own; the G1 graphics path keeps requiring NVMTL_AIR_GRAPHICS_COMPILER=nir. */
#define NVMTL_AIR_NIR_ENV_G2_AIR_NIR "NVMTL_RENDER_G2_AIR_NIR"
/* Stage 3 Phase 16: atomic disk ISA cache warm-start. Enabled by default; "0" is the explicit kill-switch. */
#define NVMTL_AIR_NIR_ENV_CACHE      "NVMTL_AIR_NIR_CACHE"
#define NVMTL_AIR_NIR_ENV_CACHE_DIR  "NVMTL_AIR_NIR_CACHE_DIR"

/* Status codes. 0 is success; every failure is negative and means "fall back to the existing path".
 *
 * STATUS-CODE NAMESPACE (Wave 18C, audit §3.2): these NVMTL_AIR_NIR_ERR_* values belong to the plugin loader
 * and are NOT the dylib ABI enum in nvmtl_air_nir_abi.h (NULLARC_AIR_NIR_ERR_*). The two namespaces overlap
 * numerically with different meanings:
 *   loader: ERR_UNSUPPORTED=-6, ERR_COMPILE=-5, ERR_ABI=-4, ERR_DLOPEN=-3, ERR_LAYOUT=-7
 *   dylib : ERR_UNSUPPORTED=-3, ERR_ACO=-6, ERR_NIR=-5
 * So `loader rc=-6 reason=3` is loader ERR_UNSUPPORTED + NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE, while
 * `loader rc=-5 reason=8` is loader ERR_COMPILE + NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE. Never read -6/-5 as
 * dylib ACO/NIR failures. Use nvmtl_air_nir_status_name() / nvmtl_air_nir_graphics_reason_name() for logging.
 */
enum {
    NVMTL_AIR_NIR_OK = 0,
    NVMTL_AIR_NIR_ERR_ARG = -1,
    NVMTL_AIR_NIR_ERR_NOT_SELECTED = -2, /* opt-in env not active: no dlopen, no telemetry */
    NVMTL_AIR_NIR_ERR_DLOPEN = -3,       /* dylib missing or dlopen refused */
    NVMTL_AIR_NIR_ERR_ABI = -4,          /* ABI symbol missing or version mismatch */
    NVMTL_AIR_NIR_ERR_COMPILE = -5,      /* AIR -> NIR -> ACO refused the module */
    NVMTL_AIR_NIR_ERR_UNSUPPORTED = -6,  /* indirect dispatch / texture / unsupported request */
    NVMTL_AIR_NIR_ERR_LAYOUT = -7,       /* compiled metadata does not fit the dispatch request */
    NVMTL_AIR_NIR_ERR_PM4 = -8,          /* the PM4 encoder refused the dispatch */
    NVMTL_AIR_NIR_ERR_NOMEM = -9,
};

/* Request flags from the dispatch site. Both force a fail-closed fallback before any dylib call. */
#define NVMTL_AIR_NIR_FLAG_INDIRECT (1u << 0)
#define NVMTL_AIR_NIR_FLAG_TEXTURE  (1u << 1)

typedef struct {
    uint32_t stage;      /* 1 = compute */
    uint32_t wave_size;  /* must be 32 */
    uint32_t tg[3];      /* workgroup size */
    uint32_t flags;      /* NVMTL_AIR_NIR_FLAG_* */
} nvmtl_air_nir_opts;

typedef struct {
    uint64_t attempts;
    uint64_t hits;
    uint64_t fallbacks;
    uint64_t dlopen_ok;
    uint64_t dlopen_failures;
    uint64_t abi_mismatches;
    uint64_t compile_failures;      /* unexpected compiler / parse / NIR / ACO / sanity-gate errors only */
    uint64_t dispatches_air_nir;    /* Stage 3 Phase 5C: dispatches executed on the AIR -> NIR -> ACO ISA */
    uint64_t unsupported_fallbacks; /* P2B: intentional fail-closed capability refusals (textures, indirect, unsupported AIR) */
    /* Graphics ABI v2 telemetry (default 0 while NVMTL_AIR_GRAPHICS_COMPILER is unset / not "nir") */
    uint64_t graphics_attempts;
    uint64_t graphics_hits;
    uint64_t graphics_unsupported_fallbacks;
    uint64_t graphics_compile_failures;
    uint64_t graphics_abi_unavailable;
    /* Stage 3 Phase 16 disk ISA cache counters (shared by compute ABI v1 and graphics ABI v2). cache_hits/
     * cache_misses count lookup outcomes; a cache hit still increments hits/graphics_hits because it is a
     * successful AIR->NIR->ACO result served from disk. cache_corrupt_rejects counts entries rejected fail-closed
     * (then recompiled). cache_stores counts successful atomic persists. */
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_stores;
    uint64_t cache_corrupt_rejects;
} nvmtl_air_nir_telemetry;

#define NVMTL_AIR_NIR_MAX_TEX_SLOTS 32u
#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D       0u
#define NVMTL_AIR_NIR_TEX_KIND_SAMPLER          1u
#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY 2u /* only reachable with NVMTL_AIR_COMPILER_TEX=1 */
#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D       3u /* Phase 15 opt-in: NVMTL_AIR_COMPILER_TEX3D=1 / PHASE15=1 */
#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE     4u /* Phase 15 opt-in: NVMTL_AIR_COMPILER_TEX3D=1 / PHASE15=1 */
#define NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D         5u /* Phase 18 opt-in: NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 / TEX=1 */
#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY 6u /* Guarded GPUPass LUT. */
#define NVMTL_AIR_NIR_SGPR_NONE           0xFFFFFFFFu

typedef struct {
    uint32_t kind;            /* NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, _TEXTURE_2D_ARRAY, _DEPTH_2D or _SAMPLER */
    uint32_t metal_index;     /* Metal [[texture(N)]] or [[sampler(N)]] index */
    uint32_t table_byte_off;  /* 32-byte-aligned offset in Set-0 T#/S# descriptor table BO */
    uint32_t access_write;    /* 1 for write/read_write storage texture, 0 for read/sample/sampler */
} nvmtl_air_nir_tex_slot;

/* The driver's view of a compiled shader's dispatch layout plus the Metal binding contract parsed from the AIR
 * metadata. The layout fields mirror the ABI result; the binding arrays map AIR slot indices to Metal binding
 * indices and record the AIR type sizes/alignments so the runtime can fail closed on a mismatch. */
typedef struct {
    uint32_t arg_abi;
    uint32_t user_sgpr_count;
    uint32_t arg_buffer_bytes;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    uint32_t scratch_bytes_per_wave;
    nullarc_air_nir_arg_slot slots[NULLARC_AIR_NIR_MAX_SLOTS];
    uint32_t buffer_binding[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_type_size[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_type_align[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t scalar_binding[NULLARC_AIR_NIR_MAX_SCALARS];
    uint32_t scalar_bytes[NULLARC_AIR_NIR_MAX_SCALARS];
    /* Opt-in 2D texture/sampler Set-0 T#/S# table metadata (0 / SGPR_NONE for pure-buffer kernels). */
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t desc_table_sgpr_offset;
    uint32_t desc_table_bytes;
    uint32_t n_tex_slots;
    nvmtl_air_nir_tex_slot tex_slots[NVMTL_AIR_NIR_MAX_TEX_SLOTS];
    /* Phase 15 opt-in metadata (zero unless Phase 15 opt-in admitted the feature). */
    uint32_t has_argbuf;
    uint32_t argbuf_mask;
    uint32_t has_tex3d_or_cube;
} nvmtl_air_nir_layout;

/* A compiled AIR shader. Owned by the caller; release the ISA copy with nvmtl_air_nir_compiled_free(). */
typedef struct {
    uint8_t *isa;
    size_t   isa_bytes;
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t lds_bytes;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t wave_size;
    uint32_t exec_size;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgpr_count;
    uint32_t arg_abi;            /* NULLARC_AIR_NIR_LAYOUT_DIRECT or _ARG_TABLE */
    uint32_t arg_buffer_bytes;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    nullarc_air_nir_arg_slot arg_slots[NULLARC_AIR_NIR_MAX_SLOTS];
    /* Driver-side Metal binding map derived from the AIR !air.kernel metadata; layout_valid == 1 only when the
     * metadata was parsed and agreed with the compiled slot list. A zero layout_valid makes the driver fall back. */
    uint32_t layout_valid;
    uint32_t buffer_binding[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_type_size[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_type_align[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t scalar_binding[NULLARC_AIR_NIR_MAX_SCALARS];
    uint32_t scalar_bytes[NULLARC_AIR_NIR_MAX_SCALARS];
    /* Opt-in 2D texture/sampler Set-0 T#/S# table metadata (zero / SGPR_NONE for pure-buffer kernels). */
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t desc_table_sgpr_offset;
    uint32_t desc_table_bytes;
    uint32_t n_tex_slots;
    nvmtl_air_nir_tex_slot tex_slots[NVMTL_AIR_NIR_MAX_TEX_SLOTS];
    /* Phase 15 opt-in metadata (zero unless Phase 15 opt-in admitted the feature). */
    uint32_t has_argbuf;
    uint32_t argbuf_mask;
    uint32_t has_tex3d_or_cube;
    uint32_t tg[3];
    char diagnostic[NULLARC_AIR_NIR_DIAG_MAX];
} nvmtl_air_nir_compiled;

/* The runtime values a dispatch supplies for a compiled AIR shader. */
typedef struct {
    uint64_t buffer_va[NULLARC_AIR_NIR_MAX_BUFFERS];   /* AIR buffer slot order */
    uint32_t n_buffers;
    uint32_t scalar[NULLARC_AIR_NIR_MAX_SCALARS];      /* AIR scalar slot order */
    uint32_t n_scalars;

    uint64_t arg_table_va;     /* overflow ABI: 8-byte-aligned argument-table BO GPUVA */
    uint64_t desc_table_va;    /* opt-in 2D tex/samp ABI: 32-byte-aligned Set-0 T#/S# table BO GPUVA */

    uint64_t scratch_va;       /* required when compiled->scratch_bytes_per_wave != 0 */
    uint64_t scratch_size;

    uint64_t isa_gpu_va;       /* 256-byte-aligned placement of compiled->isa */
    uint32_t grid[3];          /* dispatch workgroup counts */
    uint32_t tg[3];            /* workgroup size; must match the compiled tg */
    uint32_t resource_limits;  /* COMPUTE_RESOURCE_LIMITS, usually 0 */
    int      nn_shader;        /* wave32-only NN interlock flag */
} nvmtl_air_nir_bindings;

/* Pure selection rule (no getenv, no dlopen), exported for tests and the driver. Returns 1 only for the exact
 * native + nir combination on a process outside the hard exclusion set. */
int nvmtl_air_nir_selected(const char *compute_backend_env, const char *air_compiler_env, const char *progname);

/* Pure selection rule for opt-in 2D texture/sampler AIR compute compilation (no getenv, no dlopen).
 * Default OFF (0); returns 1 only when tex_env is exact "1". */
int nvmtl_air_nir_textures_selected(const char *tex_env);

/* Evaluate NVMTL_AIR_COMPILER_TEX in the current environment. Default OFF (0). Never calls dlopen. */
int nvmtl_air_nir_textures_enabled(void);

/* Phase 15 pure selection rules (no getenv, no dlopen).
 * Master switch NVMTL_AIR_COMPILER_PHASE15=1 enables ARGBUF and TEX3D unless a granular env explicitly sets
 * "0"; any granular env set to exact "1" enables that capability independently.
 * Wave 18C (Item 273) FC graduation: NVMTL_AIR_COMPILER_FC is DEFAULT-ON for AIR-NIR opt-in processes.
 * nvmtl_air_nir_fc_selected() returns 1 when fc_env is unset/empty or exact "1", returns 0 for the exact "0"
 * kill-switch (which still overrides PHASE15=1), and for any other unexpected non-empty value falls back to
 * PHASE15 exact "1" (so a typo like "true" alone stays OFF). NVMTL_AIR_COMPILER_GFX_TEX_EXT stays exact-"1"
 * default-OFF. Function-constant modules declaring unsupported FC types (double/struct/array/matrix),
 * long2..4 vector spellings, or unknown spellings fail closed pre-dlopen with a deterministic diagnostic. */
int nvmtl_air_nir_phase15_selected(const char *phase15_env);
int nvmtl_air_nir_phase15_enabled(void);
int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env);
int nvmtl_air_nir_fc_enabled(void);
int nvmtl_air_nir_argbuf_selected(const char *phase15_env, const char *argbuf_env);
int nvmtl_air_nir_argbuf_enabled(void);
int nvmtl_air_nir_tex3d_selected(const char *phase15_env, const char *tex3d_env);
int nvmtl_air_nir_tex3d_enabled(void);
/* Phase 18: pure selection rule for the explicit texture2d_array/depth2d graphics opt-in token
 * (NVMTL_AIR_COMPILER_GFX_TEX_EXT; exact "1" only, no getenv/dlopen; stays default-OFF in Wave 18C). */
int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env);
int nvmtl_air_nir_gfx_tex_ext_enabled(void);

/* Phase 15 Function Constant Metal marshaling helpers (pure C11, fail closed on unknown/mismatched types). */
uint32_t nvmtl_air_nir_fc_type_from_mtl_datatype(uint32_t mtl_data_type);
uint32_t nvmtl_air_nir_fc_type_bytes(uint32_t fc_type);
int nvmtl_air_nir_fc_marshal_metal(const uint32_t *indices, const uint32_t *mtl_dtypes,
                                   const uint32_t *byte_sizes, const uint8_t *const *payloads,
                                   size_t count, nullarc_air_nir_fc_spec_t *out_specs,
                                   uint32_t max_specs, uint32_t *out_count,
                                   char *err, size_t err_len);

/* Evaluate the current process environment. Returns 1 only when the strict opt-in is active. Never calls dlopen. */
int nvmtl_air_nir_enabled(void);

/* The dylib path that will be loaded: NVMTL_AIR_NIR_DYLIB when set/non-empty, else NVMTL_AIR_NIR_DEFAULT_DYLIB.
 * Returns a pointer to the environment string or to a static constant; never NULL. Does not call dlopen. */
const char *nvmtl_air_nir_dylib_path(void);

void nvmtl_air_nir_telemetry_reset(void);
void nvmtl_air_nir_telemetry_get(nvmtl_air_nir_telemetry *out);

/* Unload any loaded dylib and reset cached symbol state. Does not change telemetry counters. Safe on a fresh
 * process or after a failed load. Provided so offline tests can switch NVMTL_AIR_NIR_DYLIB in one process. */
void nvmtl_air_nir_loader_reset(void);

/* Compile AIR text through the loaded dylib. Returns 0 on success, negative on fail-closed refusal. When the
 * strict opt-in is not active this returns NVMTL_AIR_NIR_ERR_NOT_SELECTED without incrementing any counter and
 * without ever calling dlopen. `out` must be zeroed/freed by the caller first; on failure it is zeroed except for
 * `tg` and `diagnostic`. `err` (when non-NULL) receives a single-line diagnostic. */
int nvmtl_air_nir_compile(const char *ll, const nvmtl_air_nir_opts *opts, nvmtl_air_nir_compiled *out,
                          char *err, size_t err_len);

/* Phase 15 extended compute compile accepting optional in-memory Function Constant specializations.
 * Passing fc_specs == NULL && fc_spec_count == 0 && fc_spec_str == NULL behaves identically to
 * nvmtl_air_nir_compile(). Passing non-empty FC specs requires NVMTL_AIR_COMPILER_FC=1 or _PHASE15=1. */
int nvmtl_air_nir_compile_ex(const char *ll, const nvmtl_air_nir_opts *opts,
                             const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                             const char *fc_spec_str, nvmtl_air_nir_compiled *out,
                             char *err, size_t err_len);

/* Item 318 strict AIR compile scope: while pushed on the calling thread,
 * nvmtl_air_nir_compile_ex()/nvmtl_air_nir_compile_graphics_ex() may run the
 * same native NIR/ACO compiler even when the legacy NVMTL_COMPUTE_BACKEND /
 * NVMTL_AIR_COMPILER / NVMTL_AIR_GRAPHICS_COMPILER opt-in is unset. All
 * dylib/ABI/feature/excluded-process/binding guards remain active, and the
 * default selection gates are unchanged whenever no strict scope is pushed. */
void nvmtl_air_nir_strict_selection_push(void);
void nvmtl_air_nir_strict_selection_pop(void);

void nvmtl_air_nir_compiled_free(nvmtl_air_nir_compiled *c);

/* Extract the validated dispatch layout and AIR binding map from a compiled shader. Fails closed
 * (NVMTL_AIR_NIR_ERR_LAYOUT / _ARG) when the compiled layout or the parsed AIR metadata is incomplete or
 * inconsistent. The returned structure contains only values (no owned pointers). */
int nvmtl_air_nir_get_layout(const nvmtl_air_nir_compiled *c, nvmtl_air_nir_layout *out,
                             char *err, size_t err_len);

/* Stage 3 Phase 5C telemetry: add `count` dispatches actually submitted on the AIR -> NIR -> ACO ISA. */
void nvmtl_air_nir_note_dispatch(uint32_t count);

/* Build COMPUTE_USER_DATA words for a compiled shader. Direct mode writes the <=16-word buffer/scalar layout;
 * overflow mode writes USER_DATA[0:1] = arg_table_va and requires user_sgpr_count == 2. Returns 0 or a negative
 * NVMTL_AIR_NIR_ERR_* with a diagnostic. */
int nvmtl_air_nir_build_user_data(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                  uint32_t out_words[NULLARC_AIR_NIR_MAX_USER_DATA], uint32_t *out_n_words,
                                  char *err, size_t err_len);

/* Fill an overflow argument-table BO from the compiled slot layout and the bindings. Direct-layout shaders have
 * no table and are refused here (they use USER_DATA directly). The whole table is zero-padded to
 * compiled->arg_buffer_bytes; on any refusal the destination is not touched. */
int nvmtl_air_nir_fill_arg_table(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                 void *table, size_t table_capacity_bytes, char *err, size_t err_len);

/* Build and validate a Stage 1C PM4 dispatch from a compiled AIR shader and its bindings. Direct USER_DATA,
 * overflow argument-table pointer (USER_DATA[0:1]), and GFX11 scratch fields (scratch_bytes_per_wave, scratch_va,
 * scratch_size -> R_00B840/R_00B844 + COMPUTE_TMPRING_SIZE) are all wired here. Returns NVMTL_PM4_OK on success. */
nvmtl_pm4_status nvmtl_air_nir_prepare_dispatch(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                                nvmtl_pm4_stage1c_dispatch *out, char *err, size_t err_len);

/* Human-readable status name; never NULL. */
const char *nvmtl_air_nir_status_name(int status);

/* ---- Graphics ABI v2 loader API (opt-in via NVMTL_AIR_GRAPHICS_COMPILER=nir, default OFF) ----------------------
 *
 * Strictly additive: compute callers using nvmtl_air_nir_compile() never probe Graphics ABI v2 symbols.
 * Graphics callers lazily probe the v2 symbols via dlsym() only when NVMTL_AIR_GRAPHICS_COMPILER=nir is active
 * and nvmtl_air_nir_compile_graphics() is called; loading an older v1-only dylib fails closed with
 * NVMTL_AIR_NIR_ERR_ABI and out->reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE without disturbing v1 compute. */

typedef struct {
    uint32_t stage;      /* NULLARC_AIR_NIR_STAGE_VERTEX (2) or NULLARC_AIR_NIR_STAGE_FRAGMENT (3) */
    uint32_t wave_size;  /* must be 32 (GFX11 Wave32 interlock) */
    uint32_t flags;      /* 0 or NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES */
    /* Wave 10 (W10-NM3): graphics binding layout caps (0 = contract default 8 buffers / 8 scalars / 32
     * texture+sampler slots). Validated by nvmtl_air_nir_gfx_layout_validate() and folded into the persistent
     * disk ISA cache key. */
    uint32_t max_buffers;
    uint32_t max_scalars;
    uint32_t max_texture_slots;
} nvmtl_air_nir_graphics_opts;

/* Wave 10 (W10-NM3): resolve effective graphics binding layout limits from `opts` (zero fields select the
 * GFX11 contract defaults). Returns 1 and fills *out_limits on success, 0 when a requested cap exceeds the
 * contract (max 8 / 8 / 32). Pure; no getenv, no dlopen. */
int nvmtl_air_nir_gfx_binding_limits_from_opts(const nvmtl_air_nir_graphics_opts *opts,
                                               nvmtl_air_nir_gfx_layout_limits *out_limits);

/* Pure selection rule for Graphics ABI v2 (no getenv, no dlopen). Returns 1 only when
 * graphics_compiler_env is exactly "nir". */
int nvmtl_air_nir_graphics_selected(const char *graphics_compiler_env);

/* Evaluate NVMTL_AIR_GRAPHICS_COMPILER in the current environment. Default OFF (0). Never calls dlopen. */
int nvmtl_air_nir_graphics_enabled(void);

/* Compile !air.vertex or !air.fragment AIR LLVM IR text through Graphics ABI v2.
 * When NVMTL_AIR_GRAPHICS_COMPILER is not "nir", returns NVMTL_AIR_NIR_ERR_NOT_SELECTED immediately without
 * calling dlopen or touching telemetry. On failure returns a negative NVMTL_AIR_NIR_ERR_*, leaves out->isa NULL,
 * and sets out->reason + out->diagnostic. On success the caller owns out->isa and must release it with
 * nvmtl_air_nir_graphics_result_free(out). */
int nvmtl_air_nir_compile_graphics(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                   nullarc_air_nir_graphics_result_t *out, char *err, size_t err_len);

/* Phase 15 extended graphics compile accepting optional in-memory Function Constant specializations. */
int nvmtl_air_nir_compile_graphics_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                      const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                      const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                      char *err, size_t err_len);

/* Wave 9A W9-NATIVE: pure selection rule for the Native Render G2 AIR -> NIR bridge (no getenv, no dlopen).
 * Returns 1 only when the env value is exact "1". Default OFF. */
int nvmtl_air_nir_g2_air_nir_selected(const char *g2_air_nir_env);

/* Evaluate NVMTL_RENDER_G2_AIR_NIR in the current environment. Default OFF (0). Never calls dlopen. */
int nvmtl_air_nir_g2_air_nir_enabled(void);

/* G2 bridge compile entry points: identical Graphics ABI v2 contract, sanity gate, disk ISA cache and
 * fail-closed guards as nvmtl_air_nir_compile_graphics(), but selected by NVMTL_AIR_GRAPHICS_COMPILER=nir OR
 * NVMTL_RENDER_G2_AIR_NIR=1. Every refusal returns a negative NVMTL_AIR_NIR_ERR_* with out->isa NULL. */
int nvmtl_air_nir_compile_graphics_g2(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                      nullarc_air_nir_graphics_result_t *out, char *err, size_t err_len);
int nvmtl_air_nir_compile_graphics_g2_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                         const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                         const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                         char *err, size_t err_len);

void nvmtl_air_nir_graphics_result_free(nullarc_air_nir_graphics_result_t *r);

/* Human-readable Graphics ABI v2 fail-closed reason name; never NULL. */
const char *nvmtl_air_nir_graphics_reason_name(uint32_t reason);

/* ---- Wave 15B (Item 264): Graphics AIR metadata binding map ----------------------------------------------------
 *
 * The Graphics ABI v2 result carries dense compiler slots (n_buffers, n_textures, n_samplers) but not the
 * Metal [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] binding indices the application binds. Air records those
 * as air.location_index. nvmtl_air_nir_parse_graphics_bindings() mirrors the front end's !air.vertex /
 * !air.fragment argument walk (ascending argument index order; threadgroup buffers skipped; unused texture and
 * sampler arguments skipped; Set-0 table slots in argument order) and fails closed on malformed or disagreeing
 * metadata. Unused !"air.arg_unused" buffer arguments still occupy a dense compiler slot in the Graphics ABI v2
 * layout (the compiled layout counts them), but buffer_unused_mask[b] marks such slots so the runtime can skip
 * Private mirror validation/acquisition and supply a safe placeholder BDA for a buffer the shader explicitly
 * never reads. Usage metadata that is missing, malformed or ambiguous fails closed as live (bit stays 0). */

typedef struct {
    uint32_t has_buffer_bindings; /* 1 when buffer_binding[] carries parsed Metal buffer indices */
    uint32_t n_buffers;           /* dense compiler buffer slots (0..n_buffers-1) */
    uint32_t buffer_unused_mask;  /* bit b: dense slot b is explicit !"air.arg_unused" (Metal binding optional) */
    uint32_t buffer_binding[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_param[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t buffer_span[NULLARC_AIR_NIR_MAX_BUFFERS];  /* specialized GPUPass live loads */
    uint32_t buffer_align[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t has_tex_slots;       /* 1 when tex_slots[] carries the parsed Set-0 T#/S# table order */
    uint32_t n_tex_slots;         /* == expected_n_textures + expected_n_samplers */
    nvmtl_air_nir_tex_slot tex_slots[NVMTL_AIR_NIR_MAX_TEX_SLOTS];
} nvmtl_air_nir_gfx_binding_map;

/* Recognize the strict gateway's specialized GPUPass text. */
int nvmtl_air_nir_is_guarded_gpupass(const char *ll);

/* Parse !air.vertex / !air.fragment metadata from `ll` and verify the parsed buffer/texture/sampler counts agree
 * with the compiled result (`expected_n_*`). `stage` must be NULLARC_AIR_NIR_STAGE_VERTEX or _FRAGMENT. Returns 1
 * on success with `out` filled; returns 0 fail-closed on missing/malformed metadata, out-of-range or duplicate
 * Metal binding indices, or any disagreement with the compiled counts. `err` receives a single-line reason. */
int nvmtl_air_nir_parse_graphics_bindings(const char *ll, uint32_t stage,
                                          uint32_t expected_n_buffers,
                                          uint32_t expected_n_textures,
                                          uint32_t expected_n_samplers,
                                          nvmtl_air_nir_gfx_binding_map *out,
                                          char *err, size_t err_len);

/* Wave 18C / Item 285: bounded per-stage buffer-slot usage metadata, parsed WITHOUT compiled-layout counts so the
 * G2 capture can precompute commit liveness before compilation. `out` uses the same dense compiler buffer slot
 * order and Metal index rules as nvmtl_air_nir_parse_graphics_bindings(); buffer_unused_mask marks only explicit,
 * unambiguous !"air.arg_unused" buffer arguments. Texture/sampler unused metadata is never reported here. Returns 1
 * when the metadata parsed cleanly; returns 0 (fail-closed "usage unknown => every bound slot is live") on
 * missing/malformed/ambiguous metadata or unsupported shapes. */
typedef struct {
    uint32_t has_buffer_bindings;
    uint32_t n_buffers;
    uint32_t buffer_unused_mask;
    uint32_t buffer_binding[NULLARC_AIR_NIR_MAX_BUFFERS];
} nvmtl_air_nir_gfx_buffer_usage;

int nvmtl_air_nir_parse_graphics_buffer_usage(const char *ll, uint32_t stage,
                                              nvmtl_air_nir_gfx_buffer_usage *out,
                                              char *err, size_t err_len);

/* Wave 19 / Item 294: strict presence check for the graphics entry-point argument metadata list (the shared
 * binding parser tolerates a missing argument child as an empty list). Used only by the capture-only buffer
 * binding diagnostic so a missing/malformed argument list fails closed without changing commit liveness. */
int nvmtl_air_nir_graphics_arg_list_present(const char *ll, uint32_t stage);

/* Wave 19 / Item 292: bounded per-stage live texture/sampler usage metadata, parsed WITHOUT compiled-layout
 * counts so the G2 capture can resolve a deferred sampled-texture shape rejection against the PS's declared
 * texture slots. Uses the same argument walk and Metal index rules as nvmtl_air_nir_parse_graphics_bindings();
 * unused !"air.arg_unused" texture/sampler arguments occupy no binding slot. Returns 1 with *tex_mask_out /
 * *samp_mask_out holding Metal [[texture(N)]] / [[sampler(N)]] bitmasks (bit N = slot N, valid 0..31), or 0
 * (fail-closed "usage unknown => every bound slot is live") on missing/malformed/unsupported metadata. */
int nvmtl_air_nir_parse_graphics_texture_usage(const char *ll, uint32_t stage,
                                               uint32_t *tex_mask_out,
                                               uint32_t *samp_mask_out,
                                               char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_LOADER_H */
