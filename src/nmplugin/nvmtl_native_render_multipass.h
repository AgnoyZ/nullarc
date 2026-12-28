/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_multipass.h - Native Render P6-2 (Item 179):
 * Unified Multi-Pass & RenderTarget-to-Texture Offscreen Rendering Coordinator
 * (G1 2D Compositor + G2 3D Pipeline + Inter-Pass Barriers + Opt-In Shadow Pixel Diff).
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit calls.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * STRICT DEFAULT-OFF FAIL-CLOSED CONTRACT:
 *   - Multi-pass coordination is active ONLY when NVMTL_NO_NATIVE_RENDER != "1",
 *     NVMTL_RENDER_BACKEND == "native", and NVMTL_RENDER_ALLOW_PROC explicitly
 *     matches the exact current process basename.
 *   - Any sequence containing a G2 3D pass additionally requires NVMTL_RENDER_G2 == "1"
 *     (or NVMTL_RENDER_G2_ENABLE == "1").
 *   - Shadow pixel diff at pass boundaries is strictly opt-in (NVMTL_RENDER_SHADOW_DIFF=1);
 *     when OFF (default), shadow diff hooks execute in a single acquire atomic load
 *     with zero CPU pixel-comparison work and zero GPU overhead.
 *   - Any unsupported pass, hazard (RT/texture feedback loop, unaligned DB VA, unsupported
 *     format/blend/MSAA), or GFX11 invariant violation fails the ENTIRE command buffer
 *     atomically back to RADV with zero partial GPU submission and zero state leakage.
 */
#ifndef NVMTL_NATIVE_RENDER_MULTIPASS_H
#define NVMTL_NATIVE_RENDER_MULTIPASS_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_shadow_diff.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & Constants ----------------------------------------------------------------------------------------- */

/* Wave 7C / P10-3b (Item 206) + Wave 15 W15-NM1 (Item 262): live multi-pass commit bridge gate.
 *
 * Strict contract:
 *   - NVMTL_RENDER_MULTIPASS == "0"  -> kill switch: bridge OFF unconditionally.
 *   - NVMTL_RENDER_MULTIPASS == "1"  -> legacy explicit opt-in: bridge ON (G1/G2 native gates still required).
 *   - NVMTL_RENDER_MULTIPASS unset/empty -> bridge is DEFAULT-ON iff the native G2 gate is active
 *     (NVMTL_RENDER_G2=1 / NVMTL_RENDER_G2_ENABLE=1 with the strict G1 contract); default-OFF when
 *     NVMTL_RENDER_G2 is unset/0.
 *   - NVMTL_RENDER_MULTIPASS any other value -> OFF (strict fail-closed).
 * When OFF, every captured multi-pass command buffer fails closed to RADV with COMMIT_BRIDGE_OFF. */
#define NVMTL_MP_ENV_RENDER_MULTIPASS        "NVMTL_RENDER_MULTIPASS"

/* Pure default-on/kill-switch decision (no getenv): exact "0" always disables; exact "1" enables;
 * unset/empty/other defers to g2_optin_active (default-ON under NVMTL_RENDER_G2=1). */
int nvmtl_mp_bridge_parse_env_ex(const char *enable_env, int g2_optin_active);

#define NVMTL_MP_MAX_PASSES                 16u
#define NVMTL_MP_MAX_IB_DWORDS              131072u
#define NVMTL_MP_MAX_POISON                 256u
#define NVMTL_MP_MAX_NATIVE_BUFS            128u
#define NVMTL_MP_MAX_SET0_SLOTS_PER_PASS    NVMTL_G1_MAX_DRAWS_PER_PASS

/* Expected inter-pass GFX11 GCR_CNTL invalidation bits (CP_COHER_CNTL / GCR_CNTL):
 * invalidates TCP/L0 vector (GLV), GL1, GL2, K$ (GLK), and I$ (GLI) in forward order so
 * Pass N+1 texture samplers read fresh Pass N CB/DB output cleanly. */
