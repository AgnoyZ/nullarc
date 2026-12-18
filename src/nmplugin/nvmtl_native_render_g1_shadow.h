/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_shadow.h - Native Render G1b (Item 150): Read-Only Opt-In
 * Shadow Dry-Run Profiler Aggregator & Per-Encoder Capture State.
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit calls,
 * ZERO GPU submissions. Compiles standalone under -std=c11 -Wall -Wextra -Werror
 * with ASan+UBSan.
 *
 * Strict invariants:
 *   1. ZERO OVERHEAD WHEN DISABLED: `NVMTL_RENDER_SHADOW_PROFILE` defaults to 0
 *      (unset). When disabled, `nvmtl_g1_shadow_enabled()` returns 0 via a single
 *      cached atomic check, zero heap allocations occur, and zero render state is
 *      inspected or touched.
 *   2. 100% READ-ONLY TELEMETRY WHEN ENABLED: Even when `NVMTL_RENDER_SHADOW_PROFILE=1`
 *      is set, this module NEVER alters a single rendered pixel, command buffer,
 *      pipeline, or RADV submission. It strictly mirrors descriptor/state metadata
 *      and runs `nvmtl_g1_classify_pass()` + `nvmtl_g1_shadow_profile_record_pass()`.
 *   3. BOUNDED, SANITIZED LOGGING: Emits a crisp one-line summary every
 *      `NVMTL_RENDER_SHADOW_LOG_EVERY` passes (default 300; 0 disables periodic logs
 *      and logs on process exit only) and on process exit if any passes were observed.
 *      Never logs PII, user paths, or raw shader contents.
 */
#ifndef NVMTL_NATIVE_RENDER_G1_SHADOW_H
#define NVMTL_NATIVE_RENDER_G1_SHADOW_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g1_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Configuration Defaults & Limits ----------------------------------------------------------------------------- */

#define NVMTL_G1_SHADOW_DEFAULT_LOG_EVERY   300u
#define NVMTL_G1_SHADOW_MAX_LOG_EVERY       1000000u
#define NVMTL_G1_SHADOW_TOP_REASONS         3u

/* Optional log sink callback (e.g. plugin's nvlog wrapper or unit-test capture sink). */
typedef void (*nvmtl_g1_shadow_log_fn)(const char *line, void *user);

/* ---- Per-Encoder Read-Only Shadow Capture Context ---------------------------------------------------------------- */

/* Allocated lazily per NVMTLRenderCommandEncoder ONLY when NVMTL_RENDER_SHADOW_PROFILE=1.
 * Mirrors pass descriptor metadata and active pipeline/draw state without touching RADV. */
