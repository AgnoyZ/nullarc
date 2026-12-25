/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_runtime.h - Native Render G1a (Item 166): Runtime Opt-In
 * Offscreen Wiring, Graphics ABI v2 VS/PS Compiler Hook, 5 GFX11 Hardware Invariant
 * Validators, Per-Encoder Metal Capture State, and Fail-Closed RADV Fallback Gate.
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit dependencies.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * STRICT DEFAULT-OFF FAIL-CLOSED CONTRACT
 *
 *   Native render execution is active ONLY when ALL of the following hold:
 *     1. NVMTL_NO_NATIVE_RENDER is NOT exact "1" (kill switch overrides everything).
 *     2. NVMTL_RENDER_BACKEND is exact "native" (unset / "radv" / "shadow" => RADV).
 *     3. NVMTL_RENDER_ALLOW_PROC is non-empty and explicitly contains the exact
 *        current process basename (comma-separated exact names; wildcards are refused).
 *   Any other combination leaves effective_mode == RADV and every render pass stays on
 *   the existing Vulkan/RADV path with zero behavioral change.
 *
 *   Optional NVMTL_RENDER_ALLOW_G1B exact "1" only affects classification tier; the
 *   G1a runtime offscreen path here always executes G1a archetypes only.
 */
#ifndef NVMTL_NATIVE_RENDER_G1_RUNTIME_H
#define NVMTL_NATIVE_RENDER_G1_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_native_render_g1_plan.h"
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_iosurface_vmidb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Environment Variable Names & Runtime Limits ---------------------------------------------------------------- */

#define NVMTL_G1_ENV_RENDER_BACKEND  "NVMTL_RENDER_BACKEND"
#define NVMTL_G1_ENV_ALLOW_PROC      "NVMTL_RENDER_ALLOW_PROC"
#define NVMTL_G1_ENV_KILL_SWITCH     "NVMTL_NO_NATIVE_RENDER"
#define NVMTL_G1_ENV_ALLOW_G1B       "NVMTL_RENDER_ALLOW_G1B"

#define NVMTL_G1_RUNTIME_MAX_NATIVE_BUFS   32u
#define NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES 32u
#define NVMTL_G1_RUNTIME_MAX_PIPELINES     64u
#define NVMTL_G1_RUNTIME_MAX_IB_DWORDS     16384u
#define NVMTL_G1_RUNTIME_SET0_SLOT_BYTES   64u
#define NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES 16384u
#define NVMTL_G1_RUNTIME_MAX_POISON        96u

/* GFX11 hardware invariants enforced by the runtime validators. */
#define NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0    0xBE8E010Cu /* first VS dword: s_mov_b32 s0, ... (ring_offsets prefix) */
#define NVMTL_G1_UNCONDITIONAL_DISCARD_DW  0x917E7E7Eu /* exec_lo = 0 discard marker forbidden in PS ISA */
#define NVMTL_G1_DB_SHADER_Z_ORDER_MASK    0x00000030u
#define NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE 0x00000010u /* EARLY_Z_THEN_LATE_Z (alpha_func=ALWAYS) */
#define NVMTL_G1_DB_SHADER_KILL_ENABLE     0x00000040u /* KILL_ENABLE iff shader has discard */
#define NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC 0x00020000u /* POS_FLOAT_LOCATION=2 (sample) GFX11 invariant */

/* ---- P5-2 (Item 173) WindowServer 2D Compositor Blend / Scissor / Format Helpers -------------------------------- */

/* Numeric values match <Metal/MTLRenderPipeline.h> so pure-C11 code stays framework-free. */
#define NVMTL_G1_MTL_BLEND_OP_ADD              0u
#define NVMTL_G1_MTL_BLEND_OP_SUBTRACT         1u
#define NVMTL_G1_MTL_BLEND_OP_REV_SUBTRACT     2u
#define NVMTL_G1_MTL_BLEND_OP_MIN              3u
#define NVMTL_G1_MTL_BLEND_OP_MAX              4u

