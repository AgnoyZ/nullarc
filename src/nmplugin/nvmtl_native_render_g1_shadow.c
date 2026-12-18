/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_shadow.c - Native Render G1b (Item 150): Thread-Safe
 * Read-Only Shadow Dry-Run Profiler Aggregator & Per-Encoder Capture Engine.
 *
 * Pure C11 + POSIX pthreads. ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime,
 * ZERO IOKit calls, ZERO GPU submissions.
 */
#include "nvmtl_native_render_g1_shadow.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Global Cached State & Mutex-Guarded Aggregator -------------------------------------------------------------- */

/* -1 = uninitialized, 0 = disabled (default), 1 = read-only shadow profiling active */
int nvmtl_g1_shadow_state_cached = -1;

typedef struct {
    pthread_mutex_t           lock;
    int                       initialized;
    int                       atexit_registered;
    int                       enabled;
    uint32_t                  log_every;
    nvmtl_g1_gate_config      gate;
    nvmtl_g1_shadow_profile_t profile;
    uint64_t                  passes_logged;
    uint64_t                  summary_emits;
    uint64_t                  encoder_allocs;
    uint64_t                  encoder_abandons;
    uint64_t                  draw_overflow_passes;
    uint64_t                  total_scissor_updates;
    uint64_t                  total_blend_updates;
    uint64_t                  total_texture_binds;
    nvmtl_g1_shadow_log_fn    log_fn;
    void                     *log_user;
} nvmtl_g1_shadow_global_t;

static nvmtl_g1_shadow_global_t g_shadow = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .initialized = 0,
    .atexit_registered = 0,
    .enabled = 0,
    .log_every = NVMTL_G1_SHADOW_DEFAULT_LOG_EVERY,
};

/* ---- Internal Helpers -------------------------------------------------------------------------------------------- */

static const char *g1_shadow_progname_safe(const char *progname)
{
    if (!progname || !progname[0]) return "unknown";
    const char *slash = strrchr(progname, '/');
    const char *base = slash ? slash + 1 : progname;
    return base[0] ? base : "unknown";
}

static uint32_t g1_shadow_parse_log_every(const char *env)
{
    if (!env || !env[0]) return NVMTL_G1_SHADOW_DEFAULT_LOG_EVERY;
    char *end = NULL;
    unsigned long long val = strtoull(env, &end, 10);
    if (!end || end == env || *end != '\0') return NVMTL_G1_SHADOW_DEFAULT_LOG_EVERY;
    if (val > (unsigned long long)NVMTL_G1_SHADOW_MAX_LOG_EVERY) {
        return NVMTL_G1_SHADOW_MAX_LOG_EVERY;
    }
    return (uint32_t)val;
}

static int g1_shadow_strcasestr(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) return 0;
    const size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void g1_shadow_atexit_cb(void)
{
    nvmtl_g1_shadow_flush_summary("exit", 0);
}

static void g1_shadow_apply_config_locked(const char *progname,
                                          const char *profile_env,
                                          const char *log_every_env,
                                          const char *allow_g1b_env,
                                          int reset_stats)
{
    const char *proc = g1_shadow_progname_safe(progname);
    const int want_on = (profile_env && strcmp(profile_env, "1") == 0) ? 1 : 0;
    const uint32_t every = g1_shadow_parse_log_every(log_every_env);
    int allow_g1b = 1;
    if (allow_g1b_env && strcmp(allow_g1b_env, "0") == 0) allow_g1b = 0;

    g_shadow.enabled = want_on;
    g_shadow.log_every = every;
    g_shadow.initialized = 1;

    /* Always configure the underlying G1 plan gate strictly in SHADOW mode (never NATIVE).
     * Even when critical processes (WindowServer) enable NVMTL_RENDER_SHADOW_PROFILE=1,
     * the shadow profiler is 100% read-only telemetry and passes proc explicitly to the
     * shadow gate so nvmtl_g1_classify_pass() computes true geometry/shader/surface verdicts
     * instead of short-circuiting on GATE_DISABLED. execute_native is ALWAYS 0 in SHADOW mode. */
    if (want_on) {
        nvmtl_g1_parse_gate_env(proc, "shadow", proc, NULL, allow_g1b, &g_shadow.gate);
    } else {
        nvmtl_g1_parse_gate_env(proc, "radv", NULL, NULL, 0, &g_shadow.gate);
    }

    if (reset_stats) {
        nvmtl_g1_shadow_profile_init(&g_shadow.profile);
        g_shadow.passes_logged = 0u;
        g_shadow.summary_emits = 0u;
        g_shadow.encoder_allocs = 0u;
        g_shadow.encoder_abandons = 0u;
        g_shadow.draw_overflow_passes = 0u;
        g_shadow.total_scissor_updates = 0u;
        g_shadow.total_blend_updates = 0u;
        g_shadow.total_texture_binds = 0u;
    }

    if (want_on && !g_shadow.atexit_registered) {
        if (atexit(g1_shadow_atexit_cb) == 0) {
            g_shadow.atexit_registered = 1;
        }
    }

    __atomic_store_n(&nvmtl_g1_shadow_state_cached, want_on, __ATOMIC_RELEASE);
}

