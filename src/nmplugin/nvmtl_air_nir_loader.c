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
/* Stage 3 Phase 16: atomic disk ISA cache warm-start (compute ABI v1 + graphics ABI v2). The glue header is
 * always included; the implementation is embedded for the single-TU legacy test builds that link only this file
 * with the PM4/native helpers. Production builds compile src/nmplugin/nvmtl_air_nir_isa_cache.c as its own TU
 * (and nvmtl_native_isa_cache.c separately) with -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL. */
#include "nvmtl_air_nir_isa_cache.h"
#if !defined(NVMTL_AIR_NIR_ISA_CACHE_EXTERNAL)
#include "nvmtl_air_nir_isa_cache.c"
#endif

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_pm4_gfx11_tex.h"

/* Wave 10 (W10-NM3): pure GFX11 graphics binding layout contract + Metal function constant encoder. Both are
 * embedded for the single-TU test builds that link only this file; production builds compile them as separate
 * TUs with -DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL -DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL. */
#include "nvmtl_air_nir_gfx_layout.h"
#if !defined(NVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL)
#include "nvmtl_air_nir_gfx_layout.c"
#endif
#include "nvmtl_air_nir_fc_encode.h"
#if !defined(NVMTL_AIR_NIR_FC_ENCODE_EXTERNAL)
#include "nvmtl_air_nir_fc_encode.c"
#endif

#include <ctype.h>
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
typedef uint32_t (*nullarc_gfx_abi_version_fn)(void);
typedef int (*nullarc_gfx_compile_fn)(const char *, const nullarc_air_nir_graphics_opts_t *,
                                      nullarc_air_nir_graphics_result_t *);
typedef void (*nullarc_gfx_result_free_fn)(nullarc_air_nir_graphics_result_t *);

typedef struct {
    pthread_mutex_t lock;
    void *handle;
    char path[1024];
    nullarc_abi_version_fn version;
    nullarc_compile_fn compile;
    nullarc_result_free_fn result_free;
    /* Graphics ABI v2 symbols: probed lazily only when nvmtl_air_nir_compile_graphics() is called.
     * gfx_probe_state: 0 = unprobed, 1 = verified ABI v2 ready, -1 = unavailable / version mismatch. */
    int gfx_probe_state;
    nullarc_gfx_abi_version_fn gfx_version;
    nullarc_gfx_compile_fn gfx_compile;
    nullarc_gfx_result_free_fn gfx_result_free;
    nvmtl_air_nir_telemetry tel;
    /* Stage 3 Phase 16 disk ISA cache handle (lazily opened while g_loader.lock is held). isa_cache_state:
     * 0 = not attempted, 1 = open, -1 = unavailable for the current dir/quota config. */
    nvmtl_air_nir_isa_cache_t *isa_cache;
    char isa_cache_dir[NVMTL_ISA_CACHE_DIR_MAX];
    uint64_t isa_cache_max_bytes;
    uint32_t isa_cache_max_entries;
    int isa_cache_state;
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

static int air_parse_bindings(const char *ll, int allow_tex, int allow_argbuf, int allow_tex3d,
                              nvmtl_air_nir_compiled *out);

/* Phase 13 runtime fail-closed guard: the front end lowers texture3d and texturecube for offline/static
 * coverage, but runtime GFX11 3D/cube SRD support is not built yet (Phase 15 opt-in via
 * NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1). Any module mentioning these texture
 * kinds is refused fail-closed before dlopen by default, so the default runtime path only admits
 * pure 2D and 2D-array textures. */
static int air_ll_mentions_3d_or_cube_texture(const char *ll)
{
    if (!ll)
        return 0;
    return strstr(ll, "texture3d") != NULL || strstr(ll, "texturecube") != NULL;
}

/* Phase 13 runtime fail-closed guard for array_ref texture descriptors. The front end lowers
 * array_ref<texture2d<...>> / array_ref<texture2d_array<...>> for offline/static coverage (Phase 15 opt-in via
 * NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1). Match only texture array_ref metadata so
 * buffer-only array_ref<void> argument tables (air.buffer) are not rejected. */
static int air_ll_mentions_array_ref_texture(const char *ll)
{
    if (!ll)
        return 0;
    return strstr(ll, "array_ref<texture") != NULL;
}

/* Phase 14 runtime fail-closed guard: the front end resolves AIR function constants from specialization specs
 * and folds optional/unspecialized ones (Phase 15 opt-in via NVMTL_AIR_COMPILER_FC=1 or
 * NVMTL_AIR_COMPILER_PHASE15=1). By default any module carrying function-constant metadata or initializer
 * sections is refused fail-closed before dlopen. */
static int air_ll_mentions_function_constants(const char *ll)
{
    if (!ll)
        return 0;
    return strstr(ll, "air.function_constant") != NULL ||
           strstr(ll, "air.fc_initializer") != NULL ||
           strstr(ll, "MTL_FC_INIT") != NULL;
}

/* Wave 18B (Item 272) / Wave 18C (Item 273): return 1 only for function-constant type names modeled by the
 * runtime FC ABI: scalar/vector bool/boolean/char/uchar/short/ushort/int/uint/half/float (1..4 components) and
 * scalar long/ulong. double, struct, array and matrix function constants are unsupported and must fail closed
 * before dlopen (never silently mis-encoded or truncated).
 * Wave 18C spelling audit: the untouched live dylib's fc_type_layout() splits the base name at the first
 * digit, so `int8`/`uint8`/`int16`/`uint16` parse as `int`/`uint` with 8/16 components (32-bit elements) and
 * `int32`/`uint32`/`int64`/`uint64` exceed its 16-component cap. None of those spellings are width-matched to
 * their MTLDataType widths, so they stay strictly fail-closed here (as do long2..4, bfloat, double, struct,
 * array, matrix and unknown spellings). */
static int air_fc_type_name_supported(const char *tn, size_t tn_len)
{
    if (!tn || tn_len == 0u)
        return 0;
    size_t b = 0u;
    while (b < tn_len && tn[b] >= 'a' && tn[b] <= 'z')
        b++;
    const size_t base_len = b;
    unsigned comps = 1u;
    if (b < tn_len) {
        if (tn_len - b != 1u)
            return 0;
        const char c = tn[b];
        if (c < '1' || c > '4')
            return 0;
        comps = (unsigned)(c - '0');
        b++;
    }
    if (b != tn_len)
        return 0;
    if ((base_len == 4u && memcmp(tn, "long", 4u) == 0) ||
        (base_len == 5u && memcmp(tn, "ulong", 5u) == 0))
        return comps == 1u;
    if ((base_len == 4u && memcmp(tn, "bool", 4u) == 0) ||
        (base_len == 7u && memcmp(tn, "boolean", 7u) == 0) ||
        (base_len == 4u && memcmp(tn, "char", 4u) == 0) ||
        (base_len == 5u && memcmp(tn, "uchar", 5u) == 0) ||
        (base_len == 5u && memcmp(tn, "short", 5u) == 0) ||
        (base_len == 6u && memcmp(tn, "ushort", 6u) == 0) ||
        (base_len == 3u && memcmp(tn, "int", 3u) == 0) ||
        (base_len == 4u && memcmp(tn, "uint", 4u) == 0) ||
        (base_len == 4u && memcmp(tn, "half", 4u) == 0) ||
        (base_len == 5u && memcmp(tn, "float", 5u) == 0))
        return 1;
    return 0;
}

/* Validate every !air.function_constants metadata type name before dlopen. Returns 1 when all declared
 * types are supported (or no FC metadata exists); returns 0 and fills `msg` with a deterministic
 * fail-closed diagnostic for unsupported/malformed declarations. */
static int air_fc_metadata_types_supported(const char *ll, char *msg, size_t msg_len)
{
    if (!ll)
        return 1;
    const char *meta = NULL;
    size_t meta_len = 0u;
    const char *p = ll;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= 23u && memcmp(p, "!air.function_constants", 23u) == 0) {
            const char after = (len > 23u) ? p[23] : '\0';
            if (after == '\0' || after == ' ' || after == '\t' || after == '=') {
                meta = p;
                meta_len = len;
                break;
            }
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    if (!meta)
        return 1;
    const char *end = meta + meta_len;
    const char *q = memchr(meta, '=', meta_len);
    if (!q)
        return 1;
    q++;
    while (q < end) {
        const char *bang = memchr(q, '!', (size_t)(end - q));
        if (!bang)
            break;
        q = bang + 1;
        if (q >= end || *q < '0' || *q > '9')
            continue;
        const char *id = bang;
        while (q < end && *q >= '0' && *q <= '9')
            q++;
        const size_t id_len = (size_t)(q - id);
        /* Locate the metadata node definition `!N = !{...}`. */
        const char *def = NULL;
        size_t def_len = 0u;
        const char *lp = ll;
        while (*lp) {
            const char *lnl = strchr(lp, '\n');
            const size_t llen = lnl ? (size_t)(lnl - lp) : strlen(lp);
            if (llen > id_len && memcmp(lp, id, id_len) == 0) {
                size_t k = id_len;
                while (k < llen && (lp[k] == ' ' || lp[k] == '\t'))
                    k++;
                if (k < llen && lp[k] == '=') {
                    def = lp;
                    def_len = llen;
                    break;
                }
            }
            if (!lnl)
                break;
            lp = lnl + 1;
        }
        if (!def) {
            snprintf(msg, msg_len,
                     "AIR function constant metadata node %.*s is missing (fail closed)",
                     (int)id_len, id);
            return 0;
        }
        /* The first !"..." string literal in the node is the AIR type name. */
        const char *str = NULL;
        size_t str_len = 0u;
        for (size_t i = 0u; i + 2u < def_len; i++) {
            if (def[i] == '!' && def[i + 1u] == '"') {
                const char *s = def + i + 2u;
                const char *close = memchr(s, '"', def_len - (size_t)(s - def));
                if (!close)
                    break;
                str = s;
                str_len = (size_t)(close - s);
                break;
            }
        }
        if (!str || !air_fc_type_name_supported(str, str_len)) {
            if (str && str_len) {
                snprintf(msg, msg_len,
                         "AIR function constant type '%.*s' is not supported at runtime (fail closed)",
                         (int)str_len, str);
            } else {
                snprintf(msg, msg_len,
                         "AIR function constant metadata node %.*s has no type name (fail closed)",
                         (int)id_len, id);
            }
            return 0;
        }
    }
    return 1;
}

/* Phase 14 runtime fail-closed guard for AIR argument-buffer / bindless descriptor structs (Phase 15 opt-in via
 * NVMTL_AIR_COMPILER_ARGBUF=1 or NVMTL_AIR_COMPILER_PHASE15=1). The descriptor type wrappers are matched too so
 * a module with wrapper types but no `air.indirect_argument` node is still refused before dlopen by default. */
static int air_ll_mentions_argument_buffer(const char *ll)
{
    if (!ll)
        return 0;
    return strstr(ll, "air.indirect_argument") != NULL ||
           strstr(ll, "air.indirect_buffer") != NULL ||
           strstr(ll, "air.indirect_constant") != NULL ||
           strstr(ll, "texture2d_wrapper") != NULL ||
           strstr(ll, "texture2d_array_wrapper") != NULL ||
           strstr(ll, "texture3d_wrapper") != NULL ||
           strstr(ll, "texturecube_wrapper") != NULL ||
           strstr(ll, "sampler_wrapper") != NULL;
}

/* Phase 14 runtime fail-closed guard for newly lowered graphics stage outputs whose GFX11 export/state wiring
 * has not been live-verified yet (clip distances, render-target layer and viewport array indices). Stays
 * strictly fail-closed even when Phase 15 opt-ins are active. */
static int air_ll_mentions_unverified_gfx_outputs(const char *ll)
{
    if (!ll)
        return 0;
    return strstr(ll, "air.clip_distance") != NULL ||
           strstr(ll, "air.render_target_array_index") != NULL ||
           strstr(ll, "air.viewport_array_index") != NULL;
}

/* Phase 18 runtime guard helpers. Match actual AIR descriptor type spellings while ignoring argument-buffer
 * `texture2d_array_wrapper` type names and array_ref<texture2d_array<...>> handles (which have their own
 * array_ref / ARGBUF guards). depth2d_array / depthcube remain unsupported. */
static int air_ll_mentions_texture2d_array_descriptor(const char *ll)
{
    if (!ll)
        return 0;
    const char *p = ll;
    while ((p = strstr(p, "texture2d_array")) != NULL) {
        const size_t off = (size_t)(p - ll);
        const int is_wrapper = strncmp(p + strlen("texture2d_array"), "_wrapper", 8) == 0;
        const int is_array_ref = off >= 10u && memcmp(p - 10, "array_ref<", 10) == 0;
        if (!is_wrapper && !is_array_ref)
            return 1;
        p += strlen("texture2d_array");
    }
    return 0;
}

static int air_ll_mentions_depth2d_array(const char *ll)
{
    if (!ll)
        return 0;
    const char *p = ll;
    while ((p = strstr(p, "depth2d_array")) != NULL) {
        if (strncmp(p + strlen("depth2d_array"), "_wrapper", 8) != 0)
            return 1;
        p += strlen("depth2d_array");
    }
    return 0;
}

static int air_ll_mentions_depth2d_descriptor(const char *ll)
{
    if (!ll)
        return 0;
    const char *p = ll;
    while ((p = strstr(p, "depth2d")) != NULL) {
        const int is_array = strncmp(p + strlen("depth2d"), "_array", 6) == 0;
        const int is_wrapper = strncmp(p + strlen("depth2d"), "_wrapper", 8) == 0;
        if (!is_array && !is_wrapper)
            return 1;
        p += strlen("depth2d");
    }
    return 0;
}

static const char air_gpupass_prefix[] = NVMTL_AIR_NVSC_SAMPLE_BOUND "\n; nullarc.strict.gpupass specialized\n";

int nvmtl_air_nir_is_guarded_gpupass(const char *ll)
{
    return ll && strncmp(ll, air_gpupass_prefix, sizeof air_gpupass_prefix - 1u) == 0;
}

static int air_ll_mentions_unsupported_texture1d(const char *ll, int gpupass)
{
    static const char lut[] = "texture1d_array<float, sample>\"";
    const char *match = ll;
    while ((match = strstr(match, "texture1d")) != NULL) {
        if (!gpupass || match == ll || match[-1] != '"' ||
            strncmp(match, lut, sizeof lut - 1u) != 0)
            return 1;
        match += sizeof lut - 1u;
    }
    return 0;
}

/* Phase 15 always-fail-closed guard for AIR features not lowered by the dylib compiler (raytracing,
 * mesh/object shaders, tessellation patches, unsupported texture dimensions/array_ref forms). These stay
 * refused pre-dlopen even when NVMTL_AIR_COMPILER_PHASE15=1 is active. */
static int air_ll_mentions_unsupported_runtime_feature(const char *ll, int gpupass)
{
    if (!ll)
        return 0;
    return strstr(ll, "air.intersect") != NULL ||
           strstr(ll, "air.ray_tracing") != NULL ||
           strstr(ll, "acceleration_structure") != NULL ||
           strstr(ll, "intersection_function_table") != NULL ||
           strstr(ll, "!air.mesh") != NULL ||
           strstr(ll, "!air.object") != NULL ||
           strstr(ll, "air.mesh_grid_properties") != NULL ||
           strstr(ll, "air.patch") != NULL ||
           strstr(ll, "texturecube_array") != NULL ||
           strstr(ll, "depthcube") != NULL ||
           air_ll_mentions_depth2d_array(ll) ||
           air_ll_mentions_unsupported_texture1d(ll, gpupass) ||
           strstr(ll, "texture2d_ms") != NULL ||
           strstr(ll, "texture_buffer") != NULL ||
           strstr(ll, "array_ref<texture3d") != NULL ||
           strstr(ll, "array_ref<texturecube") != NULL ||
           strstr(ll, "array_ref<texture1d") != NULL ||
           /* Phase 16: visible-function tables and references need indirect-call support and stay fail-closed. */
           strstr(ll, "visible_function_table") != NULL ||
           strstr(ll, "visible_function_reference") != NULL ||
           strstr(ll, "MTL_VISIBLE_FN_REF") != NULL;
}

/* Wave 18C (Item 273): metadata-aware live-argument texture scan. The raw strstr guards above cannot tell a
 * live texture argument from an unused one (Apple emits !"air.arg_unused" texture/sampler parameters that have
 * no binding slot) or from dead helper/type names. This scan mirrors the entry-point argument walk already
 * parsed by air_parse_bindings()/nvmtl_air_nir_parse_graphics_bindings(): it skips every argument carrying
 * !"air.arg_unused" and matches only live air.texture arguments by their !"air.arg_type_name". When the
 * entry-point metadata is missing/malformed/unparseable it returns -1 so the caller fails closed on the raw
 * strstr result (never silently bypass malformed IR). */
#define NVMTL_AIR_LIVE_SCAN_3D_CUBE   1
#define NVMTL_AIR_LIVE_SCAN_2D_ARRAY  2
#define NVMTL_AIR_LIVE_SCAN_DEPTH2D   3

typedef struct {
    int  mode;
    int  arg_index;
    char arg_name[64];
    char type_name[128];
} air_live_arg_match;

/* Returns 1 when metadata parsed and a live matching air.texture argument was found (fills *out), 0 when the
 * metadata parsed cleanly and no live matching argument exists, -1 when the entry metadata is missing or
 * malformed (caller must fail closed on the raw strstr pre-filter). */
static int air_scan_live_texture_args(const char *ll, const char *stage_key, int mode,
                                      air_live_arg_match *out);
static void air_format_live_tex_reject(char *buf, size_t buflen, const char *base, int scan,
                                       const air_live_arg_match *m);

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

static _Thread_local int g_strict_selection;

void nvmtl_air_nir_strict_selection_push(void)
{
    g_strict_selection++;
}

void nvmtl_air_nir_strict_selection_pop(void)
{
    if (g_strict_selection > 0) g_strict_selection--;
}

static int nvmtl_air_nir_strict_selected(void)
{
    return g_strict_selection > 0 &&
           !nvmtl_compute_backend_excluded_process(nvmtl_air_nir_progname());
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

int nvmtl_air_nir_textures_selected(const char *tex_env)
{
    return (tex_env && tex_env[0] == '1' && tex_env[1] == '\0') ? 1 : 0;
}

int nvmtl_air_nir_textures_enabled(void)
{
    return nvmtl_air_nir_textures_selected(getenv(NVMTL_AIR_NIR_ENV_TEX));
}

static int phase15_opt_selected(const char *phase15_env, const char *granular_env)
{
    if (granular_env) {
        if (granular_env[0] == '1' && granular_env[1] == '\0')
            return 1;
        if (granular_env[0] == '0' && granular_env[1] == '\0')
            return 0;
    }
    return (phase15_env && phase15_env[0] == '1' && phase15_env[1] == '\0') ? 1 : 0;
}

int nvmtl_air_nir_phase15_selected(const char *phase15_env)
{
    return (phase15_env && phase15_env[0] == '1' && phase15_env[1] == '\0') ? 1 : 0;
}

int nvmtl_air_nir_phase15_enabled(void)
{
    return nvmtl_air_nir_phase15_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15));
}

