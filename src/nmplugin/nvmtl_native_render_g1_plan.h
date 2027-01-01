/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_plan.h - Native Render G1 WindowServer Architecture Plan,
 * Per-Render-Pass Fail-Closed Eligibility Classifier, Env Gate, IOSurface/VMID B
 * Surface Binding & Barrier Planner, and Telemetry Contract (Item 128).
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit dependencies.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * Design principles:
 *   1. FAIL-CLOSED DEFAULT: NVMTL_RENDER_BACKEND defaults to RADV ("radv" or unset).
 *      WindowServer and critical system graphics processes (WindowServer, loginwindow,
 *      CoreDisplay, Dock, WindowManager) are NEVER accidentally opted into Native
 *      Render unless BOTH:
 *        (a) NVMTL_RENDER_BACKEND=native (or shadow dry-run mode "shadow"), AND
 *        (b) NVMTL_RENDER_ALLOW_PROC explicitly lists the exact process name
 *            (comma-separated exact getprogname() matches; never "1", "all", or "*"), AND
 *        (c) NVMTL_NO_NATIVE_RENDER is NOT set to "1" (immediate kill switch).
 *   2. PER-RENDER-PASS & PER-DRAW CLASSIFICATION: Every MTLRenderPassDescriptor and
 *      captured sequence of MTLRenderCommandEncoder draw calls is validated against
 *      strict GFX11 IP_GFX G1a / G1b hardware contracts (SW_LINEAR 256B-aligned VMID B
 *      surface backing, supported pixel formats, sampleCount == 1, no depth/stencil,
 *      no MSAA resolve, no framebuffer fetch, supported blend mode, supported sampler,
 *      supported shader archetype, no VMID A address leaks). Any failure latches an
 *      exact bitmask of nvmtl_g1_fallback_bits so the encoder cleanly falls back to
 *      RADV with full diagnostic visibility.
 *   3. COHERENCY & BARRIER PLANNING: Emits an explicit barrier plan covering:
 *        - Pre-pass ACQUIRE_MEM (PWS/GCR) + RADV->Native handoff drain/sync,
 *        - Inter-draw CB/GL2 read-after-write hazards (when a draw samples a surface
 *          written earlier in the same pass or shares an overlapping render target
 *          with a prior incompatible blend/flush boundary),
 *        - Post-pass FLUSH_AND_INV_CB_META + PWS RELEASE_MEM + ACQUIRE_MEM,
 *        - Native->RADV fallback boundary drain and PhxAccel display present fence
 *          handoff (selector 22 pending/ready marks + selector 23 ARM/COMPOSITE
 *          exact-receipt ordering).
 */
#ifndef NVMTL_NATIVE_RENDER_G1_PLAN_H
#define NVMTL_NATIVE_RENDER_G1_PLAN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & Hardware Constants (GFX11 gfx1103 Phoenix, PhxBringup build 36) ----------------------------------- */

#define NVMTL_G1_MAX_COLOR_ATTACHMENTS  8u
#define NVMTL_G1_MAX_DRAWS_PER_PASS     256u
#define NVMTL_G1_MAX_FRAG_TEXTURES      8u
#define NVMTL_G1_DIRECT_DESC_SLOT_BYTES 32u
#define NVMTL_G1_MAX_FRAG_SAMPLERS      8u
#define NVMTL_G1_MAX_VERTEX_BUFFERS     8u
#define NVMTL_G1_MAX_BARRIERS           512u
#define NVMTL_G1_MAX_ALLOW_PROCS        16u
#define NVMTL_G1_MAX_PROC_NAME          64u
#define NVMTL_G1_MAX_SURFACES           32u

#define NVMTL_G1_SURF_VA_ALIGN          256u     /* GFX11 CB_COLOR0_BASE & T# BASE_256B alignment */
#define NVMTL_G1_SURF_PITCH_ALIGN       256u     /* GFX11 SW_LINEAR row pitch alignment (ac_descriptors.c:1411) */
#define NVMTL_G1_SURF_MAX_DIM           16384u   /* GFX11 14-bit MIP0_WIDTH/HEIGHT + 1 */
#define NVMTL_G1_ISA_VA_ALIGN           256u     /* GFX11 SPI_SHADER_PGM_LO alignment */

/* ---- Render Backend Gate & Process Allowlist -------------------------------------------------------------------- */

typedef enum {
    NVMTL_G1_BACKEND_RADV   = 0,  /* Default: existing Vulkan/RADV graphics path */
    NVMTL_G1_BACKEND_SHADOW = 1,  /* Dry-run telemetry profiler: classifies passes, executes on RADV */
    NVMTL_G1_BACKEND_NATIVE = 2   /* Active native IP_GFX execution for eligible passes; fail-closed to RADV */
} nvmtl_g1_backend_mode;

