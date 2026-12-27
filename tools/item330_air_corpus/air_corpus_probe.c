/*
 * NullArc - Item 330 AIR corpus stage probe (CPU-only, bounded, fail-closed).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * This is a dedicated one-entry probe for tools/item330_air_corpus/air_corpus.py.
 * It reuses the mainline production strict compile entry
 * nvmtl_air_strict_compile_expected() (strict gateway bytes->text + native
 * AIR -> NIR -> ACO compiler loader) without modifying any shared compiler,
 * Makefile or CI registration. It never loads LLVM, Vulkan, RADV/Turnip, the
 * legacy translator or metal2vulkan, never submits GPU work and never writes
 * the input file.
 *
 * Modes:
 *   --selfcheck --dylib PATH
 *       Report gateway/decoder constants and strict dylib ABI availability.
 *   --input PATH --offset N --length N --stage compute|vertex|fragment
 *   --entry NAME --cache-dir DIR --dylib PATH [--max-bytes N] [--mem-mb N]
 *       Read one bounded wrapper/bitcode range from the original read-only
 *       input (offset/length come from the corpus MTLB inventory), run the
 *       strict compile entry, and emit one JSON line with per-stage results.
 *       Entry names and diagnostics are never echoed.
 *
 * Exit codes: 0 ran (stage refusal is data, not an exit error), 2 usage/IO,
 *             3 internal consistency/forbidden-call violation.
 */

#define _POSIX_C_SOURCE 200809L

#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_strict_compile.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- forbidden-call instrumentation (same contract as Item 318/324) ---- */
int g_forbidden_calls;
void *nvmtl_test_forbidden_dlopen(const char *p, int m);
void *nvmtl_test_forbidden_dlsym(void *h, const char *s);
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[]);
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m);
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o);
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o);
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void);

void *nvmtl_test_forbidden_dlopen(const char *p, int m)
{ (void)p; (void)m; g_forbidden_calls++; return NULL; }
void *nvmtl_test_forbidden_dlsym(void *h, const char *s)
{ (void)h; (void)s; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[])
{ (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp; g_forbidden_calls++; return ENOSYS; }
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m)
{ (void)c; (void)b; (void)m; g_forbidden_calls++; return 1; }
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o)
{ (void)m; (void)p; (void)t; (void)o; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o)
{ (void)i; (void)o; g_forbidden_calls++; return 0; }
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void)
{ g_forbidden_calls++; return NULL; }

/* ---- instrumented loader dlopen boundary (only the mainline strict dylib) ---- */
static char g_expected_dylib[PATH_MAX];
static int g_dylib_expected_ok;
static int g_dlopen_calls;
static int g_dlopen_bad;

void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);

static int path_has_forbidden_token(const char *p)
{
    static const char *const bad[] = {
        "libLLVM", "LLVM", "air-runtime", "air-opt", "libnvmtl_translate",
        "translate", "libvulkan", "vulkan", "Vulkan", "libnvk", "radeon",
        "Radeon", "turnip", "Turnip", "metal2vulkan", "Metal2Vulkan"
    };
    if (!p) return 1;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(p, bad[i])) return 1;
    return 0;
}

static int dylib_basename_ok(const char *p)
{
    if (!p) return 0;
    const char *slash = strrchr(p, '/');
    const char *base = slash ? slash + 1 : p;
    return strcmp(base, "libnullarc_air_nir.dylib") == 0;
}

void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (!g_dylib_expected_ok) {
        /* Mainline strict dylib dependency is absent; fail closed without
         * misclassifying the missing optional stage dependency as a
         * forbidden load. */
        return NULL;
    }
    if (!path || !dylib_basename_ok(path) || path_has_forbidden_token(path)) {
        g_dlopen_bad++;
        g_forbidden_calls++;
        return NULL;
    }
    char resolved[PATH_MAX];
    if (!realpath(path, resolved) || strcmp(resolved, g_expected_dylib) != 0) {
        g_dlopen_bad++;
        g_forbidden_calls++;
        return NULL;
    }
    return dlopen(resolved, flags);
}

