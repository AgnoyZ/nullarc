/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_compute_p3.c - Native Compute P3 (Item 180 / P6-3):
 *   - GFX11 2D & 2D-Array storage texture (UAV image store) SRD + post-write L1/L2 coherency
 *   - Pure-C11 AIR -> NIR + P2/P3 ABI integration bridge
 *   - Real-world llama.cpp / MLX PM4 IB pattern auditor & validator
 *
 * Pure C11, strictly offline verifiable under ASan/UBSan. Zero device/IOKit/Metal/Vulkan calls.
 */
#include "nvmtl_native_compute_p3.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static pthread_mutex_t g_p3_live_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_native_p3_stats g_p3_live_stats;

void nvmtl_native_p3_live_stats_get(nvmtl_native_p3_stats *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_p3_live_stats_lock);
    *out = g_p3_live_stats;
    pthread_mutex_unlock(&g_p3_live_stats_lock);
}

void nvmtl_native_p3_live_stats_reset(void)
{
    pthread_mutex_lock(&g_p3_live_stats_lock);
    nvmtl_native_p3_stats_reset(&g_p3_live_stats);
    pthread_mutex_unlock(&g_p3_live_stats_lock);
}

void nvmtl_native_p3_live_stats_note_reject(nvmtl_native_p3_reject r)
{
    pthread_mutex_lock(&g_p3_live_stats_lock);
    nvmtl_native_p3_stats_note_reject(&g_p3_live_stats, r);
    pthread_mutex_unlock(&g_p3_live_stats_lock);
}

void nvmtl_native_p3_live_stats_note_private_tex(uint64_t n)
{
    if (!n) return;
    pthread_mutex_lock(&g_p3_live_stats_lock);
    g_p3_live_stats.p3_private_tex_hits += n;
    pthread_mutex_unlock(&g_p3_live_stats_lock);
}

static void p3_set_err(char *err, size_t err_len, const char *msg)
{
    if (!err || !err_len) return;
    if (!msg) msg = "";
    size_t n = strlen(msg);
    if (n >= err_len) n = err_len - 1u;
    memcpy(err, msg, n);
    err[n] = '\0';
}

/* ---- reject names & environment gate ---------------------------------------------------------------------------- */

const char *nvmtl_native_p3_reject_name(nvmtl_native_p3_reject r)
{
    switch (r) {
    case NVMTL_NATIVE_P3_REJECT_NONE:                   return "ok";
    case NVMTL_NATIVE_P3_REJECT_DISABLED:               return "p3 disabled";
    case NVMTL_NATIVE_P3_REJECT_KILL_SWITCH:            return "kill switch active";
    case NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY:          return "storage texture is read-only";
    case NVMTL_NATIVE_P3_REJECT_UAV_TYPE:               return "unsupported UAV texture type";
    case NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB:        return "direct sRGB UAV storage write refused";
    case NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_UNSUPPORTED: return "unsupported UAV storage format";
    case NVMTL_NATIVE_P3_REJECT_UAV_MSAA:               return "MSAA UAV storage texture refused";
    case NVMTL_NATIVE_P3_REJECT_UAV_MIP:                return "multi-mip UAV storage texture refused";
    case NVMTL_NATIVE_P3_REJECT_UAV_ALIGNMENT:          return "UAV VA/pitch/slice stride misaligned";
    case NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS:             return "UAV backing buffer out of bounds";
    case NVMTL_NATIVE_P3_REJECT_UAV_COHERENCY_MISSING:  return "post-UAV-store L1/L2 coherency flush missing";
    case NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH:       return "AIR -> NIR ABI metadata disagrees with dispatch";
    case NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK:       return "Wave32 compute interlock violation";
    case NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW:           return "LDS size exceeds 64 KiB";
    case NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID:        return "ML/LLM dispatch pattern invariant failed";
    case NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA:          return "Private buffer lacks valid VMID B VA/backing";
    case NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS:         return "Private buffer exceeds P3 safety bounds";
    case NVMTL_NATIVE_P3_REJECT_PRIVATE_DESYNC:         return "Private buffer coherency desynchronized";
    case NVMTL_NATIVE_P3_REJECT_TEX_STORAGE_MODE:       return "texture storage mode requires P3 opt-in";
    case NVMTL_NATIVE_P3_REJECT_REASON_COUNT:           break;
    }
    return "unknown";
}

nvmtl_native_p3_reject nvmtl_native_p3_reject_from_uav(nvmtl_gfx11_uav_status st)
{
    switch (st) {
    case NVMTL_GFX11_UAV_OK:                     return NVMTL_NATIVE_P3_REJECT_NONE;
    case NVMTL_GFX11_UAV_ERR_READ_ONLY:          return NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY;
    case NVMTL_GFX11_UAV_ERR_TYPE:               return NVMTL_NATIVE_P3_REJECT_UAV_TYPE;
    case NVMTL_GFX11_UAV_ERR_FORMAT_SRGB:        return NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB;
    case NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED: return NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_UNSUPPORTED;
    case NVMTL_GFX11_UAV_ERR_MSAA:               return NVMTL_NATIVE_P3_REJECT_UAV_MSAA;
    case NVMTL_GFX11_UAV_ERR_MIP:                return NVMTL_NATIVE_P3_REJECT_UAV_MIP;
    case NVMTL_GFX11_UAV_ERR_VA_ALIGN:
    case NVMTL_GFX11_UAV_ERR_PITCH:
    case NVMTL_GFX11_UAV_ERR_SLICE_STRIDE:       return NVMTL_NATIVE_P3_REJECT_UAV_ALIGNMENT;
    case NVMTL_GFX11_UAV_ERR_DIMS:
    case NVMTL_GFX11_UAV_ERR_BOUNDS:
    case NVMTL_GFX11_UAV_ERR_ARG:                return NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
    }
    return NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
}