#define NVMTL_G1_MTL_BLEND_ZERO                0u
#define NVMTL_G1_MTL_BLEND_ONE                 1u
#define NVMTL_G1_MTL_BLEND_SRC_COLOR           2u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_COLOR 3u
#define NVMTL_G1_MTL_BLEND_SRC_ALPHA           4u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA 5u
#define NVMTL_G1_MTL_BLEND_DST_COLOR           6u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_DST_COLOR 7u
#define NVMTL_G1_MTL_BLEND_DST_ALPHA           8u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_DST_ALPHA 9u
#define NVMTL_G1_MTL_BLEND_SRC_ALPHA_SAT       10u
#define NVMTL_G1_MTL_BLEND_CONST_COLOR         11u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_CONST_COL 12u
#define NVMTL_G1_MTL_BLEND_CONST_ALPHA         13u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_CONST_ALP 14u
#define NVMTL_G1_MTL_BLEND_SRC1_COLOR          15u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC1_COL  16u
#define NVMTL_G1_MTL_BLEND_SRC1_ALPHA          17u
#define NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC1_ALP  18u

/* Numeric values match <Metal/MTLRenderPipeline.h> MTLColorWriteMask:
 * None=0, Alpha=1, Blue=2, Green=4, Red=8, All=15. */
#define NVMTL_G1_MTL_WRITE_MASK_NONE           0x0u
#define NVMTL_G1_MTL_WRITE_MASK_ALPHA          0x1u
#define NVMTL_G1_MTL_WRITE_MASK_BLUE           0x2u
#define NVMTL_G1_MTL_WRITE_MASK_GREEN          0x4u
#define NVMTL_G1_MTL_WRITE_MASK_RED            0x8u
#define NVMTL_G1_MTL_WRITE_MASK_RGB            0xEu
#define NVMTL_G1_MTL_WRITE_MASK_ALL            0xFu

typedef enum {
    NVMTL_G1_COMP_BLEND_REPLACE = 0,        /* blendingEnabled == 0 */
    NVMTL_G1_COMP_BLEND_PREMUL_SRCOVER = 1, /* ONE, ONE_MINUS_SRC_ALPHA, ADD */
    NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA = 2, /* SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD (alpha ONE|SRC_ALPHA, ONE_MINUS_SRC_ALPHA) */
    NVMTL_G1_COMP_BLEND_ADDITIVE = 3,       /* ONE, ONE, ADD */
    NVMTL_G1_COMP_BLEND_UNSUPPORTED = 4,    /* fail-closed */
} nvmtl_g1_compositor_blend_mode;

typedef struct {
    int      blending_enabled;
    uint32_t rgb_op;
    uint32_t alpha_op;
    uint32_t src_rgb;
    uint32_t dst_rgb;
    uint32_t src_alpha;
    uint32_t dst_alpha;
    uint32_t mtl_write_mask; /* MTLColorWriteMask (R=8,G=4,B=2,A=1) */
    int      logic_op_enabled;
} nvmtl_g1_mtl_blend_desc;

typedef struct {
    nvmtl_g1_compositor_blend_mode mode;
    uint32_t cb_blend0_control; /* R_028780_CB_BLEND0_CONTROL */
    uint32_t cb_color_control;  /* R_028808_CB_COLOR_CONTROL (MODE=CB_NORMAL, ROP3=0xCC) */
    uint32_t sx_mrt0_blend_opt; /* R_028760_SX_MRT0_BLEND_OPT */
    uint32_t cb_target_mask;    /* R_028238_CB_TARGET_MASK (R=1,G=2,B=4,A=8 in nibble 0) */
} nvmtl_g1_compositor_blend_regs;

typedef struct {
    uint32_t x0, y0, x1, y1;              /* clamped coordinates within [0, rt_w] x [0, rt_h] */
    uint32_t pa_sc_generic_scissor_tl;    /* R_028240_PA_SC_GENERIC_SCISSOR_TL */
    uint32_t pa_sc_generic_scissor_br;    /* R_028244_PA_SC_GENERIC_SCISSOR_BR */
    int      is_empty;                    /* 1 iff x1 <= x0 || y1 <= y0 (zero-area no-op) */
} nvmtl_g1_compositor_scissor_regs;

typedef struct {
    uint32_t cb_color0_info;         /* R_028C70_CB_COLOR0_INFO */
    uint32_t sx_ps_downconvert;      /* R_028754_SX_PS_DOWNCONVERT */
    uint32_t sx_blend_opt_epsilon;   /* R_028758_SX_BLEND_OPT_EPSILON */
    int      is_srgb;                /* 1 for BGRA8_SRGB / RGBA8_SRGB, 0 for UNORM */
    int      is_bgra;                /* 1 for BGRA8_*, 0 for RGBA8_* */
} nvmtl_g1_compositor_cb0_format_regs;