/* Wave 18C (Item 273) FC graduation: NVMTL_AIR_COMPILER_FC is DEFAULT-ON for AIR-NIR opt-in processes.
 *   - exact "0"  -> 0 (strict kill-switch; still overrides NVMTL_AIR_COMPILER_PHASE15=1)
 *   - exact "1"  -> 1
 *   - unset/empty -> 1 (graduated default)
 *   - any other non-empty value -> fall back to PHASE15 exact "1" (so a typo like "true" alone stays OFF).
 * NVMTL_AIR_COMPILER_GFX_TEX_EXT remains exact-"1" default-OFF. The G1 mirror delegates here. */
int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)
{
    if (fc_env) {
        if (fc_env[0] == '0' && fc_env[1] == '\0')
            return 0;
        if (fc_env[0] == '1' && fc_env[1] == '\0')
            return 1;
        if (fc_env[0] != '\0')
            return (phase15_env && phase15_env[0] == '1' && phase15_env[1] == '\0') ? 1 : 0;
    }
    return 1;
}

int nvmtl_air_nir_fc_enabled(void)
{
    return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_FC));
}

int nvmtl_air_nir_argbuf_selected(const char *phase15_env, const char *argbuf_env)
{
    return phase15_opt_selected(phase15_env, argbuf_env);
}

int nvmtl_air_nir_argbuf_enabled(void)
{
    return nvmtl_air_nir_argbuf_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_ARGBUF));
}

int nvmtl_air_nir_tex3d_selected(const char *phase15_env, const char *tex3d_env)
{
    return phase15_opt_selected(phase15_env, tex3d_env);
}

int nvmtl_air_nir_tex3d_enabled(void)
{
    return nvmtl_air_nir_tex3d_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_TEX3D));
}

int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)
{
    return (gfx_tex_ext_env && gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\0') ? 1 : 0;
}

int nvmtl_air_nir_gfx_tex_ext_enabled(void)
{
    return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||
           nvmtl_air_nir_textures_enabled();
}

uint32_t nvmtl_air_nir_fc_type_from_mtl_datatype(uint32_t mtl_data_type)
{
    /* Exact Metal MTLDataType enum values from <Metal/MTLDataType.h>. */
    switch (mtl_data_type) {
    case 3u:  return NULLARC_AIR_NIR_FC_TYPE_FLOAT;
    case 4u:  return NULLARC_AIR_NIR_FC_TYPE_FLOAT2;
    case 5u:  return NULLARC_AIR_NIR_FC_TYPE_FLOAT3;
    case 6u:  return NULLARC_AIR_NIR_FC_TYPE_FLOAT4;
    case 16u: return NULLARC_AIR_NIR_FC_TYPE_HALF;
    case 17u: return NULLARC_AIR_NIR_FC_TYPE_HALF2;
    case 18u: return NULLARC_AIR_NIR_FC_TYPE_HALF3;
    case 19u: return NULLARC_AIR_NIR_FC_TYPE_HALF4;
    case 29u: return NULLARC_AIR_NIR_FC_TYPE_INT32;
    case 30u: return NULLARC_AIR_NIR_FC_TYPE_INT32X2;
    case 31u: return NULLARC_AIR_NIR_FC_TYPE_INT32X3;
    case 32u: return NULLARC_AIR_NIR_FC_TYPE_INT32X4;
    case 33u: return NULLARC_AIR_NIR_FC_TYPE_UINT32;
    case 34u: return NULLARC_AIR_NIR_FC_TYPE_UINT32X2;
    case 35u: return NULLARC_AIR_NIR_FC_TYPE_UINT32X3;
    case 36u: return NULLARC_AIR_NIR_FC_TYPE_UINT32X4;
    case 37u: return NULLARC_AIR_NIR_FC_TYPE_INT16;
    case 38u: return NULLARC_AIR_NIR_FC_TYPE_INT16X2;
    case 39u: return NULLARC_AIR_NIR_FC_TYPE_INT16X3;
    case 40u: return NULLARC_AIR_NIR_FC_TYPE_INT16X4;
    case 41u: return NULLARC_AIR_NIR_FC_TYPE_UINT16;
    case 42u: return NULLARC_AIR_NIR_FC_TYPE_UINT16X2;
    case 43u: return NULLARC_AIR_NIR_FC_TYPE_UINT16X3;
    case 44u: return NULLARC_AIR_NIR_FC_TYPE_UINT16X4;
    case 45u: return NULLARC_AIR_NIR_FC_TYPE_INT8;
    case 46u: return NULLARC_AIR_NIR_FC_TYPE_INT8X2;
    case 47u: return NULLARC_AIR_NIR_FC_TYPE_INT8X3;
    case 48u: return NULLARC_AIR_NIR_FC_TYPE_INT8X4;
    case 49u: return NULLARC_AIR_NIR_FC_TYPE_UINT8;
    case 50u: return NULLARC_AIR_NIR_FC_TYPE_UINT8X2;
    case 51u: return NULLARC_AIR_NIR_FC_TYPE_UINT8X3;
    case 52u: return NULLARC_AIR_NIR_FC_TYPE_UINT8X4;
    case 53u: return NULLARC_AIR_NIR_FC_TYPE_BOOL;
    case 54u: return NULLARC_AIR_NIR_FC_TYPE_BOOL2;
    case 55u: return NULLARC_AIR_NIR_FC_TYPE_BOOL3;
    case 56u: return NULLARC_AIR_NIR_FC_TYPE_BOOL4;
    case 81u: return NULLARC_AIR_NIR_FC_TYPE_INT64;
    case 85u: return NULLARC_AIR_NIR_FC_TYPE_UINT64;
    default:  return NULLARC_AIR_NIR_FC_TYPE_NONE;
    }
}

uint32_t nvmtl_air_nir_fc_type_bytes(uint32_t fc_type)
{
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_BOOL && fc_type <= NULLARC_AIR_NIR_FC_TYPE_BOOL4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_BOOL + 1u) * 1u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_INT8 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_INT8X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_INT8 + 1u) * 1u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_UINT8 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_UINT8X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_UINT8 + 1u) * 1u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_INT16 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_INT16X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_INT16 + 1u) * 2u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_UINT16 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_UINT16X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_UINT16 + 1u) * 2u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_INT32 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_INT32X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_INT32 + 1u) * 4u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_UINT32 && fc_type <= NULLARC_AIR_NIR_FC_TYPE_UINT32X4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_UINT32 + 1u) * 4u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_HALF && fc_type <= NULLARC_AIR_NIR_FC_TYPE_HALF4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_HALF + 1u) * 2u;
    if (fc_type >= NULLARC_AIR_NIR_FC_TYPE_FLOAT && fc_type <= NULLARC_AIR_NIR_FC_TYPE_FLOAT4)
        return (fc_type - NULLARC_AIR_NIR_FC_TYPE_FLOAT + 1u) * 4u;
    if (fc_type == NULLARC_AIR_NIR_FC_TYPE_INT64 || fc_type == NULLARC_AIR_NIR_FC_TYPE_UINT64)
        return 8u;
    return 0u;
}