static void g1_shadow_emit_line(nvmtl_g1_shadow_log_fn fn, void *user, const char *line)
{
    if (!line || !line[0]) return;
    if (fn) {
        fn(line, user);
    } else {
        fprintf(stderr, "%s\n", line);
    }
}

/* ---- Public Global Configuration & Lifecycle API ----------------------------------------------------------------- */

int nvmtl_g1_shadow_init_from_env(void)
{
    pthread_mutex_lock(&g_shadow.lock);
    if (!g_shadow.initialized) {
        const char *prog = NULL;
#if defined(__APPLE__)
        prog = getprogname();
#endif
        g1_shadow_apply_config_locked(prog,
                                      getenv("NVMTL_RENDER_SHADOW_PROFILE"),
                                      getenv("NVMTL_RENDER_SHADOW_LOG_EVERY"),
                                      getenv("NVMTL_RENDER_SHADOW_ALLOW_G1B"),
                                      1);
    }
    const int en = g_shadow.enabled;
    pthread_mutex_unlock(&g_shadow.lock);
    return en;
}

void nvmtl_g1_shadow_configure(const char *progname,
                               const char *profile_env,
                               const char *log_every_env,
                               const char *allow_g1b_env,
                               int reset_stats)
{
    pthread_mutex_lock(&g_shadow.lock);
    g1_shadow_apply_config_locked(progname, profile_env, log_every_env, allow_g1b_env, reset_stats);
    pthread_mutex_unlock(&g_shadow.lock);
}

void nvmtl_g1_shadow_set_log_sink(nvmtl_g1_shadow_log_fn fn, void *user)
{
    pthread_mutex_lock(&g_shadow.lock);
    g_shadow.log_fn = fn;
    g_shadow.log_user = user;
    pthread_mutex_unlock(&g_shadow.lock);
}

static void g1_shadow_fill_snapshot_locked(nvmtl_g1_shadow_snapshot_t *out)
{
    memset(out, 0, sizeof *out);
    out->profile = g_shadow.profile;
    out->gate = g_shadow.gate;
    out->passes_logged = g_shadow.passes_logged;
    out->summary_emits = g_shadow.summary_emits;
    out->encoder_allocs = g_shadow.encoder_allocs;
    out->encoder_abandons = g_shadow.encoder_abandons;
    out->draw_overflow_passes = g_shadow.draw_overflow_passes;
    out->total_scissor_updates = g_shadow.total_scissor_updates;
    out->total_blend_updates = g_shadow.total_blend_updates;
    out->total_texture_binds = g_shadow.total_texture_binds;
    out->log_every = g_shadow.log_every;
    out->enabled = g_shadow.enabled;
}

void nvmtl_g1_shadow_snapshot(nvmtl_g1_shadow_snapshot_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_shadow.lock);
    g1_shadow_fill_snapshot_locked(out);
    pthread_mutex_unlock(&g_shadow.lock);
}

size_t nvmtl_g1_shadow_format_oneline(const nvmtl_g1_shadow_snapshot_t *snap,
                                      const char *reason,
                                      char *buf,
                                      size_t buf_len)
{
    if (!snap || !buf || buf_len == 0u) return 0u;

    const nvmtl_g1_shadow_profile_t *p = &snap->profile;
    const uint64_t elig_passes = p->totals.passes_native_ok + p->totals.passes_shadow_eligible;
    const uint64_t total_passes = p->totals.passes_total;
    const uint64_t elig_draws = p->totals.draws_eligible;
    const uint64_t total_draws = p->totals.draws_total;
    const double pass_pct = total_passes ? (100.0 * (double)elig_passes / (double)total_passes) : 0.0;
    const double draw_pct = total_draws ? (100.0 * (double)elig_draws / (double)total_draws) : 0.0;
    const char *tag = (reason && reason[0]) ? reason : "periodic";

    nvmtl_g1_shadow_reason_rank top[NVMTL_G1_SHADOW_TOP_REASONS];
    const uint32_t ntop = nvmtl_g1_shadow_profile_top_reasons(p, top, NVMTL_G1_SHADOW_TOP_REASONS);

    char top_buf[192];
    if (ntop == 0u) {
        snprintf(top_buf, sizeof top_buf, "none");
    } else {
        size_t tpos = 0u;
        top_buf[0] = '\0';
        for (uint32_t i = 0u; i < ntop && tpos + 1u < sizeof top_buf; i++) {
            int n = snprintf(top_buf + tpos, sizeof top_buf - tpos, "%s%s:%llu",
                             (i > 0u) ? "," : "",
                             nvmtl_g1_fallback_bit_name(top[i].bit),
                             (unsigned long long)top[i].count);
            if (n > 0) {
                tpos += ((size_t)n < sizeof top_buf - tpos) ? (size_t)n : (sizeof top_buf - 1u - tpos);
            }
        }
    }

    int w = snprintf(buf, buf_len,
                     "g1_shadow(%s): passes=%llu/%llu (%.1f%% g1a=%llu g1b=%llu) "
                     "draws=%llu/%llu (%.1f%%) est_pm4_dw=%llu (max_pass=%llu) "
                     "top3_fallback=[%s] frames=%llu",
                     tag,
                     (unsigned long long)elig_passes,
                     (unsigned long long)total_passes,
                     pass_pct,
                     (unsigned long long)p->totals.passes_tier_g1a,
                     (unsigned long long)p->totals.passes_tier_g1b,
                     (unsigned long long)elig_draws,
                     (unsigned long long)total_draws,
                     draw_pct,
                     (unsigned long long)p->est_ib_dwords_total,
                     (unsigned long long)p->max_pass_ib_dwords,
                     top_buf,
                     (unsigned long long)p->frames_total);
    if (w < 0) {
        buf[0] = '\0';
        return 0u;
    }
    return ((size_t)w < buf_len) ? (size_t)w : (buf_len - 1u);
}