#define NVMTL_MP_INTERPASS_GCR_INV_MASK \
    (NVMTL_GFX11_S_587_GLV_INV(1u) | \
     NVMTL_GFX11_S_587_GL1_INV(1u) | \
     NVMTL_GFX11_S_587_GL2_INV(1u) | \
     NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD))

/* ---- Pass Kind & Fail-Closed Reason Bitmask --------------------------------------------------------------------- */

typedef enum {
    NVMTL_MP_PASS_NONE = 0,
    NVMTL_MP_PASS_G1   = 1, /* G1 2D compositor pass */
    NVMTL_MP_PASS_G2   = 2, /* G2 3D pass (VBO/IBO + D32F/D32F_S8 + MRT0/MRT1) */
    NVMTL_MP_PASS_COMPUTE = 3,
    NVMTL_MP_PASS_BLIT = 4
} nvmtl_mp_pass_kind;

#define NVMTL_GFX11_V_028A90_CS_PARTIAL_FLUSH 7u

#define NVMTL_MP_MAX_COMPUTE_RESOURCES 16u
#define NVMTL_MP_MAX_BLIT_DWORDS NVMTL_MP_MAX_IB_DWORDS

typedef struct {
    uint64_t va;
    uint64_t size_bytes;
    int is_write;
} nvmtl_mp_resource_range;

typedef struct {
    const uint32_t *ib;
    uint32_t ib_dwords;
    const nvmtl_mp_resource_range *resources;
    uint32_t resource_count;
    int requires_wave32;
    uint32_t wave_size;
} nvmtl_mp_compute_pass_desc;

typedef struct {
    const uint32_t *ib;
    uint32_t ib_dwords;
    uint64_t src_va;
    uint64_t src_bytes;
    uint64_t dst_va;
    uint64_t dst_bytes;
} nvmtl_mp_blit_pass_desc;

typedef enum {
    NVMTL_MP_FORMAT_RGBA8 = 1,
    NVMTL_MP_FORMAT_BGRA8 = 2,
    NVMTL_MP_FORMAT_RGBA16F = 3,
    NVMTL_MP_FORMAT_RGBA32F = 4
} nvmtl_mp_color_format;

typedef struct {
    uint32_t sample_count;
    uint32_t width;
    uint32_t height;
    nvmtl_mp_color_format src_format;
    nvmtl_mp_color_format dst_format;
    uint64_t src_va;
    uint64_t src_bytes;
    uint64_t dst_va;
    uint64_t dst_bytes;
} nvmtl_mp_msaa_resolve_desc;

int nvmtl_mp_compute_pass_validate(const nvmtl_mp_compute_pass_desc *desc);
int nvmtl_mp_blit_pass_validate(const nvmtl_mp_blit_pass_desc *desc);
int nvmtl_mp_msaa_resolve_validate(const nvmtl_mp_msaa_resolve_desc *desc);

typedef enum {
    NVMTL_MP_FB_BIT_GATE_OFF             = 0,  /* Native G1/G2 opt-in gate inactive or kill switch active */
    NVMTL_MP_FB_BIT_EMPTY_OR_OVERFLOW    = 1,  /* 0 passes, > NVMTL_MP_MAX_PASSES, or IB/poison/native-buf overflow */
    NVMTL_MP_FB_BIT_FEEDBACK_LOOP        = 2,  /* Active RT VA range overlaps sampled input texture in same pass */
    NVMTL_MP_FB_BIT_PASS_INELIGIBLE      = 3,  /* One or more passes failed G1 or G2 eligibility / format / blend / DB VA */
    NVMTL_MP_FB_BIT_INVARIANT_REJECT     = 4,  /* GFX11 hardware invariant validator rejected emitted multi-pass IB */
    NVMTL_MP_FB_BIT_MIXED_UNSUPPORTED    = 5,  /* Unsupported / non-native encoder interleaved in command buffer */
    NVMTL_MP_FB_BIT_IO_OR_SUBMIT         = 6,  /* ISA register / scratch / Set-0 / raw IB submit failure */
    NVMTL_MP_FB_BIT_NULL_OR_MALFORMED    = 7,  /* Null pointer, unfinalized pass, or malformed descriptor */
    NVMTL_MP_FB_BIT_COMMIT_BRIDGE_OFF    = 8,  /* Multi-pass CB captured; live transport bridge intentionally disabled (RADV fallback) */
    NVMTL_MP_FB_REASON_COUNT             = 9
} nvmtl_mp_fallback_bit;