int nvmtl_native_p3_enabled_env(const char *progname,
                                const char *backend_env,
                                const char *p3_env,
                                const char *kill_env,
                                nvmtl_native_p3_reject *why)
{
    if (why) *why = NVMTL_NATIVE_P3_REJECT_NONE;
    if (kill_env && kill_env[0] == '1' && kill_env[1] == '\0') {
        if (why) *why = NVMTL_NATIVE_P3_REJECT_KILL_SWITCH;
        return 0;
    }
    if (nvmtl_compute_backend_excluded_process(progname)) {
        if (why) *why = NVMTL_NATIVE_P3_REJECT_DISABLED;
        return 0;
    }
    if (nvmtl_compute_backend_parse(backend_env) != NVMTL_BACKEND_NATIVE) {
        if (why) *why = NVMTL_NATIVE_P3_REJECT_DISABLED;
        return 0;
    }
    if (!p3_env || !(p3_env[0] == '1' && p3_env[1] == '\0')) {
        if (why) *why = NVMTL_NATIVE_P3_REJECT_DISABLED;
        return 0;
    }
    return 1;
}

int nvmtl_native_p3_live_enabled_env(const char *progname,
                                     const char *backend_env,
                                     const char *p3_env,
                                     const char *wave_env,
                                     const char *kill_env,
                                     nvmtl_native_p3_reject *why)
{
    if (!nvmtl_native_p3_enabled_env(progname, backend_env, p3_env, kill_env, why)) {
        return 0;
    }
    /* Strict Wave32 compute interlock: P3 live execution is NEVER allowed with Wave64 or unset wave size. */
    if (!wave_env || !(wave_env[0] == '3' && wave_env[1] == '2' && wave_env[2] == '\0')) {
        if (why) *why = NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
        return 0;
    }
    return 1;
}

/* Process-level cached P3 opt-in gate (Item 180 / P10-1). Strict default-OFF unless
 * NVMTL_COMPUTE_BACKEND=native, NVMTL_COMPUTE_P3=1, NVMTL_COMPUTE_WAVE_SIZE=32, and
 * NVMTL_NO_NATIVE_COMPUTE!=1 on a non-excluded process. */
int nvmtl_vk_native_p3_optin_process(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    const char *prog = getprogname();
    cached = nvmtl_native_p3_live_enabled_env(prog,
                                              getenv("NVMTL_COMPUTE_BACKEND"),
                                              getenv("NVMTL_COMPUTE_P3"),
                                              getenv("NVMTL_COMPUTE_WAVE_SIZE"),
                                              getenv("NVMTL_NO_NATIVE_COMPUTE"),
                                              NULL) ? 1 : 0;
    return cached;
}

/* ---- P3 Live Routing: Private Buffer, 2D-Array UAV & Async Submit Bridge (Item 197 / P10-1) --------------------- */

int nvmtl_native_p3_check_private_buf(int p3_optin, uint64_t buf_size, uint64_t offset,
                                      uint64_t native_va, uint32_t native_handle,
                                      const void *native_host, int coherent,
                                      nvmtl_native_p3_reject *out_reject)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (!p3_optin) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_DISABLED;
        return 0;
    }
    if (!buf_size || buf_size > NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES || offset >= buf_size) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS;
        return 0;
    }
    if (!native_va || (native_va & 3u) != 0u || !native_handle || !native_host) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA;
        return 0;
    }
    if (native_va + offset < native_va) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS;
        return 0;
    }
    if (!coherent) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PRIVATE_DESYNC;
        return 0;
    }
    return 1;
}

int nvmtl_native_p3_check_tex_record(int p3_optin, int is_private, int is_2d_array, uint32_t array_len,
                                     nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height,
                                     uint32_t mips, uint32_t samples, nvmtl_native_p3_reject *out_reject)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (is_private && !p3_optin) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_TEX_STORAGE_MODE;
        return 0;
    }
    if (samples > 1u) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_MSAA;
        return 0;
    }
    if (mips != 1u) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_MIP;
        return 0;
    }
    if (!width || !height || width > NVMTL_GFX11_TEX_MAX_DIM || height > NVMTL_GFX11_TEX_MAX_DIM) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
        return 0;
    }
    if (is_2d_array) {
        if (array_len == 0u || array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
            return 0;
        }
    }
    if (format == NVMTL_GFX11_TEX_FMT_INVALID || format >= NVMTL_GFX11_TEX_FMT_COUNT) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_UNSUPPORTED;
        return 0;
    }
    const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(width, format);
    const uint64_t layers = is_2d_array ? (uint64_t)array_len : 1ull;
    if (!pitch || (uint64_t)pitch > (NVMTL_NATIVE_BUF_MAX_BYTES / layers) / (uint64_t)height) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
        return 0;
    }
    return 1;
}

int nvmtl_native_p3_populate_uav_entry(nvmtl_native_async_set0_entry *e,
                                       nvmtl_native_async_dispatch *ad,
                                       uint32_t binding, uint32_t buffer_index,
                                       nvmtl_gfx11_tex_format format,
                                       uint32_t width, uint32_t height,
                                       uint32_t array_len, uint32_t row_pitch_bytes,
                                       int is_array, int writable, int p3_on,
                                       nvmtl_native_p3_reject *out_reject)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (!e || !ad) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
        return 0;
    }
    if (is_array) {
        if (!p3_on) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_DISABLED;
            return 0;
        }
        if (array_len == 0u || array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
            return 0;
        }
    } else if (array_len != 0u) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_TYPE;
        return 0;
    }

    if (p3_on) {
        const uint64_t layers = is_array ? (uint64_t)array_len : 1ull;
        const uint64_t slice_bytes = (uint64_t)row_pitch_bytes * (uint64_t)height;
        if (!row_pitch_bytes || !height || slice_bytes > (UINT64_MAX / layers)) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
            return 0;
        }
        nvmtl_gfx11_uav_tex_desc ud;
        memset(&ud, 0, sizeof ud);
        ud.gpu_va = 0x1000ull; /* 256B-aligned placeholder for pre-validation */
        ud.size_bytes = slice_bytes * layers;
        ud.tex_type = is_array ? NVMTL_GFX11_TEX_TYPE_2D_ARRAY : NVMTL_GFX11_TEX_TYPE_2D;
        ud.format = format;
        ud.width = width;
        ud.height = height;
        ud.array_len = is_array ? array_len : 0u;
        ud.row_pitch_bytes = row_pitch_bytes;
        ud.slice_stride_bytes = slice_bytes;
        ud.sample_count = 1u;
        ud.mip_levels = 1u;
        ud.writable = writable ? 1 : 0;

        uint32_t probe_srd[8];
        nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;
        if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, probe_srd, &ust) != NVMTL_PM4_OK) {
            if (out_reject) *out_reject = nvmtl_native_p3_reject_from_uav(ust);
            return 0;
        }
    }

    memset(e, 0, sizeof *e);
    e->binding = binding;
    e->kind = is_array ? NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY : NVMTL_SET0_DESC_STORAGE_IMAGE;
    e->buffer_index = buffer_index;
    e->tex_format = format;
    e->tex_width = width;
    e->tex_height = height;
    e->tex_row_pitch = row_pitch_bytes;
    if (p3_on) {
        e->tex_array_len = is_array ? array_len : 0u;
        e->tex_sample_count = 1u;
        e->tex_mip_levels = 1u;
        e->uav_writable = writable ? 1 : 0;
        e->p3_uav_strict = 1;
        ad->p3_uav_store = 1;
        ad->p3_uav_trailing_flush = 1;
    }
    return 1;
}