void *test_dlsym(void *handle, const char *sym)
{
    if (!sym || strstr(sym, "LLVM") || strstr(sym, "vk") || strstr(sym, "xlate") ||
        strstr(sym, "air_opt") || strstr(sym, "air-opt") || strstr(sym, "translate") ||
        strstr(sym, "vulkan") || strstr(sym, "radeon")) {
        g_forbidden_calls++;
        return NULL;
    }
    return dlsym(handle, sym);
}

/* ---- output helpers ---- */
static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
        else if (*p < 0x20 || *p >= 0x7f) fprintf(f, "\\u%04x", *p);
        else fputc(*p, f);
    }
    fputc('"', f);
}

static const char *decode_status_symbol(int code)
{
    switch (code) {
    case NVMTL_AIR_DECODE_OK: return "ok";
    case NVMTL_AIR_DECODE_ERR_ARG: return "arg";
    case NVMTL_AIR_DECODE_ERR_NOMEM: return "nomem";
    case NVMTL_AIR_DECODE_ERR_TRUNCATED: return "truncated";
    case NVMTL_AIR_DECODE_ERR_BAD_MAGIC: return "bad_magic";
    case NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION: return "bad_wrapper_version";
    case NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS: return "bad_wrapper_bounds";
    case NVMTL_AIR_DECODE_ERR_TRAILING_DATA: return "trailing_data";
    case NVMTL_AIR_DECODE_ERR_OVERSIZE: return "oversize";
    case NVMTL_AIR_DECODE_ERR_MALFORMED: return "malformed";
    case NVMTL_AIR_DECODE_ERR_BAD_ABBREV: return "bad_abbrev";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV: return "unsupported_abbrev";
    case NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT: return "abbrev_limit";
    case NVMTL_AIR_DECODE_ERR_RECORD_LIMIT: return "record_limit";
    case NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT: return "array_limit";
    case NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH: return "block_depth";
    case NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH: return "block_length";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD: return "unsupported_record";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK: return "unsupported_block";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION: return "unsupported_version";
    case NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE: return "invalid_reference";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC: return "unsupported_semantic";
    case NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT: return "semantic_limit";
    default: return "unknown_decode_error";
    }
}

static const char *gateway_status_symbol(int code)
{
    switch (code) {
    case NVMTL_AIR_GATEWAY_OK: return "ok";
    case NVMTL_AIR_GATEWAY_ERR_ARG: return "arg";
    case NVMTL_AIR_GATEWAY_ERR_OVERSIZE: return "oversize";
    case NVMTL_AIR_GATEWAY_ERR_CONTAINER: return "container";
    case NVMTL_AIR_GATEWAY_ERR_DECODE: return "decode";
    case NVMTL_AIR_GATEWAY_ERR_GUARD: return "guard";
    case NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE: return "unsupported_stage";
    case NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS: return "unsupported_options";
    case NVMTL_AIR_GATEWAY_ERR_NOMEM: return "nomem";
    case NVMTL_AIR_GATEWAY_ERR_INTERNAL: return "internal";
    default: return "unknown_gateway_error";
    }
}

static const char *guard_reason_symbol(int reason)
{
    switch (reason) {
    case NVMTL_AIR_GATEWAY_GUARD_OK: return "ok";
    case NVMTL_AIR_GATEWAY_GUARD_NAME: return "name";
    case NVMTL_AIR_GATEWAY_GUARD_STAGE: return "stage";
    case NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH: return "entry_mismatch";
    case NVMTL_AIR_GATEWAY_GUARD_RETURN: return "return";
    case NVMTL_AIR_GATEWAY_GUARD_TYPE: return "type";
    case NVMTL_AIR_GATEWAY_GUARD_FUNCTION: return "function";
    case NVMTL_AIR_GATEWAY_GUARD_METADATA: return "metadata";
    case NVMTL_AIR_GATEWAY_GUARD_STRING: return "string";
    case NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION: return "instruction";
    default: return "other";
    }
}

static int isa_ends_endpgm(const uint8_t *isa, size_t bytes)
{
    if (!isa || bytes < 4u || (bytes & 3u) != 0u) return 0;
    uint32_t last = 0u;
    memcpy(&last, isa + bytes - 4u, 4u);
    return last == 0xBFB00000u;
}