void nvmtl_g1_shadow_flush_summary(const char *reason, int force)
{
    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_log_fn fn = NULL;
    void *user = NULL;
    int should_emit = 0;

    pthread_mutex_lock(&g_shadow.lock);
    if (g_shadow.enabled && (force || g_shadow.profile.totals.passes_total > 0u)) {
        if (g_shadow.profile.in_frame && g_shadow.profile.cur_frame_passes > 0u) {
            nvmtl_g1_shadow_profile_end_frame(&g_shadow.profile);
        }
        g_shadow.summary_emits++;
        g_shadow.passes_logged = g_shadow.profile.totals.passes_total;
        g1_shadow_fill_snapshot_locked(&snap);
        fn = g_shadow.log_fn;
        user = g_shadow.log_user;
        should_emit = 1;
    }
    pthread_mutex_unlock(&g_shadow.lock);

    if (should_emit) {
        char line[512];
        nvmtl_g1_shadow_format_oneline(&snap, reason, line, sizeof line);
        g1_shadow_emit_line(fn, user, line);
    }
}

void nvmtl_g1_shadow_note_frame_boundary(void)
{
    if (!nvmtl_g1_shadow_enabled()) return;
    pthread_mutex_lock(&g_shadow.lock);
    if (g_shadow.enabled) {
        if (g_shadow.profile.in_frame && g_shadow.profile.cur_frame_passes > 0u) {
            nvmtl_g1_shadow_profile_end_frame(&g_shadow.profile);
        }
        nvmtl_g1_shadow_profile_begin_frame(&g_shadow.profile);
    }
    pthread_mutex_unlock(&g_shadow.lock);
}

/* ---- Per-Encoder Capture API ------------------------------------------------------------------------------------- */

nvmtl_g1_shadow_encoder_t *nvmtl_g1_shadow_encoder_create(void)
{
    if (!nvmtl_g1_shadow_enabled()) return NULL;

    nvmtl_g1_shadow_encoder_t *enc = (nvmtl_g1_shadow_encoder_t *)calloc(1, sizeof *enc);
    if (!enc) return NULL;

    /* Default Wave32 pipeline baseline before setRenderPipelineState is called */
    enc->cur_pipeline.wave_size = 32u;
    enc->cur_pipeline.color_write_mask = 0xFu;
    enc->cur_pipeline.archetype = NVMTL_G1_SHADER_UNKNOWN;
    enc->cur_pipeline.blend = NVMTL_G1_BLEND_OPAQUE;

    pthread_mutex_lock(&g_shadow.lock);
    g_shadow.encoder_allocs++;
    pthread_mutex_unlock(&g_shadow.lock);
    return enc;
}

void nvmtl_g1_shadow_encoder_destroy(nvmtl_g1_shadow_encoder_t *enc)
{
    if (!enc) return;
    if (!enc->finalized) {
        pthread_mutex_lock(&g_shadow.lock);
        g_shadow.encoder_abandons++;
        pthread_mutex_unlock(&g_shadow.lock);
    }
    free(enc);
}

void nvmtl_g1_shadow_encoder_set_pass_info(nvmtl_g1_shadow_encoder_t *enc,
                                           uint32_t color_attachment_count,
                                           int has_depth_attachment,
                                           int has_stencil_attachment,
                                           int has_custom_sample_positions,
                                           uint32_t rt_width,
                                           uint32_t rt_height,
                                           uint32_t rt_array_length,
                                           int has_visibility_buf,
                                           int has_prior_radv_encoder)
{
    if (!enc) return;
    enc->pass.color_attachment_count = color_attachment_count;
    enc->pass.has_depth_attachment = has_depth_attachment ? 1 : 0;
    enc->pass.has_stencil_attachment = has_stencil_attachment ? 1 : 0;
    enc->pass.has_custom_sample_positions = has_custom_sample_positions ? 1 : 0;
    enc->pass.render_target_width = rt_width;
    enc->pass.render_target_height = rt_height;
    enc->pass.render_target_array_length = rt_array_length;
    enc->pass.has_visibility_query = has_visibility_buf ? 1 : 0;
    enc->pass.has_prior_radv_encoder_in_cb = has_prior_radv_encoder ? 1 : 0;
}

