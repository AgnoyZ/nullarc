/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_isa_cache.c - Stage 3 Phase 16: atomic disk ISA cache warm-start for the opt-in
 * AIR -> NIR -> ACO loader. See nvmtl_air_nir_isa_cache.h for the key/entry format contract.
 *
 * Standalone C11 + POSIX + pthreads. Reuses the self-contained SHA-256/CRC-32, atomic tmp+rename writer, LRU
 * quota and corruption quarantine in nvmtl_native_isa_cache.{h,c}. Strictly offline: it never opens a device,
 * never submits GPU work and never touches anything outside the cache directory it is configured with.
 */
#include "nvmtl_air_nir_isa_cache.h"

#if !defined(NVMTL_NATIVE_ISA_CACHE_EXTERNAL)
/* Embedded build (single-TU legacy test builds that link only nvmtl_air_nir_loader.c): pull in the native
 * cache implementation so the glue has no extra link dependency. Production builds compile both TUs separately
 * with -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL. */
#include "nvmtl_native_isa_cache.c"
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define AIRC_REFL_MAX_BYTES 8192u
#define AIRC_KEY_PREIMAGE_MAX 640u
#define AIRC_SPEC_MAX_BYTES 8192u

/* Keep this cache glue link-independent from the larger loader TU. */
static uint32_t airc_fc_type_bytes(uint32_t type)
{
    if (type >= NULLARC_AIR_NIR_FC_TYPE_BOOL && type <= NULLARC_AIR_NIR_FC_TYPE_BOOL4)
        return type - NULLARC_AIR_NIR_FC_TYPE_BOOL + 1u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_INT8 && type <= NULLARC_AIR_NIR_FC_TYPE_INT8X4)
        return type - NULLARC_AIR_NIR_FC_TYPE_INT8 + 1u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_UINT8 && type <= NULLARC_AIR_NIR_FC_TYPE_UINT8X4)
        return type - NULLARC_AIR_NIR_FC_TYPE_UINT8 + 1u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_INT16 && type <= NULLARC_AIR_NIR_FC_TYPE_INT16X4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_INT16 + 1u) * 2u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_UINT16 && type <= NULLARC_AIR_NIR_FC_TYPE_UINT16X4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_UINT16 + 1u) * 2u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_INT32 && type <= NULLARC_AIR_NIR_FC_TYPE_INT32X4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_INT32 + 1u) * 4u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_UINT32 && type <= NULLARC_AIR_NIR_FC_TYPE_UINT32X4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_UINT32 + 1u) * 4u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_HALF && type <= NULLARC_AIR_NIR_FC_TYPE_HALF4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_HALF + 1u) * 2u;
    if (type >= NULLARC_AIR_NIR_FC_TYPE_FLOAT && type <= NULLARC_AIR_NIR_FC_TYPE_FLOAT4)
        return (type - NULLARC_AIR_NIR_FC_TYPE_FLOAT + 1u) * 4u;
    if (type == NULLARC_AIR_NIR_FC_TYPE_INT64 || type == NULLARC_AIR_NIR_FC_TYPE_UINT64)
        return 8u;
    return 0u;
}

static inline void airc_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t airc_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- Reflection blob writer / reader ------------------------------------- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    int err;
} airc_wr_t;

static void airc_wr_u32(airc_wr_t *w, uint32_t v)
{
    if (w->err || w->len + 4u > w->cap) {
        w->err = 1;
        return;
    }
    airc_put_le32(w->buf + w->len, v);
    w->len += 4u;
}

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int err;
} airc_rd_t;

static uint32_t airc_rd_u32(airc_rd_t *r)
{
    if (r->err || r->pos + 4u > r->len) {
        r->err = 1;
        return 0u;
    }
    const uint32_t v = airc_get_le32(r->buf + r->pos);
    r->pos += 4u;
    return v;
}

/* ---- Pure selection / config helpers ------------------------------------- */

int nvmtl_air_nir_cache_selected(const char *cache_env)
{
    /* Explicit kill-switch: exact "0". Default (unset) is enabled. */
    if (cache_env && cache_env[0] == '0' && cache_env[1] == '\0')
        return 0;
    return 1;
}

int nvmtl_air_nir_cache_enabled(void)
{
    return nvmtl_air_nir_cache_selected(getenv(NVMTL_AIR_NIR_CACHE_ENV));
}

int nvmtl_air_nir_cache_resolve_dir(char *out, size_t out_len)
{
    if (!out || out_len == 0)
        return 0;
    out[0] = '\0';
    const char *env_dir = getenv(NVMTL_AIR_NIR_CACHE_DIR_ENV);
    if (env_dir && env_dir[0]) {
        const size_t n = strlen(env_dir);
        if (n >= out_len || n >= NVMTL_ISA_CACHE_DIR_MAX)
            return 0;
        memcpy(out, env_dir, n + 1u);
        return 1;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0])
        return 0;
    const char *suffix = "/Library/Caches/nullarc/air-nir-isa-v1";
    const int n = snprintf(out, out_len, "%s%s", home, suffix);
    return (n > 0 && (size_t)n < out_len && (size_t)n < NVMTL_ISA_CACHE_DIR_MAX) ? 1 : 0;
}

void nvmtl_air_nir_isa_cache_config_init(nvmtl_air_nir_isa_cache_config_t *cfg)
{
    if (!cfg)
        return;
    memset(cfg, 0, sizeof *cfg);
    cfg->max_bytes = NVMTL_AIR_NIR_CACHE_DEFAULT_MAX_BYTES;
    cfg->max_entries = NVMTL_AIR_NIR_CACHE_DEFAULT_MAX_ENTRIES;
}

