/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_loader.c - Stage 3 Phase 5: strict opt-in dlopen loader for libnullarc_air_nir.dylib.
 *
 * Pure C11 + pthreads + dlfcn. No Vulkan, no Metal, no IOKit, no device. With the strict opt-in inactive
 * (NVMTL_COMPUTE_BACKEND!=native or NVMTL_AIR_COMPILER unset/"spirv") this translation unit never calls dlopen
 * and changes no driver behaviour. See nvmtl_air_nir_loader.h for the contract.
 */
#include "nvmtl_air_nir_loader.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <crt_externs.h>
static const char *nvmtl_air_nir_progname(void)
{
    char *const *p = _NSGetProgname();
    return (p && *p) ? *p : "";
}
#else
static const char *nvmtl_air_nir_progname(void) { return ""; }
#endif

typedef uint32_t (*nullarc_abi_version_fn)(void);
typedef int (*nullarc_compile_fn)(const char *, const nullarc_air_nir_opts *, nullarc_air_nir_result *);
typedef void (*nullarc_result_free_fn)(nullarc_air_nir_result *);

typedef struct {
    pthread_mutex_t lock;
    void *handle;
    char path[1024];
    nullarc_abi_version_fn version;
    nullarc_compile_fn compile;
    nullarc_result_free_fn result_free;
    nvmtl_air_nir_telemetry tel;
} air_nir_loader_state;

static air_nir_loader_state g_loader = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
};

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (!err || !err_len)
        return;
    if (!msg)
        msg = "";
    size_t n = strlen(msg);
    if (n >= err_len)
        n = err_len - 1u;
    memcpy(err, msg, n);
    err[n] = 0;
}

static void set_compile_diag(nvmtl_air_nir_compiled *out, const char *msg)
{
    if (!out)
        return;
    if (!msg)
        msg = "";
    size_t n = strlen(msg);
    if (n >= sizeof(out->diagnostic))
        n = sizeof(out->diagnostic) - 1u;
    memcpy(out->diagnostic, msg, n);
    out->diagnostic[n] = 0;
}

const char *nvmtl_air_nir_status_name(int status)
{
    switch (status) {
    case NVMTL_AIR_NIR_OK:               return "ok";
    case NVMTL_AIR_NIR_ERR_ARG:          return "invalid argument";
    case NVMTL_AIR_NIR_ERR_NOT_SELECTED: return "AIR compiler not selected (default SPIR-V/RADV path)";
    case NVMTL_AIR_NIR_ERR_DLOPEN:       return "dylib missing or dlopen refused";
    case NVMTL_AIR_NIR_ERR_ABI:          return "dylib ABI missing or version mismatch";
    case NVMTL_AIR_NIR_ERR_COMPILE:      return "AIR -> NIR -> ACO compilation refused";
    case NVMTL_AIR_NIR_ERR_UNSUPPORTED:  return "unsupported request (indirect dispatch / texture)";
    case NVMTL_AIR_NIR_ERR_LAYOUT:       return "compiled argument layout disagrees with dispatch bindings";
    case NVMTL_AIR_NIR_ERR_PM4:          return "PM4 encoder refused the dispatch";
    case NVMTL_AIR_NIR_ERR_NOMEM:        return "out of memory";
    default:                             return "unknown";
    }
}

int nvmtl_air_nir_selected(const char *compute_backend_env, const char *air_compiler_env, const char *progname)
{
    if (nvmtl_compute_backend_parse(compute_backend_env) != NVMTL_BACKEND_NATIVE)
        return 0;
    if (!air_compiler_env || strcmp(air_compiler_env, NVMTL_AIR_NIR_COMPILER_NIR) != 0)
        return 0;
    if (nvmtl_compute_backend_excluded_process(progname))
        return 0;
    return 1;
}