typedef enum {
    NVMTL_G1_TIER_NONE = 0,       /* Ineligible for native render -> RADV fallback */
    NVMTL_G1_TIER_G1A  = 1,       /* G1a: fixed 2D compositor passes (solid fill, textured quad, premul/srcAlpha, scissor) */
    NVMTL_G1_TIER_G1B  = 2        /* G1b: extended compositor passes (AIR->NIR VS/PS: rounded-rect clip, blur, tonemap, BGR10A2/RGBA16F) */
} nvmtl_g1_tier;

typedef struct {
    nvmtl_g1_backend_mode requested_mode;     /* Parsed from NVMTL_RENDER_BACKEND */
    nvmtl_g1_backend_mode effective_mode;     /* Mode after kill-switch & process allowlist enforcement */
    int                   kill_switch_active; /* 1 if NVMTL_NO_NATIVE_RENDER=1 */
    int                   allow_g1b;          /* 1 if G1b AIR->NIR graphics shaders are opted in */
    int                   process_critical;   /* 1 if progname is WindowServer/loginwindow/CoreDisplay/Dock/WindowManager */
    int                   process_allowed;    /* 1 if progname explicitly matched NVMTL_RENDER_ALLOW_PROC */
    int                   allowlist_invalid;  /* 1 if allowlist contained wildcard ("*", "all", "1") or malformed token */
    uint32_t              n_allowed_procs;
    char                  allowed_procs[NVMTL_G1_MAX_ALLOW_PROCS][NVMTL_G1_MAX_PROC_NAME];
    uint64_t              gate_refusal_mask;  /* NVMTL_G1_FB_* bits explaining why effective_mode == RADV */
} nvmtl_g1_gate_config;

/* ---- Fail-Closed Fallback Reason Bitmask ------------------------------------------------------------------------ */

typedef enum {
    NVMTL_G1_FB_BIT_GATE_DISABLED         = 0,  /* Backend is RADV, kill-switch active, or process not allowlisted */
    NVMTL_G1_FB_BIT_NULL_OR_MALFORMED     = 1,  /* Null descriptor, zero draws, draw count overflow, invalid dimensions */
    NVMTL_G1_FB_BIT_MULTI_COLOR_ATTACH    = 2,  /* color_attachment_count != 1 (MRT or 0-attachment pass) */
    NVMTL_G1_FB_BIT_MSAA                  = 3,  /* sample_count > 1, custom sample positions, or MSAA resolve present */
    NVMTL_G1_FB_BIT_DEPTH_STENCIL         = 4,  /* Depth or stencil attachment or depth/stencil test/write enabled */
    NVMTL_G1_FB_BIT_TILED_SURFACE         = 5,  /* Render target or sampled texture is tiled/private-copy (not SW_LINEAR) */
    NVMTL_G1_FB_BIT_UNSUPPORTED_FMT       = 6,  /* Unsupported color target or sampled texture pixel format for tier */
    NVMTL_G1_FB_BIT_UNSUPPORTED_LOAD_STORE= 7,  /* Unsupported load/store action (e.g. MSAA resolve, custom depth store) */
    NVMTL_G1_FB_BIT_UNSUPPORTED_LAYOUT    = 8,  /* Array layers > 1, mip > 0, non-2D texture, pitch/VA misaligned, span OOB */
    NVMTL_G1_FB_BIT_NO_VMIDB_VA           = 9,  /* Surface/buffer/ISA lacks valid 48-bit VMID B GPU VA */
    NVMTL_G1_FB_BIT_VMID_A_POISON         = 10, /* Address overlaps known RADV VMID A address (hard isolation refusal) */
    NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER    = 11, /* Shader archetype/stage not supported for current tier or missing ISA */
    NVMTL_G1_FB_BIT_UNSUPPORTED_BLEND     = 12, /* Blend factors/op/write-mask/dual-src/constant-color unsupported */
    NVMTL_G1_FB_BIT_UNSUPPORTED_SAMPLER   = 13, /* Sampler uses anisotropy > 1, compare, custom border, or unsupported wrap */
    NVMTL_G1_FB_BIT_UNSUPPORTED_PRIMITIVE = 14, /* Unsupported primitive topology, indirect draw, tessellation, or instancing */
    NVMTL_G1_FB_BIT_UNSUPPORTED_RASTER    = 15, /* Line fill mode, depth bias/clip, culling/winding mismatch, or invalid scissor/VP */
    NVMTL_G1_FB_BIT_FRAMEBUFFER_FETCH     = 16, /* Fragment shader reads [[color(n)]] framebuffer fetch */
    NVMTL_G1_FB_BIT_STORAGE_TEX_WRITE     = 17, /* Fragment shader writes storage image / UAV */
    NVMTL_G1_FB_BIT_VISIBILITY_OR_QUERY   = 18, /* Occlusion visibility query or counter sampling active in pass */
    NVMTL_G1_FB_BIT_SURFSHARE_UNBOUND     = 19, /* Display-bound IOSurface lacks selector-23 / VMID B export grant */
    NVMTL_G1_FB_BIT_WAVE64_INTERLOCK      = 20, /* Shader requires Wave32 (GFX11 Wave32 interlock refusal) */
    NVMTL_G1_FB_BIT_BARRIER_OVERFLOW      = 21, /* Barrier plan exceeded fixed capacity */
    NVMTL_G1_FB_REASON_COUNT              = 22
} nvmtl_g1_fallback_bit;