int nvmtl_air_nir_isa_cache_config_from_env(nvmtl_air_nir_isa_cache_config_t *cfg)
{
    if (!cfg)
        return 0;
    nvmtl_air_nir_isa_cache_config_init(cfg);
    if (!nvmtl_air_nir_cache_resolve_dir(cfg->dir, sizeof cfg->dir))
        return 0;

    const char *mb = getenv(NVMTL_AIR_NIR_CACHE_MAX_BYTES_ENV);
    if (mb && mb[0]) {
        char *end = NULL;
        const unsigned long long v = strtoull(mb, &end, 10);
        if (end && end != mb && *end == '\0' && v >= 2048ULL) {
            cfg->max_bytes = v > NVMTL_AIR_NIR_CACHE_MAX_BYTES_LIMIT ? NVMTL_AIR_NIR_CACHE_MAX_BYTES_LIMIT
                                                                     : (uint64_t)v;
        }
    }
    const char *me = getenv(NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_ENV);
    if (me && me[0]) {
        char *end = NULL;
        const unsigned long v = strtoul(me, &end, 10);
        if (end && end != me && *end == '\0' && v >= 1u) {
            cfg->max_entries = v > NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_LIMIT
                                   ? NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_LIMIT : (uint32_t)v;
        }
    }
    return 1;
}

/* ---- Identity / key derivation ------------------------------------------- */

int nvmtl_air_nir_cache_dylib_fingerprint(const char *dylib_path, const char *compiler_tag,
                                          uint8_t out[32])
{
    if (!out || !dylib_path || !dylib_path[0])
        return -1;
    struct stat st;
    if (stat(dylib_path, &st) != 0)
        return -1;
    uint8_t pre[AIRC_KEY_PREIMAGE_MAX];
    memset(pre, 0, sizeof pre);
    size_t pos = 0;
    const char *domain = "NAIR-DFP-V1";
    const size_t dlen = strlen(domain) + 1u;
    if (dlen > sizeof pre)
        return -1;
    memcpy(pre + pos, domain, dlen);
    pos += dlen;
    airc_put_le32(pre + pos, NULLARC_AIR_NIR_ABI_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NVMTL_AIR_NIR_CACHE_REFL_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NVMTL_ISA_GFX_IP_GFX1103);
    pos += 4u;
    const uint64_t size = (uint64_t)st.st_size;
    for (unsigned i = 0; i < 8u; i++)
        pre[pos + i] = (uint8_t)((size >> (8u * i)) & 0xFFu);
    pos += 8u;
    const int64_t mtime_sec = (int64_t)st.st_mtime;
    for (unsigned i = 0; i < 8u; i++)
        pre[pos + i] = (uint8_t)(((uint64_t)mtime_sec >> (8u * i)) & 0xFFu);
    pos += 8u;
#if defined(__APPLE__)
    const long mtime_nsec = st.st_mtimespec.tv_nsec;
#else
    const long mtime_nsec = 0;
#endif
    for (unsigned i = 0; i < 8u; i++)
        pre[pos + i] = (uint8_t)(((uint64_t)mtime_nsec >> (8u * i)) & 0xFFu);
    pos += 8u;
    const char *tag = compiler_tag ? compiler_tag : NVMTL_AIR_NIR_CACHE_COMPILER_TAG;
    const size_t tlen = strlen(tag);
    if (pos + 4u + tlen + 1u + strlen(dylib_path) + 1u > sizeof pre)
        return -1;
    airc_put_le32(pre + pos, (uint32_t)tlen);
    pos += 4u;
    memcpy(pre + pos, tag, tlen + 1u);
    pos += tlen + 1u;
    const size_t plen = strlen(dylib_path);
    airc_put_le32(pre + pos, (uint32_t)plen);
    pos += 4u;
    memcpy(pre + pos, dylib_path, plen);
    pos += plen;
    return nvmtl_isa_sha256_bytes(pre, pos, out);
}

/* Copy the function name token `@name` that follows `ptr ` in a metadata node line. */
static int airc_copy_meta_fn_name(const char *line, size_t len, char out[NVMTL_ISA_ENTRY_NAME_MAX])
{
    const char *at = memchr(line, '@', len);
    if (!at)
        return 0;
    size_t i = 0;
    const char *p = at + 1u;
    const char *end = line + len;
    while (p < end && *p && *p != '(' && *p != ',' && *p != ' ' && *p != '\t' && *p != '}' &&
           *p != '\n' && *p != '\r') {
        if (i + 1u < NVMTL_ISA_ENTRY_NAME_MAX)
            out[i++] = *p;
        p++;
    }
    out[i] = '\0';
    return i > 0 ? 1 : 0;
}

int nvmtl_air_nir_cache_entry_name(const char *ll, size_t ll_len, uint32_t stage,
                                   char out[NVMTL_ISA_ENTRY_NAME_MAX])
{
    if (!out)
        return 0;
    const char *fallback = "air.nir.entry";
    snprintf(out, NVMTL_ISA_ENTRY_NAME_MAX, "%s", fallback);
    if (!ll || ll_len == 0)
        return 0;

    const char *key = "!air.kernel";
    size_t klen = 11u;
    if (stage == NVMTL_ISA_STAGE_VS) {
        key = "!air.vertex";
        klen = 11u;
    } else if (stage == NVMTL_ISA_STAGE_PS) {
        key = "!air.fragment";
        klen = 13u;
    }

    const char *p = ll;
    const char *ll_end = ll + ll_len;
    const char *root_id = NULL;
    size_t root_id_len = 0;
    while (p < ll_end) {
        const char *nl = memchr(p, '\n', (size_t)(ll_end - p));
        const size_t llen = nl ? (size_t)(nl - p) : (size_t)(ll_end - p);
        const char *s = p;
        while (s < p + llen && (*s == ' ' || *s == '\t'))
            s++;
        if ((size_t)(p + llen - s) > klen && memcmp(s, key, klen) == 0 &&
            (s[klen] == ' ' || s[klen] == '=')) {
            /* Find the first `!<digits>` metadata id token after the '='. */
            const char *eq = memchr(s, '=', (size_t)(p + llen - s));
            if (eq) {
                const char *r = eq + 1u;
                while (r + 1u < p + llen) {
                    if (*r == '!' && r[1] >= '0' && r[1] <= '9') {
                        const char *q = r + 1u;
                        while (q < p + llen && *q >= '0' && *q <= '9')
                            q++;
                        root_id = r;
                        root_id_len = (size_t)(q - r);
                        break;
                    }
                    r++;
                }
            }
            break;
        }
        if (!nl)
            break;
        p = nl + 1u;
    }
    if (!root_id || root_id_len == 0)
        return 0;

    /* Find the definition line `!N = !{ptr @fn, ...}`. */
    p = ll;
    while (p < ll_end) {
        const char *nl = memchr(p, '\n', (size_t)(ll_end - p));
        const size_t llen = nl ? (size_t)(nl - p) : (size_t)(ll_end - p);
        if (llen > root_id_len && memcmp(p, root_id, root_id_len) == 0 &&
            (p[root_id_len] == ' ' || p[root_id_len] == '=')) {
            size_t k = root_id_len;
            while (k < llen && (p[k] == ' ' || p[k] == '\t'))
                k++;
            if (k < llen && p[k] == '=') {
                if (airc_copy_meta_fn_name(p, llen, out))
                    return 1;
            }
        }
        if (!nl)
            break;
        p = nl + 1u;
    }
    return 0;
}