void nvmtl_g1_shadow_encoder_set_color0(nvmtl_g1_shadow_encoder_t *enc,
                                        const nvmtl_g1_color_attachment_desc *ca0)
{
    if (!enc || !ca0) return;
    enc->pass.color[0] = *ca0;
}

void nvmtl_g1_shadow_encoder_set_pipeline(nvmtl_g1_shadow_encoder_t *enc,
                                          const nvmtl_g1_pipeline_desc *pipe)
{
    if (!enc || !pipe) return;
    enc->cur_pipeline = *pipe;
    enc->has_pipeline = 1;
}

void nvmtl_g1_shadow_encoder_set_depth_stencil(nvmtl_g1_shadow_encoder_t *enc,
                                               int depth_test,
                                               int depth_write,
                                               int stencil_active)
{
    if (!enc) return;
    enc->depth_test_active = depth_test ? 1 : 0;
    enc->depth_write_active = depth_write ? 1 : 0;
    enc->stencil_active = stencil_active ? 1 : 0;
}

void nvmtl_g1_shadow_encoder_set_viewport(nvmtl_g1_shadow_encoder_t *enc,
                                          const nvmtl_g1_viewport *vp)
{
    if (!enc || !vp) return;
    enc->viewport = *vp;
    enc->has_viewport = 1;
}

void nvmtl_g1_shadow_encoder_set_scissor(nvmtl_g1_shadow_encoder_t *enc,
                                         const nvmtl_g1_scissor *sc)
{
    if (!enc || !sc) return;
    enc->scissor = *sc;
    enc->has_scissor = 1;
    enc->scissor_updates++;
}

void nvmtl_g1_shadow_encoder_set_blend_color(nvmtl_g1_shadow_encoder_t *enc,
                                             const float rgba[4])
{
    if (!enc || !rgba) return;
    memcpy(enc->blend_color, rgba, sizeof enc->blend_color);
    enc->blend_updates++;
}

void nvmtl_g1_shadow_encoder_set_raster_flags(nvmtl_g1_shadow_encoder_t *enc,
                                              int line_fill_mode,
                                              int depth_bias_enabled)
{
    if (!enc) return;
    if (line_fill_mode >= 0) enc->line_fill_mode = line_fill_mode ? 1 : 0;
    if (depth_bias_enabled >= 0) enc->depth_bias_enabled = depth_bias_enabled ? 1 : 0;
}

void nvmtl_g1_shadow_encoder_set_frag_texture(nvmtl_g1_shadow_encoder_t *enc,
                                              uint32_t slot,
                                              const nvmtl_g1_surface_desc *surf)
{
    if (!enc) return;
    enc->texture_binds++;
    if (slot >= NVMTL_G1_MAX_FRAG_TEXTURES) {
        if (surf) enc->frag_tex_oob = 1u;
        return;
    }
    if (surf) {
        enc->frag_textures[slot] = *surf;
        enc->frag_tex_mask |= (1u << slot);
    } else {
        memset(&enc->frag_textures[slot], 0, sizeof enc->frag_textures[slot]);
        enc->frag_tex_mask &= ~(1u << slot);
    }
}

void nvmtl_g1_shadow_encoder_set_frag_sampler(nvmtl_g1_shadow_encoder_t *enc,
                                              uint32_t slot,
                                              const nvmtl_g1_sampler_desc *samp)
{
    if (!enc) return;
    if (slot >= NVMTL_G1_MAX_FRAG_SAMPLERS) {
        if (samp) enc->frag_samp_oob = 1u;
        return;
    }
    if (samp) {
        enc->frag_samplers[slot] = *samp;
        enc->frag_samp_mask |= (1u << slot);
    } else {
        memset(&enc->frag_samplers[slot], 0, sizeof enc->frag_samplers[slot]);
        enc->frag_samp_mask &= ~(1u << slot);
    }
}

void nvmtl_g1_shadow_encoder_set_vertex_buffer(nvmtl_g1_shadow_encoder_t *enc,
                                               uint32_t slot,
                                               uint64_t vmid_b_va,
                                               uint64_t vmid_a_va)
{
    if (!enc || slot >= NVMTL_G1_MAX_VERTEX_BUFFERS) return;
    if (vmid_b_va == 0ull && vmid_a_va == 0ull) {
        enc->vertex_buf_va[slot] = 0ull;
        enc->vertex_buf_vmid_a[slot] = 0ull;
        enc->vertex_buf_mask &= ~(1u << slot);
        return;
    }
    enc->vertex_buf_va[slot] = vmid_b_va;
    enc->vertex_buf_vmid_a[slot] = vmid_a_va;
    enc->vertex_buf_mask |= (1u << slot);
}