#define NVMTL_G1_FB_NONE                    (0ull)
#define NVMTL_G1_FB_GATE_DISABLED           (1ull << NVMTL_G1_FB_BIT_GATE_DISABLED)
#define NVMTL_G1_FB_NULL_OR_MALFORMED       (1ull << NVMTL_G1_FB_BIT_NULL_OR_MALFORMED)
#define NVMTL_G1_FB_MULTI_COLOR_ATTACH      (1ull << NVMTL_G1_FB_BIT_MULTI_COLOR_ATTACH)
#define NVMTL_G1_FB_MSAA                    (1ull << NVMTL_G1_FB_BIT_MSAA)
#define NVMTL_G1_FB_DEPTH_STENCIL           (1ull << NVMTL_G1_FB_BIT_DEPTH_STENCIL)
#define NVMTL_G1_FB_TILED_SURFACE           (1ull << NVMTL_G1_FB_BIT_TILED_SURFACE)
#define NVMTL_G1_FB_UNSUPPORTED_FMT         (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_FMT)
#define NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE  (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_LOAD_STORE)
#define NVMTL_G1_FB_UNSUPPORTED_LAYOUT      (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_LAYOUT)
#define NVMTL_G1_FB_NO_VMIDB_VA             (1ull << NVMTL_G1_FB_BIT_NO_VMIDB_VA)
#define NVMTL_G1_FB_VMID_A_POISON           (1ull << NVMTL_G1_FB_BIT_VMID_A_POISON)
#define NVMTL_G1_FB_UNSUPPORTED_SHADER      (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER)
#define NVMTL_G1_FB_UNSUPPORTED_BLEND       (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_BLEND)
#define NVMTL_G1_FB_UNSUPPORTED_SAMPLER     (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_SAMPLER)
#define NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE   (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_PRIMITIVE)
#define NVMTL_G1_FB_UNSUPPORTED_RASTER      (1ull << NVMTL_G1_FB_BIT_UNSUPPORTED_RASTER)
#define NVMTL_G1_FB_FRAMEBUFFER_FETCH       (1ull << NVMTL_G1_FB_BIT_FRAMEBUFFER_FETCH)
#define NVMTL_G1_FB_STORAGE_TEX_WRITE       (1ull << NVMTL_G1_FB_BIT_STORAGE_TEX_WRITE)
#define NVMTL_G1_FB_VISIBILITY_OR_QUERY     (1ull << NVMTL_G1_FB_BIT_VISIBILITY_OR_QUERY)
#define NVMTL_G1_FB_SURFSHARE_UNBOUND       (1ull << NVMTL_G1_FB_BIT_SURFSHARE_UNBOUND)
#define NVMTL_G1_FB_WAVE64_INTERLOCK        (1ull << NVMTL_G1_FB_BIT_WAVE64_INTERLOCK)
#define NVMTL_G1_FB_BARRIER_OVERFLOW        (1ull << NVMTL_G1_FB_BIT_BARRIER_OVERFLOW)

/* ---- Metal-Aligned Pixel Format, Load/Store, Blend, Sampler, Shader Enums --------------------------------------- */

typedef enum {
    NVMTL_G1_FMT_INVALID         = 0,
    NVMTL_G1_FMT_BGRA8_UNORM     = 1,  /* MTLPixelFormatBGRA8Unorm (WindowServer primary SDR) */
    NVMTL_G1_FMT_BGRA8_SRGB      = 2,  /* MTLPixelFormatBGRA8Unorm_sRGB */
    NVMTL_G1_FMT_RGBA8_UNORM     = 3,  /* MTLPixelFormatRGBA8Unorm */
    NVMTL_G1_FMT_RGBA8_SRGB      = 4,  /* MTLPixelFormatRGBA8Unorm_sRGB */
    NVMTL_G1_FMT_BGR10A2_UNORM   = 5,  /* MTLPixelFormatBGR10A2Unorm (10-bit SDR 'l10r', Item 47) */
    NVMTL_G1_FMT_RGBA16_FLOAT    = 6,  /* MTLPixelFormatRGBA16Float (EDR / wide-gamut / backdrop) */
    NVMTL_G1_FMT_A8_UNORM        = 7,  /* MTLPixelFormatA8Unorm (glyph / clip mask textures) */
    NVMTL_G1_FMT_R8_UNORM        = 8,  /* MTLPixelFormatR8Unorm (single-channel mask) */
    NVMTL_G1_FMT_RG8_UNORM       = 9,  /* MTLPixelFormatRG8Unorm */
    NVMTL_G1_FMT_OTHER           = 10, /* Compressed, packed YUV, depth/stencil, etc. */
    NVMTL_G1_FMT_RGB10A2_UNORM    = 11,
    NVMTL_G1_FMT_R32_FLOAT       = 12  /* Sampled float LUT */
} nvmtl_g1_pixel_format;