#define NVMTL_MP_FB_NONE                 (0ull)
#define NVMTL_MP_FB_GATE_OFF             (1ull << NVMTL_MP_FB_BIT_GATE_OFF)
#define NVMTL_MP_FB_EMPTY_OR_OVERFLOW    (1ull << NVMTL_MP_FB_BIT_EMPTY_OR_OVERFLOW)
#define NVMTL_MP_FB_FEEDBACK_LOOP        (1ull << NVMTL_MP_FB_BIT_FEEDBACK_LOOP)
#define NVMTL_MP_FB_PASS_INELIGIBLE      (1ull << NVMTL_MP_FB_BIT_PASS_INELIGIBLE)
#define NVMTL_MP_FB_INVARIANT_REJECT     (1ull << NVMTL_MP_FB_BIT_INVARIANT_REJECT)
#define NVMTL_MP_FB_MIXED_UNSUPPORTED    (1ull << NVMTL_MP_FB_BIT_MIXED_UNSUPPORTED)
#define NVMTL_MP_FB_IO_OR_SUBMIT         (1ull << NVMTL_MP_FB_BIT_IO_OR_SUBMIT)
#define NVMTL_MP_FB_NULL_OR_MALFORMED    (1ull << NVMTL_MP_FB_BIT_NULL_OR_MALFORMED)
#define NVMTL_MP_FB_COMMIT_BRIDGE_OFF    (1ull << NVMTL_MP_FB_BIT_COMMIT_BRIDGE_OFF)

/* ---- Inter-Pass Barrier Descriptor & Cold-State Reset Plan ------------------------------------------------------ */

typedef struct {
    uint32_t           from_pass_index;
    uint32_t           to_pass_index;
    nvmtl_mp_pass_kind from_kind;
    nvmtl_mp_pass_kind to_kind;
    int                flush_cb;            /* 1: flush CB data/meta from Pass N */
    int                flush_db;            /* 1: flush DB (CACHE_FLUSH_AND_INV_TS) when Pass N used depth/stencil */
    int                inv_tcp_gl1_gl2;     /* 1: invalidate GLV (TCP/L0) + GL1 + GL2 in ACQUIRE_MEM */
    int                flush_cs;            /* 1: drain compute waves for a dependency edge */
    int                gcr_wb;              /* 1: write back GL2 before the next pass */
    int                gcr_inv;             /* 1: invalidate GLV/GL1/GL2 for the next pass */
    int                rt_to_texture_edge;  /* 1: Pass N+1 samples a color RT written by an earlier pass */
    int                cold_state_reset;    /* 1: emit VRS/DB/CB_BLEND0/PA_SC_GENERIC_SCISSOR/SPI_BARYC_CNTL reset */
    uint32_t           rt_width_next;       /* Next pass RT width (for scissor reset) */
    uint32_t           rt_height_next;      /* Next pass RT height (for scissor reset) */
} nvmtl_mp_transition_desc;

/* ---- Shadow Pixel Diff Multi-Pass Report ------------------------------------------------------------------------ */

typedef struct {
    uint32_t                    pass_index;
    nvmtl_mp_pass_kind          mode;        /* NVMTL_MP_PASS_G1 or NVMTL_MP_PASS_G2 */
    int                         compared;    /* 1 iff NVMTL_RENDER_SHADOW_DIFF=1 and valid images were compared */
    nvmtl_g1_shadow_diff_result diff;        /* Full exact_pixels, within_tol, max_delta, mismatch_bbox */
} nvmtl_mp_pass_diff_entry;

typedef struct {
    uint32_t                 pass_count;
    uint32_t                 compared_count;
    uint32_t                 exact_passes;
    uint32_t                 within_tol_passes;
    uint32_t                 mismatched_passes;
    uint32_t                 worst_max_delta;
    uint32_t                 tolerance;
    nvmtl_mp_pass_diff_entry entries[NVMTL_MP_MAX_PASSES];
} nvmtl_mp_shadow_diff_report;

