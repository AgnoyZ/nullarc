/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_compute_backend.h - Stage 0 dual-backend compute routing (pure logic).
 *
 * Decides, once per process, whether compute work goes to the existing RADV
 * backend or to the native backend. The default is RADV and the default path
 * is unchanged: with NVMTL_COMPUTE_BACKEND unset this header answers "radv"
 * and nothing else in the driver behaves differently.
 *
 * Selection is fail-closed and ordered (see docs/NATIVE-COMPUTE-BACKEND.md
 * section 1.1):
 *
 *   1. WindowServer                       -> radv, always
 *   2. a render/graphics/video process    -> radv, always
 *   3. NVMTL_COMPUTE_BACKEND unset/other  -> radv
 *   4. NVMTL_COMPUTE_BACKEND=radv         -> radv
 *   5. =native + eligible + initialised   -> native
 *   6. =native but any check fails        -> radv + a refusal reason
 *
 * Rules 1 and 2 run before the environment is read, so no environment value
 * can move WindowServer off radv. This mirrors nvmtl_nn_allow_process, which
 * checks the Wave32 interlock after the allow-list rather than instead of it.
 *
 * No Vulkan, no Objective-C, no device: this compiles under ASan/UBSan on the
 * host, which is how tests/test_native_compute_backend.c exercises it.
 */
#ifndef NVMTL_COMPUTE_BACKEND_H
#define NVMTL_COMPUTE_BACKEND_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ---- backends ---------------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_BACKEND_RADV   = 0,   /* the existing Vulkan/RADV path; the default and the fallback */
    NVMTL_BACKEND_NATIVE = 1    /* direct gfx1103 PM4 through PhxBringup (Stage 1) */
} nvmtl_backend;

/* ---- why a dispatch is not eligible for the native backend ------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_OK = 0,                  /* the native backend can encode this dispatch */
    NVMTL_NATIVE_FALLBACK_DISABLED,       /* backend not selected for this process */
    NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS,
    NVMTL_NATIVE_FALLBACK_TEXTURE,        /* textures or samplers bound */
    NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING,
    NVMTL_NATIVE_FALLBACK_INDIRECT,       /* indirect dispatch (invalid descriptor or pre-P1 gate) */
    NVMTL_NATIVE_FALLBACK_LDS_LIMIT,      /* lds_bytes > 65536 */
    NVMTL_NATIVE_FALLBACK_WAVE_SIZE,      /* wave64 on an NN/MPS process */
    NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED,  /* ISA VA not 256-byte aligned */
    NVMTL_NATIVE_FALLBACK_NOT_INITIALISED,
    NVMTL_NATIVE_FALLBACK_VMID_LEAK,      /* Stage 2B: a VMID A address would reach a VMID B submission */
    NVMTL_NATIVE_FALLBACK_REASON_COUNT
} nvmtl_native_fallback;

/* ---- the dispatch description the gate looks at ------------------------------------------------------------------ */

/* What a compute dispatch binds. Stage 1 supports plain buffers only; every other kind of binding is a fallback.
 * A caller fills this from its own pipeline state, so the gate needs no Vulkan types. */
typedef struct {
    uint32_t n_storage_buffers;
    uint32_t n_uniform_buffers;
    uint32_t n_textures;         /* any sampled image at all -> fallback */
    uint32_t n_samplers;         /* any sampler at all -> fallback */
    uint32_t n_other_bindings;   /* storage images, texel buffers, accel structures, ... -> fallback */
    int      indirect;           /* indirect dispatch -> fallback in this Stage 0/1 gate; P1 native indirect is
                                  * recorded through nvmtl_vk_native_rec_record_dispatch_indirect instead */
    uint32_t lds_bytes;
    uint32_t wave_size;          /* 32 or 64 */
    int      nn_shader;          /* the shader is an Apple NN/MPS/Espresso kernel */
    uint64_t isa_gpu_va;         /* 0 when the ISA is not yet placed */
} nvmtl_native_dispatch;

#define NVMTL_NATIVE_LDS_MAX 65536u
#define NVMTL_NATIVE_ISA_ALIGN 256u

/* ---- selection --------------------------------------------------------------------------------------------------- */