static int airc_spec_digest(const nvmtl_air_nir_cache_id_t *id, uint8_t out[32])
{
    uint8_t buf[AIRC_SPEC_MAX_BYTES];
    size_t pos = 0;
    const char *domain = "NAIR-SPEC-V1";
    const size_t dlen = strlen(domain) + 1u;
    if (dlen + 12u + 4u > sizeof buf)
        return -1;
    memcpy(buf + pos, domain, dlen);
    pos += dlen;
    for (unsigned i = 0; i < 3u; i++) {
        airc_put_le32(buf + pos, id->tg[i]);
        pos += 4u;
    }
    if (id->fc_spec_count > 0u && !id->fc_specs)
        return -1;
    if (id->fc_spec_count > 0u && id->fc_specs) {
        if (id->fc_spec_count > NULLARC_AIR_NIR_MAX_FC_SPECS)
            return -1;
        const nullarc_air_nir_fc_spec_t *sorted[NULLARC_AIR_NIR_MAX_FC_SPECS];
        for (uint32_t i = 0; i < id->fc_spec_count; i++)
            sorted[i] = &id->fc_specs[i];
        /* Insertion sort by location index: canonical key independent of caller order. */
        for (uint32_t i = 1; i < id->fc_spec_count; i++) {
            const nullarc_air_nir_fc_spec_t *v = sorted[i];
            uint32_t j = i;
            while (j > 0 && sorted[j - 1u]->index > v->index) {
                sorted[j] = sorted[j - 1u];
                j--;
            }
            sorted[j] = v;
        }
        if (pos + 4u > sizeof buf)
            return -1;
        airc_put_le32(buf + pos, id->fc_spec_count);
        pos += 4u;
        for (uint32_t i = 0; i < id->fc_spec_count; i++) {
            const nullarc_air_nir_fc_spec_t *s = sorted[i];
            if (s->byte_size == 0u || s->byte_size > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES ||
                (i > 0u && sorted[i - 1u]->index == s->index) ||
                (s->data_type != 0u && airc_fc_type_bytes(s->data_type) == 0u))
                return -1;
            if (pos + 12u + s->byte_size > sizeof buf)
                return -1;
            airc_put_le32(buf + pos, s->index);
            pos += 4u;
            airc_put_le32(buf + pos, s->data_type);
            pos += 4u;
            airc_put_le32(buf + pos, s->byte_size);
            pos += 4u;
            memcpy(buf + pos, s->value, s->byte_size);
            pos += s->byte_size;
        }
    } else {
        const char *spec = (id->fc_spec_str && id->fc_spec_str[0]) ? id->fc_spec_str
                                                                   : getenv("NULLARC_AIR_FC_SPEC");
        const uint8_t present = spec ? 1u : 0u;
        const size_t slen = spec ? strlen(spec) : 0u;
        if (pos + 1u + 4u + slen > sizeof buf)
            return -1;
        buf[pos++] = present;
        airc_put_le32(buf + pos, (uint32_t)slen);
        pos += 4u;
        if (slen) {
            memcpy(buf + pos, spec, slen);
            pos += slen;
        }
    }
    return nvmtl_isa_sha256_bytes(buf, pos, out);
}

nvmtl_isa_status_t nvmtl_air_nir_cache_build_meta(const nvmtl_air_nir_cache_id_t *id,
                                                  nvmtl_isa_entry_meta_t *out_meta)
{
    if (!id || !out_meta || !id->dylib_fingerprint)
        return NVMTL_ISA_ERR_ARG;
    if (id->abi_version == NVMTL_ISA_ABI_COMPUTE_V1) {
        if (id->stage != NVMTL_ISA_STAGE_CS)
            return NVMTL_ISA_ERR_ARG;
    } else if (id->abi_version == NVMTL_ISA_ABI_GRAPHICS_V2) {
        if (id->stage != NVMTL_ISA_STAGE_VS && id->stage != NVMTL_ISA_STAGE_PS)
            return NVMTL_ISA_ERR_ARG;
    } else {
        return NVMTL_ISA_ERR_ARG;
    }
    if (id->wave_size != 32u)
        return NVMTL_ISA_ERR_INVARIANT;
    if (id->ll_len > 0u && !id->ll)
        return NVMTL_ISA_ERR_ARG;

    memset(out_meta, 0, sizeof *out_meta);
    out_meta->air_nir_abi_version = id->abi_version;
    out_meta->stage = id->stage;
    out_meta->gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    out_meta->wave_size = id->wave_size;
    out_meta->flags = (id->request_flags & 0xFFu) | ((id->ext_flags & 0xFu) << 8) |
                      (id->allow_textures ? (1u << 12) : 0u) |
                      ((id->gfx_binding_opts & NVMTL_AIR_NIR_CACHE_FLAG_GFX_BIND_MASK)
                       << NVMTL_AIR_NIR_CACHE_FLAG_GFX_BIND_SHIFT);
    if (id->entry_name && id->entry_name[0]) {
        const size_t entry_len = strlen(id->entry_name);
        if (entry_len >= sizeof out_meta->entry_name)
            return NVMTL_ISA_ERR_ARG;
        for (size_t i = 0; i < entry_len; i++) {
            const unsigned char ch = (unsigned char)id->entry_name[i];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '$'))
                return NVMTL_ISA_ERR_ARG;
        }
        memcpy(out_meta->entry_name, id->entry_name, entry_len + 1u);
    } else {
        (void)nvmtl_air_nir_cache_entry_name(id->ll, id->ll_len, id->stage, out_meta->entry_name);
    }
    if (nvmtl_isa_sha256_bytes((const uint8_t *)(id->ll ? id->ll : ""), id->ll_len,
                               out_meta->input_ir_sha256) != 0)
        return NVMTL_ISA_ERR_ARG;
    if (airc_spec_digest(id, out_meta->spec_constants_sha256) != 0)
        return NVMTL_ISA_ERR_ARG;

    uint8_t pre[128];
    size_t pos = 0;
    const char *domain = "NAIR-CB-V1";
    const size_t dlen = strlen(domain) + 1u;
    memcpy(pre + pos, domain, dlen);
    pos += dlen;
    memcpy(pre + pos, id->dylib_fingerprint, 32u);
    pos += 32u;
    airc_put_le32(pre + pos, NVMTL_AIR_NIR_CACHE_REFL_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NULLARC_AIR_NIR_ABI_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION);
    pos += 4u;
    airc_put_le32(pre + pos, NVMTL_ISA_GFX_IP_GFX1103);
    pos += 4u;
    if (nvmtl_isa_sha256_bytes(pre, pos, out_meta->compiler_build_fingerprint) != 0)
        return NVMTL_ISA_ERR_ARG;
    return NVMTL_ISA_OK;
}