nvmtl_pm4_status nvmtl_native_p3_async_submit(nvmtl_native_async *rt,
                                              const nvmtl_native_async_submit_desc *desc,
                                              uint32_t n_private_bufs,
                                              nvmtl_native_p3_reject *out_reject,
                                              nvmtl_native_p3_submit_summary *out_summary,
                                              uint64_t *out_seqno)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (out_summary) memset(out_summary, 0, sizeof *out_summary);
    if (out_seqno) *out_seqno = 0u;

    if (!rt || !desc || !desc->dispatches || desc->n_dispatches == 0u ||
        desc->n_dispatches > NVMTL_NATIVE_ASYNC_MAX_DISPATCHES) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID);
        return NVMTL_PM4_ERR_ARG;
    }

    uint32_t uav_2d_disps = 0u;
    uint32_t uav_2d_arr_disps = 0u;
    uint32_t coherency_flushes = 0u;
    uint32_t trailing_flushes = 0u;
    int prior_uav_store = 0;

    for (uint32_t i = 0; i < desc->n_dispatches; i++) {
        const nvmtl_native_async_dispatch *ad = &desc->dispatches[i];
        /* Strict Wave32 interlock across every P3 dispatch. */
        if (ad->d.wave_size != 32u) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
            nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
            return ad->d.nn_shader ? NVMTL_PM4_ERR_WAVE64_NN : NVMTL_PM4_ERR_WAVE_SIZE;
        }

        int has_uav_2d = 0;
        int has_uav_arr = 0;
        if (ad->set0_mixed) {
            for (uint32_t k = 0; k < ad->n_set0_entries && k < NVMTL_SET0_MIXED_MAX_ENTRIES; k++) {
                const nvmtl_native_async_set0_entry *e = &ad->set0_entries[k];
                if (e->kind != NVMTL_SET0_DESC_STORAGE_IMAGE &&
                    e->kind != NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) {
                    continue;
                }
                if (e->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) continue;
                if (e->buffer_index >= desc->n_buffers) {
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
                    nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS);
                    return NVMTL_PM4_ERR_STATE;
                }
                const int is_arr = (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY);
                if (is_arr || e->p3_uav_strict) {
                    nvmtl_gfx11_uav_tex_desc ud;
                    memset(&ud, 0, sizeof ud);
                    ud.gpu_va = 0x1000ull;
                    ud.size_bytes = (uint64_t)desc->buffers[e->buffer_index].size;
                    ud.tex_type = is_arr ? NVMTL_GFX11_TEX_TYPE_2D_ARRAY : NVMTL_GFX11_TEX_TYPE_2D;
                    ud.format = e->tex_format;
                    ud.width = e->tex_width;
                    ud.height = e->tex_height;
                    ud.array_len = is_arr ? e->tex_array_len : 0u;
                    ud.row_pitch_bytes = e->tex_row_pitch;
                    ud.slice_stride_bytes = e->tex_slice_stride;
                    ud.sample_count = e->tex_sample_count ? e->tex_sample_count : 1u;
                    ud.mip_levels = e->tex_mip_levels ? e->tex_mip_levels : 1u;
                    ud.writable = e->uav_writable ? 1 : 0;

                    uint32_t srd[8];
                    nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;
                    if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, srd, &ust) != NVMTL_PM4_OK) {
                        const nvmtl_native_p3_reject r = nvmtl_native_p3_reject_from_uav(ust);
                        if (out_reject) *out_reject = r;
                        nvmtl_native_p3_live_stats_note_reject(r);
                        return NVMTL_PM4_ERR_STATE;
                    }
                }
                if (is_arr) has_uav_arr = 1;
                else if (e->p3_uav_strict) has_uav_2d = 1;
            }
        } else if (ad->air && ad->air_layout.has_textures) {
            for (uint32_t k = 0; k < ad->air_layout.n_tex_slots && k < NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS; k++) {
                const nvmtl_native_async_air_tex_slot *ts = &ad->air_layout.tex_slots[k];
                if (!ts->access_write) continue;
                if (ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D &&
                    ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) continue;
                if (ts->buffer_index >= desc->n_buffers) {
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
                    nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS);
                    return NVMTL_PM4_ERR_STATE;
                }
                const int is_arr = (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY);
                nvmtl_gfx11_uav_tex_desc ud;
                memset(&ud, 0, sizeof ud);
                ud.gpu_va = 0x1000ull;
                ud.size_bytes = (uint64_t)desc->buffers[ts->buffer_index].size;
                ud.tex_type = is_arr ? NVMTL_GFX11_TEX_TYPE_2D_ARRAY : NVMTL_GFX11_TEX_TYPE_2D;
                ud.format = ts->tex_format;
                ud.width = ts->tex_width;
                ud.height = ts->tex_height;
                ud.array_len = is_arr ? ts->tex_array_len : 0u;
                ud.row_pitch_bytes = ts->tex_row_pitch;
                ud.sample_count = 1u;
                ud.mip_levels = 1u;
                ud.writable = 1;
                uint32_t srd[8];
                nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;
                if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, srd, &ust) != NVMTL_PM4_OK) {
                    const nvmtl_native_p3_reject r = nvmtl_native_p3_reject_from_uav(ust);
                    if (out_reject) *out_reject = r;
                    nvmtl_native_p3_live_stats_note_reject(r);
                    return NVMTL_PM4_ERR_STATE;
                }
                if (is_arr) has_uav_arr = 1;
                else has_uav_2d = 1;
            }
        }

        const int cur_uav_store = (ad->p3_uav_store || has_uav_2d || has_uav_arr) ? 1 : 0;
        if (i > 0u && prior_uav_store) {
            coherency_flushes++;
        }
        if (has_uav_2d) uav_2d_disps++;
        if (has_uav_arr) uav_2d_arr_disps++;
        prior_uav_store = cur_uav_store;
        if (cur_uav_store && ad->p3_uav_trailing_flush && i + 1u == desc->n_dispatches) {
            coherency_flushes++;
            trailing_flushes++;
        }
    }

    const nvmtl_pm4_status st = nvmtl_native_async_submit(rt, desc, out_seqno);
    if (st != NVMTL_PM4_OK) {
        nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        if (st == NVMTL_PM4_ERR_LDS) rej = NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
        else if (st == NVMTL_PM4_ERR_WAVE64_NN || st == NVMTL_PM4_ERR_WAVE_SIZE)
            rej = NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
        if (out_reject) *out_reject = rej;
        nvmtl_native_p3_live_stats_note_reject(rej);
        return st;
    }

    pthread_mutex_lock(&g_p3_live_stats_lock);
    g_p3_live_stats.dispatches_p3_live += desc->n_dispatches;
    g_p3_live_stats.dispatches_p3_uav_2d += uav_2d_disps;
    g_p3_live_stats.dispatches_p3_uav_2d_array += uav_2d_arr_disps;
    g_p3_live_stats.p3_uav_coherency_flushes += coherency_flushes;
    g_p3_live_stats.p3_trailing_flushes += trailing_flushes;
    g_p3_live_stats.p3_private_buf_hits += n_private_bufs;
    pthread_mutex_unlock(&g_p3_live_stats_lock);

    if (out_summary) {
        out_summary->p3_dispatches = desc->n_dispatches;
        out_summary->uav_2d_dispatches = uav_2d_disps;
        out_summary->uav_2d_array_dispatches = uav_2d_arr_disps;
        out_summary->coherency_flushes = coherency_flushes;
        out_summary->trailing_flushes = trailing_flushes;
    }
    return NVMTL_PM4_OK;
}

