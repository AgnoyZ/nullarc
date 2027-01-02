/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nvsc.h - Item 323: shared on-memory NVSC (native strict compute /
 * graphics result) version-2 container layout. The strict compile adapter emits
 * it and the strict compute pipeline/capture loader consumes compute entries.
 * Fixed little-endian header followed by entry name, canonical AIR text and
 * native NIR/ACO ISA. No LLVM, Vulkan, device or environment dependency.
 */
#ifndef NVMTL_AIR_NVSC_H
#define NVMTL_AIR_NVSC_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_NVSC_MAGIC          "NVSC"
/* Legacy single-RT graphics/compute container version (header-compatible with
 * every existing NVSC v1 consumer). Multi-RT/compositor metadata is carried by
 * the versioned trailing extension below and uses a distinct version so that
 * legacy readers reject it cleanly instead of mis-parsing reserved fields. */
#define NVMTL_AIR_NVSC_VERSION        2u
#define NVMTL_AIR_NVSC_VERSION_LEGACY 2u
#define NVMTL_AIR_NVSC_VERSION_COMPOSITOR 3u
#define NVMTL_AIR_NVSC_HEADER_BYTES   640u

#define NVMTL_AIR_NVSC_NATIVE_COMPUTE  1u
#define NVMTL_AIR_NVSC_NATIVE_GRAPHICS 2u

#define NVMTL_AIR_NVSC_STAGE_COMPUTE  1u
#define NVMTL_AIR_NVSC_STAGE_VERTEX   2u
#define NVMTL_AIR_NVSC_STAGE_FRAGMENT 3u

#define NVMTL_AIR_NVSC_MAX_BUFFERS 8u
#define NVMTL_AIR_NVSC_MAX_SCALARS 8u
#define NVMTL_AIR_NVSC_MAX_SLOTS   8u
#define NVMTL_AIR_NVSC_MAX_PARAMS  8u
#define NVMTL_AIR_NVSC_MAX_ENTRY   63u

#define NVMTL_AIR_NVSC_SAMPLE_BOUND "; nullarc.strict.sample2d bound"
#define NVMTL_AIR_NVSC_SAMPLE_PIXEL "; nullarc.strict.sample2d pixel"
#define NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE 1u
#define NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE 2u
#define NVMTL_AIR_NVSC_STATIC_INIT "; nullarc.strict.fragment static_init"
#define NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR "; nullarc.strict.fragment quartzcore_compositor"

static inline int nvmtl_air_nvsc_is_quartzcore_compositor(const char *text, size_t len)
{
    const size_t n = sizeof(NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR) - 1u;
    return text && len >= n &&
           memcmp(text, NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR, n) == 0;
}

static inline int nvmtl_air_nvsc_has_static_init(const char *text, size_t len)
{
    const size_t n = sizeof(NVMTL_AIR_NVSC_STATIC_INIT) - 1u;
    return text && len > n && text[n] == '\n' &&
           memcmp(text, NVMTL_AIR_NVSC_STATIC_INIT, n) == 0;
}

static inline uint32_t nvmtl_air_nvsc_sample_mode(const char *text, size_t len)
{
    const size_t n = sizeof(NVMTL_AIR_NVSC_SAMPLE_BOUND) - 1u;
    if (!text || len <= n || text[n] != '\n') return 0u;
    if (memcmp(text, NVMTL_AIR_NVSC_SAMPLE_BOUND, n) == 0)
        return NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE;
    if (memcmp(text, NVMTL_AIR_NVSC_SAMPLE_PIXEL, n) == 0)
        return NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE;
    return 0u;
}

/* Match the guarded semantic decoder access encoding (0 none, 1 read,
 * 2 write, 3 read_write) without depending on the decoder header. */
#define NVMTL_AIR_NVSC_ACCESS_NONE       0u
#define NVMTL_AIR_NVSC_ACCESS_READ       1u
#define NVMTL_AIR_NVSC_ACCESS_WRITE      2u
#define NVMTL_AIR_NVSC_ACCESS_READ_WRITE 3u

#define NVMTL_AIR_NVSC_COMPUTE_MODE_CLASSIC    0u
#define NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS 1u

#define NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED      1u
#define NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT 2u

/* Header offsets (little endian). Fields 0..63 are the historical NVSC v1
 * header prefix; v2 appends the structured layout/summary fields and fixes the
 * header at NVMTL_AIR_NVSC_HEADER_BYTES. Every unused byte must be zero. */