/* ---- direct mainline strict compiler dylib classification ----
 * Used only when the strict compile entry refuses after a successful strict
 * decode, so the report can attribute the failure to NIR vs ACO. The path is
 * restricted to the same mainline dylib already configured for the loader. */
typedef uint32_t (*abi_version_fn)(void);
typedef int (*compile_fn)(const char *, const nullarc_air_nir_opts *, nullarc_air_nir_result *);
typedef void (*result_free_fn)(nullarc_air_nir_result *);
typedef int (*gfx_compile_fn)(const char *, const nullarc_air_nir_graphics_opts_t *,
                              nullarc_air_nir_graphics_result_t *);
typedef void (*gfx_free_fn)(nullarc_air_nir_graphics_result_t *);

typedef struct {
    int loaded;
    int abi_version;
    int graphics_abi_version;
    int exports_found;
    int dlopen_calls;
    int dlopen_bad;
    int rc;
    int gfx_reason;
    int nir_ok;
    int aco_ok;
    int isa_bytes;
    int instructions;
    int wave_size;
    int endpgm_ok;
    int classify_ok;
    const char *reason;
} direct_info_t;

static direct_info_t direct_classify(const char *text, uint32_t stage)
{
    direct_info_t d;
    memset(&d, 0, sizeof d);
    d.rc = INT_MIN;
    d.reason = "not_attempted";

    if (!g_dylib_expected_ok || !g_expected_dylib[0]) {
        d.reason = "dylib_unavailable";
        return d;
    }
    if (path_has_forbidden_token(g_expected_dylib)) {
        d.reason = "dylib_path_rejected";
        return d;
    }
    d.dlopen_calls = 1;
    void *h = dlopen(g_expected_dylib, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        d.dlopen_bad = 1;
        d.reason = "dylib_dlopen_failed";
        return d;
    }
    abi_version_fn abi = (abi_version_fn)dlsym(h, "nullarc_air_nir_abi_version");
    compile_fn comp = (compile_fn)dlsym(h, "nullarc_air_nir_compile");
    result_free_fn rfree = (result_free_fn)dlsym(h, "nullarc_air_nir_result_free");
    abi_version_fn gabi = (abi_version_fn)dlsym(h, "nullarc_air_nir_graphics_abi_version");
    gfx_compile_fn gcomp = (gfx_compile_fn)dlsym(h, "nullarc_air_nir_compile_graphics");
    gfx_free_fn gfree = (gfx_free_fn)dlsym(h, "nullarc_air_nir_free_graphics_result");
    if (abi) d.abi_version = (int)abi();
    if (gabi) d.graphics_abi_version = (int)gabi();
    if (!abi || !comp || !rfree || !gabi || !gcomp || !gfree) {
        d.reason = "dylib_exports_missing";
        dlclose(h);
        return d;
    }
    d.exports_found = 6;
    if (d.abi_version != (int)NULLARC_AIR_NIR_ABI_VERSION ||
        d.graphics_abi_version != (int)NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION) {
        d.reason = "dylib_abi_mismatch";
        dlclose(h);
        return d;
    }
    d.loaded = 1;
    d.classify_ok = 1;

    if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
        nullarc_air_nir_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.struct_size = (uint32_t)sizeof opts;
        opts.stage = 1u;
        opts.wave_size = 32u;
        opts.tg[0] = 64u;
        opts.tg[1] = 1u;
        opts.tg[2] = 1u;
        opts.flags = 0u;
        nullarc_air_nir_result res;
        memset(&res, 0, sizeof res);
        int rc = comp(text, &opts, &res);
        d.rc = rc;
        if (rc == NULLARC_AIR_NIR_OK) {
            int ok = res.wave_size == 32u && isa_ends_endpgm(res.isa, res.isa_bytes);
            d.isa_bytes = (int)(res.isa_bytes > (size_t)INT_MAX ? (size_t)INT_MAX : res.isa_bytes);
            d.instructions = (int)(res.instructions > (uint32_t)INT_MAX ? (uint32_t)INT_MAX : res.instructions);
            d.wave_size = (int)res.wave_size;
            d.endpgm_ok = ok;
            d.nir_ok = 1;
            d.aco_ok = ok;
            d.reason = ok ? "ok" : "isa_sanity_gate";
        } else if (rc == NULLARC_AIR_NIR_ERR_ACO) {
            d.nir_ok = 1;
            d.aco_ok = 0;
            d.reason = "dylib_aco_refusal";
        } else if (rc == NULLARC_AIR_NIR_ERR_NIR) {
            d.nir_ok = 0;
            d.reason = "dylib_nir_validation";
        } else if (rc == NULLARC_AIR_NIR_ERR_PARSE) {
            d.nir_ok = 0;
            d.reason = "dylib_parse";
        } else if (rc == NULLARC_AIR_NIR_ERR_UNSUPPORTED) {
            d.nir_ok = 0;
            d.reason = "dylib_unsupported";
        } else if (rc == NULLARC_AIR_NIR_ERR_NO_KERNEL) {
            d.nir_ok = 0;
            d.reason = "dylib_no_kernel";
        } else if (rc == NULLARC_AIR_NIR_ERR_NOMEM) {
            d.nir_ok = 0;
            d.reason = "dylib_nomem";
        } else {
            d.nir_ok = 0;
            d.reason = "dylib_other";
        }
        rfree(&res);
    } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
               stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
        nullarc_air_nir_graphics_opts_t opts;
        memset(&opts, 0, sizeof opts);
        opts.struct_size = (uint32_t)sizeof opts;
        opts.stage = stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                         ? NULLARC_AIR_NIR_STAGE_VERTEX
                         : NULLARC_AIR_NIR_STAGE_FRAGMENT;
        opts.wave_size = 32u;
        opts.flags = 0u;
        nullarc_air_nir_graphics_result_t res;
        memset(&res, 0, sizeof res);
        int rc = gcomp(text, &opts, &res);
        d.rc = rc;
        d.gfx_reason = (int)res.reason;
        if (rc == NULLARC_AIR_NIR_OK && res.reason == NULLARC_AIR_NIR_GFX_REASON_OK) {
            int ok = res.wave_size == 32u && isa_ends_endpgm(res.isa, res.isa_bytes);
            d.isa_bytes = (int)(res.isa_bytes > (size_t)INT_MAX ? (size_t)INT_MAX : res.isa_bytes);
            d.instructions = (int)(res.instructions > (uint32_t)INT_MAX ? (uint32_t)INT_MAX : res.instructions);
            d.wave_size = (int)res.wave_size;
            d.endpgm_ok = ok;
            d.nir_ok = 1;
            d.aco_ok = ok;
            d.reason = ok ? "ok" : "isa_sanity_gate";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR ||
                   res.reason == NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE) {
            d.nir_ok = 1;
            d.aco_ok = 0;
            d.reason = res.reason == NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE
                           ? "isa_sanity_gate" : "dylib_aco_refusal";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_NIR_ERROR) {
            d.nir_ok = 0;
            d.reason = "dylib_nir_validation";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR) {
            d.nir_ok = 0;
            d.reason = "dylib_parse";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE ||
                   res.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE) {
            d.nir_ok = 0;
            d.reason = "dylib_unsupported";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_NO_ENTRY) {
            d.nir_ok = 0;
            d.reason = "dylib_no_kernel";
        } else if (res.reason == NULLARC_AIR_NIR_GFX_REASON_NOMEM) {
            d.nir_ok = 0;
            d.reason = "dylib_nomem";
        } else {
            d.nir_ok = 0;
            d.reason = "dylib_other";
        }
        gfree(&res);
    } else {
        d.classify_ok = 0;
        d.reason = "unsupported_stage";
    }
    dlclose(h);
    return d;
}