/* Convert Metal MTLColorWriteMask (R=8,G=4,B=2,A=1) to GFX11 CB_TARGET_MASK nibble (R=1,G=2,B=4,A=8).
 * Fails closed (-1) if any bits outside 0xF are set. */
int nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(uint32_t mtl_write_mask, uint32_t *cb_target_mask_out);

/* Classify and encode exact GFX11 CB_BLEND0_CONTROL, CB_COLOR_CONTROL, SX_MRT0_BLEND_OPT, and
 * CB_TARGET_MASK for the WindowServer 2D hot subset. Fails closed (-1) on unsupported factors/ops
 * (dual-source, MIN/MAX, subtract, constant blend color, logic ops, invalid writeMask). */
int nvmtl_g1_runtime_encode_blend_state(const nvmtl_g1_mtl_blend_desc *desc,
                                        nvmtl_g1_compositor_blend_regs *out);

/* Clamp a Metal scissor rect safely to [0, rt_w] x [0, rt_h] without 32-bit overflow and encode
 * exact GFX11 PA_SC_GENERIC_SCISSOR_TL/BR. Marks out->is_empty=1 when the clamped rect has zero area. */
int nvmtl_g1_runtime_encode_scissor_regs(const nvmtl_g1_scissor *sc, uint32_t rt_w, uint32_t rt_h,
                                         nvmtl_g1_compositor_scissor_regs *out);

/* Validate and encode GFX11 CB_COLOR0_INFO + SX_PS_DOWNCONVERT + SX_BLEND_OPT_EPSILON for the
 * supported 8-bit 2D compositor formats (BGRA8Unorm, RGBA8Unorm, BGRA8Unorm_sRGB, RGBA8Unorm_sRGB).
 * Fails closed (-1) on any unsupported format. */
int nvmtl_g1_runtime_encode_cb0_format(nvmtl_g1_pixel_format fmt,
                                       uint32_t spi_shader_col_format,
                                       nvmtl_g1_compositor_cb0_format_regs *out);

/* ---- Runtime Gate ---------------------------------------------------------------------------------------------- */

typedef struct {
    nvmtl_g1_gate_config gate;
    int                  active;                   /* 1 iff strict opt-in contract is satisfied */
    char                 process[NVMTL_G1_MAX_PROC_NAME];
} nvmtl_g1_runtime_gate;

/* Pure gate parser (no getenv, no allocation). Applies the strict runtime contract on top of
 * nvmtl_g1_parse_gate_env(): active requires requested==NATIVE, effective==NATIVE, no kill switch,
 * valid allowlist, n_allowed_procs > 0, and process_allowed == 1. When inactive, forces
 * effective_mode=RADV and gate_refusal_mask |= NVMTL_G1_FB_GATE_DISABLED.
 * allow_g1b_env is exact "1" only. Returns 1 if active, 0 otherwise. */
int nvmtl_g1_runtime_parse_gate(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *allow_g1b_env,
                                nvmtl_g1_runtime_gate *out);

/* Configure the process-global runtime gate from explicit strings (tests / explicit overrides). */
void nvmtl_g1_runtime_configure(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *allow_g1b_env,
                                int reset_stats);

/* Evaluate the current process environment once and cache the result. Returns 0 or 1. */
int nvmtl_g1_runtime_init_from_env(void);

/* Invalidate the cached fast-path state (used by tests before reconfiguring). */
void nvmtl_g1_runtime_reset_cache(void);

/* Copy a thread-safe snapshot of the current gate configuration. */
void nvmtl_g1_runtime_gate_get(nvmtl_g1_runtime_gate *out);

/* Cached atomic fast path: -1 uninitialized, 0 disabled (default), 1 active. */
extern int nvmtl_g1_runtime_state_cached;

static inline int nvmtl_g1_runtime_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_g1_runtime_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_g1_runtime_init_from_env();
}

/* ---- Structured Telemetry Counters ------------------------------------------------------------------------------ */