void nvmtl_g1_shadow_encoder_note_visibility_or_counter(nvmtl_g1_shadow_encoder_t *enc,
                                                        int is_visibility,
                                                        int is_counter)
{
    if (!enc) return;
    if (is_visibility) enc->pass.has_visibility_query = 1;
    if (is_counter) enc->pass.has_counter_sample = 1;
}

void nvmtl_g1_shadow_encoder_note_store_action0(nvmtl_g1_shadow_encoder_t *enc,
                                                nvmtl_g1_store_action store_action)
{
    if (!enc) return;
    enc->pass.color[0].store_action = store_action;
}

void nvmtl_g1_shadow_encoder_record_draw(nvmtl_g1_shadow_encoder_t *enc,
                                         nvmtl_g1_prim_type prim_type,
                                         int indexed,
                                         int indirect,
                                         uint32_t vertex_or_index_count,
                                         uint32_t instance_count,
                                         uint64_t index_buf_va,
                                         uint64_t index_buf_vmid_a)
{
    if (!enc || enc->finalized) return;

    if (enc->pass.draw_count >= NVMTL_G1_MAX_DRAWS_PER_PASS) {
        enc->draw_overflow = 1u;
        return;
    }

    nvmtl_g1_draw_desc *d = &enc->draws[enc->pass.draw_count++];
    memset(d, 0, sizeof *d);

    d->pipeline = enc->cur_pipeline;
    if (enc->depth_test_active) d->pipeline.uses_depth_test = 1;
    if (enc->depth_write_active) d->pipeline.uses_depth_write = 1;
    if (enc->stencil_active) d->pipeline.uses_stencil = 1;

    d->prim_type = prim_type;
    d->indexed = indexed ? 1 : 0;
    d->indirect = indirect ? 1 : 0;
    d->vertex_or_index_count = vertex_or_index_count;
    d->instance_count = instance_count;
    d->index_buf_va = index_buf_va;
    d->index_buf_vmid_a = index_buf_vmid_a;

    /* Compact bound vertex buffers (only if pipeline uses vertex descriptor or explicitly bound) */
    uint32_t nvb = 0u;
    if (d->pipeline.has_vertex_descriptor) {
        for (uint32_t s = 0u; s < NVMTL_G1_MAX_VERTEX_BUFFERS; s++) {
            if ((enc->vertex_buf_mask & (1u << s)) != 0u) {
                d->vertex_buf_va[nvb] = enc->vertex_buf_va[s];
                d->vertex_buf_vmid_a[nvb] = enc->vertex_buf_vmid_a[s];
                nvb++;
            }
        }
    }
    d->n_vertex_buffers = nvb;

    /* Compact bound fragment textures & samplers */
    uint32_t nft = 0u;
    int has_mask_tex = 0;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_TEXTURES; s++) {
        if ((enc->frag_tex_mask & (1u << s)) != 0u) {
            d->frag_textures[nft] = enc->frag_textures[s];
            if (d->frag_textures[nft].format == NVMTL_G1_FMT_A8_UNORM ||
                d->frag_textures[nft].format == NVMTL_G1_FMT_R8_UNORM) {
                has_mask_tex = 1;
            }
            nft++;
        }
    }
    d->n_frag_textures = enc->frag_tex_oob ? (NVMTL_G1_MAX_FRAG_TEXTURES + 1u) : nft;

    uint32_t nfs = 0u;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_SAMPLERS; s++) {
        if ((enc->frag_samp_mask & (1u << s)) != 0u) {
            d->frag_samplers[nfs++] = enc->frag_samplers[s];
        }
    }
    d->n_frag_samplers = enc->frag_samp_oob ? (NVMTL_G1_MAX_FRAG_SAMPLERS + 1u) : nfs;

    /* Refine archetype if pipeline defaulted to UNKNOWN/SOLID_FILL/TEXTURED_QUAD and texture bindings clarified it */
    if (d->pipeline.archetype == NVMTL_G1_SHADER_TEXTURED_QUAD && nft == 2u && has_mask_tex) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD_MASK;
    } else if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL && nft == 1u) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    } else if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL && nft == 2u && has_mask_tex) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD_MASK;
    }

    d->has_viewport = enc->has_viewport;
    if (enc->has_viewport) d->viewport = enc->viewport;
    d->has_scissor = enc->has_scissor;
    if (enc->has_scissor) d->scissor = enc->scissor;
    d->line_fill_mode = enc->line_fill_mode;
    d->depth_bias_enabled = enc->depth_bias_enabled;
    memcpy(d->blend_color, enc->blend_color, sizeof d->blend_color);
}