/* Initialize/reset a multi-pass shadow diff report. */
void nvmtl_mp_shadow_diff_report_init(nvmtl_mp_shadow_diff_report *rep);

/* Opt-in pass-boundary hook: returns 0 immediately (zero overhead, no comparison) when
 * NVMTL_RENDER_SHADOW_DIFF != "1". When enabled, compares native_img vs ref_img via
 * nvmtl_g1_shadow_diff_compare_if_enabled(), records the per-pass entry into `rep`, and
 * updates aggregate report counters. Returns 1 if compared, 0 if disabled, -1 on invalid args. */
int nvmtl_mp_shadow_diff_record_pass(nvmtl_mp_shadow_diff_report *rep,
                                     uint32_t pass_index,
                                     nvmtl_mp_pass_kind mode,
                                     const nvmtl_g1_shadow_diff_image *native_img,
                                     const nvmtl_g1_shadow_diff_image *ref_img,
                                     const nvmtl_g1_shadow_diff_rect *roi);

/* Export a sanitized JSON summary of the multi-pass shadow diff report (no host paths, pointers, or PII).
 * Always NUL-terminated when buf_len > 0. Returns bytes written (excluding NUL). */
size_t nvmtl_mp_shadow_diff_format_json(const nvmtl_mp_shadow_diff_report *rep,
                                        char *buf, size_t buf_len);

/* Export a sanitized multi-line plain-text summary of the multi-pass shadow diff report.
 * Always NUL-terminated when buf_len > 0. Returns bytes written (excluding NUL). */
size_t nvmtl_mp_shadow_diff_format_text(const nvmtl_mp_shadow_diff_report *rep,
                                        char *buf, size_t buf_len);

/* ---- Multi-Pass Command Buffer Capture Coordinator -------------------------------------------------------------- */

typedef struct nvmtl_mp_cb_capture nvmtl_mp_cb_capture;

nvmtl_mp_cb_capture *nvmtl_mp_cb_capture_create(void);
void nvmtl_mp_cb_capture_destroy(nvmtl_mp_cb_capture *cb);

/* Append a finalized G1 2D pass (takes ownership of g1_cap on success; on failure, caller still owns it
 * or may pass take_ownership=0 to borrow). Returns 0 on success, -1 on overflow/invalid args. */
int nvmtl_mp_cb_capture_add_g1_pass(nvmtl_mp_cb_capture *cb,
                                    nvmtl_g1_runtime_capture *g1_cap,
                                    int take_ownership);

/* Append a finalized G2 3D pass (takes ownership of g2_cap when take_ownership != 0).
 * Returns 0 on success, -1 on overflow/invalid args. */
int nvmtl_mp_cb_capture_add_g2_pass(nvmtl_mp_cb_capture *cb,
                                    nvmtl_g2_runtime_capture *g2_cap,
                                    int take_ownership);

int nvmtl_mp_cb_capture_add_compute_pass(nvmtl_mp_cb_capture *cb,
                                         const nvmtl_mp_compute_pass_desc *desc);
int nvmtl_mp_cb_capture_add_blit_pass(nvmtl_mp_cb_capture *cb,
                                      const nvmtl_mp_blit_pass_desc *desc);
int nvmtl_mp_cb_capture_attach_msaa_resolve(nvmtl_mp_cb_capture *cb,
                                            uint32_t pass_index,
                                            const nvmtl_mp_msaa_resolve_desc *desc);

/* Mark the command buffer ineligible (e.g. an unsupported encoder or interleaved non-native op occurred).
 * Latches atomically so the entire CB falls back cleanly to RADV with zero state leakage. */
void nvmtl_mp_cb_capture_note_ineligible(nvmtl_mp_cb_capture *cb, uint64_t fallback_mask);