int nvmtl_air_nir_enabled(void)
{
    return nvmtl_air_nir_selected(getenv("NVMTL_COMPUTE_BACKEND"), getenv(NVMTL_AIR_NIR_ENV_COMPILER),
                                  nvmtl_air_nir_progname());
}

const char *nvmtl_air_nir_dylib_path(void)
{
    const char *p = getenv(NVMTL_AIR_NIR_ENV_DYLIB);
    return (p && p[0]) ? p : NVMTL_AIR_NIR_DEFAULT_DYLIB;
}

void nvmtl_air_nir_telemetry_reset(void)
{
    pthread_mutex_lock(&g_loader.lock);
    memset(&g_loader.tel, 0, sizeof g_loader.tel);
    pthread_mutex_unlock(&g_loader.lock);
}

void nvmtl_air_nir_telemetry_get(nvmtl_air_nir_telemetry *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&g_loader.lock);
    *out = g_loader.tel;
    pthread_mutex_unlock(&g_loader.lock);
}

static void loader_unload_locked(void)
{
    if (g_loader.handle)
        dlclose(g_loader.handle);
    g_loader.handle = NULL;
    g_loader.path[0] = 0;
    g_loader.version = NULL;
    g_loader.compile = NULL;
    g_loader.result_free = NULL;
}

void nvmtl_air_nir_loader_reset(void)
{
    pthread_mutex_lock(&g_loader.lock);
    loader_unload_locked();
    pthread_mutex_unlock(&g_loader.lock);
}

/* Resolve a dlsym() result into a function pointer without a cast (function-pointer and data-pointer sizes are
 * asserted equal below, which holds for Mach-O on all supported architectures). */
static int loader_load_symbol(void *handle, const char *sym, void *fn_out, size_t fn_size)
{
    void *p = dlsym(handle, sym);
    if (!p)
        return 0;
    if (fn_size > sizeof p)
        return 0;
    memcpy(fn_out, &p, fn_size);
    return 1;
}

_Static_assert(sizeof(nullarc_abi_version_fn) == sizeof(void *), "function and data pointer sizes differ");
_Static_assert(sizeof(nullarc_compile_fn) == sizeof(void *), "function and data pointer sizes differ");
_Static_assert(sizeof(nullarc_result_free_fn) == sizeof(void *), "function and data pointer sizes differ");

/* Open and verify the dylib. Caller holds g_loader.lock. Returns NVMTL_AIR_NIR_OK on a usable handle. On failure
 * the telemetry counters are already updated and err holds the reason. */