/* The process exclusions that can never be overridden. Exact getprogname() matches, like every other per-process
 * rule in this plugin (docs/NVMTL-APP-PROFILES.md). */
static inline int nvmtl_compute_backend_excluded_process(const char *progname)
{
    if (!progname) return 1;   /* no identity: refuse, never guess */
    /* The compositor. A routing mistake here is a black screen, not a wrong number. */
    if (!strcmp(progname, "WindowServer")) return 1;
    /* The graphics/RT/video processes this backend has no path for. */
    if (!strcmp(progname, "loginwindow")) return 1;
    if (!strcmp(progname, "CoreDisplay")) return 1;
    if (!strcmp(progname, "Dock")) return 1;
    if (!strcmp(progname, "WindowManager")) return 1;
    return 0;
}

/* Parse NVMTL_COMPUTE_BACKEND. Only the two exact spellings select a backend; anything else (NULL, empty, "1",
 * "Native", "native ", ...) is NVMTL_BACKEND_RADV. Fail closed. */
static inline nvmtl_backend nvmtl_compute_backend_parse(const char *value)
{
    if (value && !strcmp(value, "native")) return NVMTL_BACKEND_NATIVE;
    return NVMTL_BACKEND_RADV;   /* "radv", unset, or anything unrecognised */
}

/* The full Stage 0 decision. `progname` is getprogname(); `env_value` is NVMTL_COMPUTE_BACKEND; `native_ready`
 * says whether the native backend initialised. Returns the backend and, when non-NULL, writes the refusal reason
 * (NVMTL_NATIVE_OK when native was chosen, or when radv was chosen because it was never requested). */
static inline nvmtl_backend nvmtl_compute_backend_select(const char *progname, const char *env_value,
                                                        int native_ready, nvmtl_native_fallback *why)
{
    if (why) *why = NVMTL_NATIVE_OK;

    /* 1 and 2: the exclusions are evaluated before the environment is read, so no value can override them. */
    if (nvmtl_compute_backend_excluded_process(progname)) {
        if (why && nvmtl_compute_backend_parse(env_value) == NVMTL_BACKEND_NATIVE)
            *why = NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS;
        return NVMTL_BACKEND_RADV;
    }

    /* 3 and 4: the default, and the explicit radv spelling. */
    if (nvmtl_compute_backend_parse(env_value) != NVMTL_BACKEND_NATIVE) {
        if (why && env_value && env_value[0]) *why = NVMTL_NATIVE_FALLBACK_DISABLED;
        return NVMTL_BACKEND_RADV;
    }

    /* 5 and 6: native was asked for. It is used only if it is actually ready. */
    if (!native_ready) {
        if (why) *why = NVMTL_NATIVE_FALLBACK_NOT_INITIALISED;
        return NVMTL_BACKEND_RADV;
    }
    return NVMTL_BACKEND_NATIVE;
}

/* ---- the per-dispatch capability gate ---------------------------------------------------------------------------- */

/* Can the native backend encode this dispatch? Stage 1 is deliberately narrow: plain storage/uniform buffers, no
 * textures, no samplers, no indirect dispatch, LDS within 64 KiB, and wave32 for NN shaders. Every "no" is a
 * fallback to radv with a reason, never a silent corruption and never a crash.
 *
 * `backend` is the Stage 0 selection: when it is not NVMTL_BACKEND_NATIVE the answer is FALLBACK_DISABLED. */
