/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g2_runtime.h - Native Render G2 (Item 171): Runtime Opt-In
 * Offscreen Wiring for 3D Metal passes (VBO/IBO + D32F/D32F_S8 Depth/Stencil +
 * MRT0/MRT1 + Metal API 3D Probe integration).
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit dependencies.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * STRICT DEFAULT-OFF FAIL-CLOSED CONTRACT
 *
 *   Native Render G2 is active ONLY when ALL of the following hold:
 *     1. NVMTL_NO_NATIVE_RENDER is NOT exact "1" (kill switch overrides everything).
 *     2. NVMTL_RENDER_BACKEND is exact "native" (unset / "radv" / "shadow" => RADV).
 *     3. NVMTL_RENDER_ALLOW_PROC is non-empty and explicitly contains the exact
 *        current process basename (comma-separated exact names; wildcards are refused).
 *     4. NVMTL_RENDER_G2 is exact "1" (or alias NVMTL_RENDER_G2_ENABLE is exact "1").
 *        G2 is independently OFF even when G1 is enabled so G1 2D and G2 3D can be
 *        validated and bisected separately.
 *   Any other combination leaves effective_mode == RADV and every render pass stays on
 *   the existing Vulkan/RADV path with zero behavioral change.
 *
 *   G2 extends G1 with 3D-only state:
 *     - VBO BDA (device const Vertex* in USER_DATA_GS[0:1]) + UInt16/UInt32 IBO
 *       (PKT3_DRAW_INDEX_2 + R_03090C_VGT_INDEX_TYPE via SET_UCONFIG_REG_INDEX idx=2),
 *     - D32F / D32F_S8 / D16 depth/stencil with GFX11 DB SW_64KB_Z_X (24) + 64 KiB-aligned
 *       DB VAs (linear SW_MODE=0 / unaligned / combined interleaved D32F_S8 fail closed),
 *     - Up to 4 color render targets (MRT0..MRT3, CB_COLOR0..3), per-RT blend/write-mask and
 *       per-RT G0 solid clears for 1x RGBA8/BGRA8 (UNORM+sRGB), R8, RG8, RGBA16F, RGBA32F,
 *     - Cull mode, front-facing winding, depth compare/write, stencil compare/ops/refs/
 *       masks, depth clip clamp, depth/color store actions and clear values,
 *     - Wave 16 W16-NM2: expanded vertex-format matrix, 2D-array/depth/extra sampled T#s with
 *       compare samplers, LineStrip, 256 draws / 128 pipelines / 1024-entry shader pool.
 *
 *   Anything outside the supported 3D subset (4x MSAA, resolve actions, indirect draws,
 *   tessellation/geometry/mesh, dual-source blend, depth bias, framebuffer fetch, storage
 *   writes, invalid state, missing native VMID B backing) fails closed back to RADV with an
 *   explicit telemetry reject counter.
 */
#ifndef NVMTL_NATIVE_RENDER_G2_RUNTIME_H
#define NVMTL_NATIVE_RENDER_G2_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Environment Variable Names & Runtime Limits ---------------------------------------------------------------- */

#define NVMTL_G2_ENV_RENDER_G2        "NVMTL_RENDER_G2"
#define NVMTL_G2_ENV_RENDER_G2_ENABLE "NVMTL_RENDER_G2_ENABLE"
/* Wave 9A W9-NATIVE: explicit opt-in for the Stage 3 AIR -> NIR Graphics ABI v2 bridge inside the G2 runtime.
 * Default OFF (unset or any value != exact "1"): the existing Graphics ABI v2 hook path is untouched. */
#define NVMTL_G2_ENV_AIR_NIR          "NVMTL_RENDER_G2_AIR_NIR"
/* Wave 11 W11-NM3: opt-in refusal diagnostic log (exact "1" emits structured G2 refusal mask + loader error
 * string without requiring DYLD_INSERT_LIBRARIES). Default OFF. */
#define NVMTL_G2_ENV_LOG              "NVMTL_RENDER_G2_LOG"

#define NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS    4u   /* Wave 16 W16-NM2: MRT0..MRT3 */
#define NVMTL_G2_RUNTIME_MAX_PIPELINES        128u /* Wave 16 W16-NM2: raised 32 -> 128 */
/* Wave 18B (Item 272): capture vertex/fragment buffer slots to Metal breadth (indices 0..31; Metal allows
 * 0..30). The compact G2 BDA slot cap (NVMTL_G2_MAX_BUFFER_SLOTS = 8) still applies to declared bindings. */
#define NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS   32u
#define NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS 32u
/* Wave 19 / Item 294: captured Metal storage class for a bound VS/PS buffer slot (reported by the capture-only
 * binding diagnostic; never used for validation/commit decisions). 0 = not captured (fall back to flags). */
#define NVMTL_G2_BUF_STORAGE_UNKNOWN 0u
#define NVMTL_G2_BUF_STORAGE_SHARED  1u
#define NVMTL_G2_BUF_STORAGE_MANAGED 2u
#define NVMTL_G2_BUF_STORAGE_PRIVATE 3u
/* Wave 18B (Item 272): MTLVertexDescriptor layout slots (Metal bufferIndex 0..30). Active layouts are
 * remapped to compact G2 slots 0..7 at encode/compile validation time. */
#define NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS   31u
#define NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES    8u
#define NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS    8u
/* Wave 17 W17-NM2 (Item 269): total Set-0 T#/S# table slots (8 T# + 8 S# = 16 slots x 32B = 512B). */
#define NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS       (NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES + NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS)
#define NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS     NVMTL_G2_MAX_VERTEX_ATTRS
#define NVMTL_G2_RUNTIME_VIN_TABLE_BYTES      512u  /* 32 entries x 16 bytes ({u64 va; u32 stride; u32 offset}) */
#define NVMTL_G2_RUNTIME_VBO_TABLE_BYTES      128u  /* 8 V# descriptors x 16 bytes */
#define NVMTL_G2_RUNTIME_MAX_IOSURF_LEASES    32u
#define NVMTL_G2_RUNTIME_MAX_NATIVE_BUFS      32u
#define NVMTL_G2_RUNTIME_MAX_POISON           96u
#define NVMTL_G2_RUNTIME_MAX_IB_DWORDS        32768u
#define NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES 384u
#define NVMTL_G2_RUNTIME_SPI_BARYC_CNTL       0x00020000u
#define NVMTL_G2_RUNTIME_ISA_VA_ALIGN         NVMTL_G1_ISA_VA_ALIGN

/* Raw Metal enum values captured by the Objective-C layer (zero Metal dependency here). */
#define NVMTL_G2_MTL_PRIM_POINT               0u
#define NVMTL_G2_MTL_PRIM_LINE                1u
#define NVMTL_G2_MTL_PRIM_LINE_STRIP          2u
#define NVMTL_G2_MTL_PRIM_TRIANGLE            3u
#define NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP      4u

#define NVMTL_G2_MTL_INDEX_UINT16             0u
#define NVMTL_G2_MTL_INDEX_UINT32             1u

#define NVMTL_G2_MTL_LOAD_DONT_CARE           0u
#define NVMTL_G2_MTL_LOAD_LOAD                1u
#define NVMTL_G2_MTL_LOAD_CLEAR               2u

#define NVMTL_G2_MTL_STORE_DONT_CARE          0u
#define NVMTL_G2_MTL_STORE_STORE              1u
#define NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE 2u
#define NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE 3u

#define NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM             10u
#define NVMTL_G2_MTL_PIXEL_FORMAT_R8_UINT              13u
#define NVMTL_G2_MTL_PIXEL_FORMAT_R16_FLOAT            25u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM            30u
#define NVMTL_G2_MTL_PIXEL_FORMAT_R32_UINT             53u
#define NVMTL_G2_MTL_PIXEL_FORMAT_R32_SINT             54u
#define NVMTL_G2_MTL_PIXEL_FORMAT_R32_FLOAT            55u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RG16_FLOAT           65u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM          70u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB     71u
#define NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM          80u
#define NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB     81u
#define NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM        94u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT         115u
#define NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT         125u
#define NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM        250u
#define NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT        252u
#define NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8             253u
#define NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8 255u
#define NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8 260u

/* Raw Metal compare/stencil/blend enum values (validated by the runtime). */
#define NVMTL_G2_MTL_CMP_NEVER                0u
#define NVMTL_G2_MTL_CMP_LESS                 1u
#define NVMTL_G2_MTL_CMP_EQUAL                2u
#define NVMTL_G2_MTL_CMP_LEQUAL               3u
#define NVMTL_G2_MTL_CMP_GREATER              4u
#define NVMTL_G2_MTL_CMP_NOTEQUAL             5u
#define NVMTL_G2_MTL_CMP_GEQUAL               6u
#define NVMTL_G2_MTL_CMP_ALWAYS               7u
#define NVMTL_G2_MTL_STENCIL_KEEP             0u
#define NVMTL_G2_MTL_STENCIL_ZERO             1u
#define NVMTL_G2_MTL_STENCIL_REPLACE          2u
#define NVMTL_G2_MTL_STENCIL_INCR_CLAMP       3u
#define NVMTL_G2_MTL_STENCIL_DECR_CLAMP       4u
#define NVMTL_G2_MTL_STENCIL_INVERT           5u
#define NVMTL_G2_MTL_STENCIL_INCR_WRAP        6u
#define NVMTL_G2_MTL_STENCIL_DECR_WRAP        7u

#define NVMTL_G2_MTL_WINDING_CW               0u
#define NVMTL_G2_MTL_WINDING_CCW              1u

#define NVMTL_G2_MTL_CULL_NONE                0u
#define NVMTL_G2_MTL_CULL_FRONT               1u
#define NVMTL_G2_MTL_CULL_BACK                2u