uint32_t nvmtl_mp_cb_capture_pass_count(const nvmtl_mp_cb_capture *cb);
nvmtl_mp_pass_kind nvmtl_mp_cb_capture_pass_kind_at(const nvmtl_mp_cb_capture *cb, uint32_t index);
uint64_t nvmtl_mp_cb_capture_ineligible_mask(const nvmtl_mp_cb_capture *cb);
int nvmtl_mp_cb_capture_has_g2_pass(const nvmtl_mp_cb_capture *cb);
int nvmtl_mp_cb_capture_has_g1_pass(const nvmtl_mp_cb_capture *cb);
/* Wave 16 W16-NM3 (Item 266): per-kind pass counts and the OR of every captured G2 pass's exact capture
 * refusal mask (NVMTL_G2_FB_NONE when there is no G2 pass), used for exact commit-refusal telemetry. */
uint32_t nvmtl_mp_cb_capture_g2_pass_count(const nvmtl_mp_cb_capture *cb);
uint32_t nvmtl_mp_cb_capture_g1_pass_count(const nvmtl_mp_cb_capture *cb);
uint64_t nvmtl_mp_cb_capture_g2_ineligible_mask(const nvmtl_mp_cb_capture *cb);

/* Deduplicated native VMID B buffer references across all captured passes. */
uint32_t nvmtl_mp_cb_capture_native_buf_count(const nvmtl_mp_cb_capture *cb);
int nvmtl_mp_cb_capture_native_buf_at(const nvmtl_mp_cb_capture *cb, uint32_t idx,
                                      void **native_buf, uint64_t *va, uint64_t *size);

/* Deduplicated VMID A poison ranges across all captured passes. Returns count written or -1 on overflow. */
int nvmtl_mp_cb_capture_poison(const nvmtl_mp_cb_capture *cb,
                               uint64_t *va, uint64_t *size, uint32_t max);

/* ---- Inter-Pass Barrier & Cold-State Reset Emission / Validation ------------------------------------------------ */

/* Emit the GFX11 inter-pass barrier + cold-state isolation sequence between Pass N and Pass N+1:
 *   1. VGT_FLUSH (+ FLUSH_AND_INV_CB_META if !flush_db),
 *   2. RELEASE_MEM (PWS_ENABLE=1, CACHE_FLUSH_AND_INV_TS if flush_db else FLUSH_AND_INV_CB_DATA_TS,
 *      GLM_WB/INV, GLV/GL1/GL2 INV, GL2_WB, SEQ=FORWARD, w2..w7=0),
 *   3. ACQUIRE_MEM (PWS_STAGE_SEL=CP_ME, PWS_COUNTER_SEL=TS_SELECT, PWS_ENA2=1, PWS_ENA=1,
 *      GCR_CNTL = GLV_INV | GL1_INV | GL2_INV | GLK_INV | GLI_INV | SEQ=FORWARD so Pass N+1
 *      texture samplers read fresh Pass N RT pixels cleanly),
 *   4. Cold state reset:
 *      - PA_SC_VRS_OVERRIDE_CNTL (0x283D0) = 0, GE_VRS_RATE (0x3098C) = 0 (1x1 VRS),
 *      - DB_DEPTH_CONTROL (0x28800) = 0, DB_Z_INFO (0x28040) = 0, DB_STENCIL_INFO (0x28044) = 0,
 *      - CB_BLEND0_CONTROL (0x28780) = 0, CB_BLEND1_CONTROL (0x28784) = 0,
 *        CB_COLOR_CONTROL (0x28808) = CB_NORMAL | ROP3_COPY, CB_TARGET_MASK (0x28238) = 0xF,
 *      - PA_SC_GENERIC_SCISSOR_TL/BR (0x28240/0x28244) reset to next pass RT bounds (or 16384x16384),
 *      - SPI_BARYC_CNTL (0x286E0) = 0x00020000 (POS_FLOAT_LOCATION=SAMPLE; safe 1x default written before
 *        each PS pipeline then programs either 0x00020000 or CENTER 0x00000000 with POS_FLOAT_ENA).
 * Returns 0 on success, -1 on overflow or invalid args (atomic: ib->ndw unchanged on error). */
int nvmtl_mp_emit_interpass_barrier(nvmtl_gfx11_ib *ib, const nvmtl_mp_transition_desc *tr);