nvmtl_isa_status_t nvmtl_air_nir_cache_compute_key(const nvmtl_air_nir_cache_id_t *id,
                                                   nvmtl_isa_cache_key_t *out_key)
{
    if (!out_key)
        return NVMTL_ISA_ERR_ARG;
    nvmtl_isa_entry_meta_t meta;
    const nvmtl_isa_status_t st = nvmtl_air_nir_cache_build_meta(id, &meta);
    if (st != NVMTL_ISA_OK)
        return st;
    return nvmtl_isa_cache_compute_key(&meta, out_key);
}

/* ---- Reflection serialization -------------------------------------------- */

static int airc_serialize_compute(const nvmtl_air_nir_compiled *c, uint8_t *buf, size_t cap, size_t *out_len)
{
    if (!c || !buf || !out_len)
        return -1;
    if (!c->isa || c->isa_bytes == 0u || (c->isa_bytes % 4u) != 0u ||
        c->isa_bytes > NVMTL_ISA_MAX_CODE_BYTES)
        return -1;
    if (c->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || c->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
        c->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS || c->n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS)
        return -1;

    airc_wr_t w = {.buf = buf, .cap = cap, .len = 0, .err = 0};
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_REFL_MAGIC);
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_REFL_VERSION);
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_KIND_COMPUTE);
    airc_wr_u32(&w, NVMTL_ISA_STAGE_CS);
    airc_wr_u32(&w, (uint32_t)c->isa_bytes);
    airc_wr_u32(&w, c->instructions);
    airc_wr_u32(&w, c->vgprs);
    airc_wr_u32(&w, c->sgprs);
    airc_wr_u32(&w, c->lds_bytes);
    airc_wr_u32(&w, c->rsrc1);
    airc_wr_u32(&w, c->rsrc2);
    airc_wr_u32(&w, c->rsrc3);
    airc_wr_u32(&w, c->wave_size);
    airc_wr_u32(&w, c->exec_size);
    airc_wr_u32(&w, c->scratch_bytes_per_wave);
    airc_wr_u32(&w, c->user_sgpr_count);
    airc_wr_u32(&w, c->arg_abi);
    airc_wr_u32(&w, c->arg_buffer_bytes);
    airc_wr_u32(&w, c->n_buffers);
    airc_wr_u32(&w, c->n_scalars);
    airc_wr_u32(&w, c->n_arg_slots);
    airc_wr_u32(&w, c->layout_valid);
    airc_wr_u32(&w, c->tg[0]);
    airc_wr_u32(&w, c->tg[1]);
    airc_wr_u32(&w, c->tg[2]);
    airc_wr_u32(&w, c->has_textures);
    airc_wr_u32(&w, c->n_textures);
    airc_wr_u32(&w, c->n_samplers);
    airc_wr_u32(&w, c->desc_table_sgpr_offset);
    airc_wr_u32(&w, c->desc_table_bytes);
    airc_wr_u32(&w, c->n_tex_slots);
    airc_wr_u32(&w, c->has_argbuf);
    airc_wr_u32(&w, c->argbuf_mask);
    airc_wr_u32(&w, c->has_tex3d_or_cube);
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        airc_wr_u32(&w, c->arg_slots[i].kind);
        airc_wr_u32(&w, c->arg_slots[i].index);
        airc_wr_u32(&w, c->arg_slots[i].offset);
        airc_wr_u32(&w, c->arg_slots[i].size);
    }
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_BUFFERS; i++) {
        airc_wr_u32(&w, c->buffer_binding[i]);
        airc_wr_u32(&w, c->buffer_type_size[i]);
        airc_wr_u32(&w, c->buffer_type_align[i]);
    }
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SCALARS; i++) {
        airc_wr_u32(&w, c->scalar_binding[i]);
        airc_wr_u32(&w, c->scalar_bytes[i]);
    }
    for (unsigned i = 0; i < NVMTL_AIR_NIR_MAX_TEX_SLOTS; i++) {
        airc_wr_u32(&w, c->tex_slots[i].kind);
        airc_wr_u32(&w, c->tex_slots[i].metal_index);
        airc_wr_u32(&w, c->tex_slots[i].table_byte_off);
        airc_wr_u32(&w, c->tex_slots[i].access_write);
    }
    if (w.err)
        return -1;
    *out_len = w.len;
    return 0;
}