void nvmtl_g1_shadow_encoder_end(nvmtl_g1_shadow_encoder_t *enc,
                                 nvmtl_g1_pass_verdict *verdict_out)
{
    if (!enc || enc->finalized) return;
    enc->finalized = 1;

    enc->pass.draws = (enc->pass.draw_count > 0u) ? enc->draws : NULL;
    if (enc->draw_overflow) {
        /* Force fail-closed draw_count overflow classification inside nvmtl_g1_classify_pass(). */
        enc->pass.draw_count = NVMTL_G1_MAX_DRAWS_PER_PASS + 1u;
    }

    nvmtl_g1_pass_verdict verdict;
    memset(&verdict, 0, sizeof verdict);

    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_log_fn fn = NULL;
    void *user = NULL;
    int emit_periodic = 0;

    pthread_mutex_lock(&g_shadow.lock);
    if (g_shadow.enabled) {
        if (!g_shadow.profile.in_frame) {
            nvmtl_g1_shadow_profile_begin_frame(&g_shadow.profile);
        }
        nvmtl_g1_shadow_profile_record_pass(&g_shadow.profile, &g_shadow.gate, &enc->pass, &verdict);
        if (enc->draw_overflow) g_shadow.draw_overflow_passes++;
        g_shadow.total_scissor_updates += enc->scissor_updates;
        g_shadow.total_blend_updates += enc->blend_updates;
        g_shadow.total_texture_binds += enc->texture_binds;

        const uint64_t total_p = g_shadow.profile.totals.passes_total;
        if (g_shadow.log_every > 0u && total_p > 0u && (total_p % (uint64_t)g_shadow.log_every) == 0u) {
            g_shadow.summary_emits++;
            g_shadow.passes_logged = total_p;
            g1_shadow_fill_snapshot_locked(&snap);
            fn = g_shadow.log_fn;
            user = g_shadow.log_user;
            emit_periodic = 1;
        }
    }
    pthread_mutex_unlock(&g_shadow.lock);

    if (verdict_out) *verdict_out = verdict;

    if (emit_periodic) {
        char line[512];
        nvmtl_g1_shadow_format_oneline(&snap, "periodic", line, sizeof line);
        g1_shadow_emit_line(fn, user, line);
    }
}

/* ---- Pure Metal-Enum Mapping Helpers (No Metal Framework Header Required) ---------------------------------------- */

/* Numeric values match Apple Metal SDK <Metal/MTLPixelFormat.h> */
nvmtl_g1_pixel_format nvmtl_g1_shadow_map_mtl_pixel_format(uint32_t mtl_pixel_format)
{
    switch (mtl_pixel_format) {
    case 0u:   return NVMTL_G1_FMT_INVALID;        /* MTLPixelFormatInvalid */
    case 1u:   return NVMTL_G1_FMT_A8_UNORM;       /* MTLPixelFormatA8Unorm */
    case 10u:  return NVMTL_G1_FMT_R8_UNORM;       /* MTLPixelFormatR8Unorm */
    case 30u:  return NVMTL_G1_FMT_RG8_UNORM;      /* MTLPixelFormatRG8Unorm */
    case 70u:  return NVMTL_G1_FMT_RGBA8_UNORM;    /* MTLPixelFormatRGBA8Unorm */
    case 71u:  return NVMTL_G1_FMT_RGBA8_SRGB;     /* MTLPixelFormatRGBA8Unorm_sRGB */
    case 80u:  return NVMTL_G1_FMT_BGRA8_UNORM;    /* MTLPixelFormatBGRA8Unorm */
    case 81u:  return NVMTL_G1_FMT_BGRA8_SRGB;     /* MTLPixelFormatBGRA8Unorm_sRGB */
    case 94u:  return NVMTL_G1_FMT_BGR10A2_UNORM;  /* MTLPixelFormatBGR10A2Unorm */
    case 115u: return NVMTL_G1_FMT_RGBA16_FLOAT;   /* MTLPixelFormatRGBA16Float */
    default:   return NVMTL_G1_FMT_OTHER;
    }
}

/* Numeric values match Apple Metal SDK <Metal/MTLTexture.h> */
nvmtl_g1_tex_type nvmtl_g1_shadow_map_mtl_texture_type(uint32_t mtl_tex_type)
{
    switch (mtl_tex_type) {
    case 0u: /* MTLTextureType1D */
    case 1u: /* MTLTextureType1DArray */
        return NVMTL_G1_TEX_1D;
    case 2u: /* MTLTextureType2D */
        return NVMTL_G1_TEX_2D;
    case 3u: /* MTLTextureType2DArray */
        return NVMTL_G1_TEX_2D_ARRAY;
    case 4u: /* MTLTextureType2DMultisample */
    case 8u: /* MTLTextureType2DMultisampleArray */
        return NVMTL_G1_TEX_2D_MS;
    case 5u: /* MTLTextureTypeCube */
    case 6u: /* MTLTextureTypeCubeArray */
        return NVMTL_G1_TEX_CUBE;
    case 7u: /* MTLTextureType3D */
        return NVMTL_G1_TEX_3D;
    default:
        return NVMTL_G1_TEX_3D;
    }
}