typedef struct {
    uint64_t native_render_attempts;
    uint64_t native_render_hits;
    uint64_t native_render_fallbacks;
    uint64_t graphics_air_nir_attempts;
    uint64_t graphics_air_nir_hits;
    uint64_t graphics_air_nir_fallbacks;
    uint64_t fallback_reason_hist[NVMTL_G1_FB_REASON_COUNT];
} nvmtl_g1_runtime_stats;

void nvmtl_g1_runtime_stats_reset(void);
void nvmtl_g1_runtime_stats_get(nvmtl_g1_runtime_stats *out);
void nvmtl_g1_runtime_note_attempt_hit(void);
void nvmtl_g1_runtime_note_attempt_fallback(uint64_t fallback_mask);
/* Count one refused attempt before encode (e.g. transport open failure): increments attempts + fallbacks + hist. */
void nvmtl_g1_runtime_note_attempt_refusal(uint64_t fallback_mask);

/* Format all counters as "key=value ..." (always NUL-terminated). Returns bytes written. */
size_t nvmtl_g1_runtime_format_stats(const nvmtl_g1_runtime_stats *st, char *buf, size_t buf_len);

/* ---- Graphics ABI v2 Compiler Hook & Compiled Shader Metadata --------------------------------------------------- */

/* Wave 15B (Item 264): maximum texture/sampler table slots carried by the compiled-shader binding map. Must match
 * NVMTL_AIR_NIR_MAX_TEX_SLOTS from nvmtl_air_nir_loader.h (enforced with a static assert in the runtime TU). */
#define NVMTL_G1_MAX_TEX_SLOTS            32u
#define NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D 0u
#define NVMTL_G1_TEX_SLOT_KIND_SAMPLER    1u
/* Wave 17B (Item 269): GFX_TEX_EXT / linear T# opt-in kinds (mirror NVMTL_AIR_NIR_TEX_KIND_* values).
 * Admitted by the G2 compile/encode validators only when the loader's explicit opt-in token is active. */
#define NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY 2u
#define NVMTL_G1_TEX_SLOT_KIND_DEPTH_2D         5u

typedef struct {
    uint32_t kind;        /* NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D or _SAMPLER */
    uint32_t metal_index; /* Metal [[texture(N)]] / [[sampler(N)]] binding index */
} nvmtl_g1_tex_slot_binding;

typedef struct {
    uint8_t *isa;                      /* owned heap copy; freed by nvmtl_g1_runtime_compiled_shader_free() */
    uint32_t isa_bytes;
    uint32_t stage;                    /* NULLARC_AIR_NIR_STAGE_VERTEX (2) or FRAGMENT (3) */
    uint32_t wave_size;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgprs;
    uint32_t desc_table_sgpr_offset;
    uint32_t attr_ring_sgpr_offset;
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
    uint32_t spi_ps_input_cntl[NVMTL_G1_MAX_PS_INPUT_CNTL];
    uint32_t arg_abi;
    uint32_t arg_buffer_bytes;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    uint32_t has_base_instance_slot; /* Wave 17B: compiled result declares a base_instance USER_DATA slot */
    /* Wave 15B (Item 264): binding map parsed from real !air.vertex / !air.fragment metadata. has_binding_map == 0
     * for injectable test-hook synthetic shaders, which keep the legacy dense identity slot mapping. */
    uint32_t has_binding_map;
    uint32_t buffer_unused_mask; /* Item 285: bit b: dense slot b is explicit !"air.arg_unused" (optional) */
    uint32_t buffer_binding[NULLARC_AIR_NIR_MAX_BUFFERS]; /* dense compiler slot -> Metal [[buffer(N)]] index */
    uint32_t tex_slot_count;                              /* 0..NVMTL_G1_MAX_TEX_SLOTS */
    nvmtl_g1_tex_slot_binding tex_slots[NVMTL_G1_MAX_TEX_SLOTS]; /* Set-0 table order -> Metal binding index */
} nvmtl_g1_runtime_compiled_shader;

/* Offline-test injectable compiler hook. Return 0 on success with out->isa malloc'd (freed by free()).
 * When NULL, the default hook calls nvmtl_air_nir_compile_graphics() (Graphics ABI v2). */