/* ---- request handling ---- */
static const char *arg_value(int argc, char **argv, const char *name)
{
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return argv[i + 1];
    return NULL;
}

static int has_flag(int argc, char **argv, const char *name)
{
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
    if (!s || !*s) return 0;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end) return 0;
    *out = (uint64_t)v;
    return 1;
}

static int prepare_env(const char *dylib, const char *cache_dir)
{
    static const char *const legacy_vars[] = {
        "NVMTL_AIR_STRICT", "NVMTL_AIR_COMPILER", "NVMTL_AIR_GRAPHICS_COMPILER",
        "NVMTL_COMPUTE_BACKEND", "NVMTL_AIR_NIR_DYLIB", "NVMTL_AIR_NIR_CACHE",
        "NVMTL_AIR_NIR_CACHE_DIR", "NVMTL_AIR_COMPILER_TEX",
        "NVMTL_AIR_COMPILER_PHASE15", "NVMTL_AIR_COMPILER_ARGBUF",
        "NVMTL_AIR_COMPILER_TEX3D", "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        "NVMTL_AIR_COMPILER_FC", "NVMTL_RENDER_G2_AIR_NIR"
    };
    int clean = 1;
    for (size_t i = 0; i < sizeof legacy_vars / sizeof legacy_vars[0]; i++) {
        if (getenv(legacy_vars[i]) != NULL) clean = 0;
        unsetenv(legacy_vars[i]);
    }
    unsetenv("NULLARC_AIR_NIR_DUMP_META");
    unsetenv("AIR_NIR_DUMP_NIR");
    unsetenv("AIR_SCAN_VERBOSE");
    unsetenv("AIR_PERFTEST");
    unsetenv("RADV_PERFTEST");
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    if (cache_dir) setenv("NVMTL_AIR_NIR_CACHE_DIR", cache_dir, 1);
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    return clean;
}