#define NVMTL_AIR_NVSC_OFF_MAGIC              0u
#define NVMTL_AIR_NVSC_OFF_VERSION            4u
#define NVMTL_AIR_NVSC_OFF_STAGE              8u
#define NVMTL_AIR_NVSC_OFF_NATIVE_KIND        12u
#define NVMTL_AIR_NVSC_OFF_NATIVE_STATUS      16u
#define NVMTL_AIR_NVSC_OFF_ENTRY_LEN          20u
#define NVMTL_AIR_NVSC_OFF_ISA_LEN            24u
#define NVMTL_AIR_NVSC_OFF_TEXT_LEN           32u
#define NVMTL_AIR_NVSC_OFF_RSRC1              40u
#define NVMTL_AIR_NVSC_OFF_RSRC2              44u
#define NVMTL_AIR_NVSC_OFF_RSRC3              48u
#define NVMTL_AIR_NVSC_OFF_RSRC4              52u
#define NVMTL_AIR_NVSC_OFF_INSTRUCTIONS       56u
#define NVMTL_AIR_NVSC_OFF_ARG_ABI            60u
#define NVMTL_AIR_NVSC_OFF_WAVE_SIZE          64u
#define NVMTL_AIR_NVSC_OFF_EXEC_SIZE          68u
#define NVMTL_AIR_NVSC_OFF_VGPRS              72u
#define NVMTL_AIR_NVSC_OFF_SGPRS              76u
#define NVMTL_AIR_NVSC_OFF_LDS_BYTES          80u
#define NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE   84u
#define NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT    88u
#define NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES   92u
#define NVMTL_AIR_NVSC_OFF_N_BUFFERS          96u
#define NVMTL_AIR_NVSC_OFF_N_SCALARS          100u
#define NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS        104u
#define NVMTL_AIR_NVSC_OFF_LAYOUT_VALID       108u
#define NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS      112u
#define NVMTL_AIR_NVSC_OFF_RESERVED0          116u
#define NVMTL_AIR_NVSC_OFF_TG0                120u
#define NVMTL_AIR_NVSC_OFF_TG1                124u
#define NVMTL_AIR_NVSC_OFF_TG2                128u
#define NVMTL_AIR_NVSC_OFF_PARAM_COUNT        132u
#define NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS     136u
#define NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM   140u
#define NVMTL_AIR_NVSC_OFF_COMPUTE_MODE       144u
#define NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT    148u
#define NVMTL_AIR_NVSC_OFF_BUFFER_PARAM       152u
#define NVMTL_AIR_NVSC_OFF_BUFFER_BINDING     184u
#define NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS      216u
#define NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE   248u
#define NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN  280u
#define NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS       312u
#define NVMTL_AIR_NVSC_OFF_SCALAR_PARAM       344u
#define NVMTL_AIR_NVSC_OFF_SCALAR_BINDING     376u
#define NVMTL_AIR_NVSC_OFF_SCALAR_BYTES       408u
#define NVMTL_AIR_NVSC_OFF_ARG_SLOTS          440u
#define NVMTL_AIR_NVSC_ARG_SLOT_BYTES         16u
#define NVMTL_AIR_NVSC_OFF_RESERVED_END       568u

/* Item 325: graphics (constant VS/PS) stage metadata lives in the fixed
 * 72-byte region after the compute arg-slot table. Compute entries leave every
 * word in this region zero; graphics entries fill the exact stage/interface
 * fields below and must leave the trailing reserved words zero. */
#define NVMTL_AIR_NVSC_OFF_GRAPHICS_FIELDS     NVMTL_AIR_NVSC_OFF_RESERVED_END
#define NVMTL_AIR_NVSC_GRAPHICS_FIELDS_BYTES   72u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG      568u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT  572u
#define NVMTL_AIR_NVSC_OFF_GFX_PA_CL_VS_OUT_CNTL      576u
#define NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS       580u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA       584u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR      588u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL      592u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT  596u
#define NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK         600u
#define NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL         604u
#define NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL      608u
#define NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT    612u
#define NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR        616u
#define NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR         620u
#define NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS            624u
#define NVMTL_AIR_NVSC_OFF_GFX_RESERVED1              628u
#define NVMTL_AIR_NVSC_OFF_GFX_RESERVED2              632u
#define NVMTL_AIR_NVSC_OFF_GFX_RESERVED3              636u
#define NVMTL_AIR_NVSC_OFF_GFX_RESERVED_END           640u