/* ---- Post-UAV-store L1/L2 coherency emission -------------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_native_p3_emit_uav_coherency(nvmtl_pm4_cmd *cmd)
{
    if (!cmd || !cmd->buf) return NVMTL_PM4_ERR_ARG;
    if (cmd->overflow) return NVMTL_PM4_ERR_OVERFLOW;
    if (cmd->count_dwords + NVMTL_P3_UAV_COHERENCY_DWORDS > cmd->capacity_dwords) {
        return NVMTL_PM4_ERR_OVERFLOW;
    }

    const uint32_t saved = cmd->count_dwords;
    uint32_t *p = cmd->buf + saved;

    /* 1. PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH): drain all in-flight compute waves so every image_store
     *    instruction has issued into TCP/GL1/GL2 before cache invalidation/writeback begins. */
    p[0] = NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH; /* 0xC0004600 */
    p[1] = NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH;      /* 0x00000407 */

    /* 2. PKT3_ACQUIRE_MEM (GCR_CNTL = 0x0000C381): GLI_INV | GLK_INV | GLV_INV | GL1_INV |
     *    GL2_INV | GL2_WB -> write back GL2 dirty lines and invalidate TCP/GL1/GL2 so subsequent
     *    compute, blit, or host readback passes observe fresh UAV storage texture stores. */
    p[2] = NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7); /* 0xC0065800 */
    p[3] = 0u;                                              /* CP_COHER_CNTL */
    p[4] = 0xFFFFFFFFu;                                     /* CP_COHER_SIZE */
    p[5] = 0x00FFFFFFu;                                     /* CP_COHER_SIZE_HI */
    p[6] = 0u;                                              /* CP_COHER_BASE */
    p[7] = 0u;                                              /* CP_COHER_BASE_HI */
    p[8] = NVMTL_ACQUIRE_POLL_INTERVAL;                     /* POLL_INTERVAL = 10 */
    p[9] = NVMTL_P3_UAV_COHERENCY_GCR_CNTL;                 /* GCR_CNTL = 0x0000C381 */

    cmd->count_dwords = saved + NVMTL_P3_UAV_COHERENCY_DWORDS;
    return NVMTL_PM4_OK;
}

/* ---- P3 Batched Submit with UAV SRD Validation & Post-Write Coherency ------------------------------------------- */

