/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_gfx_layout.h - Wave 10 (W10-NM3, Item 233): pure, deterministic, fail-closed GFX11
 * Graphics Binding Layout Contract for the Stage 3 AIR -> NIR Graphics ABI v2 results.
 *
 * The contract is intentionally self-contained (no Metal, no Vulkan, no IOKit, no device, no dlopen) so both
 * the opt-in loader and the Native Render G1/G2 runtimes can validate a compiled graphics result through one
 * shared implementation without growing a dependency on each other.
 *
 * CONTRACT SUMMARY
 *
 *   - Stage must be VERTEX (2) or FRAGMENT (3); wave_size must be 32 (GFX11 Wave32 interlock).
 *   - ISA must be 4-byte aligned, end in s_endpgm (0xBFB00000), and for VS begin with the NGG-VS s[0:1]
 *     ring_offsets prefix (0xBE8E010C). PS must not contain the unconditional-discard dword (0x917E7E7E).
 *   - RSRC2.SCRATCH_EN must agree with scratch_bytes_per_wave (256-byte granularity when enabled).
 *   - USER_DATA budget is the hardware 16-SGPR limit. user_sgprs == 1 is always invalid except for the
 *     Phase 18 PS layout whose single word is the NULLARC_AIR_NIR_SLOT_BASE_INSTANCE slot.
 *   - n_buffers <= 8, n_scalars <= 8, texture/sampler slots <= 32 (matching the front end's direct
 *     USER_DATA budget and the Set-0 T#/S# descriptor table limit).
 *   - Direct layout: every buffer BDA (2 words), inline scalar (1 or 2 words), optional Set-0 descriptor-table
 *     pointer (2 words), optional VS attribute-ring V# (4 words), optional VS vertex-input table pointer
 *     (2 words) and optional Phase 18 base_instance slot (2 words for the VS {base_vertex, base_instance}
 *     pair, 1 word for PS) must be in range, non-overlapping, and cover USER_DATA[0..user_sgprs) with no holes.
 *   - Argument-table layout: USER_DATA[0:1] is the 8-byte-aligned table GPUVA; buffer (8-byte) and scalar
 *     (4/8-byte) entries must be aligned, non-overlapping and inside arg_buffer_bytes (8-byte aligned, <= 1024);
 *     the optional Set-0 descriptor-table pointer, VS attribute ring, VS vertex-input table and base_instance
 *     slot live in USER_DATA after [0:1] and must not overlap anything else or overflow user_sgprs.
 *   - VS invariants: varyings require vs_has_attr_ring with a valid 4-word attr_ring_sgpr_offset; zero varyings
 *     must not declare an attribute ring. GE_PC_ALLOC is derived from RSRC4.LATE_ALLOC_GS (late_alloc == 0 =>
 *     0, else OVERSUB_EN | NUM_PC_LINES(255)). A VS with textures carries the Set-0 descriptor table followed
 *     by the attribute ring/vertex-input table/base_instance slots (PS layout unchanged).
 *   - PS invariants: SPI_PS_INPUT_ENA/ADDR must satisfy Mesa's GFX11 validity rule, SPI_PS_IN_CONTROL must set
 *     PS_W32_EN, SPI_SHADER_COL_FORMAT and CB_SHADER_MASK must be non-zero, SPI_BARYC_CNTL must satisfy the
 *     shared GFX11 1x whitelist in nvmtl_gfx11_spi_baryc.h (0x00020000 SAMPLE always; 0x00000000 CENTER only
 *     when POS_x/y/z/w_FLOAT_ENA (0x00000F00) is enabled for interpolated inputs; all other bits fail closed),
 *     DB_SHADER_CONTROL must select EARLY_Z_THEN_LATE_Z and set KILL_ENABLE iff has_discard.
 *   - The split PWS + 64-bit EOP fence invariant is a PM4 stream property and is checked by
 *     nvmtl_air_nir_gfx_layout_check_split_pws_fence().
 */
#ifndef NVMTL_AIR_NIR_GFX_LAYOUT_H
#define NVMTL_AIR_NIR_GFX_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_gfx11_spi_baryc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GFX11 hardware / contract limits. */
#define NVMTL_AIR_NIR_GFX_MAX_BUFFERS       8u
#define NVMTL_AIR_NIR_GFX_MAX_SCALARS       8u
#define NVMTL_AIR_NIR_GFX_MAX_USER_SGPRS    16u
#define NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS     32u /* matches NVMTL_AIR_NIR_MAX_TEX_SLOTS */
#define NVMTL_AIR_NIR_GFX_SGPR_NONE         NULLARC_AIR_NIR_GFX_SGPR_NONE

/* Track G20-B compositor NVSC v2 contract limits (shared with
 * nvmtl_air_nvsc.h): a compositor fragment stage exports 1..8 color
 * attachments and binds at most 16 textures and 16 samplers inside the
 * 32-entry Set-0 descriptor table. */
#define NVMTL_AIR_NIR_GFX_MAX_COLOR_ATTACHMENTS   8u
#define NVMTL_AIR_NIR_GFX_MAX_COMPOSITOR_TEXTURES 16u
#define NVMTL_AIR_NIR_GFX_MAX_COMPOSITOR_SAMPLERS 16u

/* GFX11 hardware invariant constants (shared with the Native Render runtime validators). */
#define NVMTL_AIR_NIR_GFX_S_ENDPGM                 0xBFB00000u
#define NVMTL_AIR_NIR_GFX_NGG_VS_SGPR_PREFIX_DW0   0xBE8E010Cu
#define NVMTL_AIR_NIR_GFX_UNCONDITIONAL_DISCARD_DW 0x917E7E7Eu
#define NVMTL_AIR_NIR_GFX_SPI_PS_PERSP_ANY_MASK    0x0000000Fu
#define NVMTL_AIR_NIR_GFX_SPI_PS_BARYC_STIPPLE_MASK 0x000000FFu
#define NVMTL_AIR_NIR_GFX_SPI_PS_POS_W_FLOAT_ENA   (1u << 11)
#define NVMTL_AIR_NIR_GFX_SPI_PS_IN_CONTROL_W32   0x00008000u
#define NVMTL_AIR_NIR_GFX_SPI_BARYC_CNTL_SAMPLE_LOC 0x00020000u
#define NVMTL_AIR_NIR_GFX_DB_SHADER_Z_ORDER_MASK   0x00000030u
#define NVMTL_AIR_NIR_GFX_DB_SHADER_Z_ORDER_EARLY_LATE 0x00000010u
#define NVMTL_AIR_NIR_GFX_DB_SHADER_KILL_ENABLE    0x00000040u
#define NVMTL_AIR_NIR_GFX_RSRC2_SCRATCH_EN         0x00000001u
#define NVMTL_AIR_NIR_GFX_SCRATCH_GRANULARITY      256u
#define NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_OVERSUB_EN   1u
#define NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_NUM_PC_LINES_255 (255u << 1)

/* Loader-side graphics binding limits. A zero field selects the contract default (8 / 8 / 32). */
typedef struct {
    uint32_t max_buffers;        /* <= 8; 0 = 8 */
    uint32_t max_scalars;        /* <= 8; 0 = 8 */
    uint32_t max_texture_slots;  /* <= 32; 0 = 32 */
} nvmtl_air_nir_gfx_layout_limits;

/* Validated layout summary (pure values, no owned pointers). */
typedef struct {
    uint32_t sgpr_footprint;          /* total USER_DATA words consumed */
    uint32_t n_buffer_slots;          /* distinct buffer slots validated */
    uint32_t buffer_sgpr_offset[NVMTL_AIR_NIR_GFX_MAX_BUFFERS]; /* direct word offset, or SGPR_NONE */
    uint32_t n_scalar_slots;          /* distinct scalar slots validated */
    uint32_t scalar_sgpr_offset[NVMTL_AIR_NIR_GFX_MAX_SCALARS]; /* direct word offset, or SGPR_NONE */
    uint32_t desc_table_sgpr_offset;  /* USER_DATA word offset, or SGPR_NONE */
    uint32_t attr_ring_sgpr_offset;   /* USER_DATA word offset, or SGPR_NONE */
    uint32_t vertex_input_sgpr_offset;/* USER_DATA word offset, or SGPR_NONE */
    uint32_t base_instance_sgpr_offset;/* Phase 18: USER_DATA word offset of the base_instance slot, or 0 when absent */
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t ge_pc_alloc;             /* VS: derived GE_PC_ALLOC (0 for PS) */
} nvmtl_air_nir_gfx_layout_info;

/* Derive the GFX11 GE_PC_ALLOC value from a VS RSRC4.LATE_ALLOC_GS field. Returns 0 on success, -1 on a null
 * output pointer. */
int nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t *out_ge_pc_alloc);