typedef int (*nvmtl_g1_runtime_gfx_compile_fn)(const char *air, uint32_t stage, int allow_textures,
                                               nvmtl_g1_runtime_compiled_shader *out, void *ctx);

void nvmtl_g1_runtime_set_graphics_compiler_hook(nvmtl_g1_runtime_gfx_compile_fn fn, void *ctx);
void nvmtl_g1_runtime_compiled_shader_free(nvmtl_g1_runtime_compiled_shader *s);

/* Compile AIR text for VS/PS through the hook, update graphics_air_nir_* telemetry, and enforce
 * stage-specific GFX11 hardware invariants. Returns 0 on success, -1 on fail-closed refusal. */
int nvmtl_g1_runtime_compile_graphics_air(const char *air, uint32_t stage, int allow_textures,
                                          nvmtl_g1_runtime_compiled_shader *out);

/* Wave 9A W9-NATIVE: compile AIR text directly through the Graphics ABI v2 loader, bypassing the injectable
 * test hook. When allow_g2_air_nir is non-zero, the loader admits NVMTL_RENDER_G2_AIR_NIR=1 in addition to
 * NVMTL_AIR_GRAPHICS_COMPILER=nir. Enforces the same GFX11 NGG-VS/PS invariants and graphics_air_nir_*
 * telemetry; returns 0 on success, -1 on any fail-closed refusal. */
int nvmtl_g1_runtime_compile_graphics_air_direct(const char *air, uint32_t stage, int allow_textures,
                                                 int allow_g2_air_nir,
                                                 nvmtl_g1_runtime_compiled_shader *out);

/* Wave 16 W16-NM3 (Item 266): additive function-constant forwarding wrapper through the direct Graphics ABI v2
 * loader (`nvmtl_air_nir_compile_graphics[_g2]_ex`). Passing NULL/0/NULL is identical to the direct entry point.
 * Non-empty FC specs require the loader's NVMTL_AIR_COMPILER_FC=1 / _PHASE15=1 gate; any refusal returns -1. */
int nvmtl_g1_runtime_compile_graphics_air_fc(const char *air, uint32_t stage, int allow_textures,
                                             int allow_g2_air_nir,
                                             const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                             const char *fc_spec_str,
                                             nvmtl_g1_runtime_compiled_shader *out);

/* Pure FC opt-in gate mirror: exact "1" in NVMTL_AIR_COMPILER_FC or NVMTL_AIR_COMPILER_PHASE15 only. */
int nvmtl_g1_runtime_fc_optin_enabled(const char *fc_env, const char *phase15_env);

/* Thread-local diagnostic for the most recent G1/direct Graphics ABI v2 compile failure (never NULL, "" if none). */
const char *nvmtl_g1_runtime_last_compile_error(void);

/* ---- GFX11 Hardware Invariant Validators ------------------------------------------------------------------------ */

/* SPI_PS_INPUT_ENA/ADDR Mesa invariant (PERSP/LINEAR/STIPPLE non-zero; POS_W requires PERSP). */
int nvmtl_g1_runtime_spi_ps_input_valid(uint32_t v);

/* GE_PC_ALLOC derived from VS RSRC4.LATE_ALLOC_GS: 0 when late_alloc==0, else 0x1FF. */
int nvmtl_g1_runtime_expected_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t *out);

/* Validate VS metadata + NGG-VS s[0:1] prefix + endpgm + scratch/attr-ring invariants.
 * Returns 0 when valid; on failure returns -1 and sets *err to a static diagnostic. */
int nvmtl_g1_runtime_validate_vs(const nvmtl_g1_runtime_compiled_shader *vs, const char **err);

/* Validate PS metadata + alpha_func=ALWAYS invariants (KILL_ENABLE iff has_discard,
 * Z_ORDER=EARLY_Z_THEN_LATE_Z, no unconditional discard dword, SPI_PS_INPUT_ENA/ADDR). */
int nvmtl_g1_runtime_validate_ps(const nvmtl_g1_runtime_compiled_shader *ps, const char **err);

/* Standalone RELEASE_MEM packet-walker: every PWS_ENABLE RELEASE_MEM must have w2..w7 == 0;
 * any 64-bit fence RELEASE_MEM (!PWS, DATA_SEL=64BIT) must be a separate packet preceded by a
 * PWS RELEASE_MEM + PWS ACQUIRE_MEM. Returns 0 valid, -1 invalid. */