#define NVMTL_G2_MTL_CLIP_CLIP                0u
#define NVMTL_G2_MTL_CLIP_CLAMP               1u

/* Raw Metal MTLVertexFormat values supported by G2 vertex descriptors (Wave 10 / Wave 11 / Wave 16). */
#define NVMTL_G2_MTL_VFMT_UCHAR2              1u
#define NVMTL_G2_MTL_VFMT_UCHAR3              2u
#define NVMTL_G2_MTL_VFMT_UCHAR4              3u
#define NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED   7u
#define NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED   8u
#define NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED   9u
#define NVMTL_G2_MTL_VFMT_USHORT2             13u
#define NVMTL_G2_MTL_VFMT_USHORT3             14u
#define NVMTL_G2_MTL_VFMT_USHORT4             15u
#define NVMTL_G2_MTL_VFMT_SHORT2              16u
#define NVMTL_G2_MTL_VFMT_SHORT3              17u
#define NVMTL_G2_MTL_VFMT_SHORT4              18u
#define NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED  19u
#define NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED  20u
#define NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED  21u
#define NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED   22u
#define NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED   23u
#define NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED   24u
#define NVMTL_G2_MTL_VFMT_HALF2               25u
#define NVMTL_G2_MTL_VFMT_HALF3               26u
#define NVMTL_G2_MTL_VFMT_HALF4               27u
#define NVMTL_G2_MTL_VFMT_FLOAT               28u
#define NVMTL_G2_MTL_VFMT_FLOAT2              29u
#define NVMTL_G2_MTL_VFMT_FLOAT3              30u
#define NVMTL_G2_MTL_VFMT_FLOAT4              31u
#define NVMTL_G2_MTL_VFMT_INT                 32u
#define NVMTL_G2_MTL_VFMT_INT2                33u
#define NVMTL_G2_MTL_VFMT_INT3                34u
#define NVMTL_G2_MTL_VFMT_INT4                35u
#define NVMTL_G2_MTL_VFMT_UINT                36u
#define NVMTL_G2_MTL_VFMT_UINT2               37u
#define NVMTL_G2_MTL_VFMT_UINT3               38u
#define NVMTL_G2_MTL_VFMT_UINT4               39u
/* Raw Metal MTLVertexStepFunction values. */
#define NVMTL_G2_MTL_VSTEP_PER_VERTEX         1u
#define NVMTL_G2_MTL_VSTEP_PER_INSTANCE       2u

/* Raw Metal MTLTextureType values used by the opt-in G2 depth/MSAA surface backing planner. */
#define NVMTL_G2_MTL_TEX_TYPE_2D              2u
#define NVMTL_G2_MTL_TEX_TYPE_2D_ARRAY        3u
#define NVMTL_G2_MTL_TEX_TYPE_2D_MULTISAMPLE  4u
/* Wave 17 integration (Item 269): bounded linear 2D-array VMID-B backing / sampled texture cap (layers). */
#ifndef NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS
#define NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS     8u
#endif

/* Maximum per-texture VMID-B backing bytes for opt-in G2 depth/MSAA surfaces (64 MiB). */
#define NVMTL_G2_SURFACE_BACKING_MAX_BYTES    (64ull * 1024ull * 1024ull)

/* ---- Fail-Closed Fallback Reason Bitmask ------------------------------------------------------------------------ */

typedef enum {
    NVMTL_G2_FB_BIT_GATE_OFF = 0,                 /* G2 opt-in gate inactive (or kill switch / backend != native) */
    NVMTL_G2_FB_BIT_DEPTH_UNALIGNED_OR_LINEAR = 1,/* DB VA unaligned/<64KiB, SW_MODE!=24, or combined D32F_S8 */
    NVMTL_G2_FB_BIT_UNSUPPORTED_MRT = 2,          /* 0 or >2 color attachments */
    NVMTL_G2_FB_BIT_UNSUPPORTED_FORMAT = 3,       /* Unsupported color/depth/stencil pixel format */
    NVMTL_G2_FB_BIT_UNSUPPORTED_STATE = 4,        /* Unsupported 3D state (clear/resolve/MSAA/textures/tess/etc.) */
    NVMTL_G2_FB_BIT_SHADER_COMPILE_REJECT = 5,    /* Graphics ABI v2 compiler hook refusal / missing shader */
    NVMTL_G2_FB_BIT_INVARIANT_REJECT = 6,         /* GFX11 hardware invariant validator rejection */
    NVMTL_G2_FB_BIT_NULL_OR_MALFORMED = 7,        /* Null descriptor, zero draws, draw/poison overflow */
    NVMTL_G2_FB_BIT_IO_OR_SUBMIT = 8,             /* ISA register / scratch alloc / raw IB submit failure */
    NVMTL_G2_FB_BIT_UNSUPPORTED_TEXTURE = 9,      /* Fragment texture/sampler descriptor/tiling/VMID-B refusal */
    NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA = 10,        /* Unsupported MSAA sample count / depth parity */
    NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE = 11,     /* Invalid/unsupported MSAA resolve action/target */
    NVMTL_G2_FB_BIT_UNSUPPORTED_CLEAR = 12,       /* Invalid/unsupported clear action/value/target */
    NVMTL_G2_FB_REASON_COUNT = 13
} nvmtl_g2_fallback_bit;

#define NVMTL_G2_FB_NONE                        (0ull)
#define NVMTL_G2_FB_GATE_OFF                    (1ull << NVMTL_G2_FB_BIT_GATE_OFF)
#define NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR   (1ull << NVMTL_G2_FB_BIT_DEPTH_UNALIGNED_OR_LINEAR)
#define NVMTL_G2_FB_UNSUPPORTED_MRT             (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_MRT)
#define NVMTL_G2_FB_UNSUPPORTED_FORMAT          (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_FORMAT)
#define NVMTL_G2_FB_UNSUPPORTED_STATE           (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_STATE)
#define NVMTL_G2_FB_SHADER_COMPILE_REJECT       (1ull << NVMTL_G2_FB_BIT_SHADER_COMPILE_REJECT)
#define NVMTL_G2_FB_INVARIANT_REJECT            (1ull << NVMTL_G2_FB_BIT_INVARIANT_REJECT)
#define NVMTL_G2_FB_NULL_OR_MALFORMED           (1ull << NVMTL_G2_FB_BIT_NULL_OR_MALFORMED)
#define NVMTL_G2_FB_IO_OR_SUBMIT                (1ull << NVMTL_G2_FB_BIT_IO_OR_SUBMIT)
#define NVMTL_G2_FB_UNSUPPORTED_TEXTURE         (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_TEXTURE)
#define NVMTL_G2_FB_UNSUPPORTED_MSAA            (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA)
#define NVMTL_G2_FB_UNSUPPORTED_RESOLVE         (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE)
#define NVMTL_G2_FB_UNSUPPORTED_CLEAR           (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_CLEAR)

/* ---- Runtime Gate ---------------------------------------------------------------------------------------------- */

typedef struct {
    nvmtl_g1_runtime_gate g1;        /* strict G1 runtime contract snapshot */
    int                   g2_requested; /* 1 iff NVMTL_RENDER_G2 or NVMTL_RENDER_G2_ENABLE == exact "1" */
    int                   active;    /* 1 iff G1 contract holds AND g2_requested == 1 */
    char                  process[NVMTL_G1_MAX_PROC_NAME];
} nvmtl_g2_runtime_gate;

/* Pure gate parser (no getenv, no allocation). Active requires the strict G1 runtime contract AND
 * NVMTL_RENDER_G2 == exact "1" (or NVMTL_RENDER_G2_ENABLE == exact "1"). When inactive, forces
 * effective_mode=RADV and gate_refusal_mask |= NVMTL_G1_FB_GATE_DISABLED. Returns 1 if active. */
int nvmtl_g2_runtime_parse_gate(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *g2_env,
                                const char *g2_enable_env,
                                nvmtl_g2_runtime_gate *out);

void nvmtl_g2_runtime_configure(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *g2_env,
                                const char *g2_enable_env,
                                int reset_stats);

/* Evaluate the current process environment once and cache the result. Returns 0 or 1. */
int nvmtl_g2_runtime_init_from_env(void);

/* Invalidate the cached fast-path state (used by tests before reconfiguring). */
void nvmtl_g2_runtime_reset_cache(void);

void nvmtl_g2_runtime_gate_get(nvmtl_g2_runtime_gate *out);

/* Cached atomic fast path: -1 uninitialized, 0 disabled (default), 1 active. */
extern int nvmtl_g2_runtime_state_cached;

static inline int nvmtl_g2_runtime_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_g2_runtime_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_g2_runtime_init_from_env();
}

/* ---- Structured Telemetry Counters ------------------------------------------------------------------------------ */

typedef struct {
    uint64_t g2_attempts;
    uint64_t g2_submits;
    uint64_t g2_fallbacks;
    uint64_t g2_draws;
    uint64_t g2_indexed_draws;
    uint64_t g2_depth_stencil_draws;
    uint64_t g2_mrt_draws;
    uint64_t g2_compile_attempts;
    uint64_t g2_compile_rejects;
    uint64_t g2_textured_draws;
    uint64_t g2_msaa_draws;
    uint64_t g2_resolve_passes;
    uint64_t g2_clear_passes;
    /* Wave 9A W9-NATIVE: AIR -> NIR Graphics ABI v2 bridge counters (all zero while the flag is unset). */
    uint64_t g2_air_nir_attempts;
    uint64_t g2_air_nir_hits;
    uint64_t g2_air_nir_fallbacks;
    uint64_t g2_pipeline_switches;
    uint64_t g2_state_switches;
    uint64_t fallback_reason_hist[NVMTL_G2_FB_REASON_COUNT];
} nvmtl_g2_runtime_stats;