/* Feature-flag bit packing for graphics entries (compute keeps zero). */
#define NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD     (1u << 0)
#define NVMTL_AIR_NVSC_GFX_FEATURE_HAS_TEXTURES    (1u << 1)
#define NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING (1u << 2)
#define NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT        8u
#define NVMTL_AIR_NVSC_GFX_NUM_INPUTS_MASK         0xFFu
#define NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT        16u
#define NVMTL_AIR_NVSC_GFX_N_TEXTURES_MASK         0xFFu
#define NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT        24u
#define NVMTL_AIR_NVSC_GFX_N_SAMPLERS_MASK         0xFFu

/*
 * ---- Compositor NVSC v2 feature extension (container version 3) -----------
 *
 * Contract summary (Track G20-B, consumed by the strict render capture parser
 * in Track G20-C2):
 *
 *   - A legacy single-RT entry keeps container version 2
 *     (NVMTL_AIR_NVSC_VERSION_LEGACY): the exact 640-byte header followed by
 *     entry name, canonical AIR text and native ISA (the historical NVSC v1
 *     payload). Nothing in that layout changes.
 *   - When a QuartzCore compositor stage needs metadata beyond the legacy
 *     single-RT defaults (more than one color attachment, any texture or
 *     sampler binding, or a partial color write mask), strict compile emits
 *     container version 3 (NVMTL_AIR_NVSC_VERSION_COMPOSITOR): the identical
 *     640-byte base header with the identical entry/text/ISA layout, followed
 *     immediately after the ISA by one fixed 64-byte little-endian extension
 *     record. The base header fields keep their meaning (stage, counts,
 *     SPI_SHADER_COL_FORMAT, CB_SHADER_MASK, FEATURE_FLAGS texture/sampler
 *     counts); version 3 only adds the explicit compositor binding contract.
 *   - The extension is fail-closed: magic/version/known feature bits,
 *     reserved-zero bytes, attachment bounds (1..8), texture/sampler bounds
 *     (0..16 each, 32 combined with the Set-0 table limit), binding-mask
 *     popcounts and write-mask/format nibble consistency are all validated.
 *     Unknown flag bits or inconsistent counts are rejected.
 *   - Legacy readers that accept only version 2 reject version 3 with a clean
 *     version error; version-3 readers parse the base header, locate the
 *     extension at header + entry_len + text_len + isa_len and validate the
 *     exact file length before trusting any field.
 *
 * Extension byte layout (little endian, 64 bytes, every unused byte zero):
 *   off  0  u32  magic "NVX2" (0x3258564E)
 *   off  4  u32  extension version (1)
 *   off  8  u32  feature flags (NVMTL_AIR_NVSC_COMP_FLAG_*)
 *   off 12  u32  color attachment count (1..8)
 *   off 16  u32  per-RT format nibbles (SPI_SHADER_COL_FORMAT encoding)
 *   off 20  u32  per-RT write-mask nibbles (CB_SHADER_MASK encoding)
 *   off 24  u32  texture binding count (0..16)
 *   off 28  u32  texture binding mask (bits 0..15 = Metal texture indices)
 *   off 32  u32  sampler binding count (0..16)
 *   off 36  u32  sampler binding mask (bits 0..15 = Metal sampler indices)
 *   off 40  u32  blend compatibility flags
 *   off 44  u32  write-mask compatibility flags
 *   off 48  .. 63 reserved, must be zero
 */
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_MAGIC    0x3258564Eu /* "NVX2" LE */
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_VERSION  1u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES    64u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MAGIC          0u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_VERSION        4u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_FLAGS          8u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT    12u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_FORMATS  16u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_MASKS    20u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_COUNT      24u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_MASK       28u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_COUNT     32u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_MASK      36u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_BLEND_FLAGS    40u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MASK_FLAGS     44u
#define NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_RESERVED       48u

#define NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS       8u
#define NVMTL_AIR_NVSC_MAX_COMPOSITOR_TEXTURES     16u
#define NVMTL_AIR_NVSC_MAX_COMPOSITOR_SAMPLERS     16u