int nvmtl_g1_runtime_check_release_mem_split(const uint32_t *ib, size_t ndw, const char **err);

/* Full emitted-IB invariant walk: GE_PC_ALLOC derived from vs->rsrc4 on every write,
 * SPI_PS_INPUT_ENA/ADDR values valid, VS/PS shader VAs 256B-aligned, split RELEASE_MEM.
 * Returns 0 valid, -1 invalid. */
int nvmtl_g1_runtime_validate_ib_invariants(const uint32_t *ib, size_t ndw,
                                            const nvmtl_g1_exec_vs_shader *vs,
                                            const nvmtl_g1_exec_ps_shader *ps,
                                            const char **err);

/* ---- IOSurface -> VMID-B Import Cache Binding (Wave 7A / P10-3a) ----------------------------------------------- */

/* Attach or detach the process-global IOSurface -> VMID-B import cache used by
 * nvmtl_g1_runtime_capture_set_color0() and nvmtl_g1_runtime_capture_set_frag_texture().
 * Default is NULL (fail-closed sanitization of synthetic linear IOSurface VAs to 0). */
void nvmtl_g1_runtime_set_iosurface_vmidb_cache(nvmtl_iosurface_vmidb_cache *cache);
nvmtl_iosurface_vmidb_cache *nvmtl_g1_runtime_get_iosurface_vmidb_cache(void);

/* ---- Per-Encoder Metal Capture State (Offscreen G1a) ------------------------------------------------------------ */

typedef struct nvmtl_g1_runtime_capture nvmtl_g1_runtime_capture;

nvmtl_g1_runtime_capture *nvmtl_g1_runtime_capture_create(void);
void nvmtl_g1_runtime_capture_destroy(nvmtl_g1_runtime_capture *cap);

/* Optional per-capture IOSurface VMID-B cache override (takes precedence over process-global cache). */
void nvmtl_g1_runtime_capture_set_iosurface_vmidb_cache(nvmtl_g1_runtime_capture *cap,
                                                        nvmtl_iosurface_vmidb_cache *cache);

void nvmtl_g1_runtime_capture_set_pass_info(nvmtl_g1_runtime_capture *cap,
                                            uint32_t color_attachment_count,
                                            int has_depth_attachment,
                                            int has_stencil_attachment,
                                            int has_custom_sample_positions,
                                            uint32_t rt_width,
                                            uint32_t rt_height,
                                            uint32_t rt_array_length,
                                            int has_visibility_buf,
                                            int has_prior_radv_encoder);
void nvmtl_g1_runtime_capture_set_color0(nvmtl_g1_runtime_capture *cap,
                                         const nvmtl_g1_color_attachment_desc *ca0);
void nvmtl_g1_runtime_capture_set_pipeline(nvmtl_g1_runtime_capture *cap,
                                           const nvmtl_g1_pipeline_desc *pipe,
                                           const char *vs_air,
                                           const char *ps_air);
/* Extended P5-2 pipeline setter that also carries the exact Metal color-attachment blend
 * descriptor and per-channel writeMask (supporting Additive, Straight Alpha, Premultiplied
 * SrcOver, Replace, and partial writeMask while failing closed on unsupported blend ops/factors). */
void nvmtl_g1_runtime_capture_set_pipeline_blend(nvmtl_g1_runtime_capture *cap,
                                                 const nvmtl_g1_pipeline_desc *pipe,
                                                 const nvmtl_g1_mtl_blend_desc *blend_desc,
                                                 const char *vs_air,
                                                 const char *ps_air);
void nvmtl_g1_runtime_capture_set_depth_stencil(nvmtl_g1_runtime_capture *cap,
                                                int depth_test, int depth_write, int stencil_active);
void nvmtl_g1_runtime_capture_set_viewport(nvmtl_g1_runtime_capture *cap,
                                           const nvmtl_g1_viewport *vp);
void nvmtl_g1_runtime_capture_set_scissor(nvmtl_g1_runtime_capture *cap,
                                          const nvmtl_g1_scissor *sc);
void nvmtl_g1_runtime_capture_set_blend_color(nvmtl_g1_runtime_capture *cap,
                                              const float rgba[4]);