typedef enum {
    NVMTL_G1_LOAD_DONT_CARE = 0,
    NVMTL_G1_LOAD_LOAD      = 1,
    NVMTL_G1_LOAD_CLEAR     = 2
} nvmtl_g1_load_action;

typedef enum {
    NVMTL_G1_STORE_DONT_CARE           = 0,
    NVMTL_G1_STORE_STORE               = 1,
    NVMTL_G1_STORE_MULTISAMPLE_RESOLVE = 2,
    NVMTL_G1_STORE_STORE_AND_RESOLVE   = 3,
    NVMTL_G1_STORE_CUSTOM              = 4
} nvmtl_g1_store_action;

typedef enum {
    NVMTL_G1_TILING_LINEAR_IOSURFACE = 0,  /* Host-backed or selector-23 SW_LINEAR IOSurface */
    NVMTL_G1_TILING_LINEAR_BUFFER    = 1,  /* SW_LINEAR VMID B buffer-backed 2D texture */
    NVMTL_G1_TILING_OPTIMAL_TILED    = 2,  /* RADV GFX11 micro/macro tiled private image */
    NVMTL_G1_TILING_PRIVATE_COPY     = 3,  /* CPU copy-in/copy-out staging fallback surface */
    /* Wave 18A-4 (Item 270): GFX11 DB depth plane tiled SW_64KB_Z_X. The enum value IS the GFX11
     * SW_MODE (ADDR_SW_64KB_Z_X = 24, NVMTL_GFX11_SW_64KB_Z_X), so emitting this tiling carries
     * sw_mode 24 with it. Only the G2 sampled-depth seam admits it for D32F/D16 planes (64 KiB
     * aligned, row_pitch_bytes == 0); the G1 planner/runtime keeps it fail-closed under
     * NVMTL_G1_FB_TILED_SURFACE. */
    NVMTL_G1_TILING_TILED_64KB_Z_X   = 24
} nvmtl_g1_surface_tiling;

typedef enum {
    NVMTL_G1_TEX_2D       = 0,
    NVMTL_G1_TEX_2D_ARRAY = 1,
    NVMTL_G1_TEX_2D_MS    = 2,
    NVMTL_G1_TEX_3D       = 3,
    NVMTL_G1_TEX_CUBE     = 4,
    NVMTL_G1_TEX_1D       = 5,
    NVMTL_G1_TEX_1D_ARRAY = 6
} nvmtl_g1_tex_type;

typedef enum {
    NVMTL_G1_BLEND_OPAQUE           = 0,  /* blendingEnabled == NO, writeMask == RGBA */
    NVMTL_G1_BLEND_PREMUL_SRCOVER   = 1,  /* One / OneMinusSrcAlpha, Add (CoreAnimation default) */
    NVMTL_G1_BLEND_SRC_ALPHA_OVER   = 2,  /* SrcAlpha / OneMinusSrcAlpha, alpha One / OneMinusSrcAlpha */
    NVMTL_G1_BLEND_CONST_ALPHA_OVER = 3,  /* Uses BlendColor / ConstantAlpha (requires CB_BLEND_RGBA) */
    NVMTL_G1_BLEND_DUAL_SRC         = 4,  /* Source1* (subpixel LCD text) */
    NVMTL_G1_BLEND_CUSTOM           = 5   /* Any other blend factor/op/writeMask combination */
} nvmtl_g1_blend_kind;