static int loader_ensure_locked(const char *path, char *err, size_t err_len)
{
    if (g_loader.handle && strcmp(g_loader.path, path) == 0)
        return NVMTL_AIR_NIR_OK;

    /* A different path requested: unload the previous handle first. */
    if (g_loader.handle)
        loader_unload_locked();

    dlerror();
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    const char *de = dlerror();
    if (!h) {
        g_loader.tel.dlopen_failures++;
        g_loader.tel.fallbacks++;
        char buf[512];
        snprintf(buf, sizeof buf, "dlopen failed for %s: %s", path, de ? de : "unknown error");
        set_err(err, err_len, buf);
        return NVMTL_AIR_NIR_ERR_DLOPEN;
    }

    nullarc_abi_version_fn version = NULL;
    nullarc_compile_fn compile = NULL;
    nullarc_result_free_fn result_free = NULL;
    if (!loader_load_symbol(h, "nullarc_air_nir_abi_version", &version, sizeof version) ||
        !loader_load_symbol(h, "nullarc_air_nir_compile", &compile, sizeof compile) ||
        !loader_load_symbol(h, "nullarc_air_nir_result_free", &result_free, sizeof result_free)) {
        g_loader.tel.abi_mismatches++;
        g_loader.tel.fallbacks++;
        set_err(err, err_len, "dylib is missing one or more of the required ABI symbols");
        dlclose(h);
        return NVMTL_AIR_NIR_ERR_ABI;
    }

    const uint32_t ver = version();
    if (ver != NULLARC_AIR_NIR_ABI_VERSION) {
        g_loader.tel.abi_mismatches++;
        g_loader.tel.fallbacks++;
        char buf[256];
        snprintf(buf, sizeof buf, "dylib ABI version %u does not match the expected %u", ver,
                 (unsigned)NULLARC_AIR_NIR_ABI_VERSION);
        set_err(err, err_len, buf);
        dlclose(h);
        return NVMTL_AIR_NIR_ERR_ABI;
    }

    g_loader.handle = h;
    snprintf(g_loader.path, sizeof g_loader.path, "%s", path);
    g_loader.version = version;
    g_loader.compile = compile;
    g_loader.result_free = result_free;
    g_loader.tel.dlopen_ok++;
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_compile(const char *ll, const nvmtl_air_nir_opts *opts, nvmtl_air_nir_compiled *out,
                          char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (!out)
        return NVMTL_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    if (ll && opts)
        memcpy(out->tg, opts->tg, sizeof out->tg);

    /* DEFAULT PATH: no opt-in, no dlopen, no telemetry, zero behaviour change. This check must precede every
     * side effect in this function. */
    if (!nvmtl_air_nir_enabled()) {
        set_err(err, err_len, "AIR compiler not selected (default SPIR-V/RADV path)");
        set_compile_diag(out, "AIR compiler not selected (default SPIR-V/RADV path)");
        return NVMTL_AIR_NIR_ERR_NOT_SELECTED;
    }

    if (!ll || !opts) {
        set_err(err, err_len, "nvmtl_air_nir_compile: null argument");
        set_compile_diag(out, "nvmtl_air_nir_compile: null argument");
        return NVMTL_AIR_NIR_ERR_ARG;
    }

    pthread_mutex_lock(&g_loader.lock);
    g_loader.tel.attempts++;

    if (opts->stage != 1u || opts->wave_size != 32u || !opts->tg[0] || !opts->tg[1] || !opts->tg[2]) {
        g_loader.tel.compile_failures++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR compiler request is not compute Wave32 with a non-zero workgroup size");
        set_compile_diag(out, "AIR compiler request is not compute Wave32 with a non-zero workgroup size");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    if (opts->flags != 0u) {
        /* Texture/sampler and indirect dispatch are never AIR-encodable here: fail closed and fall back. The
         * unsupported flag is checked before any dylib load so the default/non-compilable shapes cost no work. */
        g_loader.tel.compile_failures++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR compiler refuses texture/sampler or indirect dispatch (fail closed)");
        set_compile_diag(out, "AIR compiler refuses texture/sampler or indirect dispatch (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }

    const char *path = nvmtl_air_nir_dylib_path();
    int st = loader_ensure_locked(path, err, err_len);
    if (st != NVMTL_AIR_NIR_OK) {
        set_compile_diag(out, (err && err_len && err[0]) ? err : "dylib load/ABI verification failed");
        pthread_mutex_unlock(&g_loader.lock);
        return st;
    }

    nullarc_air_nir_opts dopts;
    memset(&dopts, 0, sizeof dopts);
    dopts.struct_size = (uint32_t)sizeof dopts;
    dopts.stage = 1u;
    dopts.wave_size = 32u;
    dopts.tg[0] = opts->tg[0];
    dopts.tg[1] = opts->tg[1];
    dopts.tg[2] = opts->tg[2];
    dopts.flags = 0u;

    nullarc_air_nir_result res;
    memset(&res, 0, sizeof res);
    const int rc = g_loader.compile(ll, &dopts, &res);
    if (rc != NULLARC_AIR_NIR_OK) {
        g_loader.tel.compile_failures++;
        g_loader.tel.fallbacks++;
        if (err && err_len) {
            if (res.diagnostic[0]) set_err(err, err_len, res.diagnostic);
            else set_err(err, err_len, "AIR -> NIR -> ACO compilation refused");
        }
        set_compile_diag(out, res.diagnostic[0] ? res.diagnostic : "AIR -> NIR -> ACO compilation refused");
        g_loader.result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return rc == NULLARC_AIR_NIR_ERR_UNSUPPORTED ? NVMTL_AIR_NIR_ERR_UNSUPPORTED : NVMTL_AIR_NIR_ERR_COMPILE;
    }

    /* Re-verify every field the PM4 layer depends on; a malformed/truncated result falls back, never executes. */
    const uint32_t *words = (const uint32_t *)(const void *)res.isa;
    int bad = 0;
    if (res.struct_size != (uint32_t)sizeof res || res.abi_version != NULLARC_AIR_NIR_ABI_VERSION)
        bad = 1;
    else if (!res.isa || res.isa_bytes == 0 || (res.isa_bytes % 4u) != 0 || res.wave_size != 32u)
        bad = 1;
    else if ((res.isa_bytes / 4u) > 0 && words[res.isa_bytes / 4u - 1u] != NVMTL_GFX11_S_ENDPGM)
        bad = 1;
    else if (res.n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || res.n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
             res.n_scalars > NULLARC_AIR_NIR_MAX_SCALARS)
        bad = 1;
    else if (res.arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && res.arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        bad = 1;
    else if (res.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE &&
             (res.user_sgpr_count != 2u || res.arg_buffer_bytes == 0u ||
              res.arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
              (res.arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u))
        bad = 1;
    else if (res.arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT &&
             (res.user_sgpr_count == 0u || res.user_sgpr_count > NULLARC_AIR_NIR_MAX_USER_DATA))
        bad = 1;
    if (bad) {
        g_loader.tel.compile_failures++;
        g_loader.tel.fallbacks++;
        set_err(err, err_len, "compiler result failed the ABI/PM4 sanity gate (fail closed)");
        set_compile_diag(out, "compiler result failed the ABI/PM4 sanity gate (fail closed)");
        g_loader.result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return NVMTL_AIR_NIR_ERR_COMPILE;
    }

    out->isa = res.isa;
    out->isa_bytes = res.isa_bytes;
    out->instructions = res.instructions;
    out->vgprs = res.vgprs;
    out->sgprs = res.sgprs;
    out->lds_bytes = res.lds_bytes;
    out->rsrc1 = res.rsrc1;
    out->rsrc2 = res.rsrc2;
    out->rsrc3 = res.rsrc3;
    out->wave_size = res.wave_size;
    out->exec_size = res.exec_size;
    out->scratch_bytes_per_wave = res.scratch_bytes_per_wave;
    out->user_sgpr_count = res.user_sgpr_count;
    out->arg_abi = res.arg_abi;
    out->arg_buffer_bytes = res.arg_buffer_bytes;
    out->n_buffers = res.n_buffers;
    out->n_scalars = res.n_scalars;
    out->n_arg_slots = res.n_arg_slots;
    memcpy(out->arg_slots, res.arg_slots, sizeof out->arg_slots);
    memcpy(out->diagnostic, res.diagnostic, sizeof out->diagnostic);

    /* Transfer ISA ownership to `out` before the dylib's free clears the result. */
    res.isa = NULL;
    res.isa_bytes = 0;
    g_loader.result_free(&res);

    g_loader.tel.hits++;
    pthread_mutex_unlock(&g_loader.lock);
    return NVMTL_AIR_NIR_OK;
}

void nvmtl_air_nir_compiled_free(nvmtl_air_nir_compiled *c)
{
    if (!c)
        return;
    free(c->isa);
    memset(c, 0, sizeof *c);
}

/* ---- argument layout + PM4 helpers ----------------------------------------------------------------------------- */

/* Validate the compiled layout metadata itself: kinds, indices, bounds, coverage, uniqueness. */
static int validate_layout(const nvmtl_air_nir_compiled *c, char *err, size_t err_len)
{
    if (!c || !c->isa || c->isa_bytes == 0 || (c->isa_bytes % 4u) != 0) {
        set_err(err, err_len, "compiled shader has no valid ISA");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    if (c->wave_size != 32u) {
        set_err(err, err_len, "compiled shader is not Wave32");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    if (c->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || c->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        c->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS) {
        set_err(err, err_len, "compiled argument counts exceed the ABI limits");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    if (c->n_arg_slots != c->n_buffers + c->n_scalars) {
        set_err(err, err_len, "compiled argument slot count disagrees with buffer/scalar counts");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }

    uint64_t seen_b = 0, seen_s = 0;
    if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        if (c->user_sgpr_count == 0u || c->user_sgpr_count > NULLARC_AIR_NIR_MAX_USER_DATA ||
            c->user_sgpr_count != c->n_buffers * 2u + c->n_scalars) {
            set_err(err, err_len, "direct USER_DATA layout disagrees with user_sgpr_count");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
        uint32_t mask = 0;
        for (uint32_t i = 0; i < c->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *s = &c->arg_slots[i];
            uint32_t want_size;
            if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                want_size = 2u;
                if (s->index >= c->n_buffers || (seen_b & (1ull << s->index))) {
                    set_err(err, err_len, "direct buffer slot index is out of range or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_b |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                want_size = 1u;
                if (s->index >= c->n_scalars || (seen_s & (1ull << s->index))) {
                    set_err(err, err_len, "direct scalar slot index is out of range or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_s |= 1ull << s->index;
            } else {
                set_err(err, err_len, "unknown argument slot kind");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            if (s->size != want_size || s->offset + s->size > c->user_sgpr_count) {
                set_err(err, err_len, "direct argument slot is out of bounds or has the wrong width");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            for (uint32_t w = 0; w < s->size; w++) {
                if (mask & (1u << (s->offset + w))) {
                    set_err(err, err_len, "direct argument slots overlap in USER_DATA");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                mask |= 1u << (s->offset + w);
            }
        }
        const uint32_t full = (1u << c->user_sgpr_count) - 1u;
        const uint64_t all_b = c->n_buffers ? ((1ull << c->n_buffers) - 1ull) : 0ull;
        const uint64_t all_s = c->n_scalars ? ((1ull << c->n_scalars) - 1ull) : 0ull;
        if (mask != full || seen_b != all_b || seen_s != all_s) {
            set_err(err, err_len, "direct USER_DATA layout has holes or missing arguments");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    } else if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        if (c->user_sgpr_count != 2u || c->arg_buffer_bytes == 0u ||
            c->arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
            (c->arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u) {
            set_err(err, err_len, "overflow argument-table layout has an invalid table size or user_sgpr");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
        for (uint32_t i = 0; i < c->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *s = &c->arg_slots[i];
            uint32_t want_size;
            if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                want_size = 8u;
                if (s->index >= c->n_buffers || (seen_b & (1ull << s->index))) {
                    set_err(err, err_len, "argument-table buffer slot index is out of range or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_b |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                want_size = 4u;
                if (s->index >= c->n_scalars || (seen_s & (1ull << s->index))) {
                    set_err(err, err_len, "argument-table scalar slot index is out of range or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_s |= 1ull << s->index;
            } else {
                set_err(err, err_len, "unknown argument-table slot kind");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            if (s->size != want_size || (s->offset & (want_size - 1u)) != 0u ||
                s->offset + s->size > c->arg_buffer_bytes) {
                set_err(err, err_len, "argument-table slot is misaligned or out of bounds");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
        }
        const uint64_t all_b = c->n_buffers ? ((1ull << c->n_buffers) - 1ull) : 0ull;
        const uint64_t all_s = c->n_scalars ? ((1ull << c->n_scalars) - 1ull) : 0ull;
        if (seen_b != all_b || seen_s != all_s) {
            set_err(err, err_len, "argument-table layout is missing arguments");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    } else {
        set_err(err, err_len, "unknown argument ABI kind");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    return NVMTL_AIR_NIR_OK;
}

static int bindings_match(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b, char *err,
                          size_t err_len)
{
    if (!b) {
        set_err(err, err_len, "null dispatch bindings");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    if (b->n_buffers != c->n_buffers || b->n_scalars != c->n_scalars) {
        set_err(err, err_len, "dispatch buffer/scalar counts disagree with the compiled layout");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    if (b->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || b->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS) {
        set_err(err, err_len, "dispatch binding counts exceed the ABI limits");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_build_user_data(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                  uint32_t out_words[NULLARC_AIR_NIR_MAX_USER_DATA], uint32_t *out_n_words,
                                  char *err, size_t err_len)
{
    if (!out_words || !out_n_words) {
        set_err(err, err_len, "null user-data output");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    memset(out_words, 0, NULLARC_AIR_NIR_MAX_USER_DATA * sizeof(uint32_t));
    *out_n_words = 0;
    int st = validate_layout(c, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return st;
    st = bindings_match(c, b, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return st;

    if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        for (uint32_t i = 0; i < c->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *s = &c->arg_slots[i];
            if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                const uint64_t va = b->buffer_va[s->index];
                if (!va) {
                    set_err(err, err_len, "direct buffer binding address is zero");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                out_words[s->offset] = (uint32_t)(va & 0xFFFFFFFFu);
                out_words[s->offset + 1u] = (uint32_t)(va >> 32);
            } else {
                out_words[s->offset] = b->scalar[s->index];
            }
        }
        *out_n_words = c->user_sgpr_count;
        return NVMTL_AIR_NIR_OK;
    }

    /* Overflow argument-table ABI: USER_DATA[0:1] is the 64-bit table GPUVA, user_sgpr = 2. */
    if (!b->arg_table_va || (b->arg_table_va & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u) {
        set_err(err, err_len, "argument-table BO GPUVA is missing or not 8-byte aligned");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    out_words[0] = (uint32_t)(b->arg_table_va & 0xFFFFFFFFu);
    out_words[1] = (uint32_t)(b->arg_table_va >> 32);
    *out_n_words = 2u;
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_fill_arg_table(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                 void *table, size_t table_capacity_bytes, char *err, size_t err_len)
{
    if (!table) {
        set_err(err, err_len, "null argument-table destination");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    int st = validate_layout(c, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return st;
    if (c->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        set_err(err, err_len, "direct-layout shader has no argument table");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    st = bindings_match(c, b, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return st;
    if (table_capacity_bytes < c->arg_buffer_bytes) {
        set_err(err, err_len, "argument-table destination is smaller than arg_buffer_bytes");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }

    uint8_t tmp[NULLARC_AIR_NIR_ARG_BUFFER_MAX];
    memset(tmp, 0, c->arg_buffer_bytes);
    for (uint32_t i = 0; i < c->n_arg_slots; i++) {
        const nullarc_air_nir_arg_slot *s = &c->arg_slots[i];
        if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
            const uint64_t va = b->buffer_va[s->index];
            if (!va) {
                set_err(err, err_len, "argument-table buffer binding address is zero");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            memcpy(tmp + s->offset, &va, sizeof va);
        } else {
            memcpy(tmp + s->offset, &b->scalar[s->index], sizeof(uint32_t));
        }
    }
    memcpy(table, tmp, c->arg_buffer_bytes);
    return NVMTL_AIR_NIR_OK;
}

nvmtl_pm4_status nvmtl_air_nir_prepare_dispatch(const nvmtl_air_nir_compiled *c, const nvmtl_air_nir_bindings *b,
                                                nvmtl_pm4_stage1c_dispatch *out, char *err, size_t err_len)
{
    if (!out) {
        set_err(err, err_len, "null dispatch output");
        return NVMTL_PM4_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    int st = validate_layout(c, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return NVMTL_PM4_ERR_STATE;
    if (!b) {
        set_err(err, err_len, "null dispatch bindings");
        return NVMTL_PM4_ERR_ARG;
    }
    if (((uintptr_t)(const void *)c->isa & 3u) != 0u) {
        set_err(err, err_len, "compiled ISA is not 4-byte aligned");
        return NVMTL_PM4_ERR_STATE;
    }

    /* The dispatch tg must be the tg the shader was compiled for; zero bindings tg inherits the compiled tg. */
    uint32_t tg[3] = { c->tg[0], c->tg[1], c->tg[2] };
    if (!tg[0] || !tg[1] || !tg[2]) {
        set_err(err, err_len, "compiled workgroup size is not recorded");
        return NVMTL_PM4_ERR_TG_SIZE;
    }
    if (b->tg[0] || b->tg[1] || b->tg[2]) {
        if (b->tg[0] != tg[0] || b->tg[1] != tg[1] || b->tg[2] != tg[2]) {
            set_err(err, err_len, "dispatch workgroup size disagrees with the compiled workgroup size");
            return NVMTL_PM4_ERR_TG_SIZE;
        }
    }

    uint32_t user_data[NULLARC_AIR_NIR_MAX_USER_DATA];
    uint32_t n_user = 0;
    st = nvmtl_air_nir_build_user_data(c, b, user_data, &n_user, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return NVMTL_PM4_ERR_STATE;

    out->isa = (const uint32_t *)(const void *)c->isa;
    out->isa_dwords = (uint32_t)(c->isa_bytes / 4u);
    out->isa_gpu_va = b->isa_gpu_va;
    out->rsrc1 = c->rsrc1;
    out->rsrc2 = c->rsrc2;
    out->rsrc3 = c->rsrc3;
    out->resource_limits = b->resource_limits;
    out->wave_size = c->wave_size;
    out->tg_size[0] = tg[0];
    out->tg_size[1] = tg[1];
    out->tg_size[2] = tg[2];
    out->grid[0] = b->grid[0];
    out->grid[1] = b->grid[1];
    out->grid[2] = b->grid[2];
    out->nn_shader = b->nn_shader;
    memcpy(out->user_data, user_data, sizeof user_data);
    out->n_user_data = n_user;

    /* GFX11 compute scratch: RSRC2.SCRATCH_EN is already set by the compiler when scratch_bytes_per_wave != 0;
     * the dispatch carries the base/size the encoder turns into COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI
     * (R_00B840/R_00B844) and COMPUTE_TMPRING_SIZE. Fail closed on a partial/mismatched scratch request. */
    if (c->scratch_bytes_per_wave > 0u) {
        if (!b->scratch_va || !b->scratch_size) {
            set_err(err, err_len, "shader requires scratch but the dispatch supplies no scratch BO");
            return NVMTL_PM4_ERR_SCRATCH;
        }
        out->scratch_bytes_per_wave = c->scratch_bytes_per_wave;
        out->scratch_va = b->scratch_va;
        out->scratch_size = b->scratch_size;
    } else if (b->scratch_va || b->scratch_size) {
        set_err(err, err_len, "scratch BO supplied for a scratch-free shader");
        return NVMTL_PM4_ERR_SCRATCH;
    }

    const nvmtl_pm4_status vst = nvmtl_pm4_stage1c_validate(out);
    if (vst != NVMTL_PM4_OK) {
        if (err && err_len) {
            char buf[128];
            snprintf(buf, sizeof buf, "PM4 Stage 1C validation refused the dispatch: %s", nvmtl_pm4_status_name(vst));
            set_err(err, err_len, buf);
        }
        return vst;
    }
    return NVMTL_PM4_OK;
}