static inline nvmtl_native_fallback nvmtl_native_compute_can_handle(nvmtl_backend backend,
                                                                   const nvmtl_native_dispatch *d)
{
    if (backend != NVMTL_BACKEND_NATIVE) return NVMTL_NATIVE_FALLBACK_DISABLED;
    if (!d) return NVMTL_NATIVE_FALLBACK_DISABLED;

    if (d->n_textures || d->n_samplers) return NVMTL_NATIVE_FALLBACK_TEXTURE;
    if (d->n_other_bindings) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    if (d->indirect) return NVMTL_NATIVE_FALLBACK_INDIRECT;
    if (d->lds_bytes > NVMTL_NATIVE_LDS_MAX) return NVMTL_NATIVE_FALLBACK_LDS_LIMIT;

    /* The Wave32 hard interlock. An NN/MPS/Espresso kernel is wave32-only: wave64 hangs RDNA3 (the 2026-10-21 and
     * 2026-10-22 WindowServer hangs). This is the same rule nvmtl_nn_allow_process enforces at load time; here it
     * is enforced per dispatch, before any PM4 is emitted. */
    if (d->nn_shader && d->wave_size != 32) return NVMTL_NATIVE_FALLBACK_WAVE_SIZE;
    /* Any wave size other than 32 or 64 is not encodable at all. */
    if (d->wave_size != 32 && d->wave_size != 64) return NVMTL_NATIVE_FALLBACK_WAVE_SIZE;

    /* An ISA that is already placed must be 256-byte aligned (the hardware's requirement, checked again by the
     * encoder). ISA VA 0 means "not placed yet": the pipeline-create path supplies it later. */
    if (d->isa_gpu_va && (d->isa_gpu_va & (NVMTL_NATIVE_ISA_ALIGN - 1)))
        return NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED;

    return NVMTL_NATIVE_OK;
}

/* Human-readable reason, for a log line. Never NULL. */
static inline const char *nvmtl_native_fallback_name(nvmtl_native_fallback r)
{
    switch (r) {
    case NVMTL_NATIVE_OK:                        return "ok";
    case NVMTL_NATIVE_FALLBACK_DISABLED:         return "backend not selected";
    case NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS: return "excluded process";
    case NVMTL_NATIVE_FALLBACK_TEXTURE:          return "textures/samplers bound";
    case NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING: return "non-buffer binding";
    case NVMTL_NATIVE_FALLBACK_INDIRECT:         return "indirect dispatch";
    case NVMTL_NATIVE_FALLBACK_LDS_LIMIT:        return "LDS over 64 KiB";
    case NVMTL_NATIVE_FALLBACK_WAVE_SIZE:        return "wave size (NN requires wave32)";
    case NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED:    return "ISA VA not 256-byte aligned";
    case NVMTL_NATIVE_FALLBACK_NOT_INITIALISED:  return "native backend not initialised";
    case NVMTL_NATIVE_FALLBACK_VMID_LEAK:        return "VMID A address would reach the VMID B submission";
    case NVMTL_NATIVE_FALLBACK_REASON_COUNT:     break;
    }
    return "unknown";
}

/* ---- structured diagnostic counters ------------------------------------------------------------------------------ */

/* P1 telemetry: the native compute counters, including `dispatches_native_indirect` (dispatches actually
 * submitted through the native PM4 DISPATCH_INDIRECT path). `nvmtl_compute_backend_stats` is the original Stage 0
 * spelling and the same type, so existing callers are unchanged. */
typedef struct {
    uint64_t selected[NVMTL_NATIVE_FALLBACK_REASON_COUNT]; /* decisions by outcome */
    uint64_t dispatches_native;
    uint64_t dispatches_radv;
    uint64_t fallbacks[NVMTL_NATIVE_FALLBACK_REASON_COUNT];
    uint64_t dispatches_native_indirect;                   /* P1: native PM4 DISPATCH_INDIRECT dispatches */
    uint64_t dispatches_native_textures;                   /* P2: native PM4 dispatches binding 2D textures/samplers */
    uint64_t dispatches_native_p3;                         /* P3: live P3 routed dispatches */
    uint64_t p3_private_buf_hits;                          /* P3: bounded MTLStorageModePrivate buffer hits */
    uint64_t p3_uav_2d_array_hits;                         /* P3: 2D-Array writable UAV texture dispatches */
    uint64_t p3_trailing_flushes;                          /* P3: post-UAV trailing L2/GL2 coherency flushes */
} NVMTLNativeComputeStats;

typedef NVMTLNativeComputeStats nvmtl_compute_backend_stats;