typedef enum {
    NVMTL_G1_SHADER_UNKNOWN              = 0,
    NVMTL_G1_SHADER_SOLID_FILL           = 1,  /* G1a: constant-color quad/triangle fill */
    NVMTL_G1_SHADER_TEXTURED_QUAD        = 2,  /* G1a: 1-texture 2D quad/rect sample (+ optional constant opacity) */
    NVMTL_G1_SHADER_TEXTURED_QUAD_MASK   = 3,  /* G1a/G1b: textured quad + A8/R8 clip/glyph mask */
    NVMTL_G1_SHADER_ROUNDED_RECT_CLIP    = 4,  /* G1b: SDF rounded-rect corner/border/clip mask */
    NVMTL_G1_SHADER_GAUSSIAN_BLUR        = 5,  /* G1b: separable 1D/2D backdrop Gaussian blur */
    NVMTL_G1_SHADER_COLOR_SPACE_TONEMAP  = 6,  /* G1b: 3x3 matrix / sRGB / PQ / EDR-SDR color conversion */
    NVMTL_G1_SHADER_AIR_NIR_GFX          = 7,  /* G1b: generic AIR->NIR->ACO compiled VS+PS pair */
    NVMTL_G1_SHADER_UNSUPPORTED          = 8   /* Arbitrary Metal/3D/custom shader not yet lowered */
} nvmtl_g1_shader_archetype;

typedef enum {
    NVMTL_G1_PRIM_TRIANGLE       = 0,  /* MTLPrimitiveTypeTriangle */
    NVMTL_G1_PRIM_TRIANGLE_STRIP = 1,  /* MTLPrimitiveTypeTriangleStrip */
    NVMTL_G1_PRIM_POINT          = 2,
    NVMTL_G1_PRIM_LINE           = 3,
    NVMTL_G1_PRIM_LINE_STRIP     = 4,
    NVMTL_G1_PRIM_PATCH          = 5
} nvmtl_g1_prim_type;

typedef enum {
    NVMTL_G1_FILTER_NEAREST = 0,
    NVMTL_G1_FILTER_LINEAR  = 1
} nvmtl_g1_filter;

typedef enum {
    NVMTL_G1_WRAP_CLAMP_TO_EDGE   = 0,
    NVMTL_G1_WRAP_REPEAT          = 1,
    NVMTL_G1_WRAP_MIRROR_REPEAT   = 2,
    NVMTL_G1_WRAP_CLAMP_TO_BORDER = 3,
    NVMTL_G1_WRAP_MIRROR_CLAMP_TO_EDGE = 4,
    NVMTL_G1_WRAP_CLAMP_TO_ZERO   = 5,
    NVMTL_G1_WRAP_UNSUPPORTED     = 6
} nvmtl_g1_wrap;

typedef enum {
    NVMTL_G1_OWNER_UNKNOWN = 0,
    NVMTL_G1_OWNER_CPU     = 1,
    NVMTL_G1_OWNER_RADV    = 2,  /* Last written by VMID A RADV submission */
    NVMTL_G1_OWNER_NATIVE  = 3   /* Last written by VMID B Native IP_GFX submission */
} nvmtl_g1_surface_owner;

/* ---- Captured Surface, RenderPass, Sampler, Pipeline, and Draw Descriptors -------------------------------------- */

typedef struct {
    uint32_t                surface_id;       /* IOSurfaceID (0 for non-IOSurface texture) */
    uint32_t                plane;            /* IOSurface plane index */
    uint32_t                generation;       /* Selector-23 backing generation (0 if unbound) */
    uint64_t                vmid_b_va;        /* 256B-aligned VMID B GPU VA (0 if not mapped in VMID B) */
    uint64_t                vmid_a_va;        /* RADV VMID A VA if known (poison check; 0 if unknown) */
    uint64_t                alloc_bytes;      /* Backing byte length >= row_pitch_bytes * height */
    uint32_t                width;
    uint32_t                height;
    uint32_t                row_pitch_bytes;
    uint32_t                mip_level;        /* Attachment/view mip level */
    uint32_t                slice;            /* Attachment/view array slice */
    uint32_t                mip_count;        /* Total mip levels in view */
    uint32_t                array_length;     /* Total array slices in view */
    uint32_t                sample_count;     /* Must be 1 for G1 */
    nvmtl_g1_pixel_format   format;
    nvmtl_g1_surface_tiling tiling;
    nvmtl_g1_tex_type       tex_type;
    nvmtl_g1_surface_owner  last_owner;       /* For cross-backend coherency barrier planning */
    int                     is_iosurface;     /* 1 if backed by an IOSurface */
    int                     is_display_target;/* 1 if this surface is a WindowServer display swapchain target */
    int                     surfshare_bound;  /* 1 if exported/imported on selector 23 with active grant */
    int                     has_storage_write;/* 1 if bound as ShaderWrite / UAV */
    /* Wave 17 integration (Item 269): byte distance between array slices for linear 2D-array sampled textures
     * (pitch * height, 256B aligned). 0 = derive/not-array; the T# encoder derives pitch*height for arrays. */
    uint64_t                slice_stride_bytes;
} nvmtl_g1_surface_desc;