/* Emit the final post-sequence PWS flush + separate 64-bit EOP fence RELEASE_MEM (if fence_va != 0).
 * Never merges PWS_ENABLE=1 with DATA_SEL=64BIT. Returns 0 on success, -1 on error. */
int nvmtl_mp_emit_final_flush_and_fence(nvmtl_gfx11_ib *ib,
                                        int last_pass_used_db,
                                        uint64_t fence_va,
                                        uint64_t fence_seq);

/* Packet-level validator diagnostics for an emitted unified multi-pass IB. */
typedef struct {
    uint32_t total_dwords;
    uint32_t total_packets;
    uint32_t draw_auto_count;
    uint32_t draw_index2_count;
    uint32_t pws_release_count;
    uint32_t pws_cb_db_flush_count;      /* RELEASE_MEM with CACHE_FLUSH_AND_INV_TS + PWS_ENABLE=1 */
    uint32_t pws_cb_only_flush_count;    /* RELEASE_MEM with FLUSH_AND_INV_CB_DATA_TS + PWS_ENABLE=1 */
    uint32_t pws_acquire_count;
    uint32_t interpass_tex_inv_count;    /* PWS ACQUIRE_MEM with GLV+GL1+GL2 invalidate in GCR_CNTL */
    uint32_t eop_fence_count;            /* Separate non-PWS 64-bit EOP fence RELEASE_MEM */
    uint32_t vrs_reset_count;            /* PA_SC_VRS_OVERRIDE_CNTL=0 & GE_VRS_RATE=0 pairs */
    uint32_t db_reset_count;             /* DB_DEPTH_CONTROL=0 writes */
    uint32_t blend_reset_count;          /* CB_BLEND0_CONTROL=0 writes */
    uint32_t scissor_reset_count;        /* PA_SC_GENERIC_SCISSOR_TL/BR writes */
    uint32_t baryc_invariant_count;      /* SPI_BARYC_CNTL in {0x00000000, 0x00020000} writes (Wave 18C 1x whitelist) */
    uint32_t db_sw_mode24_count;         /* DB_Z_INFO with FORMAT!=0 and SW_MODE==24 */
    uint32_t tail_nop_count;
    const char *error_reason;
} nvmtl_mp_ib_validate_info;

/* Walk the unified multi-pass IB and verify all 7 GFX11 hardware invariants across every pass
 * and transition:
 *   1. Valid PKT3 framing, zero legacy VS (0xB120), zero compute opcodes (0x15/0x16/0x9B).
 *   2. Split PWS flush RELEASE_MEM (w2..w7 == 0) vs separate 64-bit EOP fence RELEASE_MEM
 *      (nvmtl_g1_runtime_check_release_mem_split).
 *   3. Every inter-pass transition includes PWS CB/DB flush + ACQUIRE_MEM TCP/GL1/GL2 invalidate
 *      and cold-state reset (VRS 1x1, DB_DEPTH_CONTROL=0, CB_BLEND0_CONTROL=0, scissor,
 *      SPI_BARYC_CNTL in {0x00000000, 0x00020000}).
 *   4. SPI_PS_INPUT_ENA/ADDR Mesa dual invariants on every write.
 *   5. SPI_BARYC_CNTL in {0x00000000 (CENTER), 0x00020000 (SAMPLE)} on every write (GFX11 1x whitelist;
 *      every other bit/value fails closed with the offending hex value in error_reason).
 *   6. DB_Z_INFO / DB_STENCIL_INFO SW_MODE == 24 (SW_64KB_Z_X) & 64 KiB aligned DB VAs whenever active.
 *   7. Final post-pass PWS flush + ACQUIRE_MEM + optional separate 64-bit EOP fence (at most 1 at end).
 * Returns 0 valid, -1 invalid with info->error_reason populated. */
int nvmtl_mp_validate_ib(const uint32_t *ib, size_t ndw,
                         uint32_t expected_transitions,
                         int expect_fence,
                         nvmtl_mp_ib_validate_info *info_out);