typedef struct nvmtl_g1_shadow_encoder {
    nvmtl_g1_render_pass_desc pass;
    nvmtl_g1_draw_desc        draws[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint32_t                  draw_overflow;

    /* Current encoder state snapshot applied to each captured draw */
    nvmtl_g1_pipeline_desc    cur_pipeline;
    int                       has_pipeline;
    nvmtl_g1_surface_desc     frag_textures[NVMTL_G1_MAX_FRAG_TEXTURES];
    uint32_t                  frag_tex_mask;
    uint32_t                  frag_tex_oob;
    nvmtl_g1_sampler_desc     frag_samplers[NVMTL_G1_MAX_FRAG_SAMPLERS];
    uint32_t                  frag_samp_mask;
    uint32_t                  frag_samp_oob;
    uint64_t                  vertex_buf_va[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint64_t                  vertex_buf_vmid_a[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint32_t                  vertex_buf_mask;
    int                       has_viewport;
    nvmtl_g1_viewport         viewport;
    int                       has_scissor;
    nvmtl_g1_scissor          scissor;
    int                       line_fill_mode;
    int                       depth_bias_enabled;
    float                     blend_color[4];
    int                       depth_test_active;
    int                       depth_write_active;
    int                       stencil_active;

    /* Bookkeeping counters for summary diagnostics */
    uint32_t                  scissor_updates;
    uint32_t                  blend_updates;
    uint32_t                  texture_binds;
    int                       finalized;
} nvmtl_g1_shadow_encoder_t;

/* ---- Aggregator Snapshot (Thread-Safe Copy Out) ------------------------------------------------------------------ */

typedef struct {
    nvmtl_g1_shadow_profile_t profile;
    nvmtl_g1_gate_config      gate;
    uint64_t                  passes_logged;
    uint64_t                  summary_emits;
    uint64_t                  encoder_allocs;
    uint64_t                  encoder_abandons;
    uint64_t                  draw_overflow_passes;
    uint64_t                  total_scissor_updates;
    uint64_t                  total_blend_updates;
    uint64_t                  total_texture_binds;
    uint32_t                  log_every;
    int                       enabled;
} nvmtl_g1_shadow_snapshot_t;

/* ---- Fast Inline Env Gate (Single Atomic Load on Disabled Default Path) ------------------------------------------ */

extern int nvmtl_g1_shadow_state_cached;

/* Slow path: initializes cached state once from environment variables. Returns 0 or 1. */
int nvmtl_g1_shadow_init_from_env(void);

/* Hot-path check: single acquire atomic load when already initialized.
 * Returns 0 when NVMTL_RENDER_SHADOW_PROFILE is unset or "0" (default), 1 when enabled. */
static inline int nvmtl_g1_shadow_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_g1_shadow_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_g1_shadow_init_from_env();
}

/* ---- Global Aggregator Configuration, Lifecycle & Logging -------------------------------------------------------- */

/* Explicitly configure the global shadow aggregator (primarily for unit tests or explicit
 * overrides). Resets accumulated counters when `reset_stats != 0`.
 * `profile_env`: "1" enables read-only shadow profiling; NULL/"0"/other disables.
 * `log_every_env`: decimal pass interval (default 300; "0" = exit-only logging).
 * `allow_g1b_env`: optional "1" (default 1 in shadow profile so G1a vs G1b tier split is measured).
 * `progname`: sanitized process basename (if NULL, uses "unknown"). */
void nvmtl_g1_shadow_configure(const char *progname,
                               const char *profile_env,
                               const char *log_every_env,
                               const char *allow_g1b_env,
                               int reset_stats);

/* Install an optional log sink callback (default NULL -> stderr). Thread-safe. */
void nvmtl_g1_shadow_set_log_sink(nvmtl_g1_shadow_log_fn fn, void *user);

/* Read a thread-safe snapshot of the global aggregator. */
void nvmtl_g1_shadow_snapshot(nvmtl_g1_shadow_snapshot_t *out);

/* Emit one crisp sanitized summary line through the configured log sink (or stderr) if any
 * passes have been recorded (or if `force != 0`). Safe to call from atexit(). */
void nvmtl_g1_shadow_flush_summary(const char *reason, int force);

/* Format a crisp one-line summary matching:
 *   eligible_passes/total_passes, eligible_draws/total_draws, top 3 fallback bit reasons,
 *   and estimated PM4 dwords. Always NUL-terminated. Returns bytes written (excluding NUL). */
size_t nvmtl_g1_shadow_format_oneline(const nvmtl_g1_shadow_snapshot_t *snap,
                                      const char *reason,
                                      char *buf,
                                      size_t buf_len);

/* Mark a frame boundary (e.g. drawable present or commit boundary) for frame-level shadow stats. */
void nvmtl_g1_shadow_note_frame_boundary(void);

/* ---- Per-Encoder Capture API (Called Only When nvmtl_g1_shadow_enabled() == 1) ----------------------------------- */

/* Allocate & initialize a per-encoder shadow context. Returns NULL if disabled or OOM. */
nvmtl_g1_shadow_encoder_t *nvmtl_g1_shadow_encoder_create(void);

/* Release a per-encoder shadow context. If the encoder was never finalized via end(),
 * increments encoder_abandons cleanly without recording a partial pass. */
void nvmtl_g1_shadow_encoder_destroy(nvmtl_g1_shadow_encoder_t *enc);

/* Record pass-level attachment metadata. */
void nvmtl_g1_shadow_encoder_set_pass_info(nvmtl_g1_shadow_encoder_t *enc,
                                           uint32_t color_attachment_count,
                                           int has_depth_attachment,
                                           int has_stencil_attachment,
                                           int has_custom_sample_positions,
                                           uint32_t rt_width,
                                           uint32_t rt_height,
                                           uint32_t rt_array_length,
                                           int has_visibility_buf,
                                           int has_prior_radv_encoder);

void nvmtl_g1_shadow_encoder_set_color0(nvmtl_g1_shadow_encoder_t *enc,
                                        const nvmtl_g1_color_attachment_desc *ca0);

/* Record mutable encoder state updates. */
void nvmtl_g1_shadow_encoder_set_pipeline(nvmtl_g1_shadow_encoder_t *enc,
                                          const nvmtl_g1_pipeline_desc *pipe);

void nvmtl_g1_shadow_encoder_set_depth_stencil(nvmtl_g1_shadow_encoder_t *enc,
                                               int depth_test,
                                               int depth_write,
                                               int stencil_active);

void nvmtl_g1_shadow_encoder_set_viewport(nvmtl_g1_shadow_encoder_t *enc,
                                          const nvmtl_g1_viewport *vp);

void nvmtl_g1_shadow_encoder_set_scissor(nvmtl_g1_shadow_encoder_t *enc,
                                         const nvmtl_g1_scissor *sc);

void nvmtl_g1_shadow_encoder_set_blend_color(nvmtl_g1_shadow_encoder_t *enc,
                                             const float rgba[4]);

void nvmtl_g1_shadow_encoder_set_raster_flags(nvmtl_g1_shadow_encoder_t *enc,
                                              int line_fill_mode,
                                              int depth_bias_enabled);

void nvmtl_g1_shadow_encoder_set_frag_texture(nvmtl_g1_shadow_encoder_t *enc,
                                              uint32_t slot,
                                              const nvmtl_g1_surface_desc *surf);

void nvmtl_g1_shadow_encoder_set_frag_sampler(nvmtl_g1_shadow_encoder_t *enc,
                                              uint32_t slot,
                                              const nvmtl_g1_sampler_desc *samp);

void nvmtl_g1_shadow_encoder_set_vertex_buffer(nvmtl_g1_shadow_encoder_t *enc,
                                               uint32_t slot,
                                               uint64_t vmid_b_va,
                                               uint64_t vmid_a_va);

void nvmtl_g1_shadow_encoder_note_visibility_or_counter(nvmtl_g1_shadow_encoder_t *enc,
                                                        int is_visibility,
                                                        int is_counter);

void nvmtl_g1_shadow_encoder_note_store_action0(nvmtl_g1_shadow_encoder_t *enc,
                                                nvmtl_g1_store_action store_action);

/* Capture one draw call using the encoder's current bound state. */
void nvmtl_g1_shadow_encoder_record_draw(nvmtl_g1_shadow_encoder_t *enc,
                                         nvmtl_g1_prim_type prim_type,
                                         int indexed,
                                         int indirect,
                                         uint32_t vertex_or_index_count,
                                         uint32_t instance_count,
                                         uint64_t index_buf_va,
                                         uint64_t index_buf_vmid_a);

/* Finalize the pass at endEncoding: runs nvmtl_g1_classify_pass() and
 * nvmtl_g1_shadow_profile_record_pass() under lock, updates aggregator counters,
 * and emits a periodic one-line summary when pass count hits log_every.
 * Optional `verdict_out` receives the pass verdict. */
void nvmtl_g1_shadow_encoder_end(nvmtl_g1_shadow_encoder_t *enc,
                                 nvmtl_g1_pass_verdict *verdict_out);

/* ---- Pure Metal-Enum Mapping Helpers (No Metal Framework Header Required) ---------------------------------------- */

/* Map numeric MTLPixelFormat values to nvmtl_g1_pixel_format. */
nvmtl_g1_pixel_format nvmtl_g1_shadow_map_mtl_pixel_format(uint32_t mtl_pixel_format);

/* Map numeric MTLTextureType values to nvmtl_g1_tex_type. */
nvmtl_g1_tex_type nvmtl_g1_shadow_map_mtl_texture_type(uint32_t mtl_tex_type);

/* Map numeric MTLLoadAction / MTLStoreAction values. */
nvmtl_g1_load_action nvmtl_g1_shadow_map_mtl_load_action(uint32_t mtl_load_action);
nvmtl_g1_store_action nvmtl_g1_shadow_map_mtl_store_action(uint32_t mtl_store_action);

/* Map numeric MTLPrimitiveType values. */
nvmtl_g1_prim_type nvmtl_g1_shadow_map_mtl_prim_type(uint32_t mtl_prim_type);

/* Map numeric MTLSamplerAddressMode (0..5) to nvmtl_g1_wrap. */
nvmtl_g1_wrap nvmtl_g1_shadow_map_mtl_wrap(uint32_t mtl_address_mode);

/* Map Metal blend parameters (from MTLRenderPipelineColorAttachmentDescriptor) into nvmtl_g1_blend_kind. */
nvmtl_g1_blend_kind nvmtl_g1_shadow_classify_mtl_blend(int blending_enabled,
                                                       uint32_t rgb_op,
                                                       uint32_t alpha_op,
                                                       uint32_t src_rgb,
                                                       uint32_t dst_rgb,
                                                       uint32_t src_alpha,
                                                       uint32_t dst_alpha,
                                                       int *uses_blend_color_out);

/* Infer a conservative G1 shader archetype from shader names / bound texture count / pipeline hints.
 * Never claims an unsupported shader is G1a; unknown shaders classify as UNSUPPORTED unless they
 * match known 2D compositor shapes (solid fill / single-texture quad / masked quad / rounded-rect / blur). */
nvmtl_g1_shader_archetype nvmtl_g1_shadow_infer_archetype(const char *vert_name,
                                                          const char *frag_name,
                                                          uint32_t frag_tex_count,
                                                          int has_a8_or_r8_mask,
                                                          int has_vertex_descriptor,
                                                          int is_tessellation);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G1_SHADOW_H */