/* Check an emitted/persisted GE_PC_ALLOC value against the derivation from RSRC4.LATE_ALLOC_GS.
 * Returns 0 valid, -1 invalid with a single-line diagnostic. */
int nvmtl_air_nir_gfx_layout_check_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t ge_pc_alloc,
                                               char *err, size_t err_len);

/* Validate a compiled Graphics ABI v2 result against the full binding layout + GFX11 invariant contract.
 * `limits` may be NULL (contract defaults). `info` may be NULL. Returns 0 when valid, -1 on any violation
 * (fail closed) with a single-line diagnostic in err. Never touches the result. */
int nvmtl_air_nir_gfx_layout_validate(const nullarc_air_nir_graphics_result_t *r,
                                      const nvmtl_air_nir_gfx_layout_limits *limits,
                                      nvmtl_air_nir_gfx_layout_info *info,
                                      char *err, size_t err_len);

/* Wave 18B (Item 272): validate a sparse Metal [[buffer(N)]] binding map against the compact G2 BDA slot
 * contract. `buffer_binding[0..n_buffers-1]` carries the Metal binding index for each dense compiler buffer
 * slot (0..n_buffers-1). Valid iff n_buffers <= NVMTL_AIR_NIR_GFX_MAX_BUFFERS (8), every Metal index is in
 * 0..30 (NULLARC_AIR_NIR_MAX_BUFFERS-1) and unique. On success writes compact_slot[b] = b (the compact G2
 * BDA slot for dense compiler slot b) when compact_slot is non-NULL. Returns 0 valid, -1 fail-closed with a
 * single-line diagnostic in err. */