/* ---- Unified Multi-Pass Encode & Submit Bridge ------------------------------------------------------------------ */

typedef struct {
    int (*register_isa)(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va);
    int (*alloc_scratch)(void *ctx, uint32_t bytes_per_wave, uint32_t waves,
                         uint64_t *out_va, uint32_t *out_bytes);
    int (*submit_ib)(void *ctx, const uint32_t *ib, uint32_t dwords,
                     const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                     uint64_t *out_seqno);
    /* Wave 12 W12-NM2: host plane-fill bridge forwarded to each G2 pass (see nvmtl_g2_runtime_submit_io). */
    int (*fill_native)(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                       uint32_t elem_bytes, uint32_t pattern);
    void *ctx;

    uint64_t attr_ring_va;
    uint32_t attr_ring_bytes;

    /* Shared Set-0 descriptor staging buffer sliced across G1 textured passes (64B-aligned slots). */
    uint64_t set0_va;
    void    *set0_cpu_buf;
    size_t   set0_cap;

    /* Single final 64-bit EOP fence for the entire multi-pass command buffer (0 = none). */
    uint64_t fence_va;
    uint64_t fence_seq;
} nvmtl_mp_submit_io;

typedef struct {
    uint64_t seqno;
    uint32_t pass_count;
    uint32_t g1_pass_count;
    uint32_t g2_pass_count;
    uint32_t transitions_emitted;
    uint32_t rt_to_texture_transitions;
    uint32_t total_draws;
    uint32_t ib_dwords;
    uint32_t                 set0_bytes_written;
    uint64_t                 fallback_mask;
    /* Wave 15 W15-NM1 (Item 262): per-G2-pass native telemetry aggregated across the sequence so
     * g2_native_draws / indexed / depth / mrt / textured counters account for multi-pass commits. */
    uint32_t                 g2_draws;
    uint32_t                 g2_indexed_draws;
    uint32_t                 g2_depth_stencil_draws;
    uint32_t                 g2_mrt_draws;
    uint32_t                 g2_textured_draws;
    nvmtl_mp_transition_desc transitions[NVMTL_MP_MAX_PASSES];
    nvmtl_mp_ib_validate_info validate_info;
} nvmtl_mp_submit_result;

/* Validate all passes, enforce RT/texture feedback-loop and cross-pass hazard checks, encode
 * every G1/G2 pass into a single unified GFX11 IP_GFX IB with inter-pass CB/DB flush +
 * TCP/GL1/GL2 invalidate + cold state reset barriers and one final post-pass PWS flush +
 * separate 64-bit EOP fence + 2 tail NOPs, validate the unified IB, and submit via io->submit_ib.
 * On any failure, updates multi-pass telemetry and returns -1 with ZERO GPU submissions. */
int nvmtl_mp_encode_and_submit(const nvmtl_mp_cb_capture *cb,
                               const nvmtl_mp_submit_io *io,
                               nvmtl_mp_submit_result *res_out);

/* Thread-local diagnostic for the most recent multipass refusal (never NULL, "" if none). */
const char *nvmtl_mp_last_error(void);

/* Wave 18B W18B-NM1 (Item 272): exact TLS fallback mask recorded by the most recent mp_fail()
 * refusal (0 at multipass entry and after a successful encode/submit). Shared contract marker so
 * the commit-site attribution path can map multipass failures to the closest G2 refusal bucket. */
#define NVMTL_MP_HAS_LAST_FAIL_MASK 1
uint64_t nvmtl_mp_last_fail_mask(void);

/* Wave 18C (Item 273): record a non-encode skip reason (e.g. shadow-diff multipass skip) for the
 * NVMTL_RENDER_G2_LOG=1 mp-refuse reason= field without altering multipass fallback histograms or
 * fail-mask bits. reason must be a static literal string. */
#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1
void nvmtl_mp_note_skip_reason(const char *reason);

/* ---- Wave 7C / P10-3b (Item 206): Live Multi-Pass Commit Bridge Gate ------------------------------------------- */

/* -1 uninitialized, 0 disabled (default), 1 opt-in multi-pass bridge enabled. */
extern int nvmtl_mp_bridge_state_cached;