/* Numeric values match <Metal/MTLRenderPass.h>: DontCare=0, Load=1, Clear=2 */
nvmtl_g1_load_action nvmtl_g1_shadow_map_mtl_load_action(uint32_t mtl_load_action)
{
    switch (mtl_load_action) {
    case 0u: return NVMTL_G1_LOAD_DONT_CARE;
    case 1u: return NVMTL_G1_LOAD_LOAD;
    case 2u: return NVMTL_G1_LOAD_CLEAR;
    default: return (nvmtl_g1_load_action)99;
    }
}

/* Numeric values match <Metal/MTLRenderPass.h>:
 * DontCare=0, Store=1, MultisampleResolve=2, StoreAndMultisampleResolve=3, Unknown=4, CustomSampleDepthStore=5 */
nvmtl_g1_store_action nvmtl_g1_shadow_map_mtl_store_action(uint32_t mtl_store_action)
{
    switch (mtl_store_action) {
    case 0u: return NVMTL_G1_STORE_DONT_CARE;
    case 1u: return NVMTL_G1_STORE_STORE;
    case 2u: return NVMTL_G1_STORE_MULTISAMPLE_RESOLVE;
    case 3u: return NVMTL_G1_STORE_STORE_AND_RESOLVE;
    case 4u: /* MTLStoreActionUnknown: conservatively treat as STORE until resolved */
        return NVMTL_G1_STORE_STORE;
    case 5u:
    default:
        return NVMTL_G1_STORE_CUSTOM;
    }
}

/* Numeric values match <Metal/MTLRenderCommandEncoder.h>:
 * Point=0, Line=1, LineStrip=2, Triangle=3, TriangleStrip=4 */
nvmtl_g1_prim_type nvmtl_g1_shadow_map_mtl_prim_type(uint32_t mtl_prim_type)
{
    switch (mtl_prim_type) {
    case 0u: return NVMTL_G1_PRIM_POINT;
    case 1u: return NVMTL_G1_PRIM_LINE;
    case 2u: return NVMTL_G1_PRIM_LINE_STRIP;
    case 3u: return NVMTL_G1_PRIM_TRIANGLE;
    case 4u: return NVMTL_G1_PRIM_TRIANGLE_STRIP;
    default: return NVMTL_G1_PRIM_PATCH;
    }
}

/* Numeric values match MTLSamplerAddressMode:
 * 0=ClampToEdge, 1=MirrorClampToEdge, 2=Repeat, 3=MirrorRepeat, 4=ClampToZero, 5=ClampToBorderColor */
nvmtl_g1_wrap nvmtl_g1_shadow_map_mtl_wrap(uint32_t mtl_address_mode)
{
    switch (mtl_address_mode) {
    case 0u: return NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    case 2u: return NVMTL_G1_WRAP_REPEAT;
    case 3u: return NVMTL_G1_WRAP_MIRROR_REPEAT;
    case 4u: /* ClampToZero -> border black */
    case 5u:
        return NVMTL_G1_WRAP_CLAMP_TO_BORDER;
    default:
        return NVMTL_G1_WRAP_UNSUPPORTED;
    }
}

/* Numeric values match <Metal/MTLRenderPipeline.h>:
 * MTLBlendOperationAdd = 0
 * MTLBlendFactor: Zero=0, One=1, SrcColor=2, OneMinusSrcColor=3, SrcAlpha=4, OneMinusSrcAlpha=5,
 *   DstColor=6, OneMinusDstColor=7, DstAlpha=8, OneMinusDstAlpha=9, SrcAlphaSaturated=10,
 *   BlendColor=11, OneMinusBlendColor=12, BlendAlpha=13, OneMinusBlendAlpha=14,
 *   Source1Color=15, OneMinusSource1Color=16, Source1Alpha=17, OneMinusSource1Alpha=18 */