typedef struct {
    nvmtl_g1_surface_desc surface;
    nvmtl_g1_load_action  load_action;
    nvmtl_g1_store_action store_action;
    int                   has_resolve_texture;
    float                 clear_color[4];
} nvmtl_g1_color_attachment_desc;

typedef struct {
    nvmtl_g1_filter min_filter;
    nvmtl_g1_filter mag_filter;
    nvmtl_g1_wrap   address_u;
    nvmtl_g1_wrap   address_v;
    uint32_t        max_anisotropy;
    int             compare_enable;
    int             custom_border_color; /* Custom border registers are unsupported. */
    int             unnormalized_coords; /* 0 or 1 */
    nvmtl_g1_wrap   address_w;
    uint32_t        mip_filter;          /* 0 none, 1 nearest, 2 linear */
    uint32_t        border_color;        /* 0 transparent black, 1 opaque black, 2 opaque white */
    uint32_t        compare_function;   /* Metal/GFX11 order, 0 disabled */
    float           min_lod;
    float           max_lod;
} nvmtl_g1_sampler_desc;

typedef struct {
    nvmtl_g1_shader_archetype archetype;
    uint64_t                  vs_isa_va;       /* 256B-aligned VMID B ISA VA (or 0 if fixed-table shader resolved later) */
    uint64_t                  ps_isa_va;       /* 256B-aligned VMID B ISA VA (or 0 if fixed-table shader resolved later) */
    uint32_t                  wave_size;       /* Must be 32 on GFX11 (Wave32 interlock) */
    nvmtl_g1_blend_kind       blend;
    uint8_t                   color_write_mask;/* Bitmask RGBA = 0xF */
    int                       uses_blend_color;/* 1 if constant blend color is read */
    int                       uses_fbfetch;    /* 1 if fragment shader reads [[color(n)]] */
    int                       uses_storage_write;
    int                       uses_depth_test;
    int                       uses_depth_write;
    int                       uses_stencil;
    int                       is_tessellation;
    int                       has_vertex_descriptor; /* 1 if vertex attributes pulled from vertex buffers */
} nvmtl_g1_pipeline_desc;

typedef struct {
    float    origin_x;
    float    origin_y;
    float    width;
    float    height;
    float    znear;
    float    zfar;
} nvmtl_g1_viewport;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} nvmtl_g1_scissor;