static nvmtl_isa_status_t airc_deserialize_compute(const uint8_t *buf, size_t len,
                                                   const uint8_t *isa, size_t isa_len,
                                                   nvmtl_air_nir_compiled *out)
{
    if (!buf || !out || !isa)
        return NVMTL_ISA_ERR_CORRUPT;
    memset(out, 0, sizeof *out);
    airc_rd_t r = {.buf = buf, .len = len, .pos = 0, .err = 0};
    const uint32_t magic = airc_rd_u32(&r);
    const uint32_t version = airc_rd_u32(&r);
    const uint32_t kind = airc_rd_u32(&r);
    const uint32_t stage = airc_rd_u32(&r);
    const uint32_t refl_isa = airc_rd_u32(&r);
    if (r.err || magic != NVMTL_AIR_NIR_CACHE_REFL_MAGIC ||
        version != NVMTL_AIR_NIR_CACHE_REFL_VERSION || kind != NVMTL_AIR_NIR_CACHE_KIND_COMPUTE ||
        stage != NVMTL_ISA_STAGE_CS || refl_isa != (uint32_t)isa_len)
        return NVMTL_ISA_ERR_CORRUPT;
    if (isa_len == 0u || (isa_len % 4u) != 0u || isa_len > NVMTL_ISA_MAX_CODE_BYTES)
        return NVMTL_ISA_ERR_CORRUPT;
    const uint32_t last = airc_get_le32(isa + isa_len - 4u);
    if (last != NVMTL_GFX11_S_ENDPGM)
        return NVMTL_ISA_ERR_CORRUPT;

    out->isa_bytes = isa_len;
    out->instructions = airc_rd_u32(&r);
    out->vgprs = airc_rd_u32(&r);
    out->sgprs = airc_rd_u32(&r);
    out->lds_bytes = airc_rd_u32(&r);
    out->rsrc1 = airc_rd_u32(&r);
    out->rsrc2 = airc_rd_u32(&r);
    out->rsrc3 = airc_rd_u32(&r);
    out->wave_size = airc_rd_u32(&r);
    out->exec_size = airc_rd_u32(&r);
    out->scratch_bytes_per_wave = airc_rd_u32(&r);
    out->user_sgpr_count = airc_rd_u32(&r);
    out->arg_abi = airc_rd_u32(&r);
    out->arg_buffer_bytes = airc_rd_u32(&r);
    out->n_buffers = airc_rd_u32(&r);
    out->n_scalars = airc_rd_u32(&r);
    out->n_arg_slots = airc_rd_u32(&r);
    out->layout_valid = airc_rd_u32(&r);
    out->tg[0] = airc_rd_u32(&r);
    out->tg[1] = airc_rd_u32(&r);
    out->tg[2] = airc_rd_u32(&r);
    out->has_textures = airc_rd_u32(&r);
    out->n_textures = airc_rd_u32(&r);
    out->n_samplers = airc_rd_u32(&r);
    out->desc_table_sgpr_offset = airc_rd_u32(&r);
    out->desc_table_bytes = airc_rd_u32(&r);
    out->n_tex_slots = airc_rd_u32(&r);
    out->has_argbuf = airc_rd_u32(&r);
    out->argbuf_mask = airc_rd_u32(&r);
    out->has_tex3d_or_cube = airc_rd_u32(&r);
    if (r.err || out->wave_size != 32u || out->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS ||
        out->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || out->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        out->n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
        (out->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT &&
         out->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE))
        return NVMTL_ISA_ERR_CORRUPT;
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        out->arg_slots[i].kind = airc_rd_u32(&r);
        out->arg_slots[i].index = airc_rd_u32(&r);
        out->arg_slots[i].offset = airc_rd_u32(&r);
        out->arg_slots[i].size = airc_rd_u32(&r);
    }
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_BUFFERS; i++) {
        out->buffer_binding[i] = airc_rd_u32(&r);
        out->buffer_type_size[i] = airc_rd_u32(&r);
        out->buffer_type_align[i] = airc_rd_u32(&r);
    }
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SCALARS; i++) {
        out->scalar_binding[i] = airc_rd_u32(&r);
        out->scalar_bytes[i] = airc_rd_u32(&r);
    }
    for (unsigned i = 0; i < NVMTL_AIR_NIR_MAX_TEX_SLOTS; i++) {
        out->tex_slots[i].kind = airc_rd_u32(&r);
        out->tex_slots[i].metal_index = airc_rd_u32(&r);
        out->tex_slots[i].table_byte_off = airc_rd_u32(&r);
        out->tex_slots[i].access_write = airc_rd_u32(&r);
    }
    if (r.err || r.pos != len)
        return NVMTL_ISA_ERR_CORRUPT;
    out->diagnostic[0] = '\0';
    return NVMTL_ISA_OK;
}