nvmtl_pm4_status nvmtl_native_submit_batch_p3(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                              const nvmtl_native_batch_request *req,
                                              const nvmtl_native_p3_dispatch_meta *p3_meta,
                                              nvmtl_native_p3_reject *out_reject,
                                              nvmtl_native_p3_batch_result *out)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (out) memset(out, 0, sizeof *out);

    if (!t || !req || !req->ib || req->ib_capacity_dwords == 0) return NVMTL_PM4_ERR_ARG;
    if (!req->dispatches || req->n_dispatches == 0 || req->n_dispatches > NVMTL_PM4_BATCH_MAX_DISPATCHES)
        return NVMTL_PM4_ERR_ARG;
    if (!t->submit_ib || !t->wait_seq) return NVMTL_PM4_ERR_ARG;
    if (!req->ib_gpu_va || (req->ib_gpu_va & 3u)) return NVMTL_PM4_ERR_ARG;

    uint32_t uav_srds_built = 0u;
    uint32_t uav_dispatches = 0u;
    uint32_t uav_coherency_flushes = 0u;
    uint32_t indirect_dispatches = 0u;
    uint32_t p2_lds_dispatches = 0u;
    uint32_t p2_atomic_dispatches = 0u;
    uint32_t p2_barriers_emitted = 0u;

    uint32_t captured_srds[NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH][8];
    uint32_t captured_srd_count = 0u;

    /* Pass 1: strictly fail-closed pre-validation of every dispatch (Wave32, P2 LDS/atomics, P3 UAV SRDs). */
    int prior_atomic_shared = 0;
    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        nvmtl_pm4_stage1c_dispatch probe = req->dispatches[i].d;
        if (probe.wave_size != 32u) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
            return probe.nn_shader ? NVMTL_PM4_ERR_WAVE64_NN : NVMTL_PM4_ERR_WAVE_SIZE;
        }
        if (p3_meta) {
            const nvmtl_native_p3_dispatch_meta *pm = &p3_meta[i];
            const nvmtl_native_p2_dispatch_meta *m = &pm->p2;

            if (m->has_dynamic_lds || m->lds.bound_mask != 0u || m->lds.invalid) {
                nvmtl_native_p2_lds_state lds_copy = m->lds;
                const nvmtl_native_p2_reject lr = nvmtl_native_p2_lds_pack(&lds_copy, m->static_lds_bytes);
                if (lr != NVMTL_NATIVE_P2_REJECT_NONE) {
                    if (out_reject) {
                        *out_reject = (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW)
                            ? NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW
                            : NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
                    }
                    return (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW) ? NVMTL_PM4_ERR_LDS : NVMTL_PM4_ERR_STATE;
                }
                if (nvmtl_native_p2_rsrc2_set_lds(probe.rsrc2, lds_copy.total_lds_bytes, &probe.rsrc2) != 0) {
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
                    return NVMTL_PM4_ERR_LDS;
                }
                p2_lds_dispatches++;
            }
            if (m->atomic_op != NVMTL_NATIVE_ATOMIC_NONE) {
                const int explicit_bar = (i > 0u) && ((req->barriers && req->barriers[i]) ||
                                                      req->dispatches[i].need_barrier);
                const nvmtl_native_p2_reject ar = nvmtl_native_p2_check_atomic(
                    m->atomic_op, prior_atomic_shared && m->atomic_shared_buffer,
                    explicit_bar || (i > 0u && m->atomic_shared_buffer));
                if (ar != NVMTL_NATIVE_P2_REJECT_NONE) {
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
                    return NVMTL_PM4_ERR_STATE;
                }
                p2_atomic_dispatches++;
                if (m->atomic_shared_buffer) prior_atomic_shared = 1;
            }
            if (pm->n_uavs > NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH) {
                if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS;
                return NVMTL_PM4_ERR_ARG;
            }
            if (pm->has_uav_store && pm->n_uavs == 0u) {
                if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY;
                return NVMTL_PM4_ERR_STATE;
            }
            for (uint32_t u = 0; u < pm->n_uavs; u++) {
                uint32_t srd[8];
                nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;
                const nvmtl_pm4_status st = nvmtl_pm4_write_gfx11_uav_tex_srd(&pm->uavs[u], srd, &ust);
                if (st != NVMTL_PM4_OK) {
                    if (out_reject) *out_reject = nvmtl_native_p3_reject_from_uav(ust);
                    return NVMTL_PM4_ERR_STATE;
                }
                uav_srds_built++;
                if (captured_srd_count < NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH) {
                    memcpy(captured_srds[captured_srd_count], srd, sizeof srd);
                    captured_srd_count++;
                }
            }
            if (pm->has_uav_store || pm->n_uavs > 0u) uav_dispatches++;
        }

        const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&probe);
        if (st != NVMTL_PM4_OK) {
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
            return NVMTL_PM4_ERR_STATE;
        }
        if (probe.indirect) indirect_dispatches++;
    }

    /* Pass 2: encode single IB with P2 barriers and mandatory post-UAV-store L1/L2 coherency flushes. */
    nvmtl_pm4_batch b;
    nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&b, req->ib, req->ib_capacity_dwords);
    if (st != NVMTL_PM4_OK) return st;

    prior_atomic_shared = 0;
    int prior_uav_store = 0;
    int need_trailing_uav_flush = 0;
    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        int barrier = req->barriers ? req->barriers[i] : req->dispatches[i].need_barrier;
        nvmtl_pm4_bda_dispatch d = req->dispatches[i];
        if (req->same_pipeline) d.same_pipeline = req->same_pipeline[i];

        if (i > 0u && prior_uav_store) {
            barrier = 1;
            uav_coherency_flushes++;
            prior_uav_store = 0;
        }
        if (p3_meta) {
            const nvmtl_native_p3_dispatch_meta *pm = &p3_meta[i];
            const nvmtl_native_p2_dispatch_meta *m = &pm->p2;
            if (m->has_dynamic_lds || m->lds.bound_mask != 0u) {
                nvmtl_native_p2_lds_state lds_copy = m->lds;
                if (nvmtl_native_p2_lds_pack(&lds_copy, m->static_lds_bytes) != NVMTL_NATIVE_P2_REJECT_NONE ||
                    nvmtl_native_p2_rsrc2_set_lds(d.d.rsrc2, lds_copy.total_lds_bytes, &d.d.rsrc2) != 0) {
                    nvmtl_pm4_batch_abort(&b);
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
                    return NVMTL_PM4_ERR_LDS;
                }
            }
            if (i > 0u && prior_atomic_shared && m->atomic_shared_buffer) {
                barrier = 1;
            }
            if (m->atomic_op != NVMTL_NATIVE_ATOMIC_NONE && m->atomic_shared_buffer) {
                prior_atomic_shared = 1;
            }
            if (pm->has_uav_store || pm->n_uavs > 0u) {
                prior_uav_store = 1;
                if (i == req->n_dispatches - 1u && pm->require_trailing_flush) {
                    need_trailing_uav_flush = 1;
                }
            }
        }
        if (i > 0u && barrier) p2_barriers_emitted++;
        st = nvmtl_pm4_batch_append_dispatch_bda(&b, &d, barrier);
        if (st != NVMTL_PM4_OK) {
            nvmtl_pm4_batch_abort(&b);
            return st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE;
        }
    }

    if (need_trailing_uav_flush) {
        st = nvmtl_native_p3_emit_uav_coherency(&b.cmd);
        if (st != NVMTL_PM4_OK) {
            nvmtl_pm4_batch_abort(&b);
            return st;
        }
        uav_coherency_flushes++;
    }

    size_t ib_dwords = 0;
    st = nvmtl_pm4_batch_end(&b, &ib_dwords);
    if (st != NVMTL_PM4_OK) return st;

    uint64_t seqno = 0;
    if (!t->submit_ib(t->ctx, ctx_id, req->ib_gpu_va, (uint32_t)ib_dwords, req->ip, &seqno)) {
        return NVMTL_PM4_ERR_TRANSPORT;
    }

    int retired = 0;
    if (!t->wait_seq(t->ctx, seqno, req->timeout_ns, &retired) || !retired) {
        return NVMTL_PM4_ERR_TRANSPORT;
    }

    if (out) {
        out->base.ib_dwords = ib_dwords;
        out->base.seqno = seqno;
        out->base.retired = retired;
        out->base.indirect_dispatches = indirect_dispatches;
        out->base.p2_lds_dispatches = p2_lds_dispatches;
        out->base.p2_atomic_dispatches = p2_atomic_dispatches;
        out->base.p2_barriers_emitted = p2_barriers_emitted;
        out->p3_uav_dispatches = uav_dispatches;
        out->p3_uav_srds_built = uav_srds_built;
        out->p3_uav_coherency_flushes = uav_coherency_flushes;
        out->uav_srd_count = captured_srd_count;
        for (uint32_t k = 0; k < captured_srd_count; k++) {
            memcpy(out->uav_srds[k], captured_srds[k], sizeof captured_srds[k]);
        }
    }
    return NVMTL_PM4_OK;
}