#define NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT         (1u << 0)
#define NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED         (1u << 1)
#define NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK (1u << 2)
#define NVMTL_AIR_NVSC_COMP_FLAGS_KNOWN          \
    (NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED | \
     NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK)

/* Blend compatibility: bit 0 = the shader itself requires no fixed-function
 * blend (always set for a validated strict shader); bit 1 = every active
 * target is an FP16_ABGR export with a non-zero mask, so fixed-function
 * blending is compatible at the pipeline level (the runtime still owns the
 * actual blend state). */
#define NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED (1u << 0)
#define NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK    (1u << 1)
#define NVMTL_AIR_NVSC_COMP_BLEND_FLAGS_KNOWN \
    (NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED | \
     NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK)

/* Write-mask compatibility: bit 0 = every active target exports the full
 * 0xF channel mask; bit 1 = at least one active target exports a partial
 * channel mask (a runtime supporting per-target write masks is required). */
#define NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL    (1u << 0)
#define NVMTL_AIR_NVSC_COMP_MASK_FLAG_PARTIAL     (1u << 1)
#define NVMTL_AIR_NVSC_COMP_MASK_FLAGS_KNOWN \
    (NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL | NVMTL_AIR_NVSC_COMP_MASK_FLAG_PARTIAL)

typedef struct {
    uint32_t flags;                       /* NVMTL_AIR_NVSC_COMP_FLAG_* */
    uint32_t color_attachment_count;      /* 1..8 */
    uint32_t color_attachment_formats;    /* 4-bit RT format nibbles */
    uint32_t color_attachment_write_mask; /* 4-bit CB_SHADER_MASK nibbles */
    uint32_t texture_count;               /* 0..16 */
    uint32_t texture_binding_mask;        /* bits 0..15 */
    uint32_t sampler_count;               /* 0..16 */
    uint32_t sampler_binding_mask;        /* bits 0..15 */
    uint32_t blend_compat_flags;          /* NVMTL_AIR_NVSC_COMP_BLEND_FLAG_* */
    uint32_t write_mask_compat_flags;     /* NVMTL_AIR_NVSC_COMP_MASK_FLAG_* */
} nvmtl_air_nvsc_compositor_t;

static inline uint32_t nvmtl_air_nvsc_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t nvmtl_air_nvsc_le64(const uint8_t *p)
{
    return (uint64_t)nvmtl_air_nvsc_le32(p) |
           ((uint64_t)nvmtl_air_nvsc_le32(p + 4u) << 32);
}

static inline void nvmtl_air_nvsc_store32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t nvmtl_air_nvsc_popcount16(uint32_t v)
{
    uint32_t n = 0u;
    v &= 0xFFFFu;
    while (v) { n += v & 1u; v >>= 1; }
    return n;
}

/* True when the compositor metadata cannot be represented by the legacy
 * version-2 single-RT header alone. */
static inline int nvmtl_air_nvsc_compositor_required(const nvmtl_air_nvsc_compositor_t *meta)
{
    if (!meta) return 0;
    return meta->color_attachment_count != 1u || meta->texture_count != 0u ||
           meta->sampler_count != 0u ||
           (meta->flags & (NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT |
                           NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED |
                           NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK)) != 0u;
}

/* Validate and encode compositor metadata into a 64-byte extension record.
 * Returns 1 on success, 0 on any malformed/inconsistent field. */