void nvmtl_g2_runtime_stats_reset(void);
void nvmtl_g2_runtime_stats_get(nvmtl_g2_runtime_stats *out);
void nvmtl_g2_runtime_note_attempt_hit(uint32_t draws, uint32_t indexed_draws,
                                       uint32_t depth_stencil_draws, uint32_t mrt_draws);
/* Wave 10 W10-NM1: count multi-pipeline and per-draw dynamic-state switches on a submitted pass. */
void nvmtl_g2_runtime_note_switch_hit(uint32_t pipeline_switches, uint32_t state_switches);
/* Count Wave 7C / P10-3b closure feature usage on a submitted pass (textures/MSAA/resolve/clear). */
void nvmtl_g2_runtime_note_closure_hit(uint32_t textured, uint32_t msaa, uint32_t resolve, uint32_t clear);
void nvmtl_g2_runtime_note_attempt_fallback(uint64_t fallback_mask);
/* Count one refused attempt before encode (e.g. transport open failure): attempts + fallbacks + hist. */
void nvmtl_g2_runtime_note_attempt_refusal(uint64_t fallback_mask);

/* Format all counters as "key=value ..." (always NUL-terminated). Returns bytes written. */
size_t nvmtl_g2_runtime_format_stats(const nvmtl_g2_runtime_stats *st, char *buf, size_t buf_len);

/* ---- Graphics ABI v2 Compiler Hook & G2 Shader Metadata Checks -------------------------------------------------- */

/* Delegates to the shared G1 Graphics ABI v2 compiler hook. */
void nvmtl_g2_runtime_set_graphics_compiler_hook(nvmtl_g1_runtime_gfx_compile_fn fn, void *ctx);

/* Wave 9A W9-NATIVE: pure selection rule for the G2 AIR -> NIR bridge (no getenv, no dlopen).
 * Returns 1 only when the env value is exact "1". Default OFF. */
int nvmtl_g2_runtime_air_nir_selected(const char *air_nir_env);

/* Evaluate NVMTL_RENDER_G2_AIR_NIR in the current environment. Default OFF (0). Never calls dlopen. */
int nvmtl_g2_runtime_air_nir_enabled(void);

/* Wave 11 W11-NM3: opt-in G2 refusal diagnostic logging (exact "1" only; default OFF). */
int nvmtl_g2_runtime_log_selected(const char *log_env);
int nvmtl_g2_runtime_log_enabled(void);
typedef void (*nvmtl_g2_runtime_log_fn)(const char *line, void *ctx);
void nvmtl_g2_runtime_set_log_hook(nvmtl_g2_runtime_log_fn fn, void *ctx);
/* Wave 18B (Item 272): emit one structured diagnostic line through the G2 log seam (hook or stderr) when
 * NVMTL_RENDER_G2_LOG=1. Used by the ObjC commit site for multipass refusal attribution. No-op otherwise. */
void nvmtl_g2_runtime_log_line(const char *line);

/* Thread-local diagnostic for the most recent nvmtl_g2_runtime_compile_graphics_air() refusal (never NULL). */
const char *nvmtl_g2_runtime_last_compile_error(void);

/* Wave 11 W11-NM3: pure-C sizing/eligibility planner for opt-in 64 KiB-aligned VMID-B backing of G2
 * depth (Depth32Float 1x/4x, split Depth32Float_Stencil8 1x Z+S planes, SW_MODE=24; fail-closed on
 * Depth16Unorm/Depth24Unorm_Stencil8) and 4x MSAA color textures. Zero allocation, zero Metal/IOKit.
 *
 * Wave 16 W16-NM2 interface I-2: for supported 1x 2D color formats (R8Unorm, RG8Unorm, RGBA8Unorm,
 * RGBA8Unorm_sRGB, BGRA8Unorm, BGRA8Unorm_sRGB, RGBA16Float, RGBA32Float) the planner returns an eligible
 * SW_LINEAR VMID-B plan: eligible=1, is_depth=0, has_stencil=0, align_bytes=256, sw_mode=0,
 * pitch_bytes=align(width*bpp, 256), primary_bytes=pitch_bytes*height, secondary_bytes=0, capped at 64 MiB.
 * Wave 17 integration (Item 269): for a 1-mip 1-sample linear 2D-array color texture
 * (MTLTextureType2DArray, array_length 2..NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS) the planner returns an eligible
 * SW_LINEAR VMID-B plan with pitch_bytes = align(width*bpp, 256), slice_stride_bytes = pitch_bytes*height
 * (256B aligned), array_length = layers and primary_bytes = slice_stride_bytes*layers, capped at 64 MiB.
 * Depth/stencil arrays, mip chains, MSAA and 3D textures remain refused (returns 0). */
typedef struct {
    int      eligible;        /* 1 iff G2 native VMID-B backing should be allocated */
    int      is_depth;        /* 1 for D32F / split D32F_S8 depth/stencil, 0 for 1x linear color */
    int      has_stencil;     /* 1 for split D32F_S8 (secondary_bytes > 0) */
    uint32_t align_bytes;     /* 65536 for DB SW_64KB_Z_X; 256 for SW_LINEAR color */
    uint32_t sw_mode;         /* 24 (SW_64KB_Z_X) for depth/stencil; 0 (SW_LINEAR) for color */
    uint32_t pitch_bytes;     /* 256B-aligned linear row pitch for color; 0 for tiled DB */
    uint64_t primary_bytes;   /* Z plane or color plane size in bytes */
    uint64_t secondary_bytes; /* Separate S8 plane size in bytes (64 KiB aligned) for D32F_S8, else 0 */
    uint32_t array_length;    /* 1 for 2D/depth; 2..8 for linear 2D-array color */
    uint32_t slice_stride_bytes; /* pitch_bytes*height for 2D-array color; 0 for 2D/depth */
} nvmtl_g2_surface_backing_plan;

int nvmtl_g2_runtime_plan_surface_backing(uint32_t mtl_tex_type,
                                          uint32_t mtl_pixel_format,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t sample_count,
                                          uint32_t array_length,
                                          uint32_t mip_levels,
                                          uint32_t depth,
                                          nvmtl_g2_surface_backing_plan *out);

/* Wave 9A W9-NATIVE: explicit GFX11 NGG-VS/PS invariant gate for one compiled shader.
 *   VS: NGG-VS s[0:1] ring_offsets prefix + endpgm + Wave32 + scratch parity + attr-ring layout
 *       (attr_ring_sgpr_offset == 2 when varyings are exported; no ring without exports) and
 *       GE_PC_ALLOC derivation from RSRC4.LATE_ALLOC_GS must be encodable.
 *   PS: Wave32 + endpgm + no unconditional discard + SPI_PS_INPUT_ENA/ADDR validity + PS_W32_EN +
 *       SPI_BARYC_CNTL == 0x00020000 + DB_SHADER_CONTROL Z_ORDER/KILL_ENABLE parity + Set-0 binding layout
 *       (desc_table_sgpr_offset == 2 and a buffer BDA at USER_DATA_PS[0:1] whenever textures are declared).
 * Returns 0 valid; -1 fail-closed with a static diagnostic in *err. */
int nvmtl_g2_runtime_validate_shader_invariants(uint32_t stage,
                                                const nvmtl_g1_runtime_compiled_shader *sh,
                                                const char **err);

/* Compile AIR text through the shared G1 hook with allow_textures=0 for VS and 1 for PS, then enforce
 * G2-specific shader metadata constraints:
 *   - PS: no textures/samplers (or exactly 1 texture + <=1 sampler + 4 user SGPRs), SPI_BARYC_CNTL ==
 *     0x00020000, n_buffers <= 1, user_sgprs != 1.
 *   - VS: n_buffers <= 1, user_sgprs != 1, vs_param_exports > 0 requires user_sgprs >= 6.
 * When NVMTL_RENDER_G2_AIR_NIR=1, compilation is routed through the direct Graphics ABI v2 loader bridge
 * (bypassing any test hook); any refusal fails closed to the existing G2/RADV fallback path.
 * Returns 0 on success, -1 on fail-closed refusal (increments g2_compile_attempts/rejects). */
int nvmtl_g2_runtime_compile_graphics_air(const char *air, uint32_t stage,
                                          nvmtl_g1_runtime_compiled_shader *out);

/* Wave 16 W16-NM2 (I-1): FC-aware compile entry. When fc_specs_len > 0, `fc_specs` (array of fc_specs_len
 * nullarc_air_nir_fc_spec_t entries) is forwarded to nvmtl_air_nir_compile_graphics_g2_ex(); when 0/NULL this
 * is identical to nvmtl_g2_runtime_compile_graphics_air(). All G2 ABI / invariant checks are enforced. */
int nvmtl_g2_runtime_compile_graphics_air_fc(const char *air, uint32_t stage,
                                             const void *fc_specs, uint32_t fc_specs_len,
                                             nvmtl_g1_runtime_compiled_shader *out);

/* ---- Per-Encoder Metal 3D Capture State ------------------------------------------------------------------------- */