static int airc_serialize_graphics(const nullarc_air_nir_graphics_result_t *g, uint8_t *buf, size_t cap,
                                   size_t *out_len)
{
    if (!g || !buf || !out_len)
        return -1;
    if (!g->isa || g->isa_bytes == 0u || (g->isa_bytes % 4u) != 0u ||
        g->isa_bytes > NVMTL_ISA_MAX_CODE_BYTES)
        return -1;
    if (g->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || g->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS ||
        g->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        g->spi_ps_input_cntl_count > NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL)
        return -1;

    airc_wr_t w = {.buf = buf, .cap = cap, .len = 0, .err = 0};
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_REFL_MAGIC);
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_REFL_VERSION);
    airc_wr_u32(&w, NVMTL_AIR_NIR_CACHE_KIND_GRAPHICS);
    airc_wr_u32(&w, g->stage);
    airc_wr_u32(&w, g->reason);
    airc_wr_u32(&w, (uint32_t)g->isa_bytes);
    airc_wr_u32(&w, g->instructions);
    airc_wr_u32(&w, g->vgprs);
    airc_wr_u32(&w, g->sgprs);
    airc_wr_u32(&w, g->lds_bytes);
    airc_wr_u32(&w, g->wave_size);
    airc_wr_u32(&w, g->exec_size);
    airc_wr_u32(&w, g->scratch_bytes_per_wave);
    airc_wr_u32(&w, g->rsrc1);
    airc_wr_u32(&w, g->rsrc2);
    airc_wr_u32(&w, g->rsrc3);
    airc_wr_u32(&w, g->rsrc4);
    airc_wr_u32(&w, g->num_inputs);
    airc_wr_u32(&w, g->num_outputs);
    airc_wr_u32(&w, g->has_discard);
    airc_wr_u32(&w, g->has_textures);
    airc_wr_u32(&w, g->n_textures);
    airc_wr_u32(&w, g->n_samplers);
    airc_wr_u32(&w, g->spi_vs_out_config);
    airc_wr_u32(&w, g->spi_shader_pos_format);
    airc_wr_u32(&w, g->pa_cl_vs_out_cntl);
    airc_wr_u32(&w, g->vs_param_exports);
    airc_wr_u32(&w, g->vs_has_attr_ring);
    airc_wr_u32(&w, g->spi_ps_input_ena);
    airc_wr_u32(&w, g->spi_ps_input_addr);
    airc_wr_u32(&w, g->spi_ps_in_control);
    airc_wr_u32(&w, g->spi_shader_col_format);
    airc_wr_u32(&w, g->cb_shader_mask);
    airc_wr_u32(&w, g->spi_baryc_cntl);
    airc_wr_u32(&w, g->db_shader_control);
    airc_wr_u32(&w, g->spi_ps_input_cntl_count);
    for (unsigned i = 0; i < NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL; i++)
        airc_wr_u32(&w, g->spi_ps_input_cntl[i]);
    airc_wr_u32(&w, g->user_sgprs);
    airc_wr_u32(&w, g->desc_table_sgpr_offset);
    airc_wr_u32(&w, g->attr_ring_sgpr_offset);
    airc_wr_u32(&w, g->arg_abi);
    airc_wr_u32(&w, g->arg_buffer_bytes);
    airc_wr_u32(&w, g->n_buffers);
    airc_wr_u32(&w, g->n_scalars);
    airc_wr_u32(&w, g->n_arg_slots);
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        airc_wr_u32(&w, g->arg_slots[i].kind);
        airc_wr_u32(&w, g->arg_slots[i].index);
        airc_wr_u32(&w, g->arg_slots[i].offset);
        airc_wr_u32(&w, g->arg_slots[i].size);
    }
    if (w.err)
        return -1;
    *out_len = w.len;
    return 0;
}

static nvmtl_isa_status_t airc_deserialize_graphics(const uint8_t *buf, size_t len,
                                                    const uint8_t *isa, size_t isa_len,
                                                    nullarc_air_nir_graphics_result_t *out)
{
    if (!buf || !out || !isa)
        return NVMTL_ISA_ERR_CORRUPT;
    memset(out, 0, sizeof *out);
    airc_rd_t r = {.buf = buf, .len = len, .pos = 0, .err = 0};
    const uint32_t magic = airc_rd_u32(&r);
    const uint32_t version = airc_rd_u32(&r);
    const uint32_t kind = airc_rd_u32(&r);
    const uint32_t stage = airc_rd_u32(&r);
    const uint32_t reason = airc_rd_u32(&r);
    const uint32_t refl_isa = airc_rd_u32(&r);
    if (r.err || magic != NVMTL_AIR_NIR_CACHE_REFL_MAGIC ||
        version != NVMTL_AIR_NIR_CACHE_REFL_VERSION || kind != NVMTL_AIR_NIR_CACHE_KIND_GRAPHICS ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT) ||
        reason != NULLARC_AIR_NIR_GFX_REASON_OK || refl_isa != (uint32_t)isa_len)
        return NVMTL_ISA_ERR_CORRUPT;
    if (isa_len == 0u || (isa_len % 4u) != 0u || isa_len > NVMTL_ISA_MAX_CODE_BYTES)
        return NVMTL_ISA_ERR_CORRUPT;
    if (airc_get_le32(isa + isa_len - 4u) != NVMTL_GFX11_S_ENDPGM)
        return NVMTL_ISA_ERR_CORRUPT;

    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    out->stage = stage;
    out->reason = reason;
    out->isa_bytes = isa_len;
    out->instructions = airc_rd_u32(&r);
    out->vgprs = airc_rd_u32(&r);
    out->sgprs = airc_rd_u32(&r);
    out->lds_bytes = airc_rd_u32(&r);
    out->wave_size = airc_rd_u32(&r);
    out->exec_size = airc_rd_u32(&r);
    out->scratch_bytes_per_wave = airc_rd_u32(&r);
    out->rsrc1 = airc_rd_u32(&r);
    out->rsrc2 = airc_rd_u32(&r);
    out->rsrc3 = airc_rd_u32(&r);
    out->rsrc4 = airc_rd_u32(&r);
    out->num_inputs = airc_rd_u32(&r);
    out->num_outputs = airc_rd_u32(&r);
    out->has_discard = airc_rd_u32(&r);
    out->has_textures = airc_rd_u32(&r);
    out->n_textures = airc_rd_u32(&r);
    out->n_samplers = airc_rd_u32(&r);
    out->spi_vs_out_config = airc_rd_u32(&r);
    out->spi_shader_pos_format = airc_rd_u32(&r);
    out->pa_cl_vs_out_cntl = airc_rd_u32(&r);
    out->vs_param_exports = airc_rd_u32(&r);
    out->vs_has_attr_ring = airc_rd_u32(&r);
    out->spi_ps_input_ena = airc_rd_u32(&r);
    out->spi_ps_input_addr = airc_rd_u32(&r);
    out->spi_ps_in_control = airc_rd_u32(&r);
    out->spi_shader_col_format = airc_rd_u32(&r);
    out->cb_shader_mask = airc_rd_u32(&r);
    out->spi_baryc_cntl = airc_rd_u32(&r);
    out->db_shader_control = airc_rd_u32(&r);
    out->spi_ps_input_cntl_count = airc_rd_u32(&r);
    for (unsigned i = 0; i < NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL; i++)
        out->spi_ps_input_cntl[i] = airc_rd_u32(&r);
    out->user_sgprs = airc_rd_u32(&r);
    out->desc_table_sgpr_offset = airc_rd_u32(&r);
    out->attr_ring_sgpr_offset = airc_rd_u32(&r);
    out->arg_abi = airc_rd_u32(&r);
    out->arg_buffer_bytes = airc_rd_u32(&r);
    out->n_buffers = airc_rd_u32(&r);
    out->n_scalars = airc_rd_u32(&r);
    out->n_arg_slots = airc_rd_u32(&r);
    if (r.err || out->wave_size != 32u || out->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS ||
        out->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || out->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        out->spi_ps_input_cntl_count > NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL ||
        (out->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT &&
         out->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE))
        return NVMTL_ISA_ERR_CORRUPT;
    if (out->stage == NULLARC_AIR_NIR_STAGE_FRAGMENT &&
        (out->spi_ps_input_ena == 0u || out->spi_ps_input_addr == 0u))
        return NVMTL_ISA_ERR_CORRUPT;
    for (unsigned i = 0; i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        out->arg_slots[i].kind = airc_rd_u32(&r);
        out->arg_slots[i].index = airc_rd_u32(&r);
        out->arg_slots[i].offset = airc_rd_u32(&r);
        out->arg_slots[i].size = airc_rd_u32(&r);
    }
    if (r.err || r.pos != len)
        return NVMTL_ISA_ERR_CORRUPT;
    out->diagnostic[0] = '\0';
    return NVMTL_ISA_OK;
}