static inline void nvmtl_compute_backend_stats_reset(nvmtl_compute_backend_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

/* Record one dispatch decision. Pure bookkeeping: it never changes the decision. */
static inline void nvmtl_compute_backend_stats_note(nvmtl_compute_backend_stats *s, nvmtl_native_fallback r)
{
    if (!s) return;
    if (r >= NVMTL_NATIVE_FALLBACK_REASON_COUNT) return;
    s->selected[r]++;
    if (r == NVMTL_NATIVE_OK) s->dispatches_native++;
    else { s->dispatches_radv++; s->fallbacks[r]++; }
}

/* P1: count native DISPATCH_INDIRECT dispatches folded into the counters above. */
static inline void nvmtl_native_compute_stats_note_indirect(NVMTLNativeComputeStats *s, uint64_t n)
{
    if (s) s->dispatches_native_indirect += n;
}

/* P2: count native Set-0 texture/sampler dispatches folded into the counters above. */
static inline void nvmtl_native_compute_stats_note_textures(NVMTLNativeComputeStats *s, uint64_t n)
{
    if (s) s->dispatches_native_textures += n;
}

/* P3: count live P3 routed dispatches, Private buffer hits, 2D-Array UAV hits, and trailing flushes. */
static inline void nvmtl_native_compute_stats_note_p3(NVMTLNativeComputeStats *s,
                                                      uint64_t p3_dispatches,
                                                      uint64_t private_buf_hits,
                                                      uint64_t uav_2d_array_hits,
                                                      uint64_t trailing_flushes)
{
    if (!s) return;
    s->dispatches_native_p3 += p3_dispatches;
    s->p3_private_buf_hits += private_buf_hits;
    s->p3_uav_2d_array_hits += uav_2d_array_hits;
    s->p3_trailing_flushes += trailing_flushes;
}

/* P2B: decide whether libnvmtl_translate.dylib should disable bindless-all for this process so compute shaders
 * emit Set-0 descriptors (NVMTL_NATIVE_ABI_SET0_MIXED) instead of Set-2 bindless heap + Binding 640.
 *
 * Rules (evaluated BEFORE libnvmtl_translate.dylib reads NVMTL_NO_BINDLESS_ALL into its process-wide OnceLock):
 *   1. If NVMTL_NO_BINDLESS_ALL is already set in the environment (e.g. "0" to force bindless-all on, or "1" to
 *      disable it manually), respect the explicit user override: return 0 for "0" / empty (bindless-all ON),
 *      1 for any other non-empty value (bindless-all OFF).
 *   2. Otherwise (NVMTL_NO_BINDLESS_ALL unset):
 *      - If NVMTL_COMPUTE_BACKEND=native on a non-excluded process -> disable bindless-all (return 1, Set-0 mode).
 *      - Otherwise (unset, radv, invalid, or excluded process like WindowServer) -> keep bindless-all ON (return 0,
 *        byte-for-byte unchanged RADV default).
 *
 * `auto_applied` (optional) is set to 1 iff NVMTL_NO_BINDLESS_ALL was unset and native compute opt-in triggered
 * non-bindless mode. */
static inline int nvmtl_compute_backend_disable_bindless_all(const char *progname, const char *compute_backend_env,
                                                             const char *no_bindless_all_env, int *auto_applied)
{
    if (auto_applied) *auto_applied = 0;
    if (no_bindless_all_env) {
        /* Mirrors libnvmtl_translate's bindless_all_on() OnceLock check: empty or "0" keeps bindless-all ON;
         * any other value disables bindless-all. */
        if (!no_bindless_all_env[0] || (no_bindless_all_env[0] == '0' && no_bindless_all_env[1] == '\0'))
            return 0;
        return 1;
    }
    if (nvmtl_compute_backend_excluded_process(progname)) return 0;
    if (nvmtl_compute_backend_parse(compute_backend_env) != NVMTL_BACKEND_NATIVE) return 0;
    if (auto_applied) *auto_applied = 1;
    return 1;
}

/* Suffix appended to gXlateTag when bindless-all is disabled (non-bindless Set-0 SPIR-V output).
 * Empty string when bindless-all is active so RADV default spvcache / ag1 keys remain byte-for-byte unchanged. */
#define NVMTL_XLATE_TAG_NO_BINDLESS_SUFFIX "-nb"

static inline const char *nvmtl_compute_backend_xlate_tag_suffix(int bindless_all_disabled)
{
    return bindless_all_disabled ? NVMTL_XLATE_TAG_NO_BINDLESS_SUFFIX : "";
}

#endif /* NVMTL_COMPUTE_BACKEND_H */