static int do_selfcheck(const char *dylib, const char *cache_dir)
{
    int forbidden_before = g_forbidden_calls;
    int env_clean = dylib ? prepare_env(dylib, cache_dir) : 1;
    direct_info_t d;
    memset(&d, 0, sizeof d);
    d.rc = 0;
    d.reason = "unavailable";
    if (dylib) {
        snprintf(g_expected_dylib, sizeof g_expected_dylib, "%s", dylib);
        g_dylib_expected_ok = 0;
        char resolved[PATH_MAX];
        if (!realpath(dylib, resolved)) {
            g_expected_dylib[0] = 0;
            d.reason = "dylib_unavailable";
        } else {
            snprintf(g_expected_dylib, sizeof g_expected_dylib, "%s", resolved);
            g_dylib_expected_ok = 1;
            /* Direct open to report ABI versions/exports without compiling. */
            if (!path_has_forbidden_token(g_expected_dylib)) {
                void *h = dlopen(g_expected_dylib, RTLD_NOW | RTLD_LOCAL);
                if (h) {
                    abi_version_fn abi = (abi_version_fn)dlsym(h, "nullarc_air_nir_abi_version");
                    abi_version_fn gabi = (abi_version_fn)dlsym(h, "nullarc_air_nir_graphics_abi_version");
                    int found = 0;
                    static const char *const syms[] = {
                        "nullarc_air_nir_abi_version", "nullarc_air_nir_compile",
                        "nullarc_air_nir_result_free", "nullarc_air_nir_graphics_abi_version",
                        "nullarc_air_nir_compile_graphics", "nullarc_air_nir_free_graphics_result"
                    };
                    for (size_t i = 0; i < sizeof syms / sizeof syms[0]; i++)
                        if (dlsym(h, syms[i])) found++;
                    d.loaded = 1;
                    d.exports_found = found;
                    if (abi) d.abi_version = (int)abi();
                    if (gabi) d.graphics_abi_version = (int)gabi();
                    d.reason = "ok";
                    dlclose(h);
                } else {
                    d.dlopen_bad = 1;
                    d.reason = "dylib_dlopen_failed";
                }
            } else {
                d.dlopen_bad = 1;
                d.reason = "dylib_path_rejected";
            }
        }
    }
    printf("{\"schema\":\"nullarc-item330-probe/1\",\"mode\":\"selfcheck\","
           "\"gateway_abi_version\":%u,\"decoder_contract_version\":%u,"
           "\"strict_compile_magic\":\"%s\",\"strict_compile_version\":%u,"
           "\"dylib_loaded\":%d,\"dylib_exports_found\":%d,"
           "\"dylib_abi_version\":%d,\"dylib_graphics_abi_version\":%d,"
           "\"dlopen_bad\":%d,\"forbidden_calls\":%d,\"legacy_env_clean\":%u,"
           "\"status\":\"%s\",\"reason\":\"%s\"}\n",
           (unsigned)nullarc_air_gateway_abi_version(),
           (unsigned)NVMTL_AIR_DECODE_CONTRACT_VERSION,
           NVMTL_AIR_STRICT_COMPILE_MAGIC,
           (unsigned)NVMTL_AIR_STRICT_COMPILE_VERSION,
           d.loaded, d.exports_found, d.abi_version, d.graphics_abi_version,
           g_dlopen_bad + d.dlopen_bad, g_forbidden_calls - forbidden_before,
           (unsigned)env_clean, d.reason, d.reason);
    return (g_forbidden_calls - forbidden_before == 0 && d.dlopen_bad == 0) ? 0 : 3;
}