int nvmtl_air_nir_fc_marshal_metal(const uint32_t *indices, const uint32_t *mtl_dtypes,
                                   const uint32_t *byte_sizes, const uint8_t *const *payloads,
                                   size_t count, nullarc_air_nir_fc_spec_t *out_specs,
                                   uint32_t max_specs, uint32_t *out_count,
                                   char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (out_count)
        *out_count = 0;
    if (count == 0u)
        return NVMTL_AIR_NIR_OK;
    if (!indices || !mtl_dtypes || !byte_sizes || !payloads || !out_specs || !out_count) {
        set_err(err, err_len, "FC marshal: null argument");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    if (count > NULLARC_AIR_NIR_MAX_FC_SPECS || count > (size_t)max_specs) {
        set_err(err, err_len, "FC marshal: constant count exceeds ABI limit");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    for (size_t i = 0; i < count; i++) {
        const uint32_t ft = nvmtl_air_nir_fc_type_from_mtl_datatype(mtl_dtypes[i]);
        const uint32_t expect = nvmtl_air_nir_fc_type_bytes(ft);
        if (ft == NULLARC_AIR_NIR_FC_TYPE_NONE || expect == 0u ||
            expect > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES) {
            set_err(err, err_len, "FC marshal: unsupported Metal MTLDataType (fail closed)");
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
        if (!payloads[i] || byte_sizes[i] != expect) {
            set_err(err, err_len, "FC marshal: payload pointer missing or byte_size disagrees with type");
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
        for (size_t j = 0; j < i; j++) {
            if (indices[j] == indices[i]) {
                set_err(err, err_len, "FC marshal: duplicate function constant index");
                return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
            }
        }
        nullarc_air_nir_fc_spec_t *dst = &out_specs[i];
        memset(dst, 0, sizeof *dst);
        dst->index = indices[i];
        dst->data_type = ft;
        dst->byte_size = expect;
        memcpy(dst->value, payloads[i], expect);
        if (ft >= NULLARC_AIR_NIR_FC_TYPE_BOOL && ft <= NULLARC_AIR_NIR_FC_TYPE_BOOL4) {
            for (uint32_t b = 0; b < expect; b++)
                dst->value[b] = dst->value[b] ? 1u : 0u;
        }
    }
    *out_count = (uint32_t)count;
    return NVMTL_AIR_NIR_OK;
}

static int validate_fc_specs_arg(const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                 char *err, size_t err_len)
{
    if (fc_spec_count == 0u)
        return NVMTL_AIR_NIR_OK;
    if (!fc_specs || fc_spec_count > NULLARC_AIR_NIR_MAX_FC_SPECS) {
        set_err(err, err_len, "AIR function constant spec table is null or exceeds ABI limit (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    for (uint32_t i = 0; i < fc_spec_count; i++) {
        const nullarc_air_nir_fc_spec_t *s = &fc_specs[i];
        if (s->reserved != 0u || s->byte_size == 0u || s->byte_size > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES) {
            set_err(err, err_len, "AIR function constant spec entry has invalid reserved/byte_size (fail closed)");
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
        if (s->data_type != NULLARC_AIR_NIR_FC_TYPE_NONE) {
            const uint32_t expect = nvmtl_air_nir_fc_type_bytes(s->data_type);
            if (expect == 0u || expect != s->byte_size) {
                set_err(err, err_len, "AIR function constant spec data_type/byte_size mismatch (fail closed)");
                return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
            }
        }
        for (uint32_t j = 0; j < i; j++) {
            if (fc_specs[j].index == s->index) {
                set_err(err, err_len, "AIR function constant spec contains duplicate index (fail closed)");
                return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
            }
        }
    }
    return NVMTL_AIR_NIR_OK;
}

const char *nvmtl_air_nir_dylib_path(void)
{
    const char *p = getenv(NVMTL_AIR_NIR_ENV_DYLIB);
    return (p && p[0]) ? p : NVMTL_AIR_NIR_BUNDLE_DYLIB;
}

static int loader_has_explicit_path(void)
{
    const char *p = getenv(NVMTL_AIR_NIR_ENV_DYLIB);
    return p && p[0];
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

void nvmtl_air_nir_note_dispatch(uint32_t count)
{
    if (!count)
        return;
    pthread_mutex_lock(&g_loader.lock);
    g_loader.tel.dispatches_air_nir += count;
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
    g_loader.gfx_probe_state = 0;
    g_loader.gfx_version = NULL;
    g_loader.gfx_compile = NULL;
    g_loader.gfx_result_free = NULL;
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
_Static_assert(sizeof(nullarc_gfx_abi_version_fn) == sizeof(void *), "function and data pointer sizes differ");
_Static_assert(sizeof(nullarc_gfx_compile_fn) == sizeof(void *), "function and data pointer sizes differ");
_Static_assert(sizeof(nullarc_gfx_result_free_fn) == sizeof(void *), "function and data pointer sizes differ");

/* Open and verify the dylib. Caller holds g_loader.lock. Returns NVMTL_AIR_NIR_OK on a usable handle. On failure
 * the telemetry counters are already updated and err holds the reason. */
static int loader_ensure_locked(const char *path, char *err, size_t err_len)
{
    if (g_loader.handle && strcmp(g_loader.path, path) == 0)
        return NVMTL_AIR_NIR_OK;

    /* A different path requested: unload the previous handle first. */
    if (g_loader.handle)
        loader_unload_locked();

    const char *candidates[3] = { path, NVMTL_AIR_NIR_DEFAULT_DYLIB, NVMTL_AIR_NIR_LEGACY_DYLIB };
    const size_t candidate_count = loader_has_explicit_path() ? 1u : 3u;
    void *h = NULL;
    const char *de = NULL;
    const char *loaded_path = path;
    char last_error[512] = {0};
    dlerror();
    h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    de = dlerror();
    if (!h)
        snprintf(last_error, sizeof last_error, "%s", de ? de : "unknown error");
    for (size_t i = 1u; !h && i < candidate_count; i++) {
        if (strcmp(candidates[i], candidates[i - 1u]) == 0)
            continue;
        dlerror();
        h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        de = dlerror();
        if (h) {
            loaded_path = candidates[i];
            break;
        }
        snprintf(last_error, sizeof last_error, "%s", de ? de : "unknown error");
    }
    if (!h) {
        g_loader.tel.dlopen_failures++;
        g_loader.tel.fallbacks++;
        char buf[512];
        snprintf(buf, sizeof buf, "dlopen failed for canonical compiler paths: %s", last_error);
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
    snprintf(g_loader.path, sizeof g_loader.path, "%s", loaded_path);
    g_loader.version = version;
    g_loader.compile = compile;
    g_loader.result_free = result_free;
    g_loader.tel.dlopen_ok++;
    return NVMTL_AIR_NIR_OK;
}

/* ---- Stage 3 Phase 16 disk ISA cache glue (all helpers require g_loader.lock) ---- */

static nvmtl_air_nir_isa_cache_t *loader_cache_ensure_locked(void)
{
    if (!nvmtl_air_nir_cache_enabled())
        return NULL;
    nvmtl_air_nir_isa_cache_config_t cfg;
    if (!nvmtl_air_nir_isa_cache_config_from_env(&cfg))
        return NULL;
    const int same = g_loader.isa_cache && strcmp(g_loader.isa_cache_dir, cfg.dir) == 0 &&
                     g_loader.isa_cache_max_bytes == cfg.max_bytes &&
                     g_loader.isa_cache_max_entries == cfg.max_entries;
    if (same && g_loader.isa_cache_state == 1)
        return g_loader.isa_cache;
    if (same && g_loader.isa_cache_state == -1)
        return NULL;
    if (g_loader.isa_cache) {
        nvmtl_air_nir_isa_cache_close(g_loader.isa_cache);
        g_loader.isa_cache = NULL;
    }
    snprintf(g_loader.isa_cache_dir, sizeof g_loader.isa_cache_dir, "%s", cfg.dir);
    g_loader.isa_cache_max_bytes = cfg.max_bytes;
    g_loader.isa_cache_max_entries = cfg.max_entries;
    g_loader.isa_cache_state = 0;
    nvmtl_air_nir_isa_cache_t *c = NULL;
    if (nvmtl_air_nir_isa_cache_open(&cfg, &c) == NVMTL_ISA_OK) {
        g_loader.isa_cache = c;
        g_loader.isa_cache_state = 1;
        return c;
    }
    g_loader.isa_cache_state = -1;
    return NULL;
}

static uint32_t loader_cache_ext_flags(int allow_fc, int allow_argbuf, int allow_tex3d)
{
    uint32_t e = 0u;
    if (allow_fc) e |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
    if (allow_argbuf) e |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF;
    if (allow_tex3d) e |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D;
    return e;
}

/* Build the key preimage for the currently loaded dylib. Returns 1 on success. */
static int loader_build_cache_meta_locked(const char *ll, uint32_t abi_version, uint32_t stage,
                                          uint32_t request_flags, uint32_t ext_flags,
                                          uint32_t allow_textures, const uint32_t tg[3],
                                          const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                          const char *fc_spec_str, uint32_t gfx_binding_opts,
                                          nvmtl_isa_entry_meta_t *meta)
{
    uint8_t dfp[32];
    const char *path = g_loader.path[0] ? g_loader.path : nvmtl_air_nir_dylib_path();
    if (nvmtl_air_nir_cache_dylib_fingerprint(path, NVMTL_AIR_NIR_CACHE_COMPILER_TAG, dfp) != 0)
        return 0;
    nvmtl_air_nir_cache_id_t id;
    memset(&id, 0, sizeof id);
    id.ll = ll;
    id.ll_len = ll ? strlen(ll) : 0u;
    id.abi_version = abi_version;
    id.stage = stage;
    id.wave_size = 32u;
    id.request_flags = request_flags;
    id.ext_flags = ext_flags;
    id.allow_textures = allow_textures;
    if (tg) {
        id.tg[0] = tg[0];
        id.tg[1] = tg[1];
        id.tg[2] = tg[2];
    }
    id.fc_specs = fc_specs;
    id.fc_spec_count = fc_spec_count;
    id.fc_spec_str = fc_spec_str;
    id.gfx_binding_opts = gfx_binding_opts;
    id.dylib_fingerprint = dfp;
    return nvmtl_air_nir_cache_build_meta(&id, meta) == NVMTL_ISA_OK;
}

/* Re-run the compute ABI/PM4 sanity gate over a cache-hit result. Returns 1 when the entry must be rejected. */
static int loader_cache_validate_compute(const nvmtl_air_nir_compiled *c, const uint32_t tg[3])
{
    if (!c || !c->isa || c->isa_bytes == 0u || (c->isa_bytes % 4u) != 0u || c->wave_size != 32u)
        return 1;
    const uint32_t *words = (const uint32_t *)(const void *)c->isa;
    if (words[c->isa_bytes / 4u - 1u] != NVMTL_GFX11_S_ENDPGM)
        return 1;
    uint32_t desc_slots = 0u;
    for (uint32_t i = 0; i < c->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++)
        if (c->arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE)
            desc_slots++;
    if (c->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || c->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
        c->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS || desc_slots > 1u)
        return 1;
    if (c->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && c->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        return 1;
    const uint32_t want_arg_ud = 2u + (desc_slots ? 2u : 0u);
    if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE &&
        (c->user_sgpr_count != want_arg_ud || c->arg_buffer_bytes == 0u ||
         c->arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
         (c->arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u))
        return 1;
    if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT &&
        (c->user_sgpr_count == 0u || c->user_sgpr_count > NULLARC_AIR_NIR_MAX_USER_DATA))
        return 1;
    if (tg && (c->tg[0] != tg[0] || c->tg[1] != tg[1] || c->tg[2] != tg[2]))
        return 1;
    return 0;
}

/* Re-run the graphics ABI/GFX11 sanity gate over a cache-hit result. Returns 1 when the entry must be rejected. */
static int loader_cache_validate_graphics(const nullarc_air_nir_graphics_result_t *r, uint32_t stage,
                                          const nvmtl_air_nir_gfx_layout_limits *limits)
{
    if (!r || !r->isa || r->isa_bytes == 0u || (r->isa_bytes % 4u) != 0u || r->wave_size != 32u)
        return 1;
    const uint32_t *words = (const uint32_t *)(const void *)r->isa;
    if (words[r->isa_bytes / 4u - 1u] != NVMTL_GFX11_S_ENDPGM)
        return 1;
    if (r->struct_size != (uint32_t)sizeof *r || r->abi_version != NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION)
        return 1;
    if (r->stage != stage || r->reason != NULLARC_AIR_NIR_GFX_REASON_OK)
        return 1;
    if (r->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || r->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
        r->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS)
        return 1;
    if (r->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && r->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        return 1;
    if (r->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE &&
        (r->arg_buffer_bytes == 0u || r->arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
         (r->arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u))
        return 1;
    /* Wave 10: full GFX11 graphics binding layout + hardware invariant contract (multi-buffer / inline scalar /
     * multi-texture Set-0 desc table). */
    if (nvmtl_air_nir_gfx_layout_validate(r, limits, NULL, NULL, 0) != 0)
        return 1;
    return 0;
}

int nvmtl_air_nir_compile(const char *ll, const nvmtl_air_nir_opts *opts, nvmtl_air_nir_compiled *out,
                          char *err, size_t err_len)
{
    return nvmtl_air_nir_compile_ex(ll, opts, NULL, 0u, NULL, out, err, err_len);
}

int nvmtl_air_nir_compile_ex(const char *ll, const nvmtl_air_nir_opts *opts,
                             const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                             const char *fc_spec_str, nvmtl_air_nir_compiled *out,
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
     * side effect in this function. The explicit Item 318 strict scope selects the same
     * native compiler without changing the default gates. */
    if (!nvmtl_air_nir_enabled()) {
        if (!nvmtl_air_nir_strict_selected()) {
            set_err(err, err_len, "AIR compiler not selected (default SPIR-V/RADV path)");
            set_compile_diag(out, "AIR compiler not selected (default SPIR-V/RADV path)");
            return NVMTL_AIR_NIR_ERR_NOT_SELECTED;
        }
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
    const int allow_fc = nvmtl_air_nir_fc_enabled();
    const int allow_argbuf = nvmtl_air_nir_argbuf_enabled();
    const int allow_tex3d = nvmtl_air_nir_tex3d_enabled();
    const int allow_tex = nvmtl_air_nir_textures_enabled() || allow_tex3d;
    const int has_fc_input = (fc_spec_count > 0u) || (fc_spec_str && fc_spec_str[0] != '\0');

    if ((opts->flags & ~NVMTL_AIR_NIR_FLAG_TEXTURE) != 0u ||
        ((opts->flags & NVMTL_AIR_NIR_FLAG_TEXTURE) != 0u && !allow_tex)) {
        /* Indirect dispatch (always) and texture/sampler shaders (by default when NVMTL_AIR_COMPILER_TEX!=1
         * and Phase 15 TEX3D is off) fail closed and fall back to SPIR-V/P2 without incrementing
         * compile_failures. Checked before any dylib load so non-compilable shapes cost no work. */
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR compiler refuses texture/sampler or indirect dispatch (fail closed)");
        set_compile_diag(out, "AIR compiler refuses texture/sampler or indirect dispatch (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* The front end can lower texture2d_array descriptors for offline/static analysis; at runtime they are
     * only admitted when NVMTL_AIR_COMPILER_TEX=1 (or Phase 15 TEX3D) is set. Otherwise refuse live 2D-array
     * arguments fail-closed before dlopen; unused !"air.arg_unused" 2D-array arguments have no binding slot
     * and are skipped (malformed/missing metadata fails closed on the raw substring). */
    if (strstr(ll, "texture2d_array") != NULL && !allow_tex) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, "!air.kernel", NVMTL_AIR_LIVE_SCAN_2D_ARRAY, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(msg, sizeof msg,
                                       "AIR texture2d_array descriptors are not supported at runtime (fail closed)",
                                       scan, &m);
            g_loader.tel.unsupported_fallbacks++;
            g_loader.tel.fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            set_err(err, err_len, msg);
            set_compile_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 18: live depth2d descriptors stay fail-closed without the texture opt-in (NVMTL_AIR_COMPILER_TEX=1
     * or Phase 15 TEX3D=1); unused !"air.arg_unused" depth2d arguments are skipped. */
    if (air_ll_mentions_depth2d_descriptor(ll) && !allow_tex) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, "!air.kernel", NVMTL_AIR_LIVE_SCAN_DEPTH2D, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(msg, sizeof msg,
                                       "AIR depth2d descriptors are not supported at runtime (fail closed)",
                                       scan, &m);
            g_loader.tel.unsupported_fallbacks++;
            g_loader.tel.fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            set_err(err, err_len, msg);
            set_compile_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 13/15: live texture3d/texturecube arguments stay strictly fail-closed by default; opt-in via
     * NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1. Unused !"air.arg_unused" 3D/cube arguments
     * have no binding slot and are skipped; malformed/missing metadata fails closed on the raw substring. */
    if (air_ll_mentions_3d_or_cube_texture(ll) && !allow_tex3d) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, "!air.kernel", NVMTL_AIR_LIVE_SCAN_3D_CUBE, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(msg, sizeof msg,
                                       "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)",
                                       scan, &m);
            g_loader.tel.unsupported_fallbacks++;
            g_loader.tel.fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            set_err(err, err_len, msg);
            set_compile_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 13/15: array_ref texture handles stay strictly fail-closed by default; opt-in via
     * NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1. */
    if (air_ll_mentions_array_ref_texture(ll) && !allow_tex3d) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR array_ref texture descriptors are not supported at runtime (fail closed)");
        set_compile_diag(out, "AIR array_ref texture descriptors are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Wave 18C FC graduation: function constants are default-ON for AIR-NIR opt-in processes; the exact
     * NVMTL_AIR_COMPILER_FC=0 kill-switch (which overrides PHASE15=1) keeps this pre-dlopen refusal. */
    if ((air_ll_mentions_function_constants(ll) || has_fc_input) && !allow_fc) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR function constants are not supported at runtime (fail closed)");
        set_compile_diag(out, "AIR function constants are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Wave 18B (Item 272): unsupported FC types (double/struct/array/matrix) fail closed pre-dlopen with a
     * deterministic diagnostic instead of being silently mis-encoded or reported as a compiler failure. */
    if (air_ll_mentions_function_constants(ll)) {
        char fc_type_err[NULLARC_AIR_NIR_DIAG_MAX] = {0};
        if (!air_fc_metadata_types_supported(ll, fc_type_err, sizeof fc_type_err)) {
            g_loader.tel.unsupported_fallbacks++;
            g_loader.tel.fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            set_err(err, err_len, fc_type_err);
            set_compile_diag(out, fc_type_err);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    if (fc_spec_count > 0u) {
        char fc_err[NULLARC_AIR_NIR_DIAG_MAX] = {0};
        if (validate_fc_specs_arg(fc_specs, fc_spec_count, fc_err, sizeof fc_err) != NVMTL_AIR_NIR_OK) {
            g_loader.tel.unsupported_fallbacks++;
            g_loader.tel.fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            set_err(err, err_len, fc_err);
            set_compile_diag(out, fc_err);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 14/15: AIR argument buffer / bindless descriptor structs stay strictly fail-closed by default;
     * opt-in via NVMTL_AIR_COMPILER_ARGBUF=1 or NVMTL_AIR_COMPILER_PHASE15=1. */
    if (air_ll_mentions_argument_buffer(ll) && !allow_argbuf) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len,
                "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)");
        set_compile_diag(out,
                         "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Phase 14/15: newly lowered graphics outputs stay fail-closed if they somehow appear in a compute request. */
    if (air_ll_mentions_unverified_gfx_outputs(ll)) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR unverified graphics outputs are not supported at runtime (fail closed)");
        set_compile_diag(out, "AIR unverified graphics outputs are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Phase 15: features not lowered by the dylib compiler (raytracing, mesh/object, tessellation, unsupported
     * texture shapes) ALWAYS stay fail-closed pre-dlopen even when Phase 15 opt-in flags are active. */
    if (air_ll_mentions_unsupported_runtime_feature(ll, 0)) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        set_err(err, err_len, "AIR module uses an unsupported runtime feature (fail closed)");
        set_compile_diag(out, "AIR module uses an unsupported runtime feature (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }

    const char *path = nvmtl_air_nir_dylib_path();
    int st = loader_ensure_locked(path, err, err_len);
    if (st != NVMTL_AIR_NIR_OK) {
        set_compile_diag(out, (err && err_len && err[0]) ? err : "dylib load/ABI verification failed");
        pthread_mutex_unlock(&g_loader.lock);
        return st;
    }

    /* Stage 3 Phase 16: disk ISA cache warm-start. The dylib is loaded and ABI-verified above so a cache hit
     * still counts as a usable compiler (dlopen_ok) and never bypasses the fail-closed opt-in gates. */
    nvmtl_isa_entry_meta_t cache_meta;
    memset(&cache_meta, 0, sizeof cache_meta);
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    const uint32_t cache_ext_flags = loader_cache_ext_flags(allow_fc, allow_argbuf, allow_tex3d);
    if (loader_build_cache_meta_locked(ll, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, opts->flags,
                                       cache_ext_flags, allow_tex ? 1u : 0u, opts->tg, fc_specs,
                                       fc_spec_count, fc_spec_str, 0u, &cache_meta)) {
        cache = loader_cache_ensure_locked();
    }
    if (cache) {
        nvmtl_air_nir_compiled cached;
        memset(&cached, 0, sizeof cached);
        const nvmtl_isa_status_t cst = nvmtl_air_nir_isa_cache_get_compute(cache, &cache_meta, &cached);
        if (cst == NVMTL_ISA_OK) {
            if (!loader_cache_validate_compute(&cached, opts->tg) &&
                !(allow_argbuf && air_ll_mentions_argument_buffer(ll) && !cached.layout_valid)) {
                *out = cached;
                g_loader.tel.hits++;
                g_loader.tel.cache_hits++;
                pthread_mutex_unlock(&g_loader.lock);
                return NVMTL_AIR_NIR_OK;
            }
            /* Cache entry failed re-validation: reject it, then fall through to a fresh compile. */
            free(cached.isa);
            g_loader.tel.cache_corrupt_rejects++;
        } else if (cst == NVMTL_ISA_ERR_MISS) {
            g_loader.tel.cache_misses++;
        } else if (cst == NVMTL_ISA_ERR_CORRUPT || cst == NVMTL_ISA_ERR_VERSION ||
                   cst == NVMTL_ISA_ERR_INVARIANT || cst == NVMTL_ISA_ERR_OVERSIZE ||
                   cst == NVMTL_ISA_ERR_SYMLINK) {
            g_loader.tel.cache_corrupt_rejects++;
        }
        /* Any other status (I/O, OOM) degrades silently to the normal compile path. */
    }

    nullarc_air_nir_result res;
    memset(&res, 0, sizeof res);
    int rc;
    if (has_fc_input) {
        nullarc_air_nir_opts_ex dopts_ex;
        memset(&dopts_ex, 0, sizeof dopts_ex);
        dopts_ex.base.struct_size = (uint32_t)sizeof dopts_ex;
        dopts_ex.base.stage = 1u;
        dopts_ex.base.wave_size = 32u;
        dopts_ex.base.tg[0] = opts->tg[0];
        dopts_ex.base.tg[1] = opts->tg[1];
        dopts_ex.base.tg[2] = opts->tg[2];
        dopts_ex.base.flags = allow_tex ? NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES : 0u;
        if (allow_fc) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
        if (allow_argbuf) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF;
        if (allow_tex3d) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D;
        dopts_ex.fc_spec_count = fc_spec_count;
        dopts_ex.fc_specs = fc_specs;
        dopts_ex.fc_spec_str = fc_spec_str;
        rc = g_loader.compile(ll, &dopts_ex.base, &res);
    } else {
        nullarc_air_nir_opts dopts;
        memset(&dopts, 0, sizeof dopts);
        dopts.struct_size = (uint32_t)sizeof dopts;
        dopts.stage = 1u;
        dopts.wave_size = 32u;
        dopts.tg[0] = opts->tg[0];
        dopts.tg[1] = opts->tg[1];
        dopts.tg[2] = opts->tg[2];
        dopts.flags = allow_tex ? NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES : 0u;
        rc = g_loader.compile(ll, &dopts, &res);
    }
    if (rc != NULLARC_AIR_NIR_OK) {
        /* Intentional capability refusal (NULLARC_AIR_NIR_ERR_UNSUPPORTED, e.g. AIR texture/sampler or
         * unimplemented construct) is a clean fail-closed fallback, NOT a compiler failure. Only unexpected
         * compiler/parse/NIR/ACO failures increment compile_failures. */
        const int is_unsupported =
            (rc == NULLARC_AIR_NIR_ERR_UNSUPPORTED) ||
            (rc == NULLARC_AIR_NIR_ERR_NO_KERNEL &&
             (strstr(res.diagnostic, "is an AIR texture") != NULL ||
              strstr(res.diagnostic, "is an AIR sampler") != NULL ||
              strstr(res.diagnostic, "is an AIR imageblock") != NULL)) ||
            (rc == NULLARC_AIR_NIR_ERR_PARSE &&
             (strstr(res.diagnostic, "NULLARC_AIR_FC_SPEC") != NULL ||
              strstr(res.diagnostic, "function constant") != NULL));
        if (is_unsupported)
            g_loader.tel.unsupported_fallbacks++;
        else
            g_loader.tel.compile_failures++;
        g_loader.tel.fallbacks++;
        if (err && err_len) {
            if (res.diagnostic[0]) set_err(err, err_len, res.diagnostic);
            else set_err(err, err_len, "AIR -> NIR -> ACO compilation refused");
        }
        set_compile_diag(out, res.diagnostic[0] ? res.diagnostic : "AIR -> NIR -> ACO compilation refused");
        g_loader.result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return is_unsupported ? NVMTL_AIR_NIR_ERR_UNSUPPORTED : NVMTL_AIR_NIR_ERR_COMPILE;
    }

    /* Check if the compiled result declares an opt-in Set-0 T#/S# descriptor table slot. */
    uint32_t desc_table_sgpr = NVMTL_AIR_NIR_SGPR_NONE;
    uint32_t has_desc_slot = 0u;
    for (uint32_t i = 0; i < res.n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        if (res.arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
            has_desc_slot++;
            desc_table_sgpr = res.arg_slots[i].offset;
        }
    }

    /* Re-verify every field the PM4 layer depends on; a malformed/truncated result falls back, never executes. */
    const uint32_t *words = (const uint32_t *)(const void *)res.isa;
    const uint32_t want_arg_ud = 2u + (has_desc_slot ? 2u : 0u);
    int bad = 0;
    if (res.struct_size != (uint32_t)sizeof res || res.abi_version != NULLARC_AIR_NIR_ABI_VERSION)
        bad = 1;
    else if (!res.isa || res.isa_bytes == 0 || (res.isa_bytes % 4u) != 0 || res.wave_size != 32u)
        bad = 1;
    else if ((res.isa_bytes / 4u) > 0 && words[res.isa_bytes / 4u - 1u] != NVMTL_GFX11_S_ENDPGM)
        bad = 1;
    else if (res.n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || res.n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
             res.n_scalars > NULLARC_AIR_NIR_MAX_SCALARS || has_desc_slot > 1u)
        bad = 1;
    else if (res.arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && res.arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        bad = 1;
    else if (res.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE &&
             (res.user_sgpr_count != want_arg_ud || res.arg_buffer_bytes == 0u ||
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
    out->has_textures = has_desc_slot ? 1u : 0u;
    out->desc_table_sgpr_offset = desc_table_sgpr;
    memcpy(out->arg_slots, res.arg_slots, sizeof out->arg_slots);
    memcpy(out->diagnostic, res.diagnostic, sizeof out->diagnostic);

    /* Parse the AIR metadata binding map; a mismatch leaves layout_valid == 0 so the driver falls back. */
    (void)air_parse_bindings(ll, allow_tex, allow_argbuf, allow_tex3d, out);

    /* Phase 15 fail-closed binding gate: when argument buffers are active and binding parsing fails (e.g.
     * out-of-range Metal binding index >= NULLARC_AIR_NIR_MAX_BUFFERS), fail closed cleanly to SPIR-V rather
     * than handing back a broken layout. */
    if (allow_argbuf && air_ll_mentions_argument_buffer(ll) && !out->layout_valid) {
        g_loader.tel.unsupported_fallbacks++;
        g_loader.tel.fallbacks++;
        set_err(err, err_len, "AIR argument buffer binding layout is out of range or invalid (fail closed)");
        set_compile_diag(out, "AIR argument buffer binding layout is out of range or invalid (fail closed)");
        out->isa = NULL;
        out->isa_bytes = 0;
        g_loader.result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }

    /* Transfer ISA ownership to `out` before the dylib's free clears the result. */
    res.isa = NULL;
    res.isa_bytes = 0;
    g_loader.result_free(&res);

    /* Stage 3 Phase 16: persist the freshly compiled result atomically (best-effort; never fails the compile). */
    if (cache && nvmtl_air_nir_isa_cache_put_compute(cache, &cache_meta, out) == NVMTL_ISA_OK)
        g_loader.tel.cache_stores++;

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

/* ---- AIR metadata binding-map parser --------------------------------------------------------------------------
 *
 * The dylib returns the compiled layout in metadata order; it names each slot by kind/index but not by the
 * Metal [[buffer(N)]] index the driver binds. The AIR text itself carries that as `air.location_index` on
 * `air.buffer` arguments. This parser mirrors the front end's `!air.kernel` argument walk (metadata order, only
 * the buffer/scalar arguments that occupy layout slots), fills the binding map and fails closed (layout_valid
 * stays 0) on any metadata that does not agree exactly with the compiled slot list. */

static const char *air_mem_find(const char *s, size_t n, const char *needle)
{
    const size_t m = strlen(needle);
    if (!s || !m || n < m)
        return NULL;
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(s + i, needle, m) == 0)
            return s + i;
    return NULL;
}

static int air_has_token(const char *s, size_t n, const char *key)
{
    char pat[96];
    snprintf(pat, sizeof pat, "!\"%s\"", key);
    return air_mem_find(s, n, pat) != NULL;
}

/* Parse `!"key", i32 <value>` within [s, s+n). Returns 1 parsed, 0 key absent, -1 key present but not i32. */
static int air_meta_get_i32(const char *s, size_t n, const char *key, int *out)
{
    char pat[96];
    snprintf(pat, sizeof pat, "!\"%s\", i32 ", key);
    const char *p = air_mem_find(s, n, pat);
    if (!p) {
        if (air_has_token(s, n, key))
            return -1;
        return 0;
    }
    p += strlen(pat);
    const char *end = s + n;
    int neg = 0, any = 0;
    long v = 0;
    if (p < end && *p == '-') { neg = 1; p++; }
    while (p < end && *p >= '0' && *p <= '9') {
        any = 1;
        if (v < 100000000L) v = v * 10 + (*p - '0');
        p++;
    }
    if (!any || p < end) {
        /* allow trailing whitespace only; anything else is not a plain integer */
        const char *q = p;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (!any || (q < end && *q != ',' && *q != '}'))
            return -1;
    }
    *out = (int)(neg ? -v : v);
    return 1;
}

/* Find the metadata definition line for `id` (e.g. "!13") that has `=`. */
static const char *air_find_meta_line(const char *ll, const char *id, size_t *out_len)
{
    const size_t idlen = strlen(id);
    const char *p = ll;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        const size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= idlen && memcmp(p, id, idlen) == 0) {
            size_t k = idlen;
            while (k < len && (p[k] == ' ' || p[k] == '\t')) k++;
            if (k < len && p[k] == '=') {
                if (out_len) *out_len = len;
                return p;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

/* Read the next `!<digits>` reference between *pp and end. Copies the leading '!' too. */
static int air_next_ref(const char **pp, const char *end, char *out, size_t outsz)
{
    const char *p = *pp;
    while (p < end) {
        if (*p == '!' && p + 1 < end && isdigit((unsigned char)p[1])) {
            const char *q = p + 1;
            while (q < end && isdigit((unsigned char)*q)) q++;
            const size_t digits = (size_t)(q - (p + 1));
            if (digits + 1u < outsz) {
                out[0] = '!';
                memcpy(out + 1, p + 1, digits);
                out[1 + digits] = 0;
                *pp = q;
                return 1;
            }
        }
        p++;
    }
    return 0;
}

typedef struct {
    int loc;
    int size;
    int align;
} air_parsed_arg;

static int air_parse_bindings(const char *ll, int allow_tex, int allow_argbuf, int allow_tex3d,
                              nvmtl_air_nir_compiled *out)
{
    if (!ll || !out)
        return 0;
    size_t klen = 0;
    const char *kl = air_find_meta_line(ll, "!air.kernel", &klen);
    if (!kl)
        return 0;
    const char *eq = memchr(kl, '=', klen);
    if (!eq)
        return 0;
    const char *p = eq + 1, *end = kl + klen;
    char ref[48];
    if (!air_next_ref(&p, end, ref, sizeof ref))
        return 0;

    size_t elen = 0;
    const char *ent = air_find_meta_line(ll, ref, &elen);
    if (!ent)
        return 0;
    eq = memchr(ent, '=', elen);
    if (!eq)
        return 0;
    p = eq + 1; end = ent + elen;
    char args_id[48];
    args_id[0] = 0;
    while (air_next_ref(&p, end, ref, sizeof ref)) {
        size_t nlen = 0;
        const char *nl_line = air_find_meta_line(ll, ref, &nlen);
        if (!nl_line)
            return 0;
        const char *c = memchr(nl_line, '=', nlen);
        if (!c)
            return 0;
        c++;
        const char *cend = nl_line + nlen;
        while (c < cend && (*c == ' ' || *c == '\t')) c++;
        if (c + 1 < cend && c[0] == '!' && c[1] == '{') {
            const char *q = c + 2;
            char tmp[48];
            if (air_next_ref(&q, cend, tmp, sizeof tmp)) {
                if (args_id[0])
                    return 0;   /* two non-empty ref lists: ambiguous */
                snprintf(args_id, sizeof args_id, "%s", ref);
            }
        }
    }
    if (!args_id[0])
        return 0;

    size_t alen = 0;
    const char *al = air_find_meta_line(ll, args_id, &alen);
    if (!al)
        return 0;
    eq = memchr(al, '=', alen);
    if (!eq)
        return 0;
    p = eq + 1; end = al + alen;

    air_parsed_arg bufs[NULLARC_AIR_NIR_MAX_BUFFERS];
    air_parsed_arg scs[NULLARC_AIR_NIR_MAX_SCALARS];
    nvmtl_air_nir_tex_slot texs[NVMTL_AIR_NIR_MAX_TEX_SLOTS];
    memset(bufs, 0, sizeof bufs);
    memset(scs, 0, sizeof scs);
    memset(texs, 0, sizeof texs);
    uint32_t nb = 0, ns = 0, nseq = 0, nt = 0, nsamp = 0, ntslots = 0;
    uint32_t next_loc = 0;
    uint32_t has_argbuf = 0u, argbuf_mask = 0u, has_tex3d_or_cube = 0u;
    uint8_t seq_kind[NULLARC_AIR_NIR_MAX_SLOTS];
    uint32_t seq_idx[NULLARC_AIR_NIR_MAX_SLOTS];

    while (air_next_ref(&p, end, ref, sizeof ref)) {
        size_t nlen = 0;
        const char *node = air_find_meta_line(ll, ref, &nlen);
        if (!node)
            return 0;
        const char *c = memchr(node, '=', nlen);
        if (!c)
            return 0;
        c++;
        const char *cend = node + nlen;
        const size_t clen = (size_t)(cend - c);

        const int is_unused = air_has_token(c, clen, "air.arg_unused");
        if (air_has_token(c, clen, "air.imageblock")) {
            if (is_unused)
                continue;
            return 0;   /* imageblocks are never AIR-encodable */
        }

        int is_tex = air_has_token(c, clen, "air.texture");
        int is_samp = air_has_token(c, clen, "air.sampler");
        int is_indirect_buf = allow_argbuf && (air_has_token(c, clen, "air.indirect_buffer") ||
                                               air_has_token(c, clen, "air.indirect_constant"));
        int is_buf = air_has_token(c, clen, "air.buffer") || is_indirect_buf;
        int is_sysval =
            air_has_token(c, clen, "air.thread_position_in_threadgroup") ||
            air_has_token(c, clen, "air.threads_per_threadgroup") ||
            air_has_token(c, clen, "air.threadgroup_position_in_grid") ||
            air_has_token(c, clen, "air.thread_position_in_grid") ||
            air_has_token(c, clen, "air.thread_index_in_threadgroup") ||
            air_has_token(c, clen, "air.thread_index_in_simdgroup") ||
            air_has_token(c, clen, "air.simdgroup_index_in_threadgroup") ||
            air_has_token(c, clen, "air.threads_per_simdgroup") ||
            air_has_token(c, clen, "air.simdgroups_per_threadgroup") ||
            air_has_token(c, clen, "air.threadgroups_per_grid") ||
            air_has_token(c, clen, "air.threads_per_grid");

        int loc = -1;
        int has_loc = air_has_token(c, clen, "air.location_index");
        if (has_loc) {
            if (air_meta_get_i32(c, clen, "air.location_index", &loc) != 1 || loc < 0)
                return 0;
        }
        if (is_tex || is_samp) {
            if (is_unused)
                continue;
            if (is_tex) {
                const int is_array_ref = air_mem_find(c, clen, "array_ref") != NULL;
                if (is_array_ref) {
                    const int ok2d = air_mem_find(c, clen, "array_ref<texture2d<") != NULL;
                    const int ok2da = air_mem_find(c, clen, "array_ref<texture2d_array<") != NULL;
                    if (!allow_tex3d || !(ok2d || ok2da))
                        return 0;
                    /* Mirrors AIR_ARG_TEXTURE_ARRAY_REF: lowered as a 64-bit buffer BDA slot. */
                    if (nb >= NULLARC_AIR_NIR_MAX_BUFFERS || nseq >= NULLARC_AIR_NIR_MAX_SLOTS)
                        return 0;
                    if (loc < 0) loc = (int)next_loc;
                    next_loc = (uint32_t)loc + 1u;
                    bufs[nb].loc = loc;
                    bufs[nb].size = 8;
                    bufs[nb].align = 8;
                    seq_kind[nseq] = NULLARC_AIR_NIR_SLOT_BUFFER;
                    seq_idx[nseq] = nb;
                    nseq++;
                    nb++;
                    continue;
                }
            }
            if (!out->has_textures || ntslots >= NVMTL_AIR_NIR_MAX_TEX_SLOTS)
                return 0;
            if (is_tex) {
                /* Plain 2D textures are always accepted; 2D-array with TEX=1; 3D and cube with
                 * Phase 15 TEX3D=1 / PHASE15=1; depth2d only with TEX opt-in (Phase 18 kind). Every
                 * other texture shape fails closed. */
                const int is_array = air_mem_find(c, clen, "texture2d_array") != NULL;
                const int is_3d = air_mem_find(c, clen, "texture3d") != NULL;
                const int is_cube = air_mem_find(c, clen, "texturecube") != NULL;
                const int is_depth = air_mem_find(c, clen, "depth2d") != NULL;
                if (air_mem_find(c, clen, "texturecube_array") || air_mem_find(c, clen, "depthcube") ||
                    air_mem_find(c, clen, "depth2d_array") ||
                    air_mem_find(c, clen, "texture1d") || air_mem_find(c, clen, "texture2d_ms") ||
                    air_mem_find(c, clen, "texture_buffer"))
                    return 0;
                if (is_array && !allow_tex)
                    return 0;
                if (is_depth && !allow_tex)
                    return 0;
                if ((is_3d || is_cube) && !allow_tex3d)
                    return 0;
                if (is_3d) {
                    texs[ntslots].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D;
                    has_tex3d_or_cube = 1u;
                } else if (is_cube) {
                    texs[ntslots].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE;
                    has_tex3d_or_cube = 1u;
                } else if (is_depth) {
                    texs[ntslots].kind = NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D;
                } else {
                    texs[ntslots].kind = is_array ? NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY
                                                  : NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D;
                }
            } else {
                texs[ntslots].kind = NVMTL_AIR_NIR_TEX_KIND_SAMPLER;
            }
            texs[ntslots].metal_index = (loc >= 0) ? (uint32_t)loc : (is_tex ? nt : nsamp);
            texs[ntslots].table_byte_off = ntslots * 32u;
            texs[ntslots].access_write = (is_tex && (air_has_token(c, clen, "air.write") ||
                                                     air_has_token(c, clen, "air.read_write"))) ? 1u : 0u;
            if (is_tex) nt++;
            else nsamp++;
            ntslots++;
            continue;
        }
        if (is_buf) {
            int as = 1;
            const int ar = air_meta_get_i32(c, clen, "air.address_space", &as);
            if (ar < 0)
                return 0;
            if (ar == 0) as = 1;
            if (as == 3)
                continue;   /* threadgroup buffer: an LDS slice, not a USER_DATA slot */
            int tsz = 0, tal = 0;
            if (air_has_token(c, clen, "air.arg_type_size") &&
                air_meta_get_i32(c, clen, "air.arg_type_size", &tsz) != 1)
                return 0;
            if (air_has_token(c, clen, "air.arg_type_align_size") &&
                air_meta_get_i32(c, clen, "air.arg_type_align_size", &tal) != 1)
                return 0;
            if (nb >= NULLARC_AIR_NIR_MAX_BUFFERS || nseq >= NULLARC_AIR_NIR_MAX_SLOTS)
                return 0;
            if (loc < 0) loc = (int)next_loc;
            /* Phase 15 fail-closed argbuf binding range check: Metal Tier 1/2 buffer binding indices
             * passed through the compute ABI must stay in [0, NULLARC_AIR_NIR_MAX_BUFFERS). */
            if (is_indirect_buf && (loc < 0 || (uint32_t)loc >= NULLARC_AIR_NIR_MAX_BUFFERS))
                return 0;
            next_loc = (uint32_t)loc + 1u;
            bufs[nb].loc = loc;
            bufs[nb].size = tsz;
            bufs[nb].align = tal;
            if (is_indirect_buf) {
                has_argbuf = 1u;
                argbuf_mask |= (1u << nb);
            }
            seq_kind[nseq] = NULLARC_AIR_NIR_SLOT_BUFFER;
            seq_idx[nseq] = nb;
            nseq++;
            nb++;
        } else if (is_sysval) {
            continue;
        } else if (air_has_token(c, clen, "air.arg_type_name") &&
                   !air_has_token(c, clen, "air.address_space")) {
            int tsz = 4;
            if (air_has_token(c, clen, "air.arg_type_size") &&
                air_meta_get_i32(c, clen, "air.arg_type_size", &tsz) != 1)
                return 0;
            if (tsz != 4 || ns >= NULLARC_AIR_NIR_MAX_SCALARS || nseq >= NULLARC_AIR_NIR_MAX_SLOTS)
                return 0;   /* the layout contract carries one 32-bit USER_DATA word per scalar */
            if (loc < 0) loc = (int)next_loc;
            next_loc = (uint32_t)loc + 1u;
            scs[ns].loc = loc;
            scs[ns].size = tsz;
            scs[ns].align = 4;
            seq_kind[nseq] = NULLARC_AIR_NIR_SLOT_SCALAR;
            seq_idx[nseq] = ns;
            nseq++;
            ns++;
        } else {
            return 0;
        }
    }

    const uint32_t expect_slots = nseq + (ntslots ? 1u : 0u);
    if (nb != out->n_buffers || ns != out->n_scalars || expect_slots != out->n_arg_slots ||
        expect_slots > NULLARC_AIR_NIR_MAX_SLOTS)
        return 0;
    if ((ntslots != 0u) != (out->has_textures != 0u))
        return 0;
    for (uint32_t i = 0; i < nseq; i++) {
        if (out->arg_slots[i].kind != seq_kind[i] || out->arg_slots[i].index != seq_idx[i])
            return 0;
    }
    if (ntslots) {
        if (out->arg_slots[nseq].kind != NULLARC_AIR_NIR_SLOT_DESC_TABLE ||
            out->arg_slots[nseq].index != 0u || out->arg_slots[nseq].size != 2u)
            return 0;
    }
    for (uint32_t i = 0; i < nb; i++) {
        out->buffer_binding[i] = (uint32_t)bufs[i].loc;
        out->buffer_type_size[i] = (uint32_t)bufs[i].size;
        out->buffer_type_align[i] = (uint32_t)bufs[i].align;
    }
    for (uint32_t i = 0; i < ns; i++) {
        out->scalar_binding[i] = (uint32_t)scs[i].loc;
        out->scalar_bytes[i] = (uint32_t)scs[i].size;
    }
    out->n_textures = nt;
    out->n_samplers = nsamp;
    out->n_tex_slots = ntslots;
    out->desc_table_bytes = ntslots * 32u;
    out->has_argbuf = has_argbuf;
    out->argbuf_mask = argbuf_mask;
    out->has_tex3d_or_cube = has_tex3d_or_cube;
    if (ntslots)
        memcpy(out->tex_slots, texs, ntslots * sizeof(nvmtl_air_nir_tex_slot));
    out->layout_valid = 1;
    return 1;
}

/* ---- Wave 15B (Item 264): Graphics AIR metadata binding-map parser ------------------------------------------------
 *
 * Mirrors the front end's !air.vertex / !air.fragment argument walk:
 *   - the argument list is the entry node's second child metadata list (child 0 holds graphics output descriptors);
 *   - arguments are ordered by the leading i32 argument index on each node (same order the compiler emits USER_DATA
 *     and Set-0 table slots in);
 *   - `air.buffer` / `air.indirect_buffer` / `air.indirect_constant` with address_space != 3 occupy a dense buffer
 *     slot; `air.texture` (non-array_ref) and `air.sampler` occupy a dense texture/sampler table slot in argument
 *     order unless marked `air.arg_unused`; threadgroup buffers and array_ref textures are handled exactly as the
 *     front end does (threadgroup skipped; array_ref lowered as a 64-bit buffer BDA).
 *   - Unused !"air.arg_unused" buffer arguments keep their dense slot (the compiled layout counts them) and are
 *     flagged in buffer_unused_mask. Only an explicit, well-formed bare metadata key counts; missing, malformed
 *     or ambiguous usage metadata stays live (bit 0). Texture/sampler unused metadata never sets a buffer bit.
 * The Metal binding index is the first i32 after air.location_index (falling back to the argument index for
 * texture/sampler, or sequential order for buffers, matching the front end). Any malformed metadata, out-of-range
 * or duplicate Metal binding index, or count disagreement with the compiled result fails closed. */

#define NVMTL_AIR_GFX_PARSE_MAX_ARGS  256u
#define NVMTL_AIR_GFX_ELEM_BUFFER     1u
#define NVMTL_AIR_GFX_ELEM_TEXTURE    2u
#define NVMTL_AIR_GFX_ELEM_SAMPLER    3u

typedef struct {
    int      idx;
    int      loc;
    int      has_loc;
    uint32_t kind;
    uint32_t access_write;
    uint32_t tex_kind;   /* Phase 18: NVMTL_AIR_NIR_TEX_KIND_* for texture slots */
    uint32_t span;
    uint32_t align;
    uint8_t  unused;     /* Item 285: explicit well-formed !"air.arg_unused" buffer argument */
} air_gfx_elem;

/* Item 285: strict, bounded parse of one AIR argument metadata node for an explicit !"air.arg_unused" bare key.
 * Returns 1 when the node contains exactly one well-formed bare !"air.arg_unused" metadata key, 0 when absent,
 * and -1 when the node or the usage metadata is malformed or ambiguous (duplicate keys, key used as a value,
 * unexpected value after the key, unparseable node). Callers treat every non-1 result as fail-closed live.
 * This keeps buffer usage metadata distinct from texture/sampler unused metadata and from superficially
 * identical string values such as an argument literally named "air.arg_unused". */
#define NVMTL_AIR_ARG_MD_MAX_ELEMS 128u

static int air_md_is_string_literal(const char *s, size_t n, const char **out, size_t *out_len)
{
    if (!s || n < 3u || s[0] != '!' || s[1] != '"') return 0;
    const char *p = s + 2u;
    const char *end = s + n;
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) p += 2;
        else p++;
    }
    if (p >= end || p != end - 1) return 0;
    if (out) *out = s + 2u;
    if (out_len) *out_len = (size_t)(p - (s + 2u));
    return 1;
}

static int air_md_str_eq(const char *s, size_t n, const char *lit)
{
    const size_t l = strlen(lit);
    return n == l && memcmp(s, lit, l) == 0;
}

static int air_gfx_arg_unused_explicit(const char *body, size_t len)
{
    if (!body) return -1;
    const char *p = body;
    const char *end = body + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    if (end - p < 4 || p[0] != '!' || p[1] != '{') return -1;

    /* Find the closing brace, skipping quoted string literals. Nested metadata nodes are not part of the AIR
     * graphics argument grammar and make usage ambiguous (fail closed live). */
    const char *braces = NULL;
    for (const char *c = p + 2u; c < end; c++) {
        if (*c == '!' && c + 1 < end && c[1] == '"') {
            c += 2u;
            while (c < end && *c != '"') {
                if (*c == '\\' && c + 1 < end) c += 2u;
                else c++;
            }
            if (c >= end) return -1;
        } else if (*c == '!' && c + 1 < end && c[1] == '{') {
            return -1;
        } else if (*c == '}') {
            braces = c;
            break;
        }
    }
    if (!braces) return -1;
    for (const char *c = braces + 1; c < end; c++)
        if (*c != ' ' && *c != '\t' && *c != '\r') return -1;

    const char *es = p + 2u;
    int in_str = 0;
    unsigned ne = 0u;
    const char *ev_s[NVMTL_AIR_ARG_MD_MAX_ELEMS];
    size_t ev_n[NVMTL_AIR_ARG_MD_MAX_ELEMS];
    for (const char *c = p + 2u; c <= braces; c++) {
        if (in_str) {
            if (*c == '\\' && c + 1 < braces) { c++; continue; }
            if (*c == '"') in_str = 0;
            if (c == braces) return -1;   /* unterminated string */
            continue;
        }
        if (*c == '!' && c + 1 < braces && c[1] == '"') { in_str = 1; c++; continue; }
        if (c == braces || *c == ',') {
            if (ne >= NVMTL_AIR_ARG_MD_MAX_ELEMS) return -1;
            const char *a = es, *b = c;
            while (a < b && (*a == ' ' || *a == '\t')) a++;
            while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r')) b--;
            if (a == b) return -1;
            ev_s[ne] = a;
            ev_n[ne] = (size_t)(b - a);
            ne++;
            es = c + 1;
            if (c == braces) break;
        }
    }
    if (ne == 0u) return -1;
    if (ev_n[0] < 4u || memcmp(ev_s[0], "i32 ", 4u) != 0) return -1;

    int seen_unused = 0;
    for (unsigned i = 1u; i < ne; i++) {
        const char *s = ev_s[i];
        const size_t n = ev_n[i];
        const char *str = NULL;
        size_t sl = 0u;
        if (!air_md_is_string_literal(s, n, &str, &sl)) {
            if (n >= 3u && memcmp(s, "i32", 3u) == 0) continue;
            if (n >= 2u && s[0] == '!' && s[1] >= '0' && s[1] <= '9') continue;   /* metadata reference */
            if (n == 4u && memcmp(s, "null", 4u) == 0) continue;
            return -1;
        }
        if (air_md_str_eq(str, sl, "air.arg_unused")) {
            if (seen_unused) return -1;   /* duplicate/ambiguous usage metadata: fail closed live */
            if (i + 1u < ne) {
                const char *ns = NULL;
                size_t nl = 0u;
                /* A bare flag must be followed by another air.* key or end of node. A scalar value,
                 * nested node or value-like string makes usage malformed/ambiguous -> fail closed live. */
                if (!air_md_is_string_literal(ev_s[i + 1u], ev_n[i + 1u], &ns, &nl) ||
                    nl < 4u || memcmp(ns, "air.", 4u) != 0)
                    return -1;
            }
            seen_unused = 1;
            continue;
        }
        /* Known value-bearing AIR argument keys: skip their value element(s) so a string value equal to
         * "air.arg_unused" is never mistaken for the usage key. */
        const int is_str_key = air_md_str_eq(str, sl, "air.arg_type_name") ||
                               air_md_str_eq(str, sl, "air.arg_name") ||
                               air_md_str_eq(str, sl, "air.vertex_output");
        const int is_int_key = air_md_str_eq(str, sl, "air.location_index") ||
                               air_md_str_eq(str, sl, "air.address_space") ||
                               air_md_str_eq(str, sl, "air.arg_type_size") ||
                               air_md_str_eq(str, sl, "air.arg_type_align_size") ||
                               air_md_str_eq(str, sl, "air.buffer_size") ||
                               air_md_str_eq(str, sl, "air.patch_control_point") ||
                               air_md_str_eq(str, sl, "air.render_target");
        if (is_str_key) {
            const char *vs = NULL;
            size_t vl = 0u;
            if (i + 1u >= ne || !air_md_is_string_literal(ev_s[i + 1u], ev_n[i + 1u], &vs, &vl))
                return -1;
            i++;   /* consume the string value */
        } else if (air_md_str_eq(str, sl, "air.struct_type_info")) {
            if (i + 1u >= ne || ev_n[i + 1u] < 2u || ev_s[i + 1u][0] != '!')
                return -1;
            i++;   /* consume the metadata reference */
        } else if (is_int_key) {
            unsigned consumed = 0u;
            while (i + 1u < ne && ev_n[i + 1u] >= 3u && memcmp(ev_s[i + 1u], "i32", 3u) == 0) {
                i++;
                consumed++;
            }
            if (consumed == 0u) return -1;
        }
    }
    return seen_unused ? 1 : 0;
}

/* Return the metadata node text after '=' with leading whitespace skipped. `line` is the full "!N = ..." line. */
static const char *air_meta_body(const char *line, size_t len, size_t *body_len)
{
    const char *eq = memchr(line, '=', len);
    if (!eq) return NULL;
    const char *p = eq + 1;
    const char *end = line + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (body_len) *body_len = (size_t)(end - p);
    return p;
}

/* Parse the leading `!{i32 <idx>, ...` argument-index prefix. Returns 1 and sets *idx plus the remaining body. */
static int air_gfx_arg_index(const char *body, size_t len, int *idx)
{
    const char *p = body;
    const char *end = body + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p + 3 > end || memcmp(p, "!{", 2) != 0) return 0;
    p += 2;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p + 4 > end || memcmp(p, "i32 ", 4) != 0) return 0;
    p += 4;
    int neg = 0, any = 0;
    long v = 0;
    if (p < end && *p == '-') { neg = 1; p++; }
    while (p < end && *p >= '0' && *p <= '9') {
        any = 1;
        if (v < 1000000L) v = v * 10 + (*p - '0');
        p++;
    }
    if (!any) return 0;
    if (p < end && *p != ',' && *p != ' ' && *p != '\t' && *p != '}') return 0;
    *idx = (int)(neg ? -v : v);
    return 1;
}

static int air_gfx_elem_cmp(const void *a, const void *b)
{
    const air_gfx_elem *x = (const air_gfx_elem *)a;
    const air_gfx_elem *y = (const air_gfx_elem *)b;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

/* Parse the decoder's ordered list of live constant-buffer loads. */
static int air_gpupass_spans(const char *ll, uint32_t *spans, uint32_t *aligns)
{
    static const char key[] = "; nullarc.strict.buffer_span ";
    const char *p = ll + sizeof air_gpupass_prefix - 1u;
    uint32_t next = 0u;
    while (strncmp(p, key, sizeof key - 1u) == 0) {
        p += sizeof key - 1u;
        uint32_t fields[3];
        for (unsigned i = 0; i < 3; i++) {
            if (*p < '0' || *p > '9') return 0;
            uint32_t value = 0u;
            do {
                const uint32_t digit = (uint32_t)(*p++ - '0');
                if (value > (UINT32_MAX - digit) / 10u) return 0;
                value = value * 10u + digit;
            } while (*p >= '0' && *p <= '9');
            if (*p++ != (i == 2u ? '\n' : ' ')) return 0;
            fields[i] = value;
        }
        const uint32_t param = fields[0], span = fields[1], align = fields[2];
        if (param < next || param >= NVMTL_AIR_GFX_PARSE_MAX_ARGS || !span ||
            !align || (align & (align - 1u))) return 0;
        spans[param] = span;
        aligns[param] = align;
        next = param + 1u;
    }
    return 1;
}

static int air_parse_graphics_bindings_impl(const char *ll, uint32_t stage,
                                            int check_counts,
                                            uint32_t expected_n_buffers,
                                            uint32_t expected_n_textures,
                                            uint32_t expected_n_samplers,
                                            int enforce_tex_gates,
                                            nvmtl_air_nir_gfx_binding_map *out,
                                            char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (out) memset(out, 0, sizeof *out);
    if (!ll || !out ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        set_err(err, err_len, "invalid graphics binding-map parse arguments");
        return 0;
    }
    if (check_counts &&
        (expected_n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
         expected_n_textures > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
         expected_n_samplers > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
         expected_n_textures + expected_n_samplers > NVMTL_AIR_NIR_MAX_TEX_SLOTS)) {
        set_err(err, err_len, "compiled graphics binding counts exceed the AIR ABI limits");
        return 0;
    }

    const char *key = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? "!air.vertex" : "!air.fragment";
    size_t klen = 0;
    const char *kl = air_find_meta_line(ll, key, &klen);
    if (!kl) {
        set_err(err, err_len, "graphics AIR metadata for the shader stage is missing");
        return 0;
    }
    size_t kbody_len = 0;
    const char *kbody = air_meta_body(kl, klen, &kbody_len);
    if (!kbody) {
        set_err(err, err_len, "graphics AIR stage metadata has no value");
        return 0;
    }
    const char *kp = kbody;
    char entry_id[48];
    if (!air_next_ref(&kp, kbody + kbody_len, entry_id, sizeof entry_id)) {
        set_err(err, err_len, "graphics AIR stage metadata does not reference an entry node");
        return 0;
    }
    size_t elen = 0;
    const char *ent_line = air_find_meta_line(ll, entry_id, &elen);
    if (!ent_line) {
        set_err(err, err_len, "graphics AIR entry metadata node is missing");
        return 0;
    }
    size_t ebody_len = 0;
    const char *ebody = air_meta_body(ent_line, elen, &ebody_len);
    if (!ebody) {
        set_err(err, err_len, "graphics AIR entry metadata node has no value");
        return 0;
    }

    /* The input/argument list is the first child node after the output list whose metadata starts with `!{!`. */
    const char *ep = ebody;
    const char *eend = ebody + ebody_len;
    unsigned child_idx = 0;
    int found_args = 0;
    const char *args_body = NULL;
    size_t args_len = 0;
    char ref[48];
    while (air_next_ref(&ep, eend, ref, sizeof ref)) {
        const unsigned cur = child_idx++;
        if (cur == 0u) continue;   /* child 0 is the graphics output descriptor list */
        size_t nlen = 0;
        const char *nline = air_find_meta_line(ll, ref, &nlen);
        if (!nline) continue;
        size_t nblen = 0;
        const char *nbody = air_meta_body(nline, nlen, &nblen);
        if (!nbody || nblen < 3u || nbody[0] != '!' || nbody[1] != '{' || nbody[2] != '!') continue;
        args_body = nbody;
        args_len = nblen;
        found_args = 1;
        break;
    }

    air_gfx_elem elems[NVMTL_AIR_GFX_PARSE_MAX_ARGS];
    uint8_t seen_idx[NVMTL_AIR_GFX_PARSE_MAX_ARGS];
    memset(elems, 0, sizeof elems);
    memset(seen_idx, 0, sizeof seen_idx);
    uint32_t n_elems = 0u;
    uint32_t n_buf = 0u, n_tex = 0u, n_samp = 0u;
    const int gpupass = stage == NULLARC_AIR_NIR_STAGE_FRAGMENT && nvmtl_air_nir_is_guarded_gpupass(ll);
    uint32_t spans[NVMTL_AIR_GFX_PARSE_MAX_ARGS] = {0};
    uint32_t aligns[NVMTL_AIR_GFX_PARSE_MAX_ARGS] = {0};
    if (gpupass && !air_gpupass_spans(ll, spans, aligns)) {
        set_err(err, err_len, "malformed GPUPass constant-buffer spans");
        return 0;
    }

    if (found_args) {
        const char *ap = args_body;
        const char *aend = args_body + args_len;
        char aid[48];
        while (air_next_ref(&ap, aend, aid, sizeof aid)) {
            size_t alen = 0;
            const char *aline = air_find_meta_line(ll, aid, &alen);
            if (!aline) {
                set_err(err, err_len, "graphics AIR argument metadata node is missing");
                return 0;
            }
            size_t ablen = 0;
            const char *abody = air_meta_body(aline, alen, &ablen);
            int aidx = -1;
            if (!abody || !air_gfx_arg_index(abody, ablen, &aidx) || aidx < 0 ||
                (uint32_t)aidx >= NVMTL_AIR_GFX_PARSE_MAX_ARGS) {
                set_err(err, err_len, "graphics AIR argument metadata is malformed");
                return 0;
            }
            if (seen_idx[aidx]) {
                set_err(err, err_len, "graphics AIR argument metadata repeats an argument index");
                return 0;
            }
            seen_idx[aidx] = 1u;

            const int is_unused = air_has_token(abody, ablen, "air.arg_unused");
            const int is_imageblock = air_has_token(abody, ablen, "air.imageblock");
            const int is_tex = air_has_token(abody, ablen, "air.texture");
            const int is_samp = air_has_token(abody, ablen, "air.sampler");
            const int is_indirect_buf = air_has_token(abody, ablen, "air.indirect_buffer") ||
                                        air_has_token(abody, ablen, "air.indirect_constant");
            const int is_buf = air_has_token(abody, ablen, "air.buffer") || is_indirect_buf;
            if (is_imageblock) {
                if (!is_unused) {
                    set_err(err, err_len, "graphics AIR argument buffer imageblock is unsupported");
                    return 0;
                }
                continue;
            }
            if (is_tex || is_samp) {
                if (is_unused) continue;   /* unused texture/sampler has no table slot */
                int is_tex_or_samp_buf = 0;
                if (is_tex && air_mem_find(abody, ablen, "array_ref")) {
                    const int ok2d = air_mem_find(abody, ablen, "array_ref<texture2d<") != NULL;
                    const int ok2da = air_mem_find(abody, ablen, "array_ref<texture2d_array<") != NULL;
                    if (!(ok2d || ok2da)) {
                        set_err(err, err_len, "graphics AIR array_ref texture shape is unsupported");
                        return 0;
                    }
                    is_tex_or_samp_buf = 1;   /* front end lowers array_ref as a 64-bit buffer BDA */
                }
                if (is_tex_or_samp_buf) {
                    int loc = -1;
                    const int lr = air_meta_get_i32(abody, ablen, "air.location_index", &loc);
                    if (lr < 0) {
                        set_err(err, err_len, "graphics AIR buffer location_index is malformed");
                        return 0;
                    }
                    if (n_elems >= NVMTL_AIR_GFX_PARSE_MAX_ARGS) {
                        set_err(err, err_len, "graphics AIR declares too many arguments");
                        return 0;
                    }
                    elems[n_elems].idx = aidx;
                    elems[n_elems].kind = NVMTL_AIR_GFX_ELEM_BUFFER;
                    elems[n_elems].loc = loc;
                    elems[n_elems].has_loc = (lr == 1) ? 1 : 0;
                    elems[n_elems].access_write = 0u;
                    elems[n_elems].unused = 0u;   /* live array_ref BDA is always shader-referenced */
                    n_elems++;
                    n_buf++;
                    continue;
                }
                int loc = -1;
                const int lr = air_meta_get_i32(abody, ablen, "air.location_index", &loc);
                if (lr < 0) {
                    set_err(err, err_len, "graphics AIR texture/sampler location_index is malformed");
                    return 0;
                }
                if (n_elems >= NVMTL_AIR_GFX_PARSE_MAX_ARGS) {
                    set_err(err, err_len, "graphics AIR declares too many arguments");
                    return 0;
                }
                elems[n_elems].idx = aidx;
                elems[n_elems].kind = is_tex ? NVMTL_AIR_GFX_ELEM_TEXTURE : NVMTL_AIR_GFX_ELEM_SAMPLER;
                elems[n_elems].loc = (lr == 1) ? loc : aidx;
                elems[n_elems].has_loc = 1;
                elems[n_elems].access_write =
                    (is_tex && (air_has_token(abody, ablen, "air.write") ||
                                air_has_token(abody, ablen, "air.read_write"))) ? 1u : 0u;
                elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_SAMPLER;
                if (is_tex) {
                    const int is_1d = air_mem_find(abody, ablen, "texture1d") != NULL;
                    const int lut = gpupass && is_1d && lr == 1 && loc == 1 &&
                        !elems[n_elems].access_write && air_has_token(abody, ablen, "air.sample") &&
                        air_mem_find(abody, ablen, "!\"air.arg_type_name\", !\"texture1d_array<float, sample>\"");
                    if (air_mem_find(abody, ablen, "depth2d_array") ||
                        air_mem_find(abody, ablen, "depthcube") ||
                        air_mem_find(abody, ablen, "texturecube_array") ||
                        (is_1d && !lut) ||
                        air_mem_find(abody, ablen, "texture2d_ms") ||
                        air_mem_find(abody, ablen, "texture_buffer")) {
                        set_err(err, err_len, "graphics AIR texture shape is unsupported");
                        return 0;
                    }
                    if (lut)
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY;
                    else if (air_mem_find(abody, ablen, "depth2d"))
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D;
                    else if (air_mem_find(abody, ablen, "texture2d_array"))
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY;
                    else if (air_mem_find(abody, ablen, "texture3d"))
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D;
                    else if (air_mem_find(abody, ablen, "texturecube"))
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE;
                    else
                        elems[n_elems].tex_kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D;
                }
                n_elems++;
                if (is_tex) n_tex++; else n_samp++;
                continue;
            }
            if (is_buf) {
                int as = 0;
                const int ar = air_meta_get_i32(abody, ablen, "air.address_space", &as);
                if (ar < 0) {
                    set_err(err, err_len, "graphics AIR buffer address_space is malformed");
                    return 0;
                }
                if (ar == 1 && as == 3) continue;   /* threadgroup buffer: LDS slice, not a USER_DATA slot */
                int loc = -1;
                const int lr = air_meta_get_i32(abody, ablen, "air.location_index", &loc);
                if (lr < 0) {
                    set_err(err, err_len, "graphics AIR buffer location_index is malformed");
                    return 0;
                }
                if (n_elems >= NVMTL_AIR_GFX_PARSE_MAX_ARGS) {
                    set_err(err, err_len, "graphics AIR declares too many arguments");
                    return 0;
                }
                elems[n_elems].idx = aidx;
                elems[n_elems].kind = NVMTL_AIR_GFX_ELEM_BUFFER;
                elems[n_elems].loc = loc;
                elems[n_elems].has_loc = (lr == 1) ? 1 : 0;
                elems[n_elems].access_write = 0u;
                /* Item 285: only an explicit well-formed !"air.arg_unused" marks the slot optional. Missing,
                 * malformed or ambiguous usage metadata fails closed as live (unused stays 0). */
                elems[n_elems].unused = (air_gfx_arg_unused_explicit(abody, ablen) == 1) ? 1u : 0u;
                if (gpupass) {
                    int size = 0, align = 0;
                    const int sr = air_meta_get_i32(abody, ablen, "air.buffer_size", &size);
                    if (is_indirect_buf || is_unused || ar != 1 || as != 2 || lr != 1 ||
                        !air_has_token(abody, ablen, "air.read") || air_has_token(abody, ablen, "air.write") ||
                        air_has_token(abody, ablen, "air.read_write") || !spans[aidx] || sr < 0 ||
                        (sr == 1 && (size <= 0 || spans[aidx] > (uint32_t)size)) ||
                        air_meta_get_i32(abody, ablen, "air.arg_type_align_size", &align) != 1 ||
                        align <= 0 || (uint32_t)align % aligns[aidx] != 0u) {
                        set_err(err, err_len, "GPUPass span disagrees with read-only constant-buffer metadata");
                        return 0;
                    }
                    elems[n_elems].span = spans[aidx];
                    elems[n_elems].align = aligns[aidx];
                    spans[aidx] = 0u;
                }
                n_elems++;
                n_buf++;
            }
        }
        if (n_elems > 1u) qsort(elems, n_elems, sizeof elems[0], air_gfx_elem_cmp);
    }

    if (check_counts &&
        (n_buf != expected_n_buffers || n_tex != expected_n_textures || n_samp != expected_n_samplers)) {
        set_err(err, err_len, "graphics AIR binding metadata disagrees with the compiled layout counts");
        return 0;
    }
    for (uint32_t i = 0u; gpupass && i < NVMTL_AIR_GFX_PARSE_MAX_ARGS; i++) {
        if (spans[i]) {
            set_err(err, err_len, "GPUPass has an unmatched constant-buffer span");
            return 0;
        }
    }

    /* Buffers: dense compiler slots in ascending argument order; Metal indices must be unique and in range. */
    uint64_t seen_buf_metal = 0ull;
    uint32_t bslot = 0u;
    int next_loc = 0;
    for (uint32_t i = 0u; i < n_elems; i++) {
        if (elems[i].kind != NVMTL_AIR_GFX_ELEM_BUFFER) continue;
        int loc = elems[i].has_loc ? elems[i].loc : next_loc;
        if (loc < 0 || (uint32_t)loc >= NULLARC_AIR_NIR_MAX_BUFFERS) {
            set_err(err, err_len, "graphics AIR buffer [[buffer(N)]] index is out of range");
            return 0;
        }
        if ((seen_buf_metal & (1ull << (uint32_t)loc)) != 0ull) {
            set_err(err, err_len, "graphics AIR declares a duplicate buffer [[buffer(N)]] index");
            return 0;
        }
        seen_buf_metal |= (1ull << (uint32_t)loc);
        next_loc = loc + 1;
        if (bslot >= NULLARC_AIR_NIR_MAX_BUFFERS) {
            set_err(err, err_len, "graphics AIR declares too many buffer bindings");
            return 0;
        }
        if (elems[i].unused) out->buffer_unused_mask |= (1u << bslot);
        out->buffer_binding[bslot] = (uint32_t)loc;
        out->buffer_param[bslot] = (uint32_t)elems[i].idx;
        out->buffer_span[bslot] = elems[i].span;
        out->buffer_align[bslot++] = elems[i].align;
    }

    /* Textures/samplers: Set-0 table slots follow argument order (front-end `load_named_arg` slot numbering). */
    uint32_t seen_tex_metal = 0u, seen_samp_metal = 0u;
    uint32_t tslot = 0u;
    for (uint32_t i = 0u; i < n_elems; i++) {
        if (elems[i].kind != NVMTL_AIR_GFX_ELEM_TEXTURE && elems[i].kind != NVMTL_AIR_GFX_ELEM_SAMPLER)
            continue;
        int loc = elems[i].loc;
        if (loc < 0 || (uint32_t)loc >= NVMTL_AIR_NIR_MAX_TEX_SLOTS) {
            set_err(err, err_len, "graphics AIR texture/sampler binding index is out of range");
            return 0;
        }
        const uint32_t bit = 1u << (uint32_t)loc;
        if (elems[i].kind == NVMTL_AIR_GFX_ELEM_TEXTURE) {
            if ((seen_tex_metal & bit) != 0u) {
                set_err(err, err_len, "graphics AIR declares a duplicate texture [[texture(N)]] index");
                return 0;
            }
            seen_tex_metal |= bit;
        } else {
            if ((seen_samp_metal & bit) != 0u) {
                set_err(err, err_len, "graphics AIR declares a duplicate sampler [[sampler(N)]] index");
                return 0;
            }
            seen_samp_metal |= bit;
        }
        if (tslot >= NVMTL_AIR_NIR_MAX_TEX_SLOTS) {
            set_err(err, err_len, "graphics AIR declares too many texture/sampler table slots");
            return 0;
        }
        nvmtl_air_nir_tex_slot *ts = &out->tex_slots[tslot];
        ts->kind = (elems[i].kind == NVMTL_AIR_GFX_ELEM_TEXTURE) ? elems[i].tex_kind
                                                                 : NVMTL_AIR_NIR_TEX_KIND_SAMPLER;
        if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY ||
            ts->kind == NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D) {
            /* Phase 18: texture2d_array / depth2d graphics binding admission is explicit opt-in only. */
            if (enforce_tex_gates && !nvmtl_air_nir_gfx_tex_ext_enabled()) {
                set_err(err, err_len,
                        "graphics AIR texture2d_array/depth2d bindings require "
                        "NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 or NVMTL_AIR_COMPILER_TEX=1 (fail closed)");
                return 0;
            }
        }
        ts->metal_index = (uint32_t)loc;
        ts->table_byte_off = tslot * 32u;
        ts->access_write = elems[i].access_write;
        tslot++;
    }

    out->has_buffer_bindings = 1u;
    out->n_buffers = n_buf;
    out->has_tex_slots = 1u;
    out->n_tex_slots = tslot;
    return 1;
}

int nvmtl_air_nir_parse_graphics_bindings(const char *ll, uint32_t stage,
                                          uint32_t expected_n_buffers,
                                          uint32_t expected_n_textures,
                                          uint32_t expected_n_samplers,
                                          nvmtl_air_nir_gfx_binding_map *out,
                                          char *err, size_t err_len)
{
    return air_parse_graphics_bindings_impl(ll, stage, 1, expected_n_buffers, expected_n_textures,
                                            expected_n_samplers, 1, out, err, err_len);
}

int nvmtl_air_nir_parse_graphics_buffer_usage(const char *ll, uint32_t stage,
                                              nvmtl_air_nir_gfx_buffer_usage *out,
                                              char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (out) memset(out, 0, sizeof *out);
    if (!ll || !out ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        set_err(err, err_len, "invalid graphics buffer-usage parse arguments");
        return 0;
    }
    nvmtl_air_nir_gfx_binding_map bm;
    char sub[160];
    sub[0] = '\0';
    if (!air_parse_graphics_bindings_impl(ll, stage, 0, 0u, 0u, 0u, 0, &bm, sub, sizeof sub)) {
        set_err(err, err_len, sub[0] ? sub : "graphics buffer usage metadata is unavailable");
        return 0;
    }
    if (!bm.has_buffer_bindings || bm.n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS) {
        set_err(err, err_len, "graphics buffer usage metadata is out of bounds");
        return 0;
    }
    out->has_buffer_bindings = 1u;
    out->n_buffers = bm.n_buffers;
    uint32_t valid_bits = 0u;
    for (uint32_t b = 0u; b < bm.n_buffers && b < 32u; b++) valid_bits |= (1u << b);
    out->buffer_unused_mask = bm.buffer_unused_mask & valid_bits;
    memcpy(out->buffer_binding, bm.buffer_binding, sizeof out->buffer_binding);
    return 1;
}

/* Wave 19 / Item 292: strict presence check for the entry-point argument metadata list. The shared binding
 * parser tolerates a missing argument child as an empty argument list; texture liveness must not treat missing
 * metadata as "no live textures", so the usage helper requires the child list to exist first. */
static int air_gfx_args_list_present(const char *ll, const char *stage_key)
{
    size_t klen = 0;
    const char *kl = air_find_meta_line(ll, stage_key, &klen);
    if (!kl) return 0;
    size_t kblen = 0;
    const char *kbody = air_meta_body(kl, klen, &kblen);
    if (!kbody) return 0;
    const char *kp = kbody;
    char entry_id[48];
    if (!air_next_ref(&kp, kbody + kblen, entry_id, sizeof entry_id)) return 0;
    size_t elen = 0;
    const char *el = air_find_meta_line(ll, entry_id, &elen);
    if (!el) return 0;
    size_t eblen = 0;
    const char *ebody = air_meta_body(el, elen, &eblen);
    if (!ebody) return 0;
    const char *ep = ebody;
    const char *eend = ebody + eblen;
    unsigned child_idx = 0;
    char ref[48];
    while (air_next_ref(&ep, eend, ref, sizeof ref)) {
        const unsigned cur = child_idx++;
        if (cur == 0u) continue;   /* child 0 is the graphics output descriptor list */
        size_t nlen = 0;
        const char *nline = air_find_meta_line(ll, ref, &nlen);
        if (!nline) continue;
        size_t nblen = 0;
        const char *nbody = air_meta_body(nline, nlen, &nblen);
        if (!nbody || nblen < 3u || nbody[0] != '!' || nbody[1] != '{' || nbody[2] != '!') continue;
        return 1;
    }
    return 0;
}

int nvmtl_air_nir_graphics_arg_list_present(const char *ll, uint32_t stage)
{
    if (!ll || (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT))
        return 0;
    const char *stage_key = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? "!air.vertex" : "!air.fragment";
    return air_gfx_args_list_present(ll, stage_key);
}

int nvmtl_air_nir_parse_graphics_texture_usage(const char *ll, uint32_t stage,
                                               uint32_t *tex_mask_out,
                                               uint32_t *samp_mask_out,
                                               char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (tex_mask_out) *tex_mask_out = 0u;
    if (samp_mask_out) *samp_mask_out = 0u;
    if (!ll || !tex_mask_out || !samp_mask_out ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        set_err(err, err_len, "invalid graphics texture-usage parse arguments");
        return 0;
    }
    const char *stage_key = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? "!air.vertex" : "!air.fragment";
    if (!air_gfx_args_list_present(ll, stage_key)) {
        set_err(err, err_len, "graphics texture usage metadata is unavailable");
        return 0;
    }
    nvmtl_air_nir_gfx_binding_map bm;
    char sub[160];
    sub[0] = '\0';
    if (!air_parse_graphics_bindings_impl(ll, stage, 0, 0u, 0u, 0u, 0, &bm, sub, sizeof sub)) {
        set_err(err, err_len, sub[0] ? sub : "graphics texture usage metadata is unavailable");
        return 0;
    }
    if (!bm.has_tex_slots || bm.n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS) {
        set_err(err, err_len, "graphics texture usage metadata is out of bounds");
        return 0;
    }
    uint32_t tm = 0u, sm = 0u;
    for (uint32_t k = 0u; k < bm.n_tex_slots; k++) {
        const uint32_t mi = bm.tex_slots[k].metal_index;
        if (mi >= 32u) {
            set_err(err, err_len, "graphics texture/sampler binding index is out of range");
            return 0;
        }
        if (bm.tex_slots[k].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) sm |= (1u << mi);
        else tm |= (1u << mi);
    }
    *tex_mask_out = tm;
    *samp_mask_out = sm;
    return 1;
}

/* ---- Wave 18C (Item 273): metadata-aware live-argument texture scan ------------------------------------------ */

/* Parse `!"key", !"<value>"` within [s, s+n). Returns 1 parsed, 0 key absent, -1 key present but malformed. */
static int air_meta_get_str(const char *s, size_t n, const char *key, char *out, size_t outsz)
{
    char pat[96];
    snprintf(pat, sizeof pat, "!\"%s\", !\"", key);
    const char *p = air_mem_find(s, n, pat);
    if (!p) {
        if (air_has_token(s, n, key))
            return -1;
        return 0;
    }
    p += strlen(pat);
    const char *end = s + n;
    const char *close = memchr(p, '"', (size_t)(end - p));
    if (!close)
        return -1;
    size_t len = (size_t)(close - p);
    if (out && outsz) {
        if (len >= outsz)
            len = outsz - 1u;
        memcpy(out, p, len);
        out[len] = 0;
    }
    return 1;
}

/* Match an AIR descriptor type name against a live-scan mode. Only direct descriptor spellings match:
 * array_ref<...> handles and *_wrapper argument-buffer field types have their own gates. */
static int air_type_matches_mode(const char *tn, size_t tn_len, int mode)
{
    if (!tn || tn_len == 0u)
        return 0;
    if (mode == NVMTL_AIR_LIVE_SCAN_3D_CUBE) {
        if (air_mem_find(tn, tn_len, "_wrapper") != NULL)
            return 0;
        if (tn_len >= 10u && memcmp(tn, "array_ref<", 10u) == 0)
            return 0;
        return air_mem_find(tn, tn_len, "texture3d") != NULL ||
               air_mem_find(tn, tn_len, "texturecube") != NULL;
    }
    if (mode == NVMTL_AIR_LIVE_SCAN_2D_ARRAY) {
        /* Direct texture2d_array<float, access::sample>; excludes texture2d_array_wrapper and array_ref<...>. */
        return tn_len >= 15u && memcmp(tn, "texture2d_array", 15u) == 0 &&
               (tn_len == 15u || tn[15] != '_');
    }
    if (mode == NVMTL_AIR_LIVE_SCAN_DEPTH2D) {
        /* Direct depth2d<float, access::sample>; excludes depth2d_array and depth2d_wrapper. */
        return tn_len >= 7u && memcmp(tn, "depth2d", 7u) == 0 &&
               (tn_len == 7u || tn[7] != '_');
    }
    return 0;
}

static int air_scan_live_texture_args(const char *ll, const char *stage_key, int mode,
                                      air_live_arg_match *out)
{
    if (out)
        memset(out, 0, sizeof *out);
    if (!ll || !stage_key)
        return -1;

    size_t klen = 0;
    const char *kl = air_find_meta_line(ll, stage_key, &klen);
    if (!kl)
        return -1;
    size_t kblen = 0;
    const char *kbody = air_meta_body(kl, klen, &kblen);
    if (!kbody)
        return -1;
    const char *kp = kbody;
    char entry_id[48];
    if (!air_next_ref(&kp, kbody + kblen, entry_id, sizeof entry_id))
        return -1;

    size_t elen = 0;
    const char *eline = air_find_meta_line(ll, entry_id, &elen);
    if (!eline)
        return -1;
    size_t eblen = 0;
    const char *ebody = air_meta_body(eline, elen, &eblen);
    if (!ebody || eblen < 2u || ebody[0] != '!' || ebody[1] != '{')
        return -1;

    /* Entry node: `!{ptr @fn, !outputs, !args}`. Compute entry nodes carry an empty `!{}` in child 0 and the
     * argument list in child 1; graphics entry nodes carry the output descriptor list in child 0 (skipped) and
     * the argument list in child 1. Mirror both existing binding parsers: the argument list is the first
     * non-empty `!{!...}` child (compute requires it to be unique). */
    const int is_compute = (strcmp(stage_key, "!air.kernel") == 0);
    const char *ep = ebody;
    const char *eend = ebody + eblen;
    unsigned child_idx = 0u;
    const char *args_body = NULL;
    size_t args_len = 0u;
    int saw_empty_child = 0;
    char ref[48];
    while (air_next_ref(&ep, eend, ref, sizeof ref)) {
        const unsigned cur = child_idx++;
        size_t nlen = 0;
        const char *nline = air_find_meta_line(ll, ref, &nlen);
        if (!nline)
            return -1;
        size_t nblen = 0;
        const char *nbody = air_meta_body(nline, nlen, &nblen);
        if (!nbody || nblen < 2u || nbody[0] != '!' || nbody[1] != '{')
            return -1;
        if (!is_compute && cur == 0u)
            continue;   /* graphics output descriptor list */
        if (nblen >= 3u && nbody[2] == '!') {
            if (args_body)
                return -1;   /* two non-empty ref lists: ambiguous/malformed */
            args_body = nbody;
            args_len = nblen;
        } else if (nblen == 3u && nbody[2] == '}') {
            saw_empty_child = 1;
        } else {
            return -1;   /* malformed child metadata list */
        }
    }
    if (!args_body) {
        /* Zero-argument entry point is valid metadata only when an empty argument list was present. */
        return (saw_empty_child || child_idx == 0u) ? 0 : -1;
    }

    const char *ap = args_body;
    const char *aend = args_body + args_len;
    char aid[48];
    int found = 0;
    while (air_next_ref(&ap, aend, aid, sizeof aid)) {
        size_t alen = 0;
        const char *aline = air_find_meta_line(ll, aid, &alen);
        if (!aline)
            return -1;
        size_t ablen = 0;
        const char *abody = air_meta_body(aline, alen, &ablen);
        int aidx = -1;
        if (!abody || !air_gfx_arg_index(abody, ablen, &aidx) || aidx < 0)
            return -1;
        if (!air_has_token(abody, ablen, "air.texture"))
            continue;
        const int is_unused = air_has_token(abody, ablen, "air.arg_unused");
        if (is_unused)
            continue;   /* unused texture/sampler has no binding slot and no live descriptor */

        char tname[128];
        const int tr = air_meta_get_str(abody, ablen, "air.arg_type_name", tname, sizeof tname);
        int matched = 0;
        if (tr < 0)
            return -1;
        if (tr == 1) {
            matched = air_type_matches_mode(tname, strlen(tname), mode);
        } else {
            /* No type-name metadata: fail closed on the raw node text (mirrors the binding parsers). */
            if (mode == NVMTL_AIR_LIVE_SCAN_3D_CUBE)
                matched = air_mem_find(abody, ablen, "texture3d") != NULL ||
                          air_mem_find(abody, ablen, "texturecube") != NULL;
            else if (mode == NVMTL_AIR_LIVE_SCAN_2D_ARRAY)
                matched = air_mem_find(abody, ablen, "texture2d_array") != NULL;
            else if (mode == NVMTL_AIR_LIVE_SCAN_DEPTH2D)
                matched = air_mem_find(abody, ablen, "depth2d") != NULL;
            if (matched)
                snprintf(tname, sizeof tname, "(unparsed)");
        }
        if (!matched)
            continue;
        if (!found) {
            found = 1;
            if (out) {
                char aname[64];
                out->mode = mode;
                out->arg_index = aidx;
                if (air_meta_get_str(abody, ablen, "air.arg_name", aname, sizeof aname) == 1 && aname[0])
                    snprintf(out->arg_name, sizeof out->arg_name, "%s", aname);
                else
                    snprintf(out->arg_name, sizeof out->arg_name, "(unnamed)");
                snprintf(out->type_name, sizeof out->type_name, "%s", tname);
            }
        }
    }
    return found ? 1 : 0;
}

/* Format the fail-closed live-argument diagnostic. `base` is the legacy recognizable message (kept as the
 * prefix for compatibility with existing diagnostics/tests); a live match appends arg index/name/type. */
static void air_format_live_tex_reject(char *buf, size_t buflen, const char *base, int scan,
                                       const air_live_arg_match *m)
{
    if (!buf || !buflen)
        return;
    if (scan == 1 && m) {
        snprintf(buf, buflen, "%s: live arg=%d name=%s type=%s (unused=0)", base, m->arg_index,
                 m->arg_name, m->type_name);
    } else {
        snprintf(buf, buflen, "%s", base);
    }
}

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
    const uint32_t desc_slots = c->has_textures ? 1u : 0u;
    if (c->has_textures > 1u ||
        c->n_arg_slots != c->n_buffers + c->n_scalars + desc_slots) {
        set_err(err, err_len, "compiled argument slot count disagrees with buffer/scalar/texture counts");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    if (!c->has_textures) {
        if (c->n_tex_slots != 0u || c->desc_table_bytes != 0u || c->n_textures != 0u ||
            c->n_samplers != 0u) {
            set_err(err, err_len, "compiled texture/sampler metadata is set without a descriptor-table slot");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    } else {
        if (c->n_tex_slots == 0u || c->n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
            c->n_textures > c->n_tex_slots || c->n_samplers > c->n_tex_slots ||
            c->n_textures + c->n_samplers != c->n_tex_slots ||
            c->desc_table_bytes == 0u ||
            c->desc_table_bytes != c->n_tex_slots * NVMTL_GFX11_TEX_DESC_BYTES) {
            set_err(err, err_len, "compiled texture/sampler descriptor-table counts are inconsistent");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
        uint32_t units = 0u, seen_t = 0u, seen_s = 0u;
        for (uint32_t k = 0; k < c->n_tex_slots; k++) {
            const nvmtl_air_nir_tex_slot *ts = &c->tex_slots[k];
            if ((ts->table_byte_off & (NVMTL_GFX11_TEX_DESC_BYTES - 1u)) != 0u ||
                ts->table_byte_off + NVMTL_GFX11_TEX_DESC_BYTES > c->desc_table_bytes) {
                set_err(err, err_len, "texture/sampler table slot is misaligned or out of bounds");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            const uint32_t u = ts->table_byte_off / NVMTL_GFX11_TEX_DESC_BYTES;
            if (u >= NVMTL_AIR_NIR_MAX_TEX_SLOTS || (units & (1u << u))) {
                set_err(err, err_len, "texture/sampler table slots overlap or exceed the ABI limit");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
            units |= 1u << u;
            const int allow_tex3d_slot = nvmtl_air_nir_tex3d_enabled();
            if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D ||
                ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY ||
                ts->kind == NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D ||
                (allow_tex3d_slot && (ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D ||
                                      ts->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE))) {
                seen_t++;
                if (ts->access_write > 1u) {
                    set_err(err, err_len, "texture slot has an invalid access_write flag");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
            } else if (ts->kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) {
                seen_s++;
                if (ts->access_write != 0u) {
                    set_err(err, err_len, "sampler slot cannot be write-accessed");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
            } else {
                set_err(err, err_len, "texture/sampler table slot has an unknown kind");
                return NVMTL_AIR_NIR_ERR_LAYOUT;
            }
        }
        if (seen_t != c->n_textures || seen_s != c->n_samplers) {
            set_err(err, err_len, "texture/sampler slot kinds disagree with n_textures/n_samplers");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    }

    uint64_t seen_b = 0, seen_s = 0;
    uint32_t seen_desc = 0;
    if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        const uint32_t want_ud = c->n_buffers * 2u + c->n_scalars + desc_slots * 2u;
        if (c->user_sgpr_count == 0u || c->user_sgpr_count > NULLARC_AIR_NIR_MAX_USER_DATA ||
            c->user_sgpr_count != want_ud) {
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
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                want_size = 2u;
                if (!c->has_textures || s->index != 0u || seen_desc ||
                    c->desc_table_sgpr_offset != s->offset) {
                    set_err(err, err_len, "direct descriptor-table slot is unexpected or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_desc = 1u;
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
        if (mask != full || seen_b != all_b || seen_s != all_s || seen_desc != desc_slots) {
            set_err(err, err_len, "direct USER_DATA layout has holes or missing arguments");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    } else if (c->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        const uint32_t want_ud = 2u + desc_slots * 2u;
        if (c->user_sgpr_count != want_ud || c->arg_buffer_bytes == 0u ||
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
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                if (!c->has_textures || s->index != 0u || s->offset != 2u || s->size != 2u ||
                    seen_desc || c->desc_table_sgpr_offset != 2u) {
                    set_err(err, err_len, "argument-table descriptor-table slot is invalid or duplicated");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                seen_desc = 1u;
                continue;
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
        if (seen_b != all_b || seen_s != all_s || seen_desc != desc_slots) {
            set_err(err, err_len, "argument-table layout is missing arguments");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
    } else {
        set_err(err, err_len, "unknown argument ABI kind");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_get_layout(const nvmtl_air_nir_compiled *c, nvmtl_air_nir_layout *out,
                             char *err, size_t err_len)
{
    if (!c || !out) {
        set_err(err, err_len, "null compiled shader or layout output");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    const int st = validate_layout(c, err, err_len);
    if (st != NVMTL_AIR_NIR_OK)
        return st;
    if (!c->layout_valid) {
        set_err(err, err_len, "AIR metadata binding layout was not parsed or disagrees with the compiled layout");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    out->arg_abi = c->arg_abi;
    out->user_sgpr_count = c->user_sgpr_count;
    out->arg_buffer_bytes = c->arg_buffer_bytes;
    out->n_buffers = c->n_buffers;
    out->n_scalars = c->n_scalars;
    out->n_arg_slots = c->n_arg_slots;
    out->scratch_bytes_per_wave = c->scratch_bytes_per_wave;
    memcpy(out->slots, c->arg_slots, sizeof out->slots);
    memcpy(out->buffer_binding, c->buffer_binding, sizeof out->buffer_binding);
    memcpy(out->buffer_type_size, c->buffer_type_size, sizeof out->buffer_type_size);
    memcpy(out->buffer_type_align, c->buffer_type_align, sizeof out->buffer_type_align);
    memcpy(out->scalar_binding, c->scalar_binding, sizeof out->scalar_binding);
    memcpy(out->scalar_bytes, c->scalar_bytes, sizeof out->scalar_bytes);
    out->has_textures = c->has_textures;
    out->n_textures = c->n_textures;
    out->n_samplers = c->n_samplers;
    out->desc_table_sgpr_offset = c->desc_table_sgpr_offset;
    out->desc_table_bytes = c->desc_table_bytes;
    out->n_tex_slots = c->n_tex_slots;
    memcpy(out->tex_slots, c->tex_slots, sizeof out->tex_slots);
    out->has_argbuf = c->has_argbuf;
    out->argbuf_mask = c->argbuf_mask;
    out->has_tex3d_or_cube = c->has_tex3d_or_cube;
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
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                if (!b->desc_table_va || (b->desc_table_va & 31u) != 0u) {
                    set_err(err, err_len, "Set-0 texture/sampler descriptor-table GPUVA is missing or not 32-byte aligned");
                    return NVMTL_AIR_NIR_ERR_LAYOUT;
                }
                out_words[s->offset] = (uint32_t)(b->desc_table_va & 0xFFFFFFFFu);
                out_words[s->offset + 1u] = (uint32_t)(b->desc_table_va >> 32);
            } else {
                out_words[s->offset] = b->scalar[s->index];
            }
        }
        *out_n_words = c->user_sgpr_count;
        return NVMTL_AIR_NIR_OK;
    }

    /* Overflow argument-table ABI: USER_DATA[0:1] is the 64-bit table GPUVA, optionally followed by
     * USER_DATA[2:3] = 64-bit Set-0 T#/S# descriptor table GPUVA when has_textures != 0. */
    if (!b->arg_table_va || (b->arg_table_va & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u) {
        set_err(err, err_len, "argument-table BO GPUVA is missing or not 8-byte aligned");
        return NVMTL_AIR_NIR_ERR_LAYOUT;
    }
    out_words[0] = (uint32_t)(b->arg_table_va & 0xFFFFFFFFu);
    out_words[1] = (uint32_t)(b->arg_table_va >> 32);
    if (c->has_textures) {
        if (!b->desc_table_va || (b->desc_table_va & 31u) != 0u) {
            set_err(err, err_len, "Set-0 texture/sampler descriptor-table GPUVA is missing or not 32-byte aligned");
            return NVMTL_AIR_NIR_ERR_LAYOUT;
        }
        out_words[2] = (uint32_t)(b->desc_table_va & 0xFFFFFFFFu);
        out_words[3] = (uint32_t)(b->desc_table_va >> 32);
        *out_n_words = 4u;
    } else {
        *out_n_words = 2u;
    }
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
        if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE)
            continue;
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

/* ---- Graphics ABI v2 loader (opt-in via NVMTL_AIR_GRAPHICS_COMPILER=nir, default OFF) --------------------------- */

static void set_gfx_diag(nullarc_air_nir_graphics_result_t *out, const char *msg)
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

const char *nvmtl_air_nir_graphics_reason_name(uint32_t reason)
{
    switch (reason) {
    case NULLARC_AIR_NIR_GFX_REASON_OK:                  return "ok";
    case NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG:         return "invalid_arg";
    case NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE:   return "unsupported_stage";
    case NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE: return "unsupported_feature";
    case NULLARC_AIR_NIR_GFX_REASON_NO_ENTRY:            return "no_entry";
    case NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR:         return "parse_error";
    case NULLARC_AIR_NIR_GFX_REASON_NIR_ERROR:           return "nir_error";
    case NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR:           return "aco_error";
    case NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE:         return "sanity_gate";
    case NULLARC_AIR_NIR_GFX_REASON_NOMEM:               return "nomem";
    case NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE:     return "abi_unavailable";
    case NULLARC_AIR_NIR_GFX_REASON_NOT_SELECTED:        return "not_selected";
    default:                                             return "unknown";
    }
}

int nvmtl_air_nir_graphics_selected(const char *graphics_compiler_env)
{
    if (!graphics_compiler_env || strcmp(graphics_compiler_env, NVMTL_AIR_NIR_COMPILER_NIR) != 0)
        return 0;
    return 1;
}

int nvmtl_air_nir_graphics_enabled(void)
{
    return nvmtl_air_nir_graphics_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_COMPILER));
}

int nvmtl_air_nir_g2_air_nir_selected(const char *g2_air_nir_env)
{
    return (g2_air_nir_env && strcmp(g2_air_nir_env, "1") == 0) ? 1 : 0;
}

int nvmtl_air_nir_g2_air_nir_enabled(void)
{
    return nvmtl_air_nir_g2_air_nir_selected(getenv(NVMTL_AIR_NIR_ENV_G2_AIR_NIR));
}

int nvmtl_air_nir_gfx_binding_limits_from_opts(const nvmtl_air_nir_graphics_opts *opts,
                                               nvmtl_air_nir_gfx_layout_limits *out_limits)
{
    if (!out_limits)
        return 0;
    const uint32_t max_b = (opts && opts->max_buffers) ? opts->max_buffers : NVMTL_AIR_NIR_GFX_MAX_BUFFERS;
    const uint32_t max_s = (opts && opts->max_scalars) ? opts->max_scalars : NVMTL_AIR_NIR_GFX_MAX_SCALARS;
    const uint32_t max_t = (opts && opts->max_texture_slots) ? opts->max_texture_slots
                                                              : NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS;
    if (max_b > NVMTL_AIR_NIR_GFX_MAX_BUFFERS || max_s > NVMTL_AIR_NIR_GFX_MAX_SCALARS ||
        max_t > NVMTL_AIR_NIR_GFX_MAX_TEX_SLOTS)
        return 0;
    out_limits->max_buffers = max_b;
    out_limits->max_scalars = max_s;
    out_limits->max_texture_slots = max_t;
    return 1;
}

/* Lazily probe Graphics ABI v2 symbols on the already-open dylib handle. Caller holds g_loader.lock.
 * Never unloads g_loader.handle on v2 absence so existing v1 compute callers remain 100% unaffected. */
static int loader_ensure_graphics_locked(const char *path, char *err, size_t err_len)
{
    int st = loader_ensure_locked(path, err, err_len);
    if (st != NVMTL_AIR_NIR_OK) {
        if (st == NVMTL_AIR_NIR_ERR_ABI)
            g_loader.tel.graphics_abi_unavailable++;
        return st;
    }

    if (g_loader.gfx_probe_state == 1)
        return NVMTL_AIR_NIR_OK;
    if (g_loader.gfx_probe_state < 0) {
        g_loader.tel.graphics_abi_unavailable++;
        set_err(err, err_len, "loaded dylib does not provide Graphics ABI v2 (v1-only dylib, fail closed)");
        return NVMTL_AIR_NIR_ERR_ABI;
    }

    nullarc_gfx_abi_version_fn gfx_ver = NULL;
    nullarc_gfx_compile_fn gfx_compile = NULL;
    nullarc_gfx_result_free_fn gfx_free = NULL;
    if (!loader_load_symbol(g_loader.handle, "nullarc_air_nir_graphics_abi_version", &gfx_ver, sizeof gfx_ver) ||
        !loader_load_symbol(g_loader.handle, "nullarc_air_nir_compile_graphics", &gfx_compile, sizeof gfx_compile) ||
        !loader_load_symbol(g_loader.handle, "nullarc_air_nir_free_graphics_result", &gfx_free, sizeof gfx_free)) {
        g_loader.gfx_probe_state = -1;
        g_loader.tel.graphics_abi_unavailable++;
        set_err(err, err_len, "loaded dylib lacks Graphics ABI v2 symbols (v1-only dylib, fail closed)");
        return NVMTL_AIR_NIR_ERR_ABI;
    }

    const uint32_t ver = gfx_ver();
    if (ver != NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION) {
        g_loader.gfx_probe_state = -1;
        g_loader.tel.graphics_abi_unavailable++;
        char buf[256];
        snprintf(buf, sizeof buf, "dylib Graphics ABI version %u does not match expected %u", ver,
                 (unsigned)NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION);
        set_err(err, err_len, buf);
        return NVMTL_AIR_NIR_ERR_ABI;
    }

    g_loader.gfx_version = gfx_ver;
    g_loader.gfx_compile = gfx_compile;
    g_loader.gfx_result_free = gfx_free;
    g_loader.gfx_probe_state = 1;
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_compile_graphics(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                   nullarc_air_nir_graphics_result_t *out, char *err, size_t err_len)
{
    return nvmtl_air_nir_compile_graphics_ex(ll, opts, NULL, 0u, NULL, out, err, err_len);
}

int nvmtl_air_nir_compile_graphics_g2(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                      nullarc_air_nir_graphics_result_t *out, char *err, size_t err_len)
{
    return nvmtl_air_nir_compile_graphics_g2_ex(ll, opts, NULL, 0u, NULL, out, err, err_len);
}

static int compile_graphics_ex_impl(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                    const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                    const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                    char *err, size_t err_len, int g2_selection)
{
    if (err && err_len)
        err[0] = 0;
    if (!out)
        return NVMTL_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;

    /* Strict graphics has no translator fallback. The legacy compute process
     * exclusion does not apply to this graphics-only selection. */
    const char *compiler = getenv(NVMTL_AIR_NIR_ENV_GFX_COMPILER);
    const int strict = g_strict_selection > 0;
    const int selected = strict
        ? (!compiler || strcmp(compiler, NVMTL_AIR_NIR_COMPILER_NIR) == 0)
        : (nvmtl_air_nir_graphics_enabled() ||
           (g2_selection && nvmtl_air_nir_g2_air_nir_enabled()));
    if (!selected) {
        out->reason = NULLARC_AIR_NIR_GFX_REASON_NOT_SELECTED;
        set_err(err, err_len, !strict && g2_selection
                    ? "AIR graphics compiler not selected (NVMTL_AIR_GRAPHICS_COMPILER!=nir and NVMTL_RENDER_G2_AIR_NIR!=1)"
                    : "AIR graphics compiler not selected (NVMTL_AIR_GRAPHICS_COMPILER!=nir)");
        set_gfx_diag(out, !strict && g2_selection
                              ? "AIR graphics compiler not selected (NVMTL_AIR_GRAPHICS_COMPILER!=nir and NVMTL_RENDER_G2_AIR_NIR!=1)"
                              : "AIR graphics compiler not selected (NVMTL_AIR_GRAPHICS_COMPILER!=nir)");
        return NVMTL_AIR_NIR_ERR_NOT_SELECTED;
    }

    if (!ll || !opts) {
        out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
        set_err(err, err_len, "nvmtl_air_nir_compile_graphics: null argument");
        set_gfx_diag(out, "nvmtl_air_nir_compile_graphics: null argument");
        return NVMTL_AIR_NIR_ERR_ARG;
    }

    pthread_mutex_lock(&g_loader.lock);
    g_loader.tel.graphics_attempts++;

    out->stage = opts->stage;
    if (opts->stage != NULLARC_AIR_NIR_STAGE_VERTEX && opts->stage != NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE;
        set_err(err, err_len, "AIR graphics compiler supports only VERTEX (2) and FRAGMENT (3)");
        set_gfx_diag(out, "AIR graphics compiler supports only VERTEX (2) and FRAGMENT (3)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    if (opts->wave_size != 32u) {
        g_loader.tel.graphics_compile_failures++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
        set_err(err, err_len, "AIR graphics compiler requires Wave32 (wave_size == 32)");
        set_gfx_diag(out, "AIR graphics compiler requires Wave32 (wave_size == 32)");
        return NVMTL_AIR_NIR_ERR_ARG;
    }
    if ((opts->flags & ~NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES) != 0u) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len, "AIR graphics compiler refused unknown request flag");
        set_gfx_diag(out, "AIR graphics compiler refused unknown request flag");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    const int allow_fc = nvmtl_air_nir_fc_enabled();
    const int allow_argbuf = nvmtl_air_nir_argbuf_enabled();
    const int allow_tex3d = nvmtl_air_nir_tex3d_enabled();
    const int has_fc_input = (fc_spec_count > 0u) || (fc_spec_str && fc_spec_str[0] != '\0');

    /* Wave 10: resolve effective graphics binding layout limits (0 fields select 8/8/32) before any cache key or
     * dylib work. Out-of-contract caps fail closed. */
    nvmtl_air_nir_gfx_layout_limits gfx_limits;
    if (!nvmtl_air_nir_gfx_binding_limits_from_opts(opts, &gfx_limits)) {
        g_loader.tel.graphics_compile_failures++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
        set_err(err, err_len, "AIR graphics compiler binding limits exceed the GFX11 contract (8/8/32)");
        set_gfx_diag(out, "AIR graphics compiler binding limits exceed the GFX11 contract (8/8/32)");
        return NVMTL_AIR_NIR_ERR_ARG;
    }

    /* Wave 18C (Item 273): metadata-aware live-argument guards. Each raw strstr pre-filter is followed by the
     * parsed entry-point argument scan so unused !"air.arg_unused" arguments are not over-rejected while live
     * descriptors stay strictly fail-closed; missing/malformed metadata fails closed on the raw match. */
    const char *stage_key =
        (opts->stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? "!air.vertex" : "!air.fragment";

    /* Phase 13/15: live texture3d/texturecube graphics arguments stay strictly fail-closed by default; opt-in
     * via NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1. */
    if (air_ll_mentions_3d_or_cube_texture(ll) && !allow_tex3d) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_3D_CUBE, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(
                msg, sizeof msg,
                "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)",
                scan, &m);
            g_loader.tel.graphics_unsupported_fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
            set_err(err, err_len, msg);
            set_gfx_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 13/15: array_ref texture handles stay strictly fail-closed by default; opt-in via
     * NVMTL_AIR_COMPILER_TEX3D=1 or NVMTL_AIR_COMPILER_PHASE15=1. */
    if (air_ll_mentions_array_ref_texture(ll) && !allow_tex3d) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len, "AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)");
        set_gfx_diag(out,
                     "AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Phase 18 controlled guard relaxations: live texture2d_array and depth2d graphics arguments are admitted
     * only under the explicit opt-in token (NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 or NVMTL_AIR_COMPILER_TEX=1);
     * unused !"air.arg_unused" arguments are skipped. depth2d admission is enforced on the G2 native render
     * compile entry (where the depth T# encoder lands) while the legacy Graphics ABI v2 compile path keeps the
     * Phase 13 depth2d compare contract intact. */
    if (air_ll_mentions_texture2d_array_descriptor(ll) && !nvmtl_air_nir_gfx_tex_ext_enabled()) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_2D_ARRAY, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(
                msg, sizeof msg,
                "AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)",
                scan, &m);
            g_loader.tel.graphics_unsupported_fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
            set_err(err, err_len, msg);
            set_gfx_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    if (g2_selection && air_ll_mentions_depth2d_descriptor(ll) && !nvmtl_air_nir_gfx_tex_ext_enabled()) {
        air_live_arg_match m;
        const int scan = air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_DEPTH2D, &m);
        if (scan != 0) {
            char msg[320];
            air_format_live_tex_reject(
                msg, sizeof msg,
                "AIR depth2d graphics descriptors are not supported at runtime (fail closed)",
                scan, &m);
            g_loader.tel.graphics_unsupported_fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
            set_err(err, err_len, msg);
            set_gfx_diag(out, msg);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Wave 18C FC graduation: function constants are default-ON for graphics modules on AIR-NIR opt-in
     * processes; the exact NVMTL_AIR_COMPILER_FC=0 kill-switch keeps this pre-dlopen refusal. */
    if ((air_ll_mentions_function_constants(ll) || has_fc_input) && !allow_fc) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len,
                "AIR function constants graphics modules are not supported at runtime (fail closed)");
        set_gfx_diag(out,
                     "AIR function constants graphics modules are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Wave 18B (Item 272): unsupported FC types (double/struct/array/matrix) fail closed pre-dlopen with a
     * deterministic diagnostic on the graphics path too (G1/G2 parity). */
    if (air_ll_mentions_function_constants(ll)) {
        char fc_type_err[NULLARC_AIR_NIR_DIAG_MAX] = {0};
        if (!air_fc_metadata_types_supported(ll, fc_type_err, sizeof fc_type_err)) {
            g_loader.tel.graphics_unsupported_fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
            set_err(err, err_len, fc_type_err);
            set_gfx_diag(out, fc_type_err);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    if (fc_spec_count > 0u) {
        char fc_err[NULLARC_AIR_NIR_DIAG_MAX] = {0};
        if (validate_fc_specs_arg(fc_specs, fc_spec_count, fc_err, sizeof fc_err) != NVMTL_AIR_NIR_OK) {
            g_loader.tel.graphics_unsupported_fallbacks++;
            pthread_mutex_unlock(&g_loader.lock);
            out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
            set_err(err, err_len, fc_err);
            set_gfx_diag(out, fc_err);
            return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
        }
    }
    /* Phase 14/15: AIR argument buffer / bindless descriptor structs stay strictly fail-closed for graphics
     * by default; opt-in via NVMTL_AIR_COMPILER_ARGBUF=1 or NVMTL_AIR_COMPILER_PHASE15=1. */
    if (air_ll_mentions_argument_buffer(ll) && !allow_argbuf) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len,
                "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)");
        set_gfx_diag(out,
                     "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Phase 14/15: clip distance / layer / viewport array outputs lowered offline are not runtime-verified yet. */
    if (air_ll_mentions_unverified_gfx_outputs(ll)) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len,
                "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)");
        set_gfx_diag(out,
                     "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }
    /* Phase 15: features not lowered by the dylib compiler ALWAYS stay fail-closed pre-dlopen. */
    const int gpupass = strict && opts->stage == NULLARC_AIR_NIR_STAGE_FRAGMENT &&
                        (opts->flags & NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES) &&
                        nvmtl_air_nir_is_guarded_gpupass(ll);
    if (air_ll_mentions_unsupported_runtime_feature(ll, gpupass)) {
        g_loader.tel.graphics_unsupported_fallbacks++;
        pthread_mutex_unlock(&g_loader.lock);
        out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
        set_err(err, err_len, "AIR graphics module uses an unsupported runtime feature (fail closed)");
        set_gfx_diag(out, "AIR graphics module uses an unsupported runtime feature (fail closed)");
        return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
    }

    const char *path = nvmtl_air_nir_dylib_path();
    const int st = loader_ensure_graphics_locked(path, err, err_len);
    if (st != NVMTL_AIR_NIR_OK) {
        if (st == NVMTL_AIR_NIR_ERR_DLOPEN) {
            /* Missing dylib is an ABI/load unavailability, not a compiler crash. */
            g_loader.tel.graphics_abi_unavailable++;
        }
        out->reason = NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE;
        set_gfx_diag(out, (err && err_len && err[0]) ? err : "Graphics ABI v2 unavailable");
        pthread_mutex_unlock(&g_loader.lock);
        return st;
    }

    /* Stage 3 Phase 16: disk ISA cache warm-start for graphics ABI v2 (VS/PS), after the ABI probe above. */
    nvmtl_isa_entry_meta_t cache_meta;
    memset(&cache_meta, 0, sizeof cache_meta);
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    static const uint32_t zero_tg[3] = {0u, 0u, 0u};
    const uint32_t cache_ext_flags = loader_cache_ext_flags(allow_fc, allow_argbuf, allow_tex3d);
    const uint32_t cache_allow_tex =
        (opts->flags & NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES) ? 1u : 0u;
    const uint32_t cache_gfx_bind =
        NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK(gfx_limits.max_buffers, gfx_limits.max_scalars,
                                          gfx_limits.max_texture_slots);
    if (loader_build_cache_meta_locked(ll, NVMTL_ISA_ABI_GRAPHICS_V2, opts->stage, opts->flags,
                                       cache_ext_flags, cache_allow_tex, zero_tg, fc_specs,
                                       fc_spec_count, fc_spec_str, cache_gfx_bind, &cache_meta)) {
        cache = loader_cache_ensure_locked();
    }
    if (cache) {
        nullarc_air_nir_graphics_result_t cached;
        memset(&cached, 0, sizeof cached);
        const nvmtl_isa_status_t cst = nvmtl_air_nir_isa_cache_get_graphics(cache, &cache_meta, &cached);
        if (cst == NVMTL_ISA_OK) {
            if (!loader_cache_validate_graphics(&cached, opts->stage, &gfx_limits)) {
                *out = cached;
                g_loader.tel.graphics_hits++;
                g_loader.tel.cache_hits++;
                pthread_mutex_unlock(&g_loader.lock);
                return NVMTL_AIR_NIR_OK;
            }
            free(cached.isa);
            g_loader.tel.cache_corrupt_rejects++;
        } else if (cst == NVMTL_ISA_ERR_MISS) {
            g_loader.tel.cache_misses++;
        } else if (cst == NVMTL_ISA_ERR_CORRUPT || cst == NVMTL_ISA_ERR_VERSION ||
                   cst == NVMTL_ISA_ERR_INVARIANT || cst == NVMTL_ISA_ERR_OVERSIZE ||
                   cst == NVMTL_ISA_ERR_SYMLINK) {
            g_loader.tel.cache_corrupt_rejects++;
        }
    }

    nullarc_air_nir_graphics_result_t res;
    memset(&res, 0, sizeof res);
    int rc;
    if (has_fc_input) {
        nullarc_air_nir_graphics_opts_ex_t dopts_ex;
        memset(&dopts_ex, 0, sizeof dopts_ex);
        dopts_ex.base.struct_size = (uint32_t)sizeof dopts_ex;
        dopts_ex.base.stage = opts->stage;
        dopts_ex.base.wave_size = 32u;
        dopts_ex.base.flags = opts->flags;
        if (allow_fc) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
        if (allow_argbuf) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF;
        if (allow_tex3d) dopts_ex.ext_flags |= NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D;
        dopts_ex.fc_spec_count = fc_spec_count;
        dopts_ex.fc_specs = fc_specs;
        dopts_ex.fc_spec_str = fc_spec_str;
        rc = g_loader.gfx_compile(ll, &dopts_ex.base, &res);
    } else {
        nullarc_air_nir_graphics_opts_t dopts;
        memset(&dopts, 0, sizeof dopts);
        dopts.struct_size = (uint32_t)sizeof dopts;
        dopts.stage = opts->stage;
        dopts.wave_size = 32u;
        dopts.flags = opts->flags;
        rc = g_loader.gfx_compile(ll, &dopts, &res);
    }
    if (rc != NULLARC_AIR_NIR_OK) {
        const int is_unsupported =
            (rc == NULLARC_AIR_NIR_ERR_UNSUPPORTED ||
             res.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE ||
             res.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE ||
             (rc == NULLARC_AIR_NIR_ERR_PARSE &&
              (strstr(res.diagnostic, "NULLARC_AIR_FC_SPEC") != NULL ||
               strstr(res.diagnostic, "function constant") != NULL)));
        if (is_unsupported)
            g_loader.tel.graphics_unsupported_fallbacks++;
        else
            g_loader.tel.graphics_compile_failures++;

        out->reason = res.reason ? res.reason
                                 : (is_unsupported ? NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE
                                                   : NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR);
        const char *diag = res.diagnostic[0] ? res.diagnostic : "AIR -> NIR -> ACO graphics compilation refused";
        set_err(err, err_len, diag);
        set_gfx_diag(out, diag);
        g_loader.gfx_result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return is_unsupported ? NVMTL_AIR_NIR_ERR_UNSUPPORTED : NVMTL_AIR_NIR_ERR_COMPILE;
    }

    /* Fail-closed ABI & GFX11 register sanity gate before accepting the compiled graphics ISA. */
    const uint32_t *words = (const uint32_t *)(const void *)res.isa;
    int bad = 0;
    if (res.struct_size != (uint32_t)sizeof res || res.abi_version != NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION)
        bad = 1;
    else if (res.stage != opts->stage || res.reason != NULLARC_AIR_NIR_GFX_REASON_OK)
        bad = 1;
    else if (!res.isa || res.isa_bytes == 0 || (res.isa_bytes % 4u) != 0 || res.wave_size != 32u)
        bad = 1;
    else if (words[res.isa_bytes / 4u - 1u] != NVMTL_GFX11_S_ENDPGM)
        bad = 1;
    else if (res.n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || res.n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
             res.n_scalars > NULLARC_AIR_NIR_MAX_SCALARS)
        bad = 1;
    else if (res.arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && res.arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE)
        bad = 1;
    else if (res.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE &&
             (res.arg_buffer_bytes == 0u || res.arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
              (res.arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u))
        bad = 1;
    else if (res.stage == NULLARC_AIR_NIR_STAGE_FRAGMENT &&
             (res.spi_ps_input_ena == 0u || res.spi_ps_input_addr == 0u ||
              res.spi_ps_input_cntl_count > NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL))
        bad = 1;
    /* Wave 10: enforce the full GFX11 graphics binding layout + hardware invariant contract (multi-buffer BDA,
     * inline scalars, multi-texture/sampler Set-0 desc_table, VS attr ring, PS input/baryc/DB parity). */
    char gl_err[NULLARC_AIR_NIR_DIAG_MAX];
    int layout_bad = 0;
    gl_err[0] = 0;
    if (!bad) {
        if (nvmtl_air_nir_gfx_layout_validate(&res, &gfx_limits, NULL, gl_err, sizeof gl_err) != 0) {
            bad = 1;
            layout_bad = 1;
        }
    }

    if (bad) {
        g_loader.tel.graphics_compile_failures++;
        out->reason = NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE;
        const char *why = (layout_bad && gl_err[0])
                              ? gl_err
                              : "graphics compiler result failed ABI/GFX11 sanity gate (fail closed)";
        set_err(err, err_len, why);
        set_gfx_diag(out, why);
        g_loader.gfx_result_free(&res);
        pthread_mutex_unlock(&g_loader.lock);
        return NVMTL_AIR_NIR_ERR_COMPILE;
    }

    /* Transfer ISA ownership cleanly to `out` before clearing `res`. */
    *out = res;
    res.isa = NULL;
    res.isa_bytes = 0;
    g_loader.gfx_result_free(&res);

    /* Stage 3 Phase 16: persist the freshly compiled graphics result atomically (best-effort). */
    if (cache && nvmtl_air_nir_isa_cache_put_graphics(cache, &cache_meta, out) == NVMTL_ISA_OK)
        g_loader.tel.cache_stores++;

    g_loader.tel.graphics_hits++;
    pthread_mutex_unlock(&g_loader.lock);
    return NVMTL_AIR_NIR_OK;
}

int nvmtl_air_nir_compile_graphics_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                      const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                      const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                      char *err, size_t err_len)
{
    return compile_graphics_ex_impl(ll, opts, fc_specs, fc_spec_count, fc_spec_str, out, err, err_len, 0);
}

int nvmtl_air_nir_compile_graphics_g2_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                         const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                         const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                         char *err, size_t err_len)
{
    return compile_graphics_ex_impl(ll, opts, fc_specs, fc_spec_count, fc_spec_str, out, err, err_len, 1);
}

void nvmtl_air_nir_graphics_result_free(nullarc_air_nir_graphics_result_t *r)
{
    if (!r)
        return;
    free(r->isa);
    memset(r, 0, sizeof *r);
}