int nvmtl_mp_bridge_init_from_env(void);
void nvmtl_mp_bridge_reset_cache(void);
/* Explicit configuration helper for offline tests / deterministic tooling (no getenv).
 * enable_env follows the same default-on/kill-switch contract as the live gate ("0" OFF,
 * "1" ON, NULL/empty -> default-ON when the configured G2 gate is active). */
void nvmtl_mp_bridge_configure(const char *enable_env, int reset_stats);
/* Pure legacy parser: returns 1 iff enable_env is exact "1" (kept for callers/tests). */
int nvmtl_mp_bridge_parse_env(const char *enable_env);

static inline int nvmtl_mp_bridge_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_mp_bridge_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_mp_bridge_init_from_env();
}

/* Collect the deduplicated refcounted IOSurface VMID-B leases pinned across every captured
 * pass so the async submit can retain them across GPU flight and release them on fence
 * retirement. Returns count written or -1 on invalid args/overflow. */
uint32_t nvmtl_mp_cb_capture_iosurface_lease_count(const nvmtl_mp_cb_capture *cb);
int nvmtl_mp_cb_capture_iosurface_lease_at(const nvmtl_mp_cb_capture *cb, uint32_t idx,
                                           nvmtl_iosurface_vmidb_cache **cache_out,
                                           nvmtl_iosurface_vmidb_lease *lease_out);

/* Inspect the final captured pass color0 geometry/format/load-action and redirect its
 * VMID-B VA onto an isolated shadow-diff BO (only succeeds when color0 already has a valid
 * nonzero VMID-B VA). `is_g2_out` selects G1 vs G2 format interpretation for `fmt_raw_out`. */
int nvmtl_mp_cb_capture_last_color0_info(const nvmtl_mp_cb_capture *cb,
                                         int *is_g2_out,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *pitch_bytes_out,
                                         uint32_t *fmt_raw_out,
                                         uint32_t *load_action_out,
                                         uint64_t *gpu_va_out);
int nvmtl_mp_cb_capture_override_last_color0_va(nvmtl_mp_cb_capture *cb,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes);

/* Live commit bridge (nvmtl_vk_native_render_multipass_commit in nvmtl_vk.c provides the real
 * transport callbacks; offline tests drive it with mock callbacks). The bridge:
 *   1. refuses fail-closed with COMMIT_BRIDGE_OFF when NVMTL_RENDER_MULTIPASS != "1",
 *   2. retains every pass's native VMID-B buffers + IOSurface leases via `retain_resources`,
 *   3. encodes/validates/submits the unified multi-pass IB through `io`,
 *   4. releases retained resources via `release_resources` on any refusal (zero BO leaks).
 * On success the caller's completion path owns the retained resources until fence retirement. */
typedef struct {
    int (*retain_resources)(void *ctx, const nvmtl_mp_cb_capture *cb);
    void (*release_resources)(void *ctx, int gpu_ok);
    void *ctx;
    nvmtl_mp_submit_io io;
} nvmtl_mp_bridge_io;

int nvmtl_mp_bridge_commit(const nvmtl_mp_cb_capture *cb,
                           const nvmtl_mp_bridge_io *bio,
                           nvmtl_mp_submit_result *res_out);

/* ---- Structured Multi-Pass Telemetry ---------------------------------------------------------------------------- */

typedef struct {
    uint64_t multipass_attempts;
    uint64_t multipass_submits;
    uint64_t multipass_fallbacks;
    uint64_t multipass_passes_emitted;
    uint64_t multipass_transitions_emitted;
    uint64_t multipass_rt_to_tex_edges;
    uint64_t fallback_reason_hist[NVMTL_MP_FB_REASON_COUNT];
} nvmtl_mp_stats;

void nvmtl_mp_stats_reset(void);
void nvmtl_mp_stats_get(nvmtl_mp_stats *out);
void nvmtl_mp_note_refusal(uint64_t fallback_mask);
size_t nvmtl_mp_format_stats(const nvmtl_mp_stats *st, char *buf, size_t buf_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_MULTIPASS_H */