/* ---- Cache handle -------------------------------------------------------- */

struct nvmtl_air_nir_isa_cache {
    nvmtl_isa_cache_t *native;
    pthread_mutex_t lock;
    nvmtl_air_nir_isa_cache_stats_t stats;
};

/* Create missing parent directories of `dir` (mode 0700). Parent components may be symlinks (e.g. /tmp on macOS)
 * but must resolve to directories; the final cache directory itself is created and symlink-checked by
 * nvmtl_isa_cache_open. */
static int airc_ensure_parent_dirs(const char *dir)
{
    char tmp[NVMTL_ISA_CACHE_DIR_MAX];
    size_t n = strlen(dir);
    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, dir, n + 1u);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] != '/')
            continue;
        tmp[i] = '\0';
        struct stat st;
        if (stat(tmp, &st) != 0) {
            if (errno != ENOENT)
                return -1;
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
                return -1;
            if (stat(tmp, &st) != 0)
                return -1;
        }
        if (!S_ISDIR(st.st_mode))
            return -1;
        tmp[i] = '/';
    }
    return 0;
}

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_open(const nvmtl_air_nir_isa_cache_config_t *cfg,
                                                nvmtl_air_nir_isa_cache_t **out_cache)
{
    if (!cfg || !out_cache)
        return NVMTL_ISA_ERR_ARG;
    *out_cache = NULL;
    if (cfg->dir[0] == '\0')
        return NVMTL_ISA_ERR_ARG;
    if (cfg->max_bytes == 0u || cfg->max_bytes > NVMTL_AIR_NIR_CACHE_MAX_BYTES_LIMIT ||
        cfg->max_entries == 0u || cfg->max_entries > NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_LIMIT)
        return NVMTL_ISA_ERR_ARG;
    if (airc_ensure_parent_dirs(cfg->dir) != 0)
        return NVMTL_ISA_ERR_IO;

    nvmtl_isa_cache_config_t nc;
    nvmtl_isa_cache_config_init(&nc, cfg->dir);
    nc.max_bytes = cfg->max_bytes;
    nc.max_entries = cfg->max_entries;
    nc.require_wave32 = 1u;
    nc.fsync_writes = 1u;
    nc.prewarm_max_keys = 32u;

    nvmtl_air_nir_isa_cache_t *c = calloc(1, sizeof *c);
    if (!c)
        return NVMTL_ISA_ERR_OOM;
    if (pthread_mutex_init(&c->lock, NULL) != 0) {
        free(c);
        return NVMTL_ISA_ERR_OOM;
    }
    const nvmtl_isa_status_t st = nvmtl_isa_cache_open(&nc, &c->native);
    if (st != NVMTL_ISA_OK) {
        pthread_mutex_destroy(&c->lock);
        free(c);
        return st;
    }
    *out_cache = c;
    return NVMTL_ISA_OK;
}

void nvmtl_air_nir_isa_cache_close(nvmtl_air_nir_isa_cache_t *cache)
{
    if (!cache)
        return;
    if (cache->native)
        nvmtl_isa_cache_close(cache->native);
    pthread_mutex_destroy(&cache->lock);
    free(cache);
}

void nvmtl_air_nir_isa_cache_stats(nvmtl_air_nir_isa_cache_t *cache,
                                   nvmtl_air_nir_isa_cache_stats_t *out_stats)
{
    if (!out_stats)
        return;
    memset(out_stats, 0, sizeof *out_stats);
    if (!cache)
        return;
    pthread_mutex_lock(&cache->lock);
    *out_stats = cache->stats;
    pthread_mutex_unlock(&cache->lock);
}

static void airc_meta_with_compute_program(const nvmtl_isa_entry_meta_t *meta, const nvmtl_air_nir_compiled *c,
                                           nvmtl_isa_entry_meta_t *out)
{
    *out = *meta;
    out->rsrc1 = c->rsrc1;
    out->rsrc2 = c->rsrc2;
    out->rsrc3 = c->rsrc3;
    out->rsrc4 = 0u;
    out->lds_bytes = c->lds_bytes;
    out->scratch_bytes = c->scratch_bytes_per_wave;
    out->spi_ps_input_ena = 0u;
    out->spi_ps_input_addr = 0u;
    out->num_sgprs = c->sgprs;
    out->num_vgprs = c->vgprs;
}

static void airc_meta_with_graphics_program(const nvmtl_isa_entry_meta_t *meta,
                                            const nullarc_air_nir_graphics_result_t *g,
                                            nvmtl_isa_entry_meta_t *out)
{
    *out = *meta;
    out->rsrc1 = g->rsrc1;
    out->rsrc2 = g->rsrc2;
    out->rsrc3 = g->rsrc3;
    out->rsrc4 = g->rsrc4;
    out->lds_bytes = g->lds_bytes;
    out->scratch_bytes = g->scratch_bytes_per_wave;
    out->spi_ps_input_ena = g->spi_ps_input_ena;
    out->spi_ps_input_addr = g->spi_ps_input_addr;
    out->num_sgprs = g->sgprs;
    out->num_vgprs = g->vgprs;
}