static inline int nvmtl_air_nvsc_compositor_ext_encode(uint8_t out[NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES],
                                                       const nvmtl_air_nvsc_compositor_t *meta)
{
    if (!out || !meta) return 0;
    if ((meta->flags & ~NVMTL_AIR_NVSC_COMP_FLAGS_KNOWN) != 0u ||
        (meta->blend_compat_flags & ~NVMTL_AIR_NVSC_COMP_BLEND_FLAGS_KNOWN) != 0u ||
        (meta->write_mask_compat_flags & ~NVMTL_AIR_NVSC_COMP_MASK_FLAGS_KNOWN) != 0u)
        return 0;
    if (meta->color_attachment_count == 0u ||
        meta->color_attachment_count > NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS)
        return 0;
    if (meta->texture_count > NVMTL_AIR_NVSC_MAX_COMPOSITOR_TEXTURES ||
        meta->sampler_count > NVMTL_AIR_NVSC_MAX_COMPOSITOR_SAMPLERS)
        return 0;
    if ((meta->texture_binding_mask & ~0xFFFFu) != 0u ||
        (meta->sampler_binding_mask & ~0xFFFFu) != 0u ||
        nvmtl_air_nvsc_popcount16(meta->texture_binding_mask) != meta->texture_count ||
        nvmtl_air_nvsc_popcount16(meta->sampler_binding_mask) != meta->sampler_count)
        return 0;
    uint32_t active = 0u, partial = 0u;
    for (uint32_t rt = 0u; rt < NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS; rt++) {
        const uint32_t cf = (meta->color_attachment_formats >> (rt * 4u)) & 0xFu;
        const uint32_t cm = (meta->color_attachment_write_mask >> (rt * 4u)) & 0xFu;
        if ((cf == 0u) != (cm == 0u)) return 0;
        if (cf == 0u) continue;
        if (cf > 9u) return 0;
        active++;
        if (cm != 0xFu) partial = 1u;
    }
    if (active != meta->color_attachment_count) return 0;
    if (((meta->flags & NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT) != 0u) !=
        (meta->color_attachment_count > 1u)) return 0;
    if (((meta->flags & NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED) != 0u) !=
        (meta->texture_count != 0u || meta->sampler_count != 0u)) return 0;
    if (((meta->flags & NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK) != 0u) !=
        (partial != 0u)) return 0;
    memset(out, 0, NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MAGIC,
                           NVMTL_AIR_NVSC_COMPOSITOR_EXT_MAGIC);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_VERSION,
                           NVMTL_AIR_NVSC_COMPOSITOR_EXT_VERSION);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_FLAGS, meta->flags);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT,
                           meta->color_attachment_count);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_FORMATS,
                           meta->color_attachment_formats);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_MASKS,
                           meta->color_attachment_write_mask);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_COUNT,
                           meta->texture_count);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_MASK,
                           meta->texture_binding_mask);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_COUNT,
                           meta->sampler_count);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_MASK,
                           meta->sampler_binding_mask);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_BLEND_FLAGS,
                           meta->blend_compat_flags);
    nvmtl_air_nvsc_store32(out + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MASK_FLAGS,
                           meta->write_mask_compat_flags);
    return 1;
}

/* Decode and validate a 64-byte compositor extension record. Returns 1 on
 * success and fills *out; 0 on any malformed, reserved-nonzero, out-of-range
 * or inconsistent field. */
static inline int nvmtl_air_nvsc_compositor_ext_decode(const uint8_t *ext, size_t len,
                                                       nvmtl_air_nvsc_compositor_t *out)
{
    if (!ext || !out || len != NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES) return 0;
    if (nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MAGIC) !=
            NVMTL_AIR_NVSC_COMPOSITOR_EXT_MAGIC ||
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_VERSION) !=
            NVMTL_AIR_NVSC_COMPOSITOR_EXT_VERSION)
        return 0;
    for (size_t i = NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_RESERVED;
         i < NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES; i++) {
        if (ext[i] != 0u) return 0;
    }
    nvmtl_air_nvsc_compositor_t m;
    memset(&m, 0, sizeof m);
    m.flags = nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_FLAGS);
    m.color_attachment_count =
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT);
    m.color_attachment_formats =
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_FORMATS);
    m.color_attachment_write_mask =
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_MASKS);
    m.texture_count = nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_COUNT);
    m.texture_binding_mask = nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_MASK);
    m.sampler_count = nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_COUNT);
    m.sampler_binding_mask = nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_MASK);
    m.blend_compat_flags =
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_BLEND_FLAGS);
    m.write_mask_compat_flags =
        nvmtl_air_nvsc_le32(ext + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MASK_FLAGS);
    /* Reuse the encoder's consistency validation without touching bytes. */
    if ((m.flags & ~NVMTL_AIR_NVSC_COMP_FLAGS_KNOWN) != 0u ||
        (m.blend_compat_flags & ~NVMTL_AIR_NVSC_COMP_BLEND_FLAGS_KNOWN) != 0u ||
        (m.write_mask_compat_flags & ~NVMTL_AIR_NVSC_COMP_MASK_FLAGS_KNOWN) != 0u)
        return 0;
    if (m.color_attachment_count == 0u ||
        m.color_attachment_count > NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS ||
        m.texture_count > NVMTL_AIR_NVSC_MAX_COMPOSITOR_TEXTURES ||
        m.sampler_count > NVMTL_AIR_NVSC_MAX_COMPOSITOR_SAMPLERS ||
        (m.texture_binding_mask & ~0xFFFFu) != 0u ||
        (m.sampler_binding_mask & ~0xFFFFu) != 0u ||
        nvmtl_air_nvsc_popcount16(m.texture_binding_mask) != m.texture_count ||
        nvmtl_air_nvsc_popcount16(m.sampler_binding_mask) != m.sampler_count)
        return 0;
    uint32_t active = 0u, partial = 0u;
    for (uint32_t rt = 0u; rt < NVMTL_AIR_NVSC_MAX_COLOR_ATTACHMENTS; rt++) {
        const uint32_t cf = (m.color_attachment_formats >> (rt * 4u)) & 0xFu;
        const uint32_t cm = (m.color_attachment_write_mask >> (rt * 4u)) & 0xFu;
        if ((cf == 0u) != (cm == 0u)) return 0;
        if (cf == 0u) continue;
        if (cf > 9u) return 0;
        active++;
        if (cm != 0xFu) partial = 1u;
    }
    if (active != m.color_attachment_count) return 0;
    if (((m.flags & NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT) != 0u) !=
        (m.color_attachment_count > 1u)) return 0;
    if (((m.flags & NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED) != 0u) !=
        (m.texture_count != 0u || m.sampler_count != 0u)) return 0;
    if (((m.flags & NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK) != 0u) !=
        (partial != 0u)) return 0;
    *out = m;
    return 1;
}