void nvmtl_g1_runtime_capture_set_raster_flags(nvmtl_g1_runtime_capture *cap,
                                               int line_fill_mode, int depth_bias_enabled);
void nvmtl_g1_runtime_capture_set_frag_texture(nvmtl_g1_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_surface_desc *surf);
void nvmtl_g1_runtime_capture_set_frag_sampler(nvmtl_g1_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_sampler_desc *samp);
void nvmtl_g1_runtime_capture_set_vertex_buffer(nvmtl_g1_runtime_capture *cap,
                                                uint32_t slot,
                                                uint64_t va_b, uint64_t va_a,
                                                void *native_buf, uint64_t size, uint64_t offset);
void nvmtl_g1_runtime_capture_set_fragment_buffer(nvmtl_g1_runtime_capture *cap,
                                                  uint32_t slot,
                                                  uint64_t va_b, uint64_t va_a,
                                                  void *native_buf, uint64_t size, uint64_t offset);
void nvmtl_g1_runtime_capture_note_visibility_or_counter(nvmtl_g1_runtime_capture *cap,
                                                         int is_visibility, int is_counter);
void nvmtl_g1_runtime_capture_note_store_action0(nvmtl_g1_runtime_capture *cap,
                                                 nvmtl_g1_store_action store_action);
void nvmtl_g1_runtime_capture_note_ineligible(nvmtl_g1_runtime_capture *cap, uint64_t fallback_mask);
void nvmtl_g1_runtime_capture_add_native_buf(nvmtl_g1_runtime_capture *cap,
                                             void *native_buf, uint64_t va, uint64_t size);
void nvmtl_g1_runtime_capture_record_draw(nvmtl_g1_runtime_capture *cap,
                                          nvmtl_g1_prim_type prim_type,
                                          int indexed, int indirect,
                                          uint32_t vertex_or_index_count,
                                          uint32_t instance_count,
                                          uint64_t index_buf_va, uint64_t index_buf_vmid_a,
                                          uint64_t vertex_start, uint64_t base_instance);
void nvmtl_g1_runtime_capture_end(nvmtl_g1_runtime_capture *cap);

/* Helpers used by the Metal encoder hooks. */
void nvmtl_g1_runtime_capture_frag_tex_stats(const nvmtl_g1_runtime_capture *cap,
                                             uint32_t *n_textures_out, int *has_mask_out);
int nvmtl_g1_runtime_capture_has_draws(const nvmtl_g1_runtime_capture *cap);
uint64_t nvmtl_g1_runtime_capture_ineligible_mask(const nvmtl_g1_runtime_capture *cap);
uint32_t nvmtl_g1_runtime_capture_native_buf_count(const nvmtl_g1_runtime_capture *cap);
int nvmtl_g1_runtime_capture_native_buf_at(const nvmtl_g1_runtime_capture *cap, uint32_t idx,
                                           void **native_buf, uint64_t *va, uint64_t *size);
/* Inspect active refcounted IOSurface VMID-B leases pinned by this capture (so async submits can
 * retain them across GPU flight and release them on EOP completion). */
uint32_t nvmtl_g1_runtime_capture_iosurface_lease_count(const nvmtl_g1_runtime_capture *cap);
int nvmtl_g1_runtime_capture_iosurface_lease_at(const nvmtl_g1_runtime_capture *cap, uint32_t idx,
                                                nvmtl_iosurface_vmidb_cache **cache_out,
                                                nvmtl_iosurface_vmidb_lease *lease_out);

/* Inspect color attachment 0 geometry/load-action and redirect its VMID-B VA onto an isolated
 * shadow-diff render target BO (only succeeds when color0 already has a valid nonzero VMID-B VA). */
int nvmtl_g1_runtime_capture_color0_info(const nvmtl_g1_runtime_capture *cap,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *row_pitch_out,
                                         uint64_t *alloc_bytes_out,
                                         nvmtl_g1_pixel_format *fmt_out,
                                         nvmtl_g1_load_action *load_action_out,
                                         uint64_t *vmid_b_va_out);
int nvmtl_g1_runtime_capture_override_color0_va(nvmtl_g1_runtime_capture *cap,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes);
/* Collect VMID A poison ranges (render target, sampled textures, bound buffers) for the submit.
 * Returns number of entries written, or -1 when more than max entries are required. */