static int do_request(int argc, char **argv)
{
    const char *input = arg_value(argc, argv, "--input");
    const char *stage_s = arg_value(argc, argv, "--stage");
    const char *entry = arg_value(argc, argv, "--entry");
    const char *cache_dir = arg_value(argc, argv, "--cache-dir");
    const char *dylib = arg_value(argc, argv, "--dylib");
    uint64_t offset = 0, length = 0, max_bytes = 64u * 1024u * 1024u, mem_mb = 0;
    if (!input || !stage_s || !entry || !cache_dir || !dylib ||
        !parse_u64(arg_value(argc, argv, "--offset"), &offset) ||
        !parse_u64(arg_value(argc, argv, "--length"), &length) ||
        length == 0u || length > max_bytes) {
        fprintf(stderr, "air_corpus_probe: usage error\n");
        return 2;
    }
    if (arg_value(argc, argv, "--max-bytes")) {
        if (!parse_u64(arg_value(argc, argv, "--max-bytes"), &max_bytes) || length > max_bytes) {
            fprintf(stderr, "air_corpus_probe: max-bytes error\n");
            return 2;
        }
    }
    if (arg_value(argc, argv, "--mem-mb")) {
        if (!parse_u64(arg_value(argc, argv, "--mem-mb"), &mem_mb)) return 2;
        if (mem_mb > 0u) {
            struct rlimit rl;
            uint64_t lim = mem_mb * 1024u * 1024u;
            rl.rlim_cur = (rlim_t)lim;
            rl.rlim_max = (rlim_t)lim;
            (void)setrlimit(RLIMIT_AS, &rl);
            (void)setrlimit(RLIMIT_DATA, &rl);
        }
    }
    uint32_t stage = 0u;
    if (strcmp(stage_s, "compute") == 0) stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    else if (strcmp(stage_s, "vertex") == 0) stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    else if (strcmp(stage_s, "fragment") == 0) stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    else { fprintf(stderr, "air_corpus_probe: bad stage\n"); return 2; }

    if (*dylib == 0 || !dylib_basename_ok(dylib) || path_has_forbidden_token(dylib)) {
        fprintf(stderr, "air_corpus_probe: rejected dylib argument\n");
        return 2;
    }
    char resolved[PATH_MAX];
    g_dylib_expected_ok = 0;
    if (realpath(dylib, resolved)) {
        snprintf(g_expected_dylib, sizeof g_expected_dylib, "%s", resolved);
        g_dylib_expected_ok = 1;
    } else {
        g_expected_dylib[0] = 0;
    }

    struct stat cst;
    int cache_ok = (cache_dir && stat(cache_dir, &cst) == 0 && S_ISDIR(cst.st_mode)) ? 1 : 0;

    int fd = open(input, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "air_corpus_probe: open input failed\n"); return 2; }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || offset > (uint64_t)st.st_size ||
        length > (uint64_t)st.st_size - offset) {
        close(fd);
        fprintf(stderr, "air_corpus_probe: input range invalid\n");
        return 2;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)length);
    if (!buf) { close(fd); return 2; }
    size_t got = 0u;
    while (got < (size_t)length) {
        ssize_t n = pread(fd, buf + got, (size_t)length - got, (off_t)(offset + got));
        if (n <= 0) { free(buf); close(fd); return 2; }
        got += (size_t)n;
    }
    close(fd);

    int forbidden_before = g_forbidden_calls;
    int env_clean = prepare_env(dylib, cache_dir);
    g_dlopen_calls = 0;
    g_dlopen_bad = 0;

    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int strict_rc = nvmtl_air_strict_compile_expected(buf, (size_t)length, stage, entry,
                                                      cache_dir, 0u, &cr);
    int gw_status = (int)cr.text.status;
    int decode_ok = (gw_status == NVMTL_AIR_GATEWAY_OK && cr.text.gw.text != NULL &&
                     cr.text.gw.text_len > 0u);
    int strict_aco_ok = 0;
    int strict_isa_bytes = 0;
    int strict_instructions = 0;
    int strict_wave = 0;
    if (strict_rc == NVMTL_AIR_GATEWAY_OK && decode_ok && cr.native_status == NULLARC_AIR_NIR_OK) {
        if (cr.native_kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
            strict_isa_bytes = (int)(cr.compute.isa_bytes > (size_t)INT_MAX ? (size_t)INT_MAX : cr.compute.isa_bytes);
            strict_instructions = (int)cr.compute.instructions;
            strict_wave = (int)cr.compute.wave_size;
            strict_aco_ok = cr.compute.wave_size == 32u &&
                            isa_ends_endpgm(cr.compute.isa, cr.compute.isa_bytes);
        } else if (cr.native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS) {
            strict_isa_bytes = (int)(cr.graphics.isa_bytes > (size_t)INT_MAX ? (size_t)INT_MAX : cr.graphics.isa_bytes);
            strict_instructions = (int)cr.graphics.instructions;
            strict_wave = (int)cr.graphics.wave_size;
            strict_aco_ok = cr.graphics.reason == NULLARC_AIR_NIR_GFX_REASON_OK &&
                            cr.graphics.wave_size == 32u &&
                            isa_ends_endpgm(cr.graphics.isa, cr.graphics.isa_bytes);
        }
    }

    direct_info_t d;
    memset(&d, 0, sizeof d);
    d.rc = INT_MIN;
    d.reason = "not_attempted";
    int nir_ok = 0, aco_ok = 0, consistency_ok = 1;
    const char *nir_reason = "not_attempted";
    const char *aco_reason = "not_attempted";
    if (decode_ok) {
        const char *text = NULL;
        size_t text_len = 0u;
        /* The gateway result text pointer is owned by cr.text.gw; use it directly. */
        text = cr.text.gw.text;
        text_len = cr.text.gw.text_len;
        if (!text || text_len == 0u) {
            consistency_ok = 0;
            nir_reason = "strict_text_missing";
        } else {
            d = direct_classify(text, stage);
            if (strict_rc == 0 && strict_aco_ok) {
                nir_ok = 1;
                aco_ok = 1;
                nir_reason = "ok";
                aco_reason = "ok";
                if (d.loaded && d.classify_ok && !d.aco_ok) consistency_ok = 0;
            } else if (strict_rc == 0 && !strict_aco_ok) {
                nir_ok = 1;
                aco_ok = 0;
                nir_reason = "ok";
                aco_reason = "isa_sanity_gate";
                consistency_ok = 0;
            } else {
                if (d.loaded && d.classify_ok) {
                    nir_ok = d.nir_ok;
                    aco_ok = d.aco_ok;
                    nir_reason = d.nir_ok ? "ok" : d.reason;
                    aco_reason = (d.nir_ok && !d.aco_ok) ? d.reason : "not_attempted";
                } else {
                    nir_ok = 0;
                    aco_ok = 0;
                    nir_reason = d.reason;
                    aco_reason = "not_attempted";
                    /* A missing optional NIR/ACO dylib is reported as a
                     * dependency unavailability, not a strict/direct mismatch. */
                    consistency_ok = (strcmp(d.reason, "dylib_unavailable") == 0) ? 1 : 0;
                }
                if (d.loaded && d.classify_ok && d.aco_ok) consistency_ok = 0;
            }
        }
    }

    int forbidden_delta = g_forbidden_calls - forbidden_before;

    printf("{\"schema\":\"nullarc-item330-probe/1\",\"mode\":\"request\","
           "\"gateway_abi_version\":%u,\"decoder_contract_version\":%u,"
           "\"env_clean\":%d,\"cache_dir_ok\":%d,"
           "\"strict_rc\":%d,\"gw_status\":%d,\"gw_status_name\":",
           (unsigned)nullarc_air_gateway_abi_version(),
           (unsigned)NVMTL_AIR_DECODE_CONTRACT_VERSION,
           env_clean, cache_ok, strict_rc, gw_status);
    json_str(stdout, gateway_status_symbol(gw_status));
    printf(",\"decode_ok\":%d,\"decode_status\":%d,\"decode_status_name\":",
           decode_ok, (int)cr.text.diag.decode_status);
    json_str(stdout, decode_status_symbol((int)cr.text.diag.decode_status));
    printf(",\"decode_block_id\":%u,\"decode_record_code\":%u,"
           "\"decode_bit_offset\":%llu,\"guard_reason\":%u,\"guard_reason_name\":",
           (unsigned)cr.text.diag.decode_block_id,
           (unsigned)cr.text.diag.decode_record_code,
           (unsigned long long)cr.text.diag.decode_byte_offset,
           (unsigned)cr.text.diag.guard_reason);
    json_str(stdout, guard_reason_symbol((int)cr.text.diag.guard_reason));
    printf(",\"text_len\":%llu,\"strict_native_kind\":%u,\"strict_native_status\":%d,"
           "\"strict_aco_ok\":%d,\"strict_isa_bytes\":%d,\"strict_instructions\":%d,"
           "\"strict_wave_size\":%d,\"direct_classified\":%d,\"direct_rc\":%d,"
           "\"direct_gfx_reason\":%d,\"direct_nir_ok\":%d,\"direct_aco_ok\":%d,"
           "\"dylib_available\":%d,\"dylib_loaded\":%d,\"dylib_abi_version\":%d,\"dylib_graphics_abi_version\":%d,"
           "\"dylib_exports_found\":%d,\"nir_ok\":%d,\"aco_ok\":%d,"
           "\"consistency_ok\":%d,\"isa_bytes\":%d,\"instructions\":%d,\"wave_size\":%d,"
           "\"endpgm_ok\":%d,\"nir_reason\":",
           (unsigned long long)(decode_ok ? cr.text.gw.text_len : 0u),
           (unsigned)cr.native_kind, (int)cr.native_status,
           strict_aco_ok, strict_isa_bytes, strict_instructions, strict_wave,
           d.classify_ok, d.rc, d.gfx_reason, d.nir_ok, d.aco_ok,
           g_dylib_expected_ok, d.loaded, d.abi_version, d.graphics_abi_version, d.exports_found,
           nir_ok, aco_ok, consistency_ok,
           aco_ok ? (d.loaded && d.isa_bytes ? d.isa_bytes : strict_isa_bytes) : 0,
           aco_ok ? (d.loaded && d.instructions ? d.instructions : strict_instructions) : 0,
           aco_ok ? (d.loaded && d.wave_size ? d.wave_size : strict_wave) : 0,
           aco_ok ? (d.loaded ? d.endpgm_ok : strict_aco_ok) : 0);
    json_str(stdout, nir_reason);
    printf(",\"aco_reason\":");
    json_str(stdout, aco_reason);
    printf(",\"dlopen_calls\":%d,\"dlopen_bad\":%d,\"direct_dlopen_calls\":%d,"
           "\"direct_dlopen_bad\":%d,\"forbidden_calls\":%d,\"exit_status\":0}\n",
           g_dlopen_calls, g_dlopen_bad, d.dlopen_calls, d.dlopen_bad, forbidden_delta);

    nvmtl_air_strict_compile_result_free(&cr);
    free(buf);
    if (forbidden_delta != 0 || g_dlopen_bad != 0 || d.dlopen_bad != 0) return 3;
    return consistency_ok ? 0 : 3;
}

int main(int argc, char **argv)
{
    if (has_flag(argc, argv, "--selfcheck")) {
        const char *dylib = arg_value(argc, argv, "--dylib");
        const char *cache_dir = arg_value(argc, argv, "--cache-dir");
        return do_selfcheck(dylib, cache_dir);
    }
    return do_request(argc, argv);
}