int nvmtl_air_nir_gfx_layout_validate_sparse_buffers(const uint32_t *buffer_binding,
                                                     uint32_t n_buffers,
                                                     uint32_t *compact_slot,
                                                     char *err, size_t err_len);

/* Track G20-B compositor layout summary (pure values, no owned pointers). */
typedef struct {
    uint32_t flags;                       /* NVMTL_AIR_NVSC_COMP_FLAG_* */
    uint32_t color_attachment_count;      /* active PS render targets, 1..8 */
    uint32_t color_attachment_formats;    /* SPI_SHADER_COL_FORMAT encoding */
    uint32_t color_attachment_write_mask; /* CB_SHADER_MASK encoding */
    uint32_t texture_count;               /* 0..16 */
    uint32_t sampler_count;               /* 0..16 */
    uint32_t blend_compat_flags;          /* NVMTL_AIR_NVSC_COMP_BLEND_FLAG_* */
    uint32_t write_mask_compat_flags;     /* NVMTL_AIR_NVSC_COMP_MASK_FLAG_* */
} nvmtl_air_nir_gfx_layout_compositor_info;

/* Validate a compiled graphics result against the full binding layout AND the Track G20-B compositor
 * contract (fragment stage only): 1..8 FP16_ABGR render targets with non-zero per-target export masks,
 * num_outputs == active target count, at most 16 textures and 16 samplers, and consistent write-mask
 * compatibility flags. Returns 0 valid, -1 fail-closed with a single-line diagnostic. When `info` is
 * non-NULL it receives the derived compositor summary. Never mutates the result. */
int nvmtl_air_nir_gfx_layout_validate_compositor(
    const nullarc_air_nir_graphics_result_t *r,
    nvmtl_air_nir_gfx_layout_compositor_info *info,
    char *err, size_t err_len);

/* Pure PM4 stream check for invariant 4 (split PWS flush + 64-bit EOP fence): a standalone PWS RELEASE_MEM,
 * followed by a PWS ACQUIRE_MEM, followed by a separate non-PWS DATA_SEL=64BIT fence RELEASE_MEM. Returns 0
 * valid, -1 invalid with a single-line diagnostic. */
int nvmtl_air_nir_gfx_layout_check_split_pws_fence(const uint32_t *ib, size_t ndw,
                                                   char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_GFX_LAYOUT_H */