static int airc_bad_entry_status(nvmtl_isa_status_t st)
{
    return st == NVMTL_ISA_ERR_CORRUPT || st == NVMTL_ISA_ERR_VERSION ||
           st == NVMTL_ISA_ERR_INVARIANT || st == NVMTL_ISA_ERR_OVERSIZE ||
           st == NVMTL_ISA_ERR_SYMLINK;
}

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_get_compute(nvmtl_air_nir_isa_cache_t *cache,
                                                       const nvmtl_isa_entry_meta_t *meta,
                                                       nvmtl_air_nir_compiled *out)
{
    if (!cache || !meta || !out)
        return NVMTL_ISA_ERR_ARG;
    memset(out, 0, sizeof *out);
    nvmtl_isa_entry_meta_t got;
    memset(&got, 0, sizeof got);
    uint8_t *code = NULL;
    uint8_t *res = NULL;
    size_t code_sz = 0, res_sz = 0;

    pthread_mutex_lock(&cache->lock);
    const nvmtl_isa_status_t st = nvmtl_isa_cache_load(cache->native, meta, &got, &code, &code_sz,
                                                       &res, &res_sz);
    if (st == NVMTL_ISA_OK) {
        nvmtl_air_nir_compiled tmp;
        if (airc_deserialize_compute(res, res_sz, code, code_sz, &tmp) != NVMTL_ISA_OK) {
            cache->stats.corrupt_rejects++;
            pthread_mutex_unlock(&cache->lock);
            free(code);
            free(res);
            return NVMTL_ISA_ERR_CORRUPT;
        }
        tmp.isa = code;
        tmp.isa_bytes = code_sz;
        *out = tmp;
        free(res);
        cache->stats.hits++;
        pthread_mutex_unlock(&cache->lock);
        return NVMTL_ISA_OK;
    }
    if (st == NVMTL_ISA_ERR_MISS)
        cache->stats.misses++;
    else if (airc_bad_entry_status(st))
        cache->stats.corrupt_rejects++;
    pthread_mutex_unlock(&cache->lock);
    free(code);
    free(res);
    return st;
}

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_put_compute(nvmtl_air_nir_isa_cache_t *cache,
                                                       const nvmtl_isa_entry_meta_t *meta,
                                                       const nvmtl_air_nir_compiled *c)
{
    if (!cache || !meta || !c || !c->isa || c->isa_bytes == 0u)
        return NVMTL_ISA_ERR_ARG;
    uint8_t blob[AIRC_REFL_MAX_BYTES];
    size_t blob_len = 0;
    if (airc_serialize_compute(c, blob, sizeof blob, &blob_len) != 0)
        return NVMTL_ISA_ERR_INVARIANT;
    nvmtl_isa_entry_meta_t m;
    airc_meta_with_compute_program(meta, c, &m);

    pthread_mutex_lock(&cache->lock);
    const nvmtl_isa_status_t st = nvmtl_isa_cache_store(cache->native, &m, c->isa, c->isa_bytes,
                                                        blob, blob_len);
    if (st == NVMTL_ISA_OK)
        cache->stats.stores++;
    else
        cache->stats.store_failures++;
    pthread_mutex_unlock(&cache->lock);
    return st;
}

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_get_graphics(nvmtl_air_nir_isa_cache_t *cache,
                                                        const nvmtl_isa_entry_meta_t *meta,
                                                        nullarc_air_nir_graphics_result_t *out)
{
    if (!cache || !meta || !out)
        return NVMTL_ISA_ERR_ARG;
    memset(out, 0, sizeof *out);
    nvmtl_isa_entry_meta_t got;
    memset(&got, 0, sizeof got);
    uint8_t *code = NULL;
    uint8_t *res = NULL;
    size_t code_sz = 0, res_sz = 0;

    pthread_mutex_lock(&cache->lock);
    const nvmtl_isa_status_t st = nvmtl_isa_cache_load(cache->native, meta, &got, &code, &code_sz,
                                                       &res, &res_sz);
    if (st == NVMTL_ISA_OK) {
        nullarc_air_nir_graphics_result_t tmp;
        if (airc_deserialize_graphics(res, res_sz, code, code_sz, &tmp) != NVMTL_ISA_OK) {
            cache->stats.corrupt_rejects++;
            pthread_mutex_unlock(&cache->lock);
            free(code);
            free(res);
            return NVMTL_ISA_ERR_CORRUPT;
        }
        tmp.isa = code;
        tmp.isa_bytes = code_sz;
        *out = tmp;
        free(res);
        cache->stats.hits++;
        pthread_mutex_unlock(&cache->lock);
        return NVMTL_ISA_OK;
    }
    if (st == NVMTL_ISA_ERR_MISS)
        cache->stats.misses++;
    else if (airc_bad_entry_status(st))
        cache->stats.corrupt_rejects++;
    pthread_mutex_unlock(&cache->lock);
    free(code);
    free(res);
    return st;
}

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_put_graphics(nvmtl_air_nir_isa_cache_t *cache,
                                                        const nvmtl_isa_entry_meta_t *meta,
                                                        const nullarc_air_nir_graphics_result_t *r)
{
    if (!cache || !meta || !r || !r->isa || r->isa_bytes == 0u)
        return NVMTL_ISA_ERR_ARG;
    uint8_t blob[AIRC_REFL_MAX_BYTES];
    size_t blob_len = 0;
    if (airc_serialize_graphics(r, blob, sizeof blob, &blob_len) != 0)
        return NVMTL_ISA_ERR_INVARIANT;
    nvmtl_isa_entry_meta_t m;
    airc_meta_with_graphics_program(meta, r, &m);

    pthread_mutex_lock(&cache->lock);
    const nvmtl_isa_status_t st = nvmtl_isa_cache_store(cache->native, &m, r->isa, r->isa_bytes,
                                                        blob, blob_len);
    if (st == NVMTL_ISA_OK)
        cache->stats.stores++;
    else
        cache->stats.store_failures++;
    pthread_mutex_unlock(&cache->lock);
    return st;
}