int nvmtl_g1_runtime_capture_poison(const nvmtl_g1_runtime_capture *cap,
                                    uint64_t *va, uint64_t *size, uint32_t max);

/* Inspect the active render target and sampled fragment texture VMID B ranges (used by the
 * unified multi-pass coordinator for RT-to-texture dependency tracking and feedback-loop checks). */
typedef struct {
    uint64_t rt_va;
    uint64_t rt_bytes;
    uint32_t rt_width;
    uint32_t rt_height;
    uint32_t rt_pitch_bytes;
    nvmtl_g1_pixel_format rt_format;
    int      has_depth;
    int      has_stencil;
    uint32_t sampled_count;
    uint64_t sampled_va[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint64_t sampled_bytes[NVMTL_G1_MAX_DRAWS_PER_PASS];
} nvmtl_g1_runtime_surface_usage;

int nvmtl_g1_runtime_capture_surface_usage(const nvmtl_g1_runtime_capture *cap,
                                           nvmtl_g1_runtime_surface_usage *out);

/* ---- Encode & Submit Bridge ------------------------------------------------------------------------------------ */

typedef struct {
    /* Register compiled ISA bytes in the VMID B arena and return its 256B-aligned GPU VA. Return 0 on success. */
    int (*register_isa)(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va);
    /* Allocate a GFX11 graphics scratch BO (256B aligned) >= bytes_per_wave * waves. Return 0 on success. */
    int (*alloc_scratch)(void *ctx, uint32_t bytes_per_wave, uint32_t waves,
                         uint64_t *out_va, uint32_t *out_bytes);
    /* Allocate an optional zeroed fence BO. Return 0 on success. May be NULL when fence_va is unused. */
    int (*alloc_zero_bo)(void *ctx, uint32_t bytes, uint64_t *out_va);
    /* Submit the raw pre-validated IB (already includes the two 0xFFFF1000 tail NOPs) on IP_GFX. Return 0 on success. */
    int (*submit_ib)(void *ctx, const uint32_t *ib, uint32_t dwords,
                     const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                     uint64_t *out_seqno);
    void *ctx;

    uint64_t attr_ring_va;
    uint32_t attr_ring_bytes;

    uint64_t set0_va;
    void    *set0_cpu_buf;
    size_t   set0_cap;

    uint64_t fence_va;
    uint64_t fence_seq;
} nvmtl_g1_runtime_submit_io;

typedef struct {
    uint64_t               seqno;
    uint32_t               ib_dwords;
    uint32_t               draws_emitted;
    uint32_t               set0_bytes_written;
    nvmtl_g1_exec_result   exec;
    nvmtl_g1_pass_verdict  verdict;
} nvmtl_g1_runtime_submit_result;

/* Encode a G1a offscreen pass into a caller-owned PM4 IB buffer WITHOUT submitting it or
 * appending the two tail NOPs. Used by the unified multi-pass coordinator (Item 179 / P6-2)
 * so G1 2D and G2 3D passes can be chained inside one command buffer with inter-pass barriers.
 * Does NOT mutate G1 attempt/hit/fallback counters; caller tracks multi-pass telemetry.
 * On failure, writes *fail_mask_out (if non-NULL) and returns -1. */
int nvmtl_g1_runtime_encode_pass_ib(const nvmtl_g1_runtime_capture *cap,
                                    const nvmtl_g1_runtime_submit_io *io,
                                    uint32_t *ib_out,
                                    size_t ib_cap_dw,
                                    size_t *ib_ndw_out,
                                    nvmtl_g1_runtime_submit_result *res_out,
                                    uint64_t *fail_mask_out);

/* Compile VS/PS AIR via Graphics ABI v2, enforce all 5 GFX11 invariants, encode the G1a offscreen pass
 * through nvmtl_g1_exec_encode_pass(), re-validate the emitted IB invariants, append the two tail NOPs,
 * and submit via io->submit_ib(). Any refusal updates telemetry and returns -1 with zero GPU submission. */
int nvmtl_g1_runtime_encode_and_submit(const nvmtl_g1_runtime_capture *cap,
                                       const nvmtl_g1_runtime_submit_io *io,
                                       nvmtl_g1_runtime_submit_result *res_out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G1_RUNTIME_H */