typedef struct {
    uint64_t gpu_va;              /* 256B-aligned SW_LINEAR native VMID B VA (base + offset) */
    uint64_t vmid_a_va;           /* RADV VMID A address (poison range) */
    uint64_t vmid_a_bytes;
    void    *native_buf;          /* opaque nvmtl_native_buf * */
    uint64_t native_buf_va;       /* base native VA of the backing buffer */
    uint64_t native_buf_size;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_bytes;         /* row pitch (bytes per row) */
    uint32_t format;              /* raw MTLPixelFormat */
    uint32_t sample_count;        /* 1 or 4 (4x MSAA) */
    uint32_t load_action;         /* raw MTLLoadAction */
    uint32_t store_action;        /* raw MTLStoreAction (0,1,2,3) */
    int      has_resolve;         /* 1 if resolveTexture != nil */
    float    clear_color[4];
    /* Resolve target (MTLStoreActionMultisampleResolve / StoreAndMultisampleResolve). */
    uint64_t resolve_gpu_va;      /* 256B-aligned linear 1x VMID-B VA */
    uint64_t resolve_vmid_a_va;
    uint64_t resolve_vmid_a_bytes;
    void    *resolve_native_buf;
    uint64_t resolve_native_buf_va;
    uint64_t resolve_native_buf_size;
    uint32_t resolve_width;
    uint32_t resolve_height;
    uint32_t resolve_pitch_bytes;
    uint32_t resolve_format;      /* raw MTLPixelFormat of resolveTexture */

    /* Wave 8A / W8-N2: linear IOSurface-backed color target (selector-23 VMID-B import).
     * When is_iosurface != 0, nvmtl_g2_runtime_capture_set_color_attachment() resolves
     * iosurf.vmid_b_va through the attached nvmtl_iosurface_vmidb cache, pins a refcounted lease
     * on the capture, and fills gpu_va/pitch_bytes/vmid_a poison from the real imported mapping.
     * Any refusal (non-linear tiling, missing cache/registration, import failure) fails closed:
     * gpu_va is cleared and the capture becomes ineligible. Never trusted as a synthetic VA. */
    int                      is_iosurface;
    nvmtl_g1_surface_desc    iosurf;
} nvmtl_g2_runtime_color_attachment;

typedef struct {
    int      present;
    uint64_t z_gpu_va;            /* 64 KiB-aligned SW_64KB_Z_X Z plane VA */
    uint64_t z_vmid_a_va;
    uint64_t z_vmid_a_bytes;
    void    *z_native_buf;
    uint64_t z_native_buf_va;
    uint64_t z_native_buf_size;
    uint64_t stencil_gpu_va;      /* 64 KiB-aligned separate S8 plane VA (D32F_S8) */
    uint64_t stencil_vmid_a_va;
    uint64_t stencil_vmid_a_bytes;
    void    *stencil_native_buf;
    uint64_t stencil_native_buf_va;
    uint64_t stencil_native_buf_size;
    int      stencil_separate;    /* 1 iff depth and stencil use distinct textures */
    uint32_t format;              /* raw MTLPixelFormat of depth attachment */
    uint32_t stencil_format;      /* raw MTLPixelFormat of stencil attachment */
    uint32_t width;
    uint32_t height;
    uint32_t sample_count;        /* 1 or 4 (must match color sample_count) */
    uint32_t load_action;
    uint32_t store_action;
    uint32_t stencil_load_action;
    uint32_t stencil_store_action;
    float    clear_depth;
    uint8_t  clear_stencil;
    int      has_resolve;
    int      z_read_only;
    int      stencil_read_only;
} nvmtl_g2_runtime_depth_attachment;

typedef struct {
    uint32_t attribute_index; /* Metal attribute location 0..31 */
    uint32_t buffer_index;    /* Vertex buffer slot 0..7 */
    uint32_t format;          /* raw MTLVertexFormat */
    uint32_t offset;          /* byte offset within the layout stride */
} nvmtl_g2_runtime_vertex_attr;

typedef struct {
    uint32_t present;         /* 1 if this layout slot is declared by MTLVertexDescriptor */
    uint32_t stride_bytes;    /* static layout stride (0/ignored when stride_dynamic != 0) */
    uint32_t stride_dynamic;  /* 1 = MTLBufferLayoutStrideDynamic (dynamic attributeStride required) */
    uint32_t step_function;   /* raw MTLVertexStepFunction */
    uint32_t step_rate;
} nvmtl_g2_runtime_vertex_layout;