nvmtl_g1_blend_kind nvmtl_g1_shadow_classify_mtl_blend(int blending_enabled,
                                                       uint32_t rgb_op,
                                                       uint32_t alpha_op,
                                                       uint32_t src_rgb,
                                                       uint32_t dst_rgb,
                                                       uint32_t src_alpha,
                                                       uint32_t dst_alpha,
                                                       int *uses_blend_color_out)
{
    if (uses_blend_color_out) *uses_blend_color_out = 0;
    if (!blending_enabled) return NVMTL_G1_BLEND_OPAQUE;

    const int uses_const = (src_rgb >= 11u && src_rgb <= 14u) ||
                           (dst_rgb >= 11u && dst_rgb <= 14u) ||
                           (src_alpha >= 11u && src_alpha <= 14u) ||
                           (dst_alpha >= 11u && dst_alpha <= 14u);
    if (uses_blend_color_out) *uses_blend_color_out = uses_const;

    const int dual_src = (src_rgb >= 15u && src_rgb <= 18u) ||
                         (dst_rgb >= 15u && dst_rgb <= 18u) ||
                         (src_alpha >= 15u && src_alpha <= 18u) ||
                         (dst_alpha >= 15u && dst_alpha <= 18u);
    if (dual_src) return NVMTL_G1_BLEND_DUAL_SRC;

    if (rgb_op != 0u || alpha_op != 0u) return NVMTL_G1_BLEND_CUSTOM;

    /* Premultiplied SrcOver: (One, OneMinusSrcAlpha) for both RGB and Alpha */
    if (src_rgb == 1u && dst_rgb == 5u && src_alpha == 1u && dst_alpha == 5u) {
        return NVMTL_G1_BLEND_PREMUL_SRCOVER;
    }

    /* Non-premultiplied SrcAlpha Over: RGB=(SrcAlpha, OneMinusSrcAlpha), Alpha=(One|SrcAlpha, OneMinusSrcAlpha) */
    if (src_rgb == 4u && dst_rgb == 5u && (src_alpha == 1u || src_alpha == 4u) && dst_alpha == 5u) {
        return NVMTL_G1_BLEND_SRC_ALPHA_OVER;
    }

    /* Constant alpha over: RGB/Alpha=(BlendAlpha, OneMinusBlendAlpha) */
    if (src_rgb == 13u && dst_rgb == 14u && src_alpha == 13u && dst_alpha == 14u) {
        return NVMTL_G1_BLEND_CONST_ALPHA_OVER;
    }

    return NVMTL_G1_BLEND_CUSTOM;
}

nvmtl_g1_shader_archetype nvmtl_g1_shadow_infer_archetype(const char *vert_name,
                                                          const char *frag_name,
                                                          uint32_t frag_tex_count,
                                                          int has_a8_or_r8_mask,
                                                          int has_vertex_descriptor,
                                                          int is_tessellation)
{
    if (is_tessellation) return NVMTL_G1_SHADER_UNSUPPORTED;

    const char *fn = frag_name ? frag_name : "";
    const char *vn = vert_name ? vert_name : "";

    /* Check specific G1b compositor archetypes by shader function name hints */
    if (g1_shadow_strcasestr(fn, "blur") || g1_shadow_strcasestr(fn, "gaussian")) {
        return NVMTL_G1_SHADER_GAUSSIAN_BLUR;
    }
    if (g1_shadow_strcasestr(fn, "round") || g1_shadow_strcasestr(fn, "corner") ||
        g1_shadow_strcasestr(fn, "sdf") || g1_shadow_strcasestr(fn, "rrect")) {
        return NVMTL_G1_SHADER_ROUNDED_RECT_CLIP;
    }
    if (g1_shadow_strcasestr(fn, "tonemap") || g1_shadow_strcasestr(fn, "colorspace") ||
        g1_shadow_strcasestr(fn, "color_matrix") || g1_shadow_strcasestr(fn, "hdr") ||
        g1_shadow_strcasestr(fn, "edr")) {
        return NVMTL_G1_SHADER_COLOR_SPACE_TONEMAP;
    }

    /* Explicit solid-fill / quad / composite / blit / layer naming hints (CoreAnimation / QuartzCore / tests) */
    const int looks_2d = g1_shadow_strcasestr(fn, "solid") || g1_shadow_strcasestr(fn, "clear") ||
                         g1_shadow_strcasestr(fn, "fill") || g1_shadow_strcasestr(fn, "quad") ||
                         g1_shadow_strcasestr(fn, "rect") || g1_shadow_strcasestr(fn, "copy") ||
                         g1_shadow_strcasestr(fn, "blit") || g1_shadow_strcasestr(fn, "composite") ||
                         g1_shadow_strcasestr(fn, "layer") || g1_shadow_strcasestr(fn, "texture") ||
                         g1_shadow_strcasestr(fn, "image") || g1_shadow_strcasestr(fn, "glyph") ||
                         g1_shadow_strcasestr(fn, "mask") || g1_shadow_strcasestr(fn, "ca_") ||
                         g1_shadow_strcasestr(vn, "quad") || g1_shadow_strcasestr(vn, "rect") ||
                         g1_shadow_strcasestr(vn, "composite") || g1_shadow_strcasestr(vn, "layer") ||
                         g1_shadow_strcasestr(vn, "ca_");

    if (!looks_2d && has_vertex_descriptor) {
        return NVMTL_G1_SHADER_UNSUPPORTED;
    }

    if (looks_2d) {
        if (frag_tex_count == 0u) return NVMTL_G1_SHADER_SOLID_FILL;
        if (frag_tex_count == 1u) return NVMTL_G1_SHADER_TEXTURED_QUAD;
        if (frag_tex_count == 2u && has_a8_or_r8_mask) return NVMTL_G1_SHADER_TEXTURED_QUAD_MASK;
        return NVMTL_G1_SHADER_UNSUPPORTED;
    }

    return NVMTL_G1_SHADER_UNSUPPORTED;
}