/* Locate and validate the trailing version-3 compositor extension of a full
 * NVSC blob. Returns 1 on success, 0 for any non-version-3, truncated,
 * trailing-data or malformed extension input. */
static inline int nvmtl_air_nvsc_parse_compositor_ext(const uint8_t *nvsc, size_t nvsc_len,
                                                      nvmtl_air_nvsc_compositor_t *out)
{
    if (!nvsc || !out || nvsc_len < NVMTL_AIR_NVSC_HEADER_BYTES + NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES)
        return 0;
    if (memcmp(nvsc + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u) != 0 ||
        nvmtl_air_nvsc_le32(nvsc + NVMTL_AIR_NVSC_OFF_VERSION) !=
            NVMTL_AIR_NVSC_VERSION_COMPOSITOR)
        return 0;
    const uint64_t entry_len = nvmtl_air_nvsc_le32(nvsc + NVMTL_AIR_NVSC_OFF_ENTRY_LEN);
    const uint64_t text_len = nvmtl_air_nvsc_le64(nvsc + NVMTL_AIR_NVSC_OFF_TEXT_LEN);
    const uint64_t isa_len = nvmtl_air_nvsc_le64(nvsc + NVMTL_AIR_NVSC_OFF_ISA_LEN);
    if (entry_len == 0u || entry_len > 0xFFFFFFFFu || text_len == 0u ||
        isa_len < 4u || (isa_len & 3u) != 0u)
        return 0;
    const uint64_t base = (uint64_t)NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + isa_len;
    if (base > UINT64_MAX - NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES ||
        base + NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES != (uint64_t)nvsc_len)
        return 0;
    return nvmtl_air_nvsc_compositor_ext_decode(nvsc + (size_t)base,
                                                NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES, out);
}

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(NVMTL_AIR_NVSC_OFF_ARG_SLOTS +
                   NVMTL_AIR_NVSC_MAX_SLOTS * NVMTL_AIR_NVSC_ARG_SLOT_BYTES ==
                   NVMTL_AIR_NVSC_OFF_RESERVED_END,
               "NVSC arg slot table must end at the reserved region");
_Static_assert(NVMTL_AIR_NVSC_OFF_RESERVED_END <= NVMTL_AIR_NVSC_HEADER_BYTES,
               "NVSC fixed field region exceeds the header");
_Static_assert(NVMTL_AIR_NVSC_OFF_GRAPHICS_FIELDS +
                   NVMTL_AIR_NVSC_GRAPHICS_FIELDS_BYTES ==
                   NVMTL_AIR_NVSC_HEADER_BYTES,
               "NVSC graphics fields must fill the remaining header bytes");
_Static_assert(NVMTL_AIR_NVSC_OFF_GFX_RESERVED_END == NVMTL_AIR_NVSC_HEADER_BYTES,
               "NVSC graphics reserved end mismatch");
#endif

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NVSC_H */