typedef struct {
    uint32_t color_pixel_format[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_write_mask[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_blending_enabled[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_rgb_op[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_alpha_op[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_src_rgb[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_dst_rgb[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_src_alpha[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_dst_alpha[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_attachment_count; /* total non-invalid attachments (may exceed 2 -> MRT reject) */
    uint32_t sample_count;
    int      has_tessellation;
    int      has_fbfetch;
    int      has_storage_write;
    int      has_vertex_descriptor;
    /* Wave 10 W10-NM1: bounded MTLVertexDescriptor attribute/layout metadata.
     * Wave 18B (Item 272): layouts are indexed by the sparse Metal bufferIndex 0..30; active layouts are
     * remapped to compact G2 slots 0..7 at encode/compile validation time. */
    uint32_t vertex_attr_count;
    nvmtl_g2_runtime_vertex_attr vertex_attrs[NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS];
    uint32_t vertex_layout_count; /* number of present layouts (0..31) */
    nvmtl_g2_runtime_vertex_layout vertex_layouts[NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS];
    /* Wave 16 W16-NM2 interface I-1: optional Function Constant specializations for this pipeline.
     * fc_specs points to fc_specs_len nullarc_air_nir_fc_spec_t entries (0/NULL = none). Captured by
     * nvmtl_g2_runtime_capture_set_pipeline() / nvmtl_g2_runtime_set_pipeline_fc() and forwarded to
     * nvmtl_air_nir_compile_graphics_g2_ex() during the AIR->NIR bridge compile. */
    const void *fc_specs;
    uint32_t    fc_specs_len;
    /* Wave 16 integration (Item 266): optional per-stage Function Constant specializations. Metal/AIR
     * function constants are per-stage (VS and PS indices are independent and each module rejects any
     * spec index it does not declare), so a non-NULL per-stage table takes precedence over the shared
     * fc_specs list for that stage's compile only. 0/NULL falls back to the shared fc_specs list. */
    const void *fc_specs_vs;
    uint32_t    fc_specs_vs_len;
    const void *fc_specs_ps;
    uint32_t    fc_specs_ps_len;
} nvmtl_g2_runtime_pipeline;

typedef struct {
    uint32_t depth_write_enable;
    uint32_t depth_compare_function;
    uint32_t stencil_active;
    uint32_t backface_stencil_enable;
    uint32_t front_compare, front_fail, front_depth_fail, front_pass, front_read_mask, front_write_mask;
    uint32_t back_compare, back_fail, back_depth_fail, back_pass, back_read_mask, back_write_mask;
    uint32_t front_reference, back_reference;
    uint32_t depth_clip_clamp;
} nvmtl_g2_runtime_depth_stencil;

typedef struct {
    uint32_t mtl_prim_type;
    uint32_t mtl_index_type;
    int      indexed;
    int      indirect;
    int      tessellation;
    uint32_t vertex_count;
    uint32_t index_count;
    uint32_t instance_count;
    uint64_t vertex_start;
    int64_t  base_vertex;
    uint64_t base_instance;
    uint64_t ibo_va_b;
    uint64_t ibo_va_a;
    uint64_t ibo_buf_size;
    uint64_t ibo_offset;
    void    *ibo_native_buf;
    /* Item 275: index buffer storage is MTLStorageModePrivate; G2 requires a G2 private mirror
     * (never a compute-P3-only backing). ibo_private_mirror is an opaque nvmtl_g2_pmirror *. */
    int      ibo_is_private;
    void    *ibo_private_mirror;
    /* Item 287: Managed index buffer + opaque nvmtl_g2_mmirror * (NULL when the gate is off or
     * the mirror is absent/unavailable). A managed slot requires the snapshot mirror. */
    int      ibo_is_managed;
    void    *ibo_managed_mirror;
    /* Item 295: captured Metal storage class of the draw's index buffer (NVMTL_G2_BUF_STORAGE_*);
     * diagnostic metadata only (0 = unknown). Never used for validation/commit decisions. */
    uint8_t  ibo_storage_class;
} nvmtl_g2_runtime_draw_desc;

typedef struct nvmtl_g2_runtime_capture nvmtl_g2_runtime_capture;

nvmtl_g2_runtime_capture *nvmtl_g2_runtime_capture_create(void);
void nvmtl_g2_runtime_capture_destroy(nvmtl_g2_runtime_capture *cap);

void nvmtl_g2_runtime_capture_set_pass_info(nvmtl_g2_runtime_capture *cap,
                                            uint32_t color_attachment_count,
                                            int has_depth_attachment,
                                            int has_stencil_attachment,
                                            int has_custom_sample_positions,
                                            uint32_t rt_width,
                                            uint32_t rt_height,
                                            uint32_t rt_array_length,
                                            int has_visibility_buf,
                                            int has_prior_radv_encoder);
void nvmtl_g2_runtime_capture_set_color_attachment(nvmtl_g2_runtime_capture *cap,
                                                   uint32_t index,
                                                   const nvmtl_g2_runtime_color_attachment *ca);
void nvmtl_g2_runtime_capture_set_depth_attachment(nvmtl_g2_runtime_capture *cap,
                                                   const nvmtl_g2_runtime_depth_attachment *da);
void nvmtl_g2_runtime_capture_set_pipeline(nvmtl_g2_runtime_capture *cap,
                                           const nvmtl_g2_runtime_pipeline *pipe,
                                           const char *vs_air,
                                           const char *ps_air);
/* Wave 16 W16-NM2 interface I-1: attach Function Constant specializations to the most recently captured
 * pipeline (or stage them for the next nvmtl_g2_runtime_capture_set_pipeline() call when no pipeline has been
 * captured yet). `fc_specs` is an array of `fc_specs_len` nullarc_air_nir_fc_spec_t entries and is deep-copied
 * into the capture; NULL/0 clears. Refuses (marks capture ineligible SHADER_COMPILE_REJECT) on malformed input. */
void nvmtl_g2_runtime_set_pipeline_fc(nvmtl_g2_runtime_capture *cap,
                                      const void *fc_specs, uint32_t fc_specs_len);
/* Wave 16 integration (Item 266): per-stage variant of nvmtl_g2_runtime_set_pipeline_fc(). `stage` is
 * NULLARC_AIR_NIR_STAGE_VERTEX or NULLARC_AIR_NIR_STAGE_FRAGMENT; the deep-copied specs apply only to that
 * stage's compile. NULL/0 clears that stage's table; malformed input marks the capture ineligible. */
void nvmtl_g2_runtime_set_pipeline_fc_stage(nvmtl_g2_runtime_capture *cap, uint32_t stage,
                                            const void *fc_specs, uint32_t fc_specs_len);
void nvmtl_g2_runtime_capture_set_depth_stencil(nvmtl_g2_runtime_capture *cap,
                                                const nvmtl_g2_runtime_depth_stencil *ds);
void nvmtl_g2_runtime_capture_set_stencil_reference(nvmtl_g2_runtime_capture *cap,
                                                    uint32_t front_ref, uint32_t back_ref);
void nvmtl_g2_runtime_capture_set_viewport(nvmtl_g2_runtime_capture *cap,
                                           const nvmtl_g2_viewport_t *vp);
void nvmtl_g2_runtime_capture_set_scissor(nvmtl_g2_runtime_capture *cap,
                                          const nvmtl_g2_scissor_t *sc);
void nvmtl_g2_runtime_capture_set_cull_mode(nvmtl_g2_runtime_capture *cap, uint32_t cull_mode);
void nvmtl_g2_runtime_capture_set_front_facing_winding(nvmtl_g2_runtime_capture *cap, uint32_t winding);
void nvmtl_g2_runtime_capture_set_line_fill(nvmtl_g2_runtime_capture *cap, int line_fill);
void nvmtl_g2_runtime_capture_set_depth_bias(nvmtl_g2_runtime_capture *cap, int enabled);
void nvmtl_g2_runtime_capture_set_depth_clip_mode(nvmtl_g2_runtime_capture *cap, uint32_t mode);
void nvmtl_g2_runtime_capture_set_blend_color(nvmtl_g2_runtime_capture *cap, const float rgba[4]);
void nvmtl_g2_runtime_capture_set_vertex_buffer(nvmtl_g2_runtime_capture *cap,
                                                uint32_t slot,
                                                uint64_t va_b, uint64_t va_a,
                                                void *native_buf, uint64_t size,
                                                uint64_t offset, uint32_t stride);
void nvmtl_g2_runtime_capture_set_vertex_stride(nvmtl_g2_runtime_capture *cap,
                                                uint32_t slot, uint32_t stride);
void nvmtl_g2_runtime_capture_set_fragment_buffer(nvmtl_g2_runtime_capture *cap,
                                                  uint32_t slot,
                                                  uint64_t va_b, uint64_t va_a,
                                                  void *native_buf, uint64_t size,
                                                  uint64_t offset);
/* Item 275: mark a bound VS/PS slot as MTLStorageModePrivate and attach its G2 private mirror
 * (opaque nvmtl_g2_pmirror *, NULL when the gate is off or the backing is not a G2 mirror).
 * A private slot without a G2 mirror is refused fail-closed; compute-P3 backings are not
 * G2-admissible. No-op if the slot is not currently bound. */
void nvmtl_g2_runtime_capture_mark_private_mirror(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  void *private_mirror);
/* Item 287: mark a bound VS/PS slot as MTLStorageModeManaged and attach its ordered G2 Managed
 * snapshot mirror (opaque nvmtl_g2_mmirror *, NULL when unavailable). A managed slot without the
 * mirror is refused fail-closed; no bind-time shadow copy exists. No-op if the slot is not bound. */
void nvmtl_g2_runtime_capture_mark_managed_mirror(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  void *managed_mirror);
/* Wave 19 / Item 294: record the captured Metal storage class of a currently bound VS/PS buffer slot
 * (NVMTL_G2_BUF_STORAGE_*). Diagnostic metadata only: no gate, validation or commit behavior changes. */
void nvmtl_g2_runtime_capture_mark_buffer_storage(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  uint32_t storage_class);
/* Wave 7C / P10-3b: bounded fragment texture/sampler bindings. IOSurface surfaces resolve
 * their VMID-B VA through the process-global selector-23 import cache (or per-capture override)
 * and pin a refcounted lease released on capture destroy / fence retirement. */
void nvmtl_g2_runtime_set_iosurface_vmidb_cache(nvmtl_iosurface_vmidb_cache *cache);
nvmtl_iosurface_vmidb_cache *nvmtl_g2_runtime_get_iosurface_vmidb_cache(void);
void nvmtl_g2_runtime_capture_set_iosurface_vmidb_cache(nvmtl_g2_runtime_capture *cap,
                                                        nvmtl_iosurface_vmidb_cache *cache);
void nvmtl_g2_runtime_capture_set_frag_texture(nvmtl_g2_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_surface_desc *surf);
/* Wave 16 W16-NM2: extended fragment texture setter with an explicit GFX11 sampled/depth image format
 * (nvmtl_gfx11_tex_format value; 0 = derive from surf->format). Enables RGBA32Float/R16Float/RG16Float/R32Float,
 * BGR10A2Unorm and sampleable Depth32Float/Depth16Unorm linear textures. */
void nvmtl_g2_runtime_capture_set_frag_texture_ex(nvmtl_g2_runtime_capture *cap,
                                                  uint32_t slot,
                                                  const nvmtl_g1_surface_desc *surf,
                                                  uint32_t gfx_tex_format);
/* Map a raw MTLPixelFormat value to nvmtl_gfx11_tex_format (returns NVMTL_GFX11_TEX_FMT_INVALID if unsupported). */
nvmtl_gfx11_tex_format nvmtl_g2_runtime_tex_format_from_mtl(uint32_t mtl_pixel_format);
/* Wave 17 integration (Item 269): validate an explicit slice_stride_bytes supplied for a 2D-array sampled
 * texture against the canonical linear pitch * height that the GFX11 2D-array T# encoder derives. A zero
 * stride means "derive" and is always accepted; a non-array texture ignores the field. */
static inline int nvmtl_g2_tex_slice_stride_ok(uint32_t array_length, uint32_t row_pitch_bytes,
                                               uint32_t height, uint64_t slice_stride_bytes)
{
    if (array_length <= 1u) return 1;
    if (slice_stride_bytes == 0ull) return 1;
    return slice_stride_bytes == (uint64_t)row_pitch_bytes * (uint64_t)height;
}
void nvmtl_g2_runtime_capture_set_frag_sampler(nvmtl_g2_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_sampler_desc *samp);
/* Wave 16 W16-NM2: depth-compare function for a fragment sampler slot (MTLCompareFunction raw 0..7;
 * 0 = Never/disabled). Requires the bound sampler's compare_enable flag to agree (1 => 1..7). */
void nvmtl_g2_runtime_capture_set_frag_sampler_compare(nvmtl_g2_runtime_capture *cap,
                                                       uint32_t slot,
                                                       uint32_t mtl_compare_function);
uint32_t nvmtl_g2_runtime_capture_iosurface_lease_count(const nvmtl_g2_runtime_capture *cap);
int nvmtl_g2_runtime_capture_iosurface_lease_at(const nvmtl_g2_runtime_capture *cap, uint32_t idx,
                                                nvmtl_iosurface_vmidb_cache **cache_out,
                                                nvmtl_iosurface_vmidb_lease *lease_out);
void nvmtl_g2_runtime_capture_note_color_store_action(nvmtl_g2_runtime_capture *cap,
                                                      uint32_t index, uint32_t raw_store_action);
void nvmtl_g2_runtime_capture_note_depth_store_action(nvmtl_g2_runtime_capture *cap,
                                                      uint32_t raw_store_action);
void nvmtl_g2_runtime_capture_note_stencil_store_action(nvmtl_g2_runtime_capture *cap,
                                                        uint32_t raw_store_action);
void nvmtl_g2_runtime_capture_note_visibility_or_counter(nvmtl_g2_runtime_capture *cap,
                                                         int is_visibility, int is_counter);
void nvmtl_g2_runtime_capture_note_ineligible(nvmtl_g2_runtime_capture *cap, uint64_t fallback_mask);
/* Wave 18B (Item 272): record the exact rejected sampled-texture shape (raw Metal values) for capture
 * diagnostics. Bounded: the first offending shape is kept; never changes the frozen ineligible_mask. */
void nvmtl_g2_runtime_capture_note_texture_shape(nvmtl_g2_runtime_capture *cap,
                                                 uint32_t slot,
                                                 uint32_t mtl_tex_type,
                                                 uint32_t mip_levels,
                                                 uint32_t array_length,
                                                 uint32_t sample_count,
                                                 uint32_t mtl_pixel_format);
/* Wave 19 / Item 292: record a sampled-texture shape rejection for `slot` as DEFERRED so the encode pass can
 * resolve it against the PS's declared [[texture(N)]] slots. A bound slot the PS does not declare (e.g. a
 * SceneKit texture2d_array argument marked !"air.arg_unused") is inert and pruned; a live declared slot still
 * fails closed with NVMTL_G2_FB_UNSUPPORTED_TEXTURE + non2d_or_mip_tex before compilation. Rebounding or
 * clearing the slot drops the deferred rejection. Never changes the frozen ineligible_mask at capture time. */
void nvmtl_g2_runtime_capture_note_texture_shape_deferred(nvmtl_g2_runtime_capture *cap,
                                                          uint32_t slot,
                                                          uint32_t mtl_tex_type,
                                                          uint32_t mip_levels,
                                                          uint32_t array_length,
                                                          uint32_t sample_count,
                                                          uint32_t mtl_pixel_format);
/* Wave 19 / Item 292: bitmask of fragment texture slots with a pending deferred shape rejection. */
uint32_t nvmtl_g2_runtime_capture_deferred_texture_mask(const nvmtl_g2_runtime_capture *cap);
/* Wave 18B (Item 272): record which attachment/plane subresource triggered the attachment-subresource latch
 * (kind: 0=color, 1=depth, 2=stencil). Bounded: the first offending subresource is kept. */
void nvmtl_g2_runtime_capture_note_attachment_subresource(nvmtl_g2_runtime_capture *cap,
                                                          uint32_t kind,
                                                          uint32_t index,
                                                          uint32_t level,
                                                          uint32_t slice,
                                                          uint32_t depth_plane);
void nvmtl_g2_runtime_capture_add_native_buf(nvmtl_g2_runtime_capture *cap,
                                             void *native_buf, uint64_t va, uint64_t size);
void nvmtl_g2_runtime_capture_record_draw(nvmtl_g2_runtime_capture *cap,
                                          const nvmtl_g2_runtime_draw_desc *draw);
void nvmtl_g2_runtime_capture_end(nvmtl_g2_runtime_capture *cap);

int nvmtl_g2_runtime_capture_has_draws(const nvmtl_g2_runtime_capture *cap);
uint64_t nvmtl_g2_runtime_capture_ineligible_mask(const nvmtl_g2_runtime_capture *cap);

/* ---- Wave 17 W17-NM2 (Item 269): Additive Per-Attempt Capture Diagnostics --------------------------------------
 * I-CAP frozen contract: nvmtl_g2_runtime_capture_ineligible_mask() and nvmtl_g2_runtime_last_fail_mask()
 * keep their exact signatures and refusal masks. Every capture-level ineligible_mask latch additionally
 * records a compact structured sub-reason bit in a separate uint64_t on the capture. With
 * NVMTL_RENDER_G2_LOG=1 each latch emits a single structured line and the encode refusal at the capture
 * mask check appends the sub-reason names; with the log unset/0 nothing is emitted. */
#define NVMTL_G2_CAP_DIAG_BIT_CUSTOM_SAMPLE_POS         0u
#define NVMTL_G2_CAP_DIAG_BIT_RT_ARRAY                  1u
#define NVMTL_G2_CAP_DIAG_BIT_VISIBILITY_BUF            2u
#define NVMTL_G2_CAP_DIAG_BIT_COUNTER_BUF               3u
#define NVMTL_G2_CAP_DIAG_BIT_PRIOR_RADV_ENCODER        4u
#define NVMTL_G2_CAP_DIAG_BIT_RT_DIM_OVERFLOW           5u
#define NVMTL_G2_CAP_DIAG_BIT_MRT_OVERFLOW              6u
#define NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_TILING          7u
#define NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_STATE           8u
#define NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_VMIDB           9u
#define NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_LEASE          10u
#define NVMTL_G2_CAP_DIAG_BIT_PIPELINE_NULL            11u
#define NVMTL_G2_CAP_DIAG_BIT_TESS_FBFETCH_STORAGE     12u
#define NVMTL_G2_CAP_DIAG_BIT_SAMPLE_COUNT             13u
#define NVMTL_G2_CAP_DIAG_BIT_PIPELINE_FC_MALFORMED    14u
#define NVMTL_G2_CAP_DIAG_BIT_PIPELINE_OVERFLOW        15u
#define NVMTL_G2_CAP_DIAG_BIT_DEPTH_BIAS               16u
#define NVMTL_G2_CAP_DIAG_BIT_BLEND_COLOR_NONFINITE    17u
#define NVMTL_G2_CAP_DIAG_BIT_VBUF_SLOT_OOB            18u
#define NVMTL_G2_CAP_DIAG_BIT_FBUF_SLOT_OOB            19u
#define NVMTL_G2_CAP_DIAG_BIT_FRAG_TEX_SLOT_OOB        20u
#define NVMTL_G2_CAP_DIAG_BIT_FRAG_SAMP_SLOT_OOB       21u
#define NVMTL_G2_CAP_DIAG_BIT_SAMPLER_COMPARE_RANGE    22u
#define NVMTL_G2_CAP_DIAG_BIT_COLOR_STORE_ACTION       23u
#define NVMTL_G2_CAP_DIAG_BIT_DEPTH_STORE_RESOLVE      24u
#define NVMTL_G2_CAP_DIAG_BIT_STENCIL_STORE_RESOLVE    25u
#define NVMTL_G2_CAP_DIAG_BIT_NON2D_OR_MIP_TEX         26u
#define NVMTL_G2_CAP_DIAG_BIT_SUBRESOURCE_STATE        27u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_NULL                28u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_OVERFLOW            29u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_PIPELINE_MISSING    30u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_INDIRECT_TESS       31u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_PRIM_TYPE           32u
#define NVMTL_G2_CAP_DIAG_BIT_DRAW_INDEX_TYPE          33u
#define NVMTL_G2_CAP_DIAG_BIT_POISON_OVERFLOW          34u
#define NVMTL_G2_CAP_DIAG_BIT_NATIVE_BUF_OVERFLOW      35u
#define NVMTL_G2_CAP_DIAG_BIT_OTHER                    36u
#define NVMTL_G2_CAP_DIAG_COUNT                        37u

#define NVMTL_G2_CAP_DIAG_CUSTOM_SAMPLE_POS         (1ull << NVMTL_G2_CAP_DIAG_BIT_CUSTOM_SAMPLE_POS)
#define NVMTL_G2_CAP_DIAG_RT_ARRAY                  (1ull << NVMTL_G2_CAP_DIAG_BIT_RT_ARRAY)
#define NVMTL_G2_CAP_DIAG_VISIBILITY_BUF            (1ull << NVMTL_G2_CAP_DIAG_BIT_VISIBILITY_BUF)
#define NVMTL_G2_CAP_DIAG_COUNTER_BUF               (1ull << NVMTL_G2_CAP_DIAG_BIT_COUNTER_BUF)
#define NVMTL_G2_CAP_DIAG_PRIOR_RADV_ENCODER        (1ull << NVMTL_G2_CAP_DIAG_BIT_PRIOR_RADV_ENCODER)
#define NVMTL_G2_CAP_DIAG_RT_DIM_OVERFLOW           (1ull << NVMTL_G2_CAP_DIAG_BIT_RT_DIM_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_MRT_OVERFLOW              (1ull << NVMTL_G2_CAP_DIAG_BIT_MRT_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_IOSURFACE_TILING          (1ull << NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_TILING)
#define NVMTL_G2_CAP_DIAG_IOSURFACE_STATE           (1ull << NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_STATE)
#define NVMTL_G2_CAP_DIAG_IOSURFACE_VMIDB           (1ull << NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_VMIDB)
#define NVMTL_G2_CAP_DIAG_IOSURFACE_LEASE           (1ull << NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_LEASE)
#define NVMTL_G2_CAP_DIAG_PIPELINE_NULL             (1ull << NVMTL_G2_CAP_DIAG_BIT_PIPELINE_NULL)
#define NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE      (1ull << NVMTL_G2_CAP_DIAG_BIT_TESS_FBFETCH_STORAGE)
#define NVMTL_G2_CAP_DIAG_SAMPLE_COUNT              (1ull << NVMTL_G2_CAP_DIAG_BIT_SAMPLE_COUNT)
#define NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED     (1ull << NVMTL_G2_CAP_DIAG_BIT_PIPELINE_FC_MALFORMED)
#define NVMTL_G2_CAP_DIAG_PIPELINE_OVERFLOW         (1ull << NVMTL_G2_CAP_DIAG_BIT_PIPELINE_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_DEPTH_BIAS                (1ull << NVMTL_G2_CAP_DIAG_BIT_DEPTH_BIAS)
#define NVMTL_G2_CAP_DIAG_BLEND_COLOR_NONFINITE     (1ull << NVMTL_G2_CAP_DIAG_BIT_BLEND_COLOR_NONFINITE)
#define NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB             (1ull << NVMTL_G2_CAP_DIAG_BIT_VBUF_SLOT_OOB)
#define NVMTL_G2_CAP_DIAG_FBUF_SLOT_OOB             (1ull << NVMTL_G2_CAP_DIAG_BIT_FBUF_SLOT_OOB)
#define NVMTL_G2_CAP_DIAG_FRAG_TEX_SLOT_OOB         (1ull << NVMTL_G2_CAP_DIAG_BIT_FRAG_TEX_SLOT_OOB)
#define NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB        (1ull << NVMTL_G2_CAP_DIAG_BIT_FRAG_SAMP_SLOT_OOB)
#define NVMTL_G2_CAP_DIAG_SAMPLER_COMPARE_RANGE     (1ull << NVMTL_G2_CAP_DIAG_BIT_SAMPLER_COMPARE_RANGE)
#define NVMTL_G2_CAP_DIAG_COLOR_STORE_ACTION        (1ull << NVMTL_G2_CAP_DIAG_BIT_COLOR_STORE_ACTION)
#define NVMTL_G2_CAP_DIAG_DEPTH_STORE_RESOLVE       (1ull << NVMTL_G2_CAP_DIAG_BIT_DEPTH_STORE_RESOLVE)
#define NVMTL_G2_CAP_DIAG_STENCIL_STORE_RESOLVE     (1ull << NVMTL_G2_CAP_DIAG_BIT_STENCIL_STORE_RESOLVE)
#define NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX          (1ull << NVMTL_G2_CAP_DIAG_BIT_NON2D_OR_MIP_TEX)
#define NVMTL_G2_CAP_DIAG_SUBRESOURCE_STATE         (1ull << NVMTL_G2_CAP_DIAG_BIT_SUBRESOURCE_STATE)
#define NVMTL_G2_CAP_DIAG_DRAW_NULL                 (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_NULL)
#define NVMTL_G2_CAP_DIAG_DRAW_OVERFLOW             (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_DRAW_PIPELINE_MISSING     (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_PIPELINE_MISSING)
#define NVMTL_G2_CAP_DIAG_DRAW_INDIRECT_TESS        (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_INDIRECT_TESS)
#define NVMTL_G2_CAP_DIAG_DRAW_PRIM_TYPE            (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_PRIM_TYPE)
#define NVMTL_G2_CAP_DIAG_DRAW_INDEX_TYPE           (1ull << NVMTL_G2_CAP_DIAG_BIT_DRAW_INDEX_TYPE)
#define NVMTL_G2_CAP_DIAG_POISON_OVERFLOW           (1ull << NVMTL_G2_CAP_DIAG_BIT_POISON_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_NATIVE_BUF_OVERFLOW       (1ull << NVMTL_G2_CAP_DIAG_BIT_NATIVE_BUF_OVERFLOW)
#define NVMTL_G2_CAP_DIAG_OTHER                     (1ull << NVMTL_G2_CAP_DIAG_BIT_OTHER)

/* Structured sub-reason bitmask recorded on the capture (0 when no latch fired or none classified). */
uint64_t nvmtl_g2_runtime_capture_diag_reasons(const nvmtl_g2_runtime_capture *cap);
/* Static lowercase name for a diag bit index (0..NVMTL_G2_CAP_DIAG_COUNT-1), or "unknown". */
const char *nvmtl_g2_runtime_capture_diag_name(uint32_t bit_index);
/* Format "sub=0x%llx [name,name,...]" into buf (always NUL-terminated). Returns bytes written. */
size_t nvmtl_g2_runtime_capture_format_diag(const nvmtl_g2_runtime_capture *cap,
                                            char *buf, size_t buf_len);
/* Wave 19 / Item 294: capture-only bounded VS/PS buffer-binding diagnostic gated by exact
 * NVMTL_RENDER_G2_LOG=1 (default OFF; returns 0 and emits nothing otherwise). For each captured draw (or the
 * capture-level slots when no draw exists) it emits bounded lines of already-captured metadata with fields
 * stage=vs|ps slot=<shader slot|none|unknown> metal_index=<N|none> offset=<byte offset> size=<bound size>
 * storage=shared|managed|private|unbound|none|unknown state=live|unused|undeclared|missing|unknown
 * (at most 64 binding lines + one truncation summary). It never prints raw GPU VAs, native buffer pointers,
 * Metal object identity, shader/argument names or unbounded data; missing/malformed AIR buffer metadata fails
 * closed as state=unknown. Strictly read-only: never acquires native buffers, never compiles, never validates
 * or changes commit/encode behavior.
 * Item 295 additive extension: each indexed draw also emits one bounded IBO binding row with fields
 * stage=ibo offset=<byte offset> size=<bound size> storage=shared|managed|private|none|unknown
 * state=indexed|unknown (same exact log gate and global 64-line bound; non-indexed draws emit no IBO row;
 * indexed draws without captured IBO facts, e.g. indirect/tessellation, fail closed as state=unknown with
 * storage=none). The IBO row reports captured binding facts only and never changes IBO validation/commit. */
int nvmtl_g2_runtime_capture_log_buffer_bindings(const nvmtl_g2_runtime_capture *cap);
/* Wave 10 W10-NM1: nonzero when the captured pass needs the aux vertex-input/V# staging slot. */
size_t nvmtl_g2_runtime_capture_aux_bytes_needed(const nvmtl_g2_runtime_capture *cap);
/* Item 285: commit-acquisition view of captured native buffers. Attachments/IBO/textures/explicit adds are
 * always reported; buffer-slot native buffers are reported only when at least one draw binds them to a live
 * shader-referenced slot or a vertex-descriptor attribute slot. Explicit !"air.arg_unused" declared slots and
 * undeclared extra bound slots are excluded so they never cause Private mirror refresh/fence/native-read
 * reference acquisition or commit blocking. Absent/malformed/ambiguous usage metadata fails closed as live
 * (every bound slot stays reported). */
uint32_t nvmtl_g2_runtime_capture_native_buf_count(const nvmtl_g2_runtime_capture *cap);
int nvmtl_g2_runtime_capture_native_buf_at(const nvmtl_g2_runtime_capture *cap, uint32_t idx,
                                           void **native_buf, uint64_t *va, uint64_t *size);
int nvmtl_g2_runtime_capture_poison(const nvmtl_g2_runtime_capture *cap,
                                    uint64_t *va, uint64_t *size, uint32_t max);

/* Inspect active color/depth attachment VMID B ranges (used by the unified multi-pass
 * coordinator for RT-to-texture dependency tracking and DB/CB transition barrier planning). */
typedef struct {
    uint32_t color_count;
    uint64_t color_va[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint64_t color_bytes[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_width[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_height[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_pitch_bytes[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t color_format[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    int      has_depth;
    int      has_stencil;
    uint64_t depth_va;
    uint64_t depth_bytes;
    uint64_t stencil_va;
    uint64_t stencil_bytes;
    /* Wave 14 W14-NM1: sampled fragment texture VMID-B ranges for RT-to-texture dependency tracking
     * and same-pass feedback-loop rejection in the unified multi-pass coordinator. */
    uint32_t sampled_count;
    uint64_t sampled_va[8];
    uint64_t sampled_bytes[8];
} nvmtl_g2_runtime_surface_usage;

int nvmtl_g2_runtime_capture_surface_usage(const nvmtl_g2_runtime_capture *cap,
                                           nvmtl_g2_runtime_surface_usage *out);

/* Inspect color attachment 0 geometry/load-action and redirect its VMID-B VA onto an isolated
 * shadow-diff render target BO (only succeeds when color0 already has a valid nonzero VMID-B VA,
 * is a 1x non-resolve target, and the shadow BO is at least pitch * height bytes). */
int nvmtl_g2_runtime_capture_color0_info(const nvmtl_g2_runtime_capture *cap,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *pitch_bytes_out,
                                         uint32_t *mtl_format_out,
                                         uint32_t *load_action_out,
                                         uint64_t *gpu_va_out,
                                         void **native_buf_out);
int nvmtl_g2_runtime_capture_color0_shadow_span(const nvmtl_g2_runtime_capture *cap,
                                                uint64_t *span_out);
int nvmtl_g2_runtime_capture_override_color0_va(nvmtl_g2_runtime_capture *cap,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes);
/* Wave 18C M2 follow-up (Item 277): 1 when color0 was redirected onto an isolated shadow-diff BO.
 * The G2 commit bridge then leaves the user's original RADV-authoritative planes outside native
 * coherency ownership for that shadow submission only. */
int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap);

/* ---- GFX11 G2 Invariant Validator ------------------------------------------------------------------------------- */

/* Independent re-validation of the emitted G2 3D IB beyond the core G2 validator:
 *   - nvmtl_g2_validate_ib() framing/state checks,
 *   - split PWS RELEASE_MEM vs 64-bit fence RELEASE_MEM (nvmtl_g1_runtime_check_release_mem_split),
 *   - per-draw VS/PS ISA prefix/alpha_func metadata validation (nvmtl_g1_runtime_validate_vs/ps),
 *   - dynamic GE_PC_ALLOC derived from VS RSRC4.LATE_ALLOC_GS,
 *   - SPI_BARYC_CNTL == 0x00020000 and SPI_PS_INPUT_ENA/ADDR validity,
 *   - DB SW_MODE == 24 (SW_64KB_Z_X), 64 KiB-aligned DB VAs, exact DB_Z/STENCIL_INFO/DEPTH_CONTROL/
 *     STENCIL_CONTROL/REFMASK/BASE values,
 *   - MRT parity: single-RT low-nibble only, 2-RT SPI_SHADER_COL_FORMAT=0x44 & CB_SHADER_MASK=0xFF,
 *   - VS/PS program VAs + RSRC1..4 + USER_DATA_GS/PS BDA match compiled metadata,
 *   - attribute ring BASE/SIZE, scratch TMPRING_SIZE/BASE, VGT_INDEX_TYPE idx=2, topology,
 *     DRAW_INDEX_AUTO / DRAW_INDEX_2 payloads, NUM_INSTANCES, GE_INDX_OFFSET, VGT_INSTANCE_BASE_ID.
 * Returns 0 valid, -1 invalid with *err set to a static diagnostic. */
int nvmtl_g2_runtime_validate_ib_invariants(const uint32_t *ib, size_t ndw,
                                            const nvmtl_g2_pass_desc_t *pass,
                                            const nvmtl_g1_runtime_compiled_shader *const *vs_shaders,
                                            const nvmtl_g1_runtime_compiled_shader *const *ps_shaders,
                                            uint32_t draw_count, const char **err);

/* Wave 14 W14-NM1: continuation-aware variant used to validate the 4x MSAA resolve suffix (a second
 * pass inside the same IB that omits PKT3_CONTEXT_CONTROL). require_context_control == 0 admits it. */
int nvmtl_g2_runtime_validate_ib_invariants_ex(const uint32_t *ib, size_t ndw,
                                               const nvmtl_g2_pass_desc_t *pass,
                                               const nvmtl_g1_runtime_compiled_shader *const *vs_shaders,
                                               const nvmtl_g1_runtime_compiled_shader *const *ps_shaders,
                                               uint32_t draw_count, int require_context_control,
                                               const char **err);

/* ---- Wave 17B (Item 269): AIR-typed vertex-input layout + Metal vertex-format conversion ---------------- */

/* The unchanged AIR -> NIR frontend lowers `air.vertex_input` to raw per-lane global-memory loads whose lane
 * count/width/kind come from the AIR metadata type name (half4 -> 4 x 16-bit float, float2 -> 2 x 32-bit
 * float, short4 -> 4 x 16-bit int, ...). It never consults the GFX11 V# format/DST_SEL. For a Metal vertex
 * format whose stored layout differs from that AIR-typed load (3-component formats declared wider -> missing W
 * must read 1.0/1, 2-component declared wider -> Z=0, normalized integer formats -> converted float), the G2
 * runtime stages a converted per-vertex record in the aux VMID-B slot and points the vertex-input table at it.
 * `nvmtl_g2_vin_type_t` mirrors the frontend's type-name decoding. */
#define NVMTL_G2_VIN_KIND_FLOAT   0u
#define NVMTL_G2_VIN_KIND_SINT    1u
#define NVMTL_G2_VIN_KIND_UINT    2u

typedef struct {
    uint32_t present; /* 1 if AIR metadata declared a vertex_input at this location */
    uint32_t valid;   /* 1 if `present` and the type name was recognised */
    uint32_t comps;   /* 1..4 lanes loaded by the frontend */
    uint32_t bits;    /* 8, 16 or 32 lane width */
    uint32_t kind;    /* NVMTL_G2_VIN_KIND_* */
} nvmtl_g2_vin_type;

/* Decode an AIR `air.arg_type_name` string exactly as the frontend does (digit suffix = lane count). */
int nvmtl_g2_vin_type_parse_name(const char *type_name, nvmtl_g2_vin_type *out);
/* Scan AIR text for `air.vertex_input` metadata nodes and fill `by_loc[0..31]`. Returns the number of
 * metadata nodes seen (0 = legacy/no stage_in metadata; then the raw vertex-input table path is unchanged). */
uint32_t nvmtl_g2_vin_parse_air_inputs(const char *air, nvmtl_g2_vin_type by_loc[32]);
/* 1 when the raw stored components of `mtl_fmt` read as AIR type `t` already match Metal semantics
 * (identical scalar class/width and the AIR load reads no more components than the format stores). */
int nvmtl_g2_vin_format_direct(uint32_t mtl_fmt, const nvmtl_g2_vin_type *t);
/* Bytes per converted vertex record for AIR type `t` (0 on invalid type). */
uint32_t nvmtl_g2_vin_record_bytes(const nvmtl_g2_vin_type *t);
/* Convert one stored vertex-format record into the AIR-typed record layout: missing Y/Z lanes become 0,
 * missing W becomes 1.0 (float/half/norm) or 1 (int/uint), normalized integers convert to float/half with
 * Metal/Vulkan rounding rules (unorm n/max, snorm clamp(n/max_pos,-1,1)). Returns bytes written or -1. */
int nvmtl_g2_vin_format_convert(uint32_t mtl_fmt, const nvmtl_g2_vin_type *t,
                                const uint8_t *src, uint8_t *dst);

/* ---- Encode & Submit Bridge ------------------------------------------------------------------------------------ */

typedef struct {
    /* Register compiled ISA bytes in the VMID B arena and return its 256B-aligned GPU VA. Return 0 on success. */
    int (*register_isa)(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va);
    /* Allocate a GFX11 graphics scratch BO (256B aligned) >= bytes_per_wave * waves. Return 0 on success. */
    int (*alloc_scratch)(void *ctx, uint32_t bytes_per_wave, uint32_t waves,
                         uint64_t *out_va, uint32_t *out_bytes);
    /* Submit the raw pre-validated IB (already includes the two 0xFFFF1000 tail NOPs) on IP_GFX. Return 0 on success. */
    int (*submit_ib)(void *ctx, const uint32_t *ib, uint32_t dwords,
                     const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                     uint64_t *out_seqno);
    /* Wave 12 W12-NM2 + Wave 13 W13-NM1: fill a host-mapped native VMID-B BO with a repeating pattern.
     *
     * G2 programs the DB with HTILE off (DB_HTILE_SURFACE=0, DB_HTILE_DATA_BASE=0, TILE_SURFACE_ENABLE=0),
     * so it cannot clear a depth/stencil plane through the DB hardware clear path. DB_RENDER_CONTROL's
     * DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE bits must NOT be used for that either: on GFX11 they put the
     * DB into its clear-pass mode and override the normal depth/stencil test/write path of every draw (Mesa
     * RADV never sets them; radeonsi enables them only around a single blitter clear draw). G2 therefore
     * honours a Metal `MTLLoadActionClear` on a depth/stencil attachment by writing the plane itself. Every
     * element of a cleared plane holds the same value, so the write is invariant under the SW_64KB_Z_X
     * element permutation and needs no tiling maths.
     *
     * `native_buf` is the opaque nvmtl_native_buf* the capture recorded; the bridge resolves its CPU mapping.
     * `elem_bytes` is 4 (D32F) or 1 (S8); `pattern` is repeated every `elem_bytes` for the whole span.
     * Return 0 on success. When the callback is NULL, or the capture has no host-mapped plane, a Clear load
     * action fails closed. */
    int (*fill_native)(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                       uint32_t elem_bytes, uint32_t pattern);
    /* Wave 17B (Item 269): host CPU mapping of a VMID-B native buffer (NULL when unavailable). Used only to
     * stage converted vertex-format records into the aux slot when the AIR-typed load does not match the
     * Metal vertex format; NULL makes such draws fail closed to RADV. */
    void *(*native_buf_host)(void *ctx, void *native_buf);
    void *ctx;

    uint64_t attr_ring_va;
    uint32_t attr_ring_bytes;

    /* Optional Set-0 T#/S# staging slot (required when the PS declares textures). */
    uint64_t set0_va;
    void    *set0_cpu_buf;
    size_t   set0_cap;

    /* Wave 10 W10-NM1: optional 64B-aligned high-window VMID-B staging slot for the VS vertex-input table
     * (512 B) followed by an optional VBO V# table (128 B). Required when a VS uses [[stage_in]] or when the
     * inline V# budget is exhausted. Never consumed by the default (no vertex descriptor) path. */
    uint64_t aux_va;
    void    *aux_cpu_buf;
    size_t   aux_cap;

    uint64_t fence_va;
    uint64_t fence_seq;
} nvmtl_g2_runtime_submit_io;

typedef struct {
    uint64_t               seqno;
    uint32_t               ib_dwords;
    uint32_t               draws_emitted;
    uint32_t               indexed_draws;
    uint32_t               depth_stencil_draws;
    uint32_t               mrt_draws;
    uint32_t               set0_bytes_written;
    uint32_t               sample_count;
    uint32_t               textured;
    uint32_t               resolve_emitted;
    uint32_t               clear_emitted;
    uint32_t               pipeline_switches;
    uint32_t               state_switches;
    uint32_t               aux_bytes_written;
    /* Wave 18B (Item 272): per-draw 64B-aligned PS Set-0 descriptor-table plan. draw_ps_desc_table_va[i]
     * is the VA wired to nvmtl_g2_draw_t.ps_desc_table_va when Track A's NVMTL_G2_DRAW_HAS_PS_DESC_TABLE
     * contract is present; always populated so tests can observe the runtime plan. */
    uint32_t               draw_ps_desc_table_count;
    uint64_t               draw_ps_desc_table_va[NVMTL_G2_MAX_DRAWS];
    nvmtl_g2_eligibility_t elig;
} nvmtl_g2_runtime_submit_result;

/* Encode a G2 3D offscreen pass into a caller-owned PM4 IB buffer WITHOUT submitting it or
 * appending the two tail NOPs. Used by the unified multi-pass coordinator (Item 179 / P6-2)
 * so G2 3D and G1 2D passes can be chained inside one command buffer with inter-pass barriers.
 * Does NOT mutate G2 attempt/submit/fallback counters; caller tracks multi-pass telemetry.
 * On failure, writes *fail_mask_out (if non-NULL) and returns -1. */
int nvmtl_g2_runtime_encode_pass_ib(const nvmtl_g2_runtime_capture *cap,
                                    const nvmtl_g2_runtime_submit_io *io,
                                    uint32_t *ib_out,
                                    size_t ib_cap_dw,
                                    size_t *ib_ndw_out,
                                    nvmtl_g2_runtime_submit_result *res_out,
                                    uint64_t *fail_mask_out);

/* Validate the captured G2 3D pass, compile VS/PS via the Graphics ABI v2 hook, register ISA,
 * allocate scratch when needed, emit the G2 pass through nvmtl_g2_emit_pass(), re-validate all
 * GFX11 hardware invariants, append the two tail NOPs, and submit via io->submit_ib().
 * Any refusal updates G2 telemetry and returns -1 with zero GPU submission. */
int nvmtl_g2_runtime_encode_and_submit(const nvmtl_g2_runtime_capture *cap,
                                       const nvmtl_g2_runtime_submit_io *io,
                                       nvmtl_g2_runtime_submit_result *res_out);

/* Thread-local diagnostic for the most recent encode_and_submit() refusal (never NULL, "" if none). */
const char *nvmtl_g2_runtime_last_error(void);

/* Wave 16 W16-NM2 interface I-3: exact fail-closed bitmask of the most recent encode-time refusal.
 * `cap == NULL` returns the calling thread's last refusal mask (0 if none). With a capture, returns the
 * capture's recorded mask from its most recent encode attempt, falling back to the thread-local mask when
 * the capture has not recorded one yet. Never collapses the reason to a generic bit. */
uint32_t nvmtl_g2_runtime_last_fail_mask(const nvmtl_g2_runtime_capture *cap);

/* Wave 16 integration (Item 266): clear the calling thread's last refusal mask so a later
 * nvmtl_g2_runtime_last_fail_mask(cap) cannot observe a stale refusal from an unrelated capture. */
void nvmtl_g2_runtime_reset_last_fail_mask(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G2_RUNTIME_H */