/* ---- P3 AIR -> NIR + P2/P3 End-to-End ABI Bridge ---------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_native_p3_air_prepare(const nvmtl_native_p3_air_bridge_req *req,
                                             nvmtl_native_p3_air_bridge_out *out,
                                             nvmtl_native_p3_reject *out_reject,
                                             char *err, size_t err_len)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_NONE;
    if (err && err_len) err[0] = '\0';
    if (!req || !out || !req->compiled || !req->bindings) {
        p3_set_err(err, err_len, "null AIR->NIR P3 bridge argument");
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
        return NVMTL_PM4_ERR_ARG;
    }

    const nvmtl_air_nir_compiled *c = req->compiled;
    const nvmtl_air_nir_bindings *b = req->bindings;

    if (c->wave_size != 32u) {
        p3_set_err(err, err_len, "AIR compiled shader violates Wave32 compute interlock");
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
        return b->nn_shader ? NVMTL_PM4_ERR_WAVE64_NN : NVMTL_PM4_ERR_WAVE_SIZE;
    }

    /* Validate P2 atomics contract first. */
    if (req->atomic_op != NVMTL_NATIVE_ATOMIC_NONE) {
        const nvmtl_native_p2_reject ar = nvmtl_native_p2_check_atomic(
            req->atomic_op,
            req->has_prior_atomic_hazard && req->atomic_shared_buffer,
            req->has_coherency_barrier);
        if (ar != NVMTL_NATIVE_P2_REJECT_NONE) {
            p3_set_err(err, err_len, nvmtl_native_p2_reject_name(ar));
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* Prepare base Stage 1C dispatch from compiled AIR metadata + bindings (checks ISA, user SGPRs, scratch). */
    nvmtl_native_p3_air_bridge_out staged;
    memset(&staged, 0, sizeof staged);

    nvmtl_pm4_status st = nvmtl_air_nir_prepare_dispatch(c, b, &staged.dispatch, err, err_len);
    if (st != NVMTL_PM4_OK) {
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
        return st;
    }

    /* Pack P2 dynamic threadgroup LDS on top of compiled static `c->lds_bytes` and patch RSRC2.LDS_SIZE. */
    if (req->has_dynamic_lds || req->dynamic_lds.bound_mask != 0u || req->dynamic_lds.invalid) {
        nvmtl_native_p2_lds_state lds_copy = req->dynamic_lds;
        const nvmtl_native_p2_reject lr = nvmtl_native_p2_lds_pack(&lds_copy, c->lds_bytes);
        if (lr != NVMTL_NATIVE_P2_REJECT_NONE) {
            p3_set_err(err, err_len, nvmtl_native_p2_reject_name(lr));
            if (out_reject) {
                *out_reject = (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW)
                    ? NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW
                    : NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
            }
            return (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW) ? NVMTL_PM4_ERR_LDS : NVMTL_PM4_ERR_STATE;
        }
        if (nvmtl_native_p2_rsrc2_set_lds(staged.dispatch.rsrc2, lds_copy.total_lds_bytes,
                                          &staged.dispatch.rsrc2) != 0) {
            p3_set_err(err, err_len, "LDS size exceeds GFX11 64 KiB limit");
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
            return NVMTL_PM4_ERR_LDS;
        }
        staged.total_lds_bytes = lds_copy.total_lds_bytes;
        staged.lds_blocks_gfx11 = lds_copy.lds_blocks_gfx11;
    } else {
        uint32_t blocks = 0u;
        if (nvmtl_native_p2_lds_blocks_gfx11(c->lds_bytes, &blocks) != 0) {
            p3_set_err(err, err_len, "static LDS size exceeds GFX11 64 KiB limit");
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
            return NVMTL_PM4_ERR_LDS;
        }
        staged.total_lds_bytes = c->lds_bytes;
        staged.lds_blocks_gfx11 = blocks;
    }

    /* Validate & materialize Set-0 T#/S# table when AIR metadata declares textures/samplers. */
    if (c->has_textures) {
        if (c->n_tex_slots == 0u || c->n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
            c->desc_table_bytes == 0u || c->desc_table_bytes > NVMTL_SET0_MIXED_MAX_BYTES ||
            req->n_tex_bindings != c->n_tex_slots) {
            p3_set_err(err, err_len, "AIR texture/sampler binding count disagrees with compiled metadata");
            if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
            return NVMTL_PM4_ERR_STATE;
        }

        staged.desc_table_bytes = c->desc_table_bytes;
        for (uint32_t k = 0; k < c->n_tex_slots; k++) {
            const nvmtl_air_nir_tex_slot *ts = &c->tex_slots[k];
            if ((ts->table_byte_off & 31u) != 0u || ts->table_byte_off + 32u > c->desc_table_bytes) {
                p3_set_err(err, err_len, "AIR texture descriptor offset misaligned or OOB");
                if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
                return NVMTL_PM4_ERR_STATE;
            }
            if (req->tex_bindings[k].kind != ts->kind) {
                p3_set_err(err, err_len, "AIR texture slot kind disagrees with runtime binding");
                if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
                return NVMTL_PM4_ERR_STATE;
            }

            if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) {
                if (ts->access_write != 0u || req->tex_bindings[k].writable != 0) {
                    p3_set_err(err, err_len, "sampler slot cannot be writable");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
                    return NVMTL_PM4_ERR_STATE;
                }
                uint32_t sdw[4];
                if (nvmtl_pm4_write_gfx11_sampler(&req->tex_bindings[k].sampler, sdw) != NVMTL_PM4_OK) {
                    p3_set_err(err, err_len, "sampler descriptor rejected fail-closed");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
                    return NVMTL_PM4_ERR_STATE;
                }
                memcpy(staged.desc_table + ts->table_byte_off, sdw, sizeof sdw);
                staged.sampler_slots++;
            } else if (ts->access_write) {
                /* Writable UAV storage texture: strictly validate via P3 UAV builder. */
                if (!req->tex_bindings[k].writable) {
                    p3_set_err(err, err_len, "AIR write texture slot bound to read-only texture");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY;
                    return NVMTL_PM4_ERR_STATE;
                }
                const nvmtl_gfx11_tex_type want_type =
                    (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY)
                        ? NVMTL_GFX11_TEX_TYPE_2D_ARRAY
                        : NVMTL_GFX11_TEX_TYPE_2D;
                if (req->tex_bindings[k].uav.tex_type != want_type) {
                    p3_set_err(err, err_len, "AIR UAV texture dimension disagrees with runtime binding");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_TYPE;
                    return NVMTL_PM4_ERR_STATE;
                }
                uint32_t tdw[8];
                nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;
                if (nvmtl_pm4_write_gfx11_uav_tex_srd(&req->tex_bindings[k].uav, tdw, &ust) != NVMTL_PM4_OK) {
                    p3_set_err(err, err_len, nvmtl_gfx11_uav_status_name(ust));
                    if (out_reject) *out_reject = nvmtl_native_p3_reject_from_uav(ust);
                    return NVMTL_PM4_ERR_STATE;
                }
                memcpy(staged.desc_table + ts->table_byte_off, tdw, sizeof tdw);
                staged.uav_write_slots++;
                staged.needs_post_uav_coherency = 1;
            } else if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D) {
                uint32_t tdw[8];
                if (nvmtl_pm4_write_gfx11_tex2d_linear(&req->tex_bindings[k].srv_2d, tdw) != NVMTL_PM4_OK) {
                    p3_set_err(err, err_len, "2D SRV texture descriptor rejected fail-closed");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_ALIGNMENT;
                    return NVMTL_PM4_ERR_STATE;
                }
                memcpy(staged.desc_table + ts->table_byte_off, tdw, sizeof tdw);
                staged.srv_read_slots++;
            } else if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY) {
                uint32_t tdw[8];
                if (nvmtl_pm4_write_gfx11_tex2d_array_linear(&req->tex_bindings[k].srv_2d_array, tdw) != NVMTL_PM4_OK) {
                    p3_set_err(err, err_len, "2D-array SRV texture descriptor rejected fail-closed");
                    if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_ALIGNMENT;
                    return NVMTL_PM4_ERR_STATE;
                }
                memcpy(staged.desc_table + ts->table_byte_off, tdw, sizeof tdw);
                staged.srv_read_slots++;
            } else {
                p3_set_err(err, err_len, "unknown AIR texture kind");
                if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_UAV_TYPE;
                return NVMTL_PM4_ERR_STATE;
            }
        }
    }

    st = nvmtl_pm4_stage1c_validate(&staged.dispatch);
    if (st != NVMTL_PM4_OK) {
        p3_set_err(err, err_len, nvmtl_pm4_status_name(st));
        if (out_reject) *out_reject = NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH;
        return st;
    }

    *out = staged;
    return NVMTL_PM4_OK;
}