typedef struct {
    nvmtl_g1_pipeline_desc pipeline;
    nvmtl_g1_prim_type     prim_type;
    int                    indexed;           /* 1 = drawIndexedPrimitives, 0 = drawPrimitives */
    int                    indirect;          /* 1 = indirect draw (refused in G1) */
    uint32_t               vertex_start;      /* First vertex of a non-indexed draw */
    uint32_t               vertex_or_index_count;
    uint32_t               instance_count;    /* Must be 1 for G1a */
    uint64_t               index_buf_va;      /* VMID B VA if indexed */
    uint64_t               index_buf_vmid_a;  /* Optional RADV poison VA */
    uint32_t               n_vertex_buffers;
    uint64_t               vertex_buf_va[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint64_t               vertex_buf_vmid_a[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint32_t               n_frag_textures;
    nvmtl_g1_surface_desc  frag_textures[NVMTL_G1_MAX_FRAG_TEXTURES];
    uint32_t               n_frag_samplers;
    nvmtl_g1_sampler_desc  frag_samplers[NVMTL_G1_MAX_FRAG_SAMPLERS];
    int                    has_viewport;
    nvmtl_g1_viewport      viewport;
    int                    has_scissor;
    nvmtl_g1_scissor       scissor;
    int                    line_fill_mode;    /* 1 = MTLTriangleFillModeLines (refused) */
    int                    depth_bias_enabled;
    float                  blend_color[4];
} nvmtl_g1_draw_desc;

typedef struct {
    uint32_t                       color_attachment_count;
    nvmtl_g1_color_attachment_desc color[NVMTL_G1_MAX_COLOR_ATTACHMENTS];
    int                            has_depth_attachment;
    int                            has_stencil_attachment;
    int                            has_custom_sample_positions;
    uint32_t                       render_target_width;
    uint32_t                       render_target_height;
    uint32_t                       render_target_array_length; /* Must be 0 or 1 */
    int                            has_visibility_query;
    int                            has_counter_sample;
    int                            has_prior_radv_encoder_in_cb;
    int                            has_following_radv_encoder_in_cb;
    int                            has_shared_event_wait;
    int                            has_shared_event_signal;
    uint32_t                       draw_count;
    const nvmtl_g1_draw_desc      *draws; /* Array of draw_count elements */
} nvmtl_g1_render_pass_desc;

/* ---- Classification Results ------------------------------------------------------------------------------------- */

typedef struct {
    int            eligible;      /* 1 if draw is eligible on native IP_GFX, 0 -> RADV fallback */
    nvmtl_g1_tier  required_tier; /* G1A or G1B when eligible, NONE when ineligible */
    uint64_t       fallback_mask; /* Bitmask of NVMTL_G1_FB_* reasons (0 iff eligible) */
} nvmtl_g1_draw_verdict;

typedef struct {
    int                   execute_native;   /* 1 iff effective_mode == NATIVE AND pass is eligible */
    int                   eligible;         /* 1 if pass geometry/draws satisfy G1 contract (even in SHADOW mode) */
    nvmtl_g1_tier         required_tier;    /* Highest tier needed across all draws in the pass */
    uint64_t              fallback_mask;    /* Union of pass-level and draw-level NVMTL_G1_FB_* reasons */
    uint32_t              first_bad_draw;   /* Index of first failing draw, or UINT32_MAX if none */
    uint32_t              eligible_draws;   /* Count of draws in pass that individually qualified */
    uint32_t              g1a_draws;        /* Count of draws satisfied by G1a fixed 2D path */
    uint32_t              g1b_draws;        /* Count of draws requiring G1b AIR->NIR VS/PS */
    uint32_t              total_draws;
    int                   requires_clear_draw; /* 1 when color[0].load_action == CLEAR (emit fullscreen clear quad) */
} nvmtl_g1_pass_verdict;

/* ---- IOSurface / VMID B Coherency & Barrier Planner ------------------------------------------------------------- */

typedef enum {
    NVMTL_G1_BARRIER_NONE = 0,
    NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN,  /* Drain VMID A RADV writes before VMID B IP_GFX reads/writes */
    NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM,  /* GFX11 ACQUIRE_MEM (GL2_INV/GL1_INV/GLV_INV) before pass */
    NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW, /* FLUSH_AND_INV_CB_META + PWS RELEASE_MEM + ACQUIRE_MEM for RAW texture hazard */
    NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH,   /* EVENT_WRITE(PS_PARTIAL_FLUSH) between overlapping state/blend boundaries */
    NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE,  /* FLUSH_AND_INV_CB_META + PWS RELEASE_MEM (FLUSH_AND_INV_CB_DATA_TS + GL2 WB/INV) + ACQUIRE_MEM */
    NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF,/* Drain IP_GFX seqno before following VMID A RADV encoder in same CB */
    NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE /* Selector 22 ready mark + selector 23 ARM/COMPOSITE exact-receipt handoff */
} nvmtl_g1_barrier_kind;

typedef struct {
    nvmtl_g1_barrier_kind kind;
    int32_t               before_draw_index; /* -1 = pre-pass, 0..N-1 = before draw i, N = post-pass */
    uint32_t              surface_id;        /* Affected IOSurfaceID (0 if pass-global) */
    uint32_t              plane;
    uint32_t              gcr_cntl;          /* GFX11 GCR/PWS hint mask (e.g. GL2_WB | GL2_INV | GLM_WB | GLM_INV) */
} nvmtl_g1_barrier_op;

typedef struct {
    nvmtl_g1_barrier_op ops[NVMTL_G1_MAX_BARRIERS];
    uint32_t            count;
    int                 overflow;
    int                 needs_radv_drain_before;
    int                 needs_radv_drain_after;
    int                 needs_present_handoff;
    uint32_t            inter_draw_raw_hazards;
    uint32_t            present_surface_id;
    uint32_t            present_plane;
    uint32_t            present_generation;
} nvmtl_g1_barrier_plan;

/* ---- Encoder Batch Planner (State-Diffing / Batching Estimate) -------------------------------------------------- */

typedef struct {
    uint32_t total_draws;
    uint32_t pipeline_switches;
    uint32_t scissor_switches;
    uint32_t viewport_switches;
    uint32_t texture_rebinds;
    uint32_t unique_surfaces;
    uint32_t estimated_ib_dwords;
    uint32_t estimated_set0_bytes;
} nvmtl_g1_batch_plan;

/* ---- Telemetry Counters (Live WindowServer Shadow & Native Profiling) ------------------------------------------- */

typedef struct {
    uint64_t passes_total;
    uint64_t passes_native_ok;           /* Executed on native IP_GFX */
    uint64_t passes_shadow_eligible;     /* Qualified in SHADOW mode (still ran on RADV) */
    uint64_t passes_fallback;            /* Fell back to RADV */
    uint64_t passes_tier_g1a;
    uint64_t passes_tier_g1b;
    uint64_t draws_total;
    uint64_t draws_eligible;
    uint64_t draws_g1a;
    uint64_t draws_g1b;
    uint64_t draws_fallback;
    uint64_t fallback_reason_hist[NVMTL_G1_FB_REASON_COUNT];
    uint64_t barriers_pre_pass;
    uint64_t barriers_inter_draw_raw;
    uint64_t barriers_post_pass;
    uint64_t barriers_radv_handoff;
    uint64_t barriers_present_handoff;
} nvmtl_g1_telemetry;

/* ---- Public API ------------------------------------------------------------------------------------------------- */

/* Critical compositor/system processes that are NEVER opted in without an explicit exact entry in
 * NVMTL_RENDER_ALLOW_PROC (WindowServer, loginwindow, CoreDisplay, Dock, WindowManager). */
int nvmtl_g1_is_critical_process(const char *progname);

/* Parse NVMTL_RENDER_BACKEND ("radv"|"shadow"|"native", default "radv"), NVMTL_RENDER_ALLOW_PROC
 * (comma-separated exact process names; wildcards "*", "all", "1" are rejected fail-closed),
 * NVMTL_NO_NATIVE_RENDER ("1" = immediate kill switch), and optional allow_g1b flag. */
void nvmtl_g1_parse_gate_env(const char *progname,
                             const char *backend_env,
                             const char *allow_proc_env,
                             const char *kill_switch_env,
                             int allow_g1b,
                             nvmtl_g1_gate_config *out);

/* Validate one 48-bit GFX11 GPU VA against alignment and optional RADV VMID A poison address. */
uint64_t nvmtl_g1_check_vmidb_va(uint64_t vmid_b_va, uint64_t vmid_a_poison, uint32_t align);

/* Format support queries for G1a (BGRA8/RGBA8 UNORM/sRGB + A8/R8 masks for sampled textures)
 * and G1b (adds BGR10A2Unorm, RGBA16Float). Returns bpp (>0) or 0 if unsupported. */
uint32_t nvmtl_g1_format_bpp(nvmtl_g1_pixel_format fmt);
int nvmtl_g1_format_supported_rt(nvmtl_g1_pixel_format fmt, nvmtl_g1_tier *min_tier_out);
int nvmtl_g1_format_supported_sampled(nvmtl_g1_pixel_format fmt, nvmtl_g1_tier *min_tier_out);

/* Classify a single draw call inside a render pass (pure, fail-closed, deterministic). */
void nvmtl_g1_classify_draw(const nvmtl_g1_gate_config *gate,
                            const nvmtl_g1_draw_desc *draw,
                            nvmtl_g1_draw_verdict *out);

/* Classify a full MTLRenderPassDescriptor + its captured draws. Fail-closed: any single ineligible
 * pass property or draw causes the entire pass to fall back to RADV with exact fallback bitmask. */
void nvmtl_g1_classify_pass(const nvmtl_g1_gate_config *gate,
                            const nvmtl_g1_render_pass_desc *pass,
                            nvmtl_g1_pass_verdict *out);

/* Plan GFX11 IP_GFX barriers, RADV<->Native VMID A/B coherency drains, inter-draw RAW hazards,
 * and PhxAccel display present fence handoffs for a classified render pass.
 * Returns 0 on success, -1 if plan overflowed or pass is invalid (fail-closed). */
int nvmtl_g1_plan_barriers(const nvmtl_g1_render_pass_desc *pass,
                           const nvmtl_g1_pass_verdict *verdict,
                           nvmtl_g1_barrier_plan *plan_out);

/* Estimate PM4 IB size, Set-0 descriptor table footprint, and state-diff counts for an eligible pass. */
int nvmtl_g1_plan_batch(const nvmtl_g1_render_pass_desc *pass,
                        const nvmtl_g1_pass_verdict *verdict,
                        nvmtl_g1_batch_plan *batch_out);

/* Telemetry helpers. */
void nvmtl_g1_telemetry_reset(nvmtl_g1_telemetry *t);
void nvmtl_g1_telemetry_record(nvmtl_g1_telemetry *t,
                               const nvmtl_g1_pass_verdict *verdict,
                               const nvmtl_g1_barrier_plan *barriers);

/* Human-readable names for logging & diagnostics (never NULL). */
const char *nvmtl_g1_backend_mode_name(nvmtl_g1_backend_mode mode);
const char *nvmtl_g1_tier_name(nvmtl_g1_tier tier);
const char *nvmtl_g1_fallback_bit_name(nvmtl_g1_fallback_bit bit);
const char *nvmtl_g1_barrier_kind_name(nvmtl_g1_barrier_kind kind);
const char *nvmtl_g1_format_name(nvmtl_g1_pixel_format fmt);
const char *nvmtl_g1_shader_archetype_name(nvmtl_g1_shader_archetype arch);

/* Format a fallback bitmask as a comma-separated string into buf (always NUL-terminated).
 * Returns number of bytes written (excluding NUL). */
size_t nvmtl_g1_format_fallback_mask(uint64_t mask, char *buf, size_t buf_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G1_PLAN_H */