/* ---- ML/LLM Operator Pattern Auditor & Verifier ----------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_native_p3_audit_ib(const uint32_t *ib, size_t n_dwords,
                                          nvmtl_native_p3_ib_audit *out)
{
    if (!ib || !n_dwords || !out) return NVMTL_PM4_ERR_ARG;
    memset(out, 0, sizeof *out);

    size_t bad_at = 0;
    const nvmtl_pm4_status vst = nvmtl_pm4_validate_ib(ib, n_dwords, &bad_at);
    if (vst != NVMTL_PM4_OK) return vst;

    out->wave32_all_dispatches = 1;
    int have_rsrc1 = 0, have_rsrc2 = 0;
    int saw_flush_since_last_dispatch = 0;
    int saw_acq_after_flush_since_last_dispatch = 0;

    size_t i = 0;
    while (i < n_dwords) {
        const uint32_t hdr = ib[i];
        if (hdr == NVMTL_PM4_VERIFIED_CLEAR_NOP) {
            i++;
            continue;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;

        if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
            const uint32_t init = ib[i + 4u];
            if ((init & NVMTL_INIT_CS_W32_EN) == 0u) out->wave32_all_dispatches = 0;
            out->dispatch_direct_count++;
            saw_flush_since_last_dispatch = 0;
            saw_acq_after_flush_since_last_dispatch = 0;
        } else if (op == NVMTL_PKT3_OP_DISPATCH_INDIRECT) {
            const uint32_t init = ib[i + 3u];
            if ((init & NVMTL_INIT_CS_W32_EN) == 0u) out->wave32_all_dispatches = 0;
            out->dispatch_indirect_count++;
            saw_flush_since_last_dispatch = 0;
            saw_acq_after_flush_since_last_dispatch = 0;
        } else if (op == NVMTL_PKT3_OP_SET_BASE) {
            out->set_base_count++;
        } else if (op == NVMTL_PKT3_OP_EVENT_WRITE) {
            if (count >= 1u && ib[i + 1u] == NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                out->cs_partial_flush_count++;
                saw_flush_since_last_dispatch = 1;
            }
        } else if (op == NVMTL_PKT3_OP_ACQUIRE_MEM) {
            if (count == 7u && ib[i + 7u] == NVMTL_ACQUIRE_GCR_CNTL) {
                out->acquire_mem_c381_count++;
                if (saw_flush_since_last_dispatch) {
                    saw_acq_after_flush_since_last_dispatch = 1;
                }
            }
        } else if (op == NVMTL_PKT3_OP_SET_SH_REG && count >= 2u) {
            const uint32_t reg_off = ib[i + 1u] & 0xFFFFu;
            const uint32_t n_regs = count - 1u;
            for (uint32_t r = 0; r < n_regs; r++) {
                const uint32_t reg = reg_off + r;
                const uint32_t val = ib[i + 2u + r];
                if (reg == NVMTL_SH_COMPUTE_PGM_RSRC1 && !have_rsrc1) {
                    out->rsrc1_first = val;
                    have_rsrc1 = 1;
                } else if (reg == NVMTL_SH_COMPUTE_PGM_RSRC2) {
                    if (!have_rsrc2) {
                        out->rsrc2_first = val;
                        have_rsrc2 = 1;
                    }
                    const uint32_t lds_blocks = (val & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT;
                    if (lds_blocks > out->lds_blocks_max) out->lds_blocks_max = lds_blocks;
                    if ((val & (NVMTL_RSRC2_TGID_X_EN | NVMTL_RSRC2_TGID_Y_EN)) ==
                        (NVMTL_RSRC2_TGID_X_EN | NVMTL_RSRC2_TGID_Y_EN)) {
                        out->has_tgid_xy = 1;
                    }
                    const uint32_t tidig = (val & NVMTL_RSRC2_TIDIG_COMP_CNT_MASK) >> NVMTL_RSRC2_TIDIG_COMP_CNT_SHIFT;
                    if (tidig > out->tidig_comp_cnt) out->tidig_comp_cnt = tidig;
                }
            }
        }

        i += 1u + count;
    }

    out->has_trailing_uav_flush = (saw_flush_since_last_dispatch && saw_acq_after_flush_since_last_dispatch) ? 1 : 0;
    return NVMTL_PM4_OK;
}

nvmtl_native_p3_reject nvmtl_native_p3_verify_pattern(nvmtl_native_p3_pattern_kind kind,
                                                      const nvmtl_native_p3_ib_audit *audit)
{
    if (!audit) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
    if (!audit->wave32_all_dispatches) return NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK;
    if (audit->set_base_count != 0u) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;

    const uint32_t total_dispatches = audit->dispatch_direct_count + audit->dispatch_indirect_count;
    if (total_dispatches == 0u) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;

    switch (kind) {
    case NVMTL_P3_PATTERN_RMSNORM_SOFTMAX:
        /* Chained reduction: >=2 dispatches, dynamic LDS blocks in [1..128], >=1 CS_PARTIAL_FLUSH + ACQUIRE_MEM. */
        if (total_dispatches < 2u) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        if (audit->lds_blocks_max == 0u || audit->lds_blocks_max > NVMTL_NATIVE_P2_LDS_MAX_BLOCKS)
            return NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW;
        if (audit->cs_partial_flush_count < 1u || audit->acquire_mem_c381_count < 2u)
            return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        return NVMTL_NATIVE_P3_REJECT_NONE;

    case NVMTL_P3_PATTERN_QUANT_MATMUL:
        /* 2D tiled GEMV / quantized matmul: >=1 direct dispatch, Wave32, TGID_X_EN|TGID_Y_EN, TIDIG_COMP_CNT >= 1. */
        if (audit->dispatch_direct_count < 1u) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        if (!audit->has_tgid_xy || audit->tidig_comp_cnt < 1u)
            return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        return NVMTL_NATIVE_P3_REJECT_NONE;

    case NVMTL_P3_PATTERN_MOE_INDIRECT:
        /* Batched token/MoE routing: >=2 consecutive PKT3_DISPATCH_INDIRECT, 0 SET_BASE, >=1 barrier. */
        if (audit->dispatch_indirect_count < 2u) return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        if (audit->cs_partial_flush_count < 1u || audit->acquire_mem_c381_count < 2u)
            return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        return NVMTL_NATIVE_P3_REJECT_NONE;

    case NVMTL_P3_PATTERN_UAV_IMG_FILTER:
        /* 2D/2D-Array image filter UAV: >=1 dispatch + post-UAV-store L1/L2 coherency flush. */
        if (audit->cs_partial_flush_count < 1u || audit->acquire_mem_c381_count < 2u)
            return NVMTL_NATIVE_P3_REJECT_UAV_COHERENCY_MISSING;
        if (total_dispatches == 1u && !audit->has_trailing_uav_flush)
            return NVMTL_NATIVE_P3_REJECT_UAV_COHERENCY_MISSING;
        return NVMTL_NATIVE_P3_REJECT_NONE;
    }

    return NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
}
