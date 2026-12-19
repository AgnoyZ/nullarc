/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_funcconst.c - Standalone Metal Function Constants specialization
 * engine, canonical SHA-256 ISA cache key integration, and offline dead-branch
 * predicate evaluator (Item 188 / P8-3).
 *
 * Pure C11, zero external library dependencies (self-contained FIPS 180-4
 * SHA-256). Strictly offline: no Vulkan, RADV, ObjC, or IOKit calls.
 */
#include "nvmtl_native_funcconst.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal Table Layout ----------------------------------------------- */

struct nvmtl_funcconst_table {
    nvmtl_funcconst_decl_t  *decls;    /* optional schema, sorted by index */
    uint32_t                 n_decls;
    nvmtl_funcconst_entry_t *entries;  /* kept sorted strictly ascending by index */
    uint32_t                 n_entries;
    uint32_t                 cap_entries;
};

/* ---- Self-Contained FIPS 180-4 SHA-256 ----------------------------------- */

typedef struct {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  block[64];
    size_t   block_len;
} fc_sha256_ctx_t;

static const uint32_t fc_sha256_k[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
    0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
    0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
    0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
    0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
    0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
};

static inline uint32_t fc_rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t fc_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void fc_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void fc_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void fc_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t fc_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t fc_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void fc_sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned i = 0u; i < 16u; ++i)
        w[i] = fc_get_be32(block + 4u * i);
    for (unsigned i = 16u; i < 64u; ++i) {
        const uint32_t s0 = fc_rotr32(w[i - 15u], 7u) ^
                            fc_rotr32(w[i - 15u], 18u) ^
                            (w[i - 15u] >> 3);
        const uint32_t s1 = fc_rotr32(w[i - 2u], 17u) ^
                            fc_rotr32(w[i - 2u], 19u) ^
                            (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (unsigned i = 0u; i < 64u; ++i) {
        const uint32_t s1 = fc_rotr32(e, 6u) ^ fc_rotr32(e, 11u) ^ fc_rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + s1 + ch + fc_sha256_k[i] + w[i];
        const uint32_t s0 = fc_rotr32(a, 2u) ^ fc_rotr32(a, 13u) ^ fc_rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void fc_sha256_init(fc_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6A09E667u; ctx->state[1] = 0xBB67AE85u;
    ctx->state[2] = 0x3C6EF372u; ctx->state[3] = 0xA54FF53Au;
    ctx->state[4] = 0x510E527Fu; ctx->state[5] = 0x9B05688Cu;
    ctx->state[6] = 0x1F83D9ABu; ctx->state[7] = 0x5BE0CD19u;
    ctx->total_bytes = 0ull;
    ctx->block_len = 0u;
}

static void fc_sha256_update(fc_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!data || len == 0u) return;
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0u;
    if (ctx->block_len > 0u) {
        const size_t need = 64u - ctx->block_len;
        const size_t take = len < need ? len : need;
        memcpy(ctx->block + ctx->block_len, data, take);
        ctx->block_len += take;
        off += take;
        if (ctx->block_len == 64u) {
            fc_sha256_transform(ctx->state, ctx->block);
            ctx->block_len = 0u;
        }
    }
    while (off + 64u <= len) {
        fc_sha256_transform(ctx->state, data + off);
        off += 64u;
    }
    if (off < len) {
        ctx->block_len = len - off;
        memcpy(ctx->block, data + off, ctx->block_len);
    }
}

static void fc_sha256_final(fc_sha256_ctx_t *ctx, uint8_t out[32])
{
    const uint64_t bit_len = ctx->total_bytes * 8ull;
    uint8_t pad[72];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80u;
    size_t pad_len = (ctx->block_len < 56u) ? (56u - ctx->block_len)
                                            : (120u - ctx->block_len);
    if (pad_len > sizeof(pad)) pad_len = sizeof(pad);
    fc_sha256_update(ctx, pad, pad_len);

    uint8_t len_be[8];
    for (unsigned i = 0u; i < 8u; ++i)
        len_be[i] = (uint8_t)((bit_len >> (56u - 8u * i)) & 0xFFu);
    fc_sha256_update(ctx, len_be, sizeof(len_be));

    for (unsigned i = 0u; i < 8u; ++i)
        fc_put_be32(out + 4u * i, ctx->state[i]);
}

/* ---- Type Metadata Table ------------------------------------------------- */

typedef enum {
    FC_BASE_NONE = 0,
    FC_BASE_BOOL,
    FC_BASE_INT8,
    FC_BASE_INT16,
    FC_BASE_INT32,
    FC_BASE_UINT8,
    FC_BASE_UINT16,
    FC_BASE_UINT32,
    FC_BASE_FLOAT16,
    FC_BASE_FLOAT32
} fc_base_kind_t;

typedef struct {
    fc_base_kind_t base;
    uint32_t       elem_bytes;
    uint32_t       components;
    const char    *name;
} fc_type_info_t;

static const fc_type_info_t k_fc_types[NVMTL_FC_TYPE_COUNT] = {
    [NVMTL_FC_TYPE_INVALID]  = { FC_BASE_NONE,    0u, 0u, "invalid"  },

    [NVMTL_FC_TYPE_BOOL]     = { FC_BASE_BOOL,    1u, 1u, "bool"     },
    [NVMTL_FC_TYPE_INT8]     = { FC_BASE_INT8,    1u, 1u, "int8"     },
    [NVMTL_FC_TYPE_INT16]    = { FC_BASE_INT16,   2u, 1u, "int16"    },
    [NVMTL_FC_TYPE_INT32]    = { FC_BASE_INT32,   4u, 1u, "int32"    },
    [NVMTL_FC_TYPE_UINT8]    = { FC_BASE_UINT8,   1u, 1u, "uint8"    },
    [NVMTL_FC_TYPE_UINT16]   = { FC_BASE_UINT16,  2u, 1u, "uint16"   },
    [NVMTL_FC_TYPE_UINT32]   = { FC_BASE_UINT32,  4u, 1u, "uint32"   },
    [NVMTL_FC_TYPE_FLOAT16]  = { FC_BASE_FLOAT16, 2u, 1u, "float16"  },
    [NVMTL_FC_TYPE_FLOAT32]  = { FC_BASE_FLOAT32, 4u, 1u, "float32"  },

    [NVMTL_FC_TYPE_BOOL2]    = { FC_BASE_BOOL,    1u, 2u, "bool2"    },
    [NVMTL_FC_TYPE_INT8X2]   = { FC_BASE_INT8,    1u, 2u, "int8x2"   },
    [NVMTL_FC_TYPE_INT16X2]  = { FC_BASE_INT16,   2u, 2u, "int16x2"  },
    [NVMTL_FC_TYPE_INT32X2]  = { FC_BASE_INT32,   4u, 2u, "int32x2"  },
    [NVMTL_FC_TYPE_UINT8X2]  = { FC_BASE_UINT8,   1u, 2u, "uint8x2"  },
    [NVMTL_FC_TYPE_UINT16X2] = { FC_BASE_UINT16,  2u, 2u, "uint16x2" },
    [NVMTL_FC_TYPE_UINT32X2] = { FC_BASE_UINT32,  4u, 2u, "uint32x2" },
    [NVMTL_FC_TYPE_FLOAT16X2]= { FC_BASE_FLOAT16, 2u, 2u, "float16x2"},
    [NVMTL_FC_TYPE_FLOAT32X2]= { FC_BASE_FLOAT32, 4u, 2u, "float32x2"},

    [NVMTL_FC_TYPE_BOOL3]    = { FC_BASE_BOOL,    1u, 3u, "bool3"    },
    [NVMTL_FC_TYPE_INT8X3]   = { FC_BASE_INT8,    1u, 3u, "int8x3"   },
    [NVMTL_FC_TYPE_INT16X3]  = { FC_BASE_INT16,   2u, 3u, "int16x3"  },
    [NVMTL_FC_TYPE_INT32X3]  = { FC_BASE_INT32,   4u, 3u, "int32x3"  },
    [NVMTL_FC_TYPE_UINT8X3]  = { FC_BASE_UINT8,   1u, 3u, "uint8x3"  },
    [NVMTL_FC_TYPE_UINT16X3] = { FC_BASE_UINT16,  2u, 3u, "uint16x3" },
    [NVMTL_FC_TYPE_UINT32X3] = { FC_BASE_UINT32,  4u, 3u, "uint32x3" },
    [NVMTL_FC_TYPE_FLOAT16X3]= { FC_BASE_FLOAT16, 2u, 3u, "float16x3"},
    [NVMTL_FC_TYPE_FLOAT32X3]= { FC_BASE_FLOAT32, 4u, 3u, "float32x3"},

    [NVMTL_FC_TYPE_BOOL4]    = { FC_BASE_BOOL,    1u, 4u, "bool4"    },
    [NVMTL_FC_TYPE_INT8X4]   = { FC_BASE_INT8,    1u, 4u, "int8x4"   },
    [NVMTL_FC_TYPE_INT16X4]  = { FC_BASE_INT16,   2u, 4u, "int16x4"  },
    [NVMTL_FC_TYPE_INT32X4]  = { FC_BASE_INT32,   4u, 4u, "int32x4"  },
    [NVMTL_FC_TYPE_UINT8X4]  = { FC_BASE_UINT8,   1u, 4u, "uint8x4"  },
    [NVMTL_FC_TYPE_UINT16X4] = { FC_BASE_UINT16,  2u, 4u, "uint16x4" },
    [NVMTL_FC_TYPE_UINT32X4] = { FC_BASE_UINT32,  4u, 4u, "uint32x4" },
    [NVMTL_FC_TYPE_FLOAT16X4]= { FC_BASE_FLOAT16, 2u, 4u, "float16x4"},
    [NVMTL_FC_TYPE_FLOAT32X4]= { FC_BASE_FLOAT32, 4u, 4u, "float32x4"}
};

static const fc_type_info_t *get_type_info(nvmtl_funcconst_type_t type)
{
    if (type <= NVMTL_FC_TYPE_INVALID || type >= NVMTL_FC_TYPE_COUNT)
        return NULL;
    return &k_fc_types[type];
}

uint32_t nvmtl_funcconst_type_size(nvmtl_funcconst_type_t type)
{
    const fc_type_info_t *ti = get_type_info(type);
    return ti ? (ti->elem_bytes * ti->components) : 0u;
}

uint32_t nvmtl_funcconst_type_components(nvmtl_funcconst_type_t type)
{
    const fc_type_info_t *ti = get_type_info(type);
    return ti ? ti->components : 0u;
}

const char *nvmtl_funcconst_type_name(nvmtl_funcconst_type_t type)
{
    const fc_type_info_t *ti = get_type_info(type);
    return ti ? ti->name : "invalid";
}

const char *nvmtl_funcconst_status_name(nvmtl_funcconst_status_t status)
{
    switch (status) {
    case NVMTL_FUNCCONST_OK:                return "ok";
    case NVMTL_FUNCCONST_ERR_ARG:           return "invalid argument";
    case NVMTL_FUNCCONST_ERR_OOM:           return "out of memory";
    case NVMTL_FUNCCONST_ERR_LIMIT:         return "constant count limit exceeded";
    case NVMTL_FUNCCONST_ERR_INDEX:         return "constant index out of range";
    case NVMTL_FUNCCONST_ERR_TYPE_MISMATCH: return "constant type mismatch";
    case NVMTL_FUNCCONST_ERR_SIZE_MISMATCH: return "constant value byte size mismatch";
    case NVMTL_FUNCCONST_ERR_MISSING_REQ:   return "required function constant missing";
    case NVMTL_FUNCCONST_ERR_DUPLICATE:     return "duplicate constant declaration";
    case NVMTL_FUNCCONST_ERR_NOT_FOUND:     return "constant not found in schema";
    case NVMTL_FUNCCONST_ERR_PREDICATE:     return "invalid predicate or incompatible constant type";
    }
    return "unknown";
}

/* ---- Canonical Value Normalization --------------------------------------- */

static void canonicalize_value(const fc_type_info_t *ti,
                               const uint8_t *src,
                               uint8_t dst[NVMTL_FUNCCONST_MAX_VALUE_BYTES])
{
    memset(dst, 0, NVMTL_FUNCCONST_MAX_VALUE_BYTES);
    const uint32_t total = ti->elem_bytes * ti->components;

    switch (ti->base) {
    case FC_BASE_BOOL:
        for (uint32_t i = 0u; i < ti->components; ++i)
            dst[i] = src[i] ? 1u : 0u;
        break;

    case FC_BASE_FLOAT16:
        for (uint32_t i = 0u; i < ti->components; ++i) {
            uint16_t bits = 0u;
            memcpy(&bits, src + 2u * i, 2u);
            /* Canonicalize any IEEE-754 half NaN to quiet NaN 0x7E00. */
            if ((bits & 0x7C00u) == 0x7C00u && (bits & 0x03FFu) != 0u)
                bits = 0x7E00u;
            fc_put_le16(dst + 2u * i, bits);
        }
        break;

    case FC_BASE_FLOAT32:
        for (uint32_t i = 0u; i < ti->components; ++i) {
            uint32_t bits = 0u;
            memcpy(&bits, src + 4u * i, 4u);
            /* Canonicalize any IEEE-754 float32 NaN to quiet NaN 0x7FC00000. */
            if ((bits & 0x7F800000u) == 0x7F800000u && (bits & 0x007FFFFFu) != 0u)
                bits = 0x7FC00000u;
            fc_put_le32(dst + 4u * i, bits);
        }
        break;

    case FC_BASE_INT16:
    case FC_BASE_UINT16:
        for (uint32_t i = 0u; i < ti->components; ++i) {
            uint16_t v = 0u;
            memcpy(&v, src + 2u * i, 2u);
            fc_put_le16(dst + 2u * i, v);
        }
        break;

    case FC_BASE_INT32:
    case FC_BASE_UINT32:
        for (uint32_t i = 0u; i < ti->components; ++i) {
            uint32_t v = 0u;
            memcpy(&v, src + 4u * i, 4u);
            fc_put_le32(dst + 4u * i, v);
        }
        break;

    case FC_BASE_INT8:
    case FC_BASE_UINT8:
    default:
        memcpy(dst, src, total);
        break;
    }
}

/* ---- Schema Helpers ------------------------------------------------------ */

static int decl_cmp(const void *a, const void *b)
{
    const nvmtl_funcconst_decl_t *da = (const nvmtl_funcconst_decl_t *)a;
    const nvmtl_funcconst_decl_t *db = (const nvmtl_funcconst_decl_t *)b;
    if (da->index < db->index) return -1;
    if (da->index > db->index) return 1;
    return 0;
}

static const nvmtl_funcconst_decl_t *find_decl_by_index(
    const nvmtl_funcconst_decl_t *decls,
    uint32_t n_decls,
    uint32_t index)
{
    uint32_t lo = 0u, hi = n_decls;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (index < decls[mid].index) hi = mid;
        else if (index > decls[mid].index) lo = mid + 1u;
        else return &decls[mid];
    }
    return NULL;
}

static const nvmtl_funcconst_decl_t *find_decl_by_name(
    const nvmtl_funcconst_table_t *table,
    const char *name)
{
    if (!table || !table->decls || !name || name[0] == '\0') return NULL;
    for (uint32_t i = 0u; i < table->n_decls; ++i) {
        if (table->decls[i].name[0] != '\0' &&
            strncmp(table->decls[i].name, name, NVMTL_FUNCCONST_MAX_NAME_LEN) == 0) {
            return &table->decls[i];
        }
    }
    return NULL;
}

/* ---- Table Lifecycle ----------------------------------------------------- */

nvmtl_funcconst_status_t nvmtl_funcconst_table_create(
    const nvmtl_funcconst_decl_t *decls,
    uint32_t n_decls,
    nvmtl_funcconst_table_t **out_table)
{
    if (out_table) *out_table = NULL;
    if (!out_table) return NVMTL_FUNCCONST_ERR_ARG;
    if (n_decls > 0u && !decls) return NVMTL_FUNCCONST_ERR_ARG;
    if (n_decls > NVMTL_FUNCCONST_MAX_ENTRIES) return NVMTL_FUNCCONST_ERR_LIMIT;

    nvmtl_funcconst_decl_t *sorted_decls = NULL;
    if (n_decls > 0u) {
        sorted_decls = (nvmtl_funcconst_decl_t *)calloc(n_decls, sizeof(*sorted_decls));
        if (!sorted_decls) return NVMTL_FUNCCONST_ERR_OOM;

        for (uint32_t i = 0u; i < n_decls; ++i) {
            if (decls[i].index > NVMTL_FUNCCONST_MAX_INDEX) {
                free(sorted_decls);
                return NVMTL_FUNCCONST_ERR_INDEX;
            }
            if (!get_type_info(decls[i].type)) {
                free(sorted_decls);
                return NVMTL_FUNCCONST_ERR_TYPE_MISMATCH;
            }
            if (!memchr(decls[i].name, '\0', NVMTL_FUNCCONST_MAX_NAME_LEN)) {
                free(sorted_decls);
                return NVMTL_FUNCCONST_ERR_ARG;
            }
            sorted_decls[i] = decls[i];
            sorted_decls[i].required = decls[i].required ? 1u : 0u;
        }

        qsort(sorted_decls, n_decls, sizeof(*sorted_decls), decl_cmp);

        /* Reject duplicate indices and duplicate non-empty names. */
        for (uint32_t i = 1u; i < n_decls; ++i) {
            if (sorted_decls[i].index == sorted_decls[i - 1u].index) {
                free(sorted_decls);
                return NVMTL_FUNCCONST_ERR_DUPLICATE;
            }
        }
        for (uint32_t i = 0u; i < n_decls; ++i) {
            if (sorted_decls[i].name[0] == '\0') continue;
            for (uint32_t j = i + 1u; j < n_decls; ++j) {
                if (sorted_decls[j].name[0] != '\0' &&
                    strncmp(sorted_decls[i].name, sorted_decls[j].name,
                            NVMTL_FUNCCONST_MAX_NAME_LEN) == 0) {
                    free(sorted_decls);
                    return NVMTL_FUNCCONST_ERR_DUPLICATE;
                }
            }
        }
    }

    nvmtl_funcconst_table_t *t = (nvmtl_funcconst_table_t *)calloc(1u, sizeof(*t));
    if (!t) {
        free(sorted_decls);
        return NVMTL_FUNCCONST_ERR_OOM;
    }

    t->decls = sorted_decls;
    t->n_decls = n_decls;
    *out_table = t;
    return NVMTL_FUNCCONST_OK;
}

void nvmtl_funcconst_table_destroy(nvmtl_funcconst_table_t *table)
{
    if (!table) return;
    free(table->decls);
    free(table->entries);
    free(table);
}

void nvmtl_funcconst_table_reset(nvmtl_funcconst_table_t *table)
{
    if (!table) return;
    table->n_entries = 0u;
}

/* ---- Entry Insertion & Lookup (Kept Sorted by Index) --------------------- */

static uint32_t find_insert_pos(const nvmtl_funcconst_table_t *table,
                                uint32_t index,
                                int *out_found)
{
    uint32_t lo = 0u, hi = table->n_entries;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (index < table->entries[mid].index) hi = mid;
        else if (index > table->entries[mid].index) lo = mid + 1u;
        else {
            if (out_found) *out_found = 1;
            return mid;
        }
    }
    if (out_found) *out_found = 0;
    return lo;
}

nvmtl_funcconst_status_t nvmtl_funcconst_set_by_index(
    nvmtl_funcconst_table_t *table,
    uint32_t index,
    nvmtl_funcconst_type_t type,
    const void *value,
    uint32_t byte_size)
{
    if (!table || !value) return NVMTL_FUNCCONST_ERR_ARG;
    if (index > NVMTL_FUNCCONST_MAX_INDEX) return NVMTL_FUNCCONST_ERR_INDEX;

    const fc_type_info_t *ti = get_type_info(type);
    if (!ti) return NVMTL_FUNCCONST_ERR_TYPE_MISMATCH;

    const uint32_t expected_sz = ti->elem_bytes * ti->components;
    if (byte_size != expected_sz) return NVMTL_FUNCCONST_ERR_SIZE_MISMATCH;

    /* Enforce schema strictly when attached. */
    if (table->n_decls > 0u) {
        const nvmtl_funcconst_decl_t *d = find_decl_by_index(
            table->decls, table->n_decls, index);
        if (!d) return NVMTL_FUNCCONST_ERR_NOT_FOUND;
        if (d->type != type) return NVMTL_FUNCCONST_ERR_TYPE_MISMATCH;
    }

    int found = 0;
    const uint32_t pos = find_insert_pos(table, index, &found);

    if (!found) {
        if (table->n_entries >= NVMTL_FUNCCONST_MAX_ENTRIES)
            return NVMTL_FUNCCONST_ERR_LIMIT;
        if (table->n_entries == table->cap_entries) {
            const uint32_t new_cap = table->cap_entries ? (table->cap_entries * 2u) : 16u;
            const uint32_t clamped_cap = new_cap > NVMTL_FUNCCONST_MAX_ENTRIES
                                             ? NVMTL_FUNCCONST_MAX_ENTRIES
                                             : new_cap;
            nvmtl_funcconst_entry_t *grown = (nvmtl_funcconst_entry_t *)realloc(
                table->entries, (size_t)clamped_cap * sizeof(*grown));
            if (!grown) return NVMTL_FUNCCONST_ERR_OOM;
            table->entries = grown;
            table->cap_entries = clamped_cap;
        }
        if (pos < table->n_entries) {
            memmove(&table->entries[pos + 1u], &table->entries[pos],
                    (size_t)(table->n_entries - pos) * sizeof(*table->entries));
        }
        table->n_entries++;
    }

    nvmtl_funcconst_entry_t *e = &table->entries[pos];
    e->index = index;
    e->type = type;
    e->byte_size = expected_sz;
    canonicalize_value(ti, (const uint8_t *)value, e->value);
    return NVMTL_FUNCCONST_OK;
}

nvmtl_funcconst_status_t nvmtl_funcconst_set_by_name(
    nvmtl_funcconst_table_t *table,
    const char *name,
    nvmtl_funcconst_type_t type,
    const void *value,
    uint32_t byte_size)
{
    if (!table || !name || !value) return NVMTL_FUNCCONST_ERR_ARG;
    const nvmtl_funcconst_decl_t *d = find_decl_by_name(table, name);
    if (!d) return NVMTL_FUNCCONST_ERR_NOT_FOUND;
    if (d->type != type) return NVMTL_FUNCCONST_ERR_TYPE_MISMATCH;
    return nvmtl_funcconst_set_by_index(table, d->index, type, value, byte_size);
}

const nvmtl_funcconst_entry_t *nvmtl_funcconst_get(
    const nvmtl_funcconst_table_t *table,
    uint32_t index)
{
    if (!table || index > NVMTL_FUNCCONST_MAX_INDEX) return NULL;
    int found = 0;
    const uint32_t pos = find_insert_pos(table, index, &found);
    return found ? &table->entries[pos] : NULL;
}

uint32_t nvmtl_funcconst_count(const nvmtl_funcconst_table_t *table)
{
    return table ? table->n_entries : 0u;
}

nvmtl_funcconst_status_t nvmtl_funcconst_validate_required(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_funcconst_decl_t *decls,
    uint32_t n_decls,
    uint32_t *out_bad_index)
{
    if (!table) return NVMTL_FUNCCONST_ERR_ARG;
    if (n_decls > 0u && !decls) return NVMTL_FUNCCONST_ERR_ARG;

    const nvmtl_funcconst_decl_t *check_decls = decls ? decls : table->decls;
    const uint32_t check_count = decls ? n_decls : table->n_decls;

    for (uint32_t i = 0u; i < check_count; ++i) {
        const nvmtl_funcconst_decl_t *d = &check_decls[i];
        if (d->index > NVMTL_FUNCCONST_MAX_INDEX) {
            if (out_bad_index) *out_bad_index = d->index;
            return NVMTL_FUNCCONST_ERR_INDEX;
        }
        const nvmtl_funcconst_entry_t *e = nvmtl_funcconst_get(table, d->index);
        if (!e) {
            if (d->required) {
                if (out_bad_index) *out_bad_index = d->index;
                return NVMTL_FUNCCONST_ERR_MISSING_REQ;
            }
            continue;
        }
        if (e->type != d->type) {
            if (out_bad_index) *out_bad_index = d->index;
            return NVMTL_FUNCCONST_ERR_TYPE_MISMATCH;
        }
    }
    return NVMTL_FUNCCONST_OK;
}

/* ---- Canonical Serialization & SHA-256 ISA Cache Key Integration --------- */

#define FC_SPEC_DOMAIN      "NMFC-SPEC-V1"
#define FC_SPEC_DOMAIN_LEN  13u /* includes NUL terminator */
#define FC_SPEC_HEADER_LEN  (FC_SPEC_DOMAIN_LEN + 4u)
#define FC_ENTRY_HDR_LEN    8u  /* u16 index + u16 type + u32 byte_size */

nvmtl_funcconst_status_t nvmtl_funcconst_serialize_canonical(
    const nvmtl_funcconst_table_t *table,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len)
{
    if (!table || !out_len) return NVMTL_FUNCCONST_ERR_ARG;

    size_t need = FC_SPEC_HEADER_LEN;
    for (uint32_t i = 0u; i < table->n_entries; ++i) {
        need += FC_ENTRY_HDR_LEN + (size_t)table->entries[i].byte_size;
    }
    *out_len = need;

    if (!dst && dst_cap == 0u) return NVMTL_FUNCCONST_OK;
    if (!dst || dst_cap < need) return NVMTL_FUNCCONST_ERR_SIZE_MISMATCH;

    size_t off = 0u;
    memcpy(dst + off, FC_SPEC_DOMAIN, FC_SPEC_DOMAIN_LEN);
    off += FC_SPEC_DOMAIN_LEN;
    fc_put_le32(dst + off, table->n_entries);
    off += 4u;

    for (uint32_t i = 0u; i < table->n_entries; ++i) {
        const nvmtl_funcconst_entry_t *e = &table->entries[i];
        fc_put_le16(dst + off, (uint16_t)e->index);
        fc_put_le16(dst + off + 2u, (uint16_t)e->type);
        fc_put_le32(dst + off + 4u, e->byte_size);
        off += FC_ENTRY_HDR_LEN;
        memcpy(dst + off, e->value, e->byte_size);
        off += e->byte_size;
    }

    return NVMTL_FUNCCONST_OK;
}

nvmtl_funcconst_status_t nvmtl_funcconst_compute_digest(
    const nvmtl_funcconst_table_t *table,
    uint8_t out_sha256[NVMTL_FUNCCONST_SHA256_BYTES])
{
    if (!table || !out_sha256) return NVMTL_FUNCCONST_ERR_ARG;

    if (table->n_decls > 0u) {
        const nvmtl_funcconst_status_t vst = nvmtl_funcconst_validate_required(
            table, NULL, 0u, NULL);
        if (vst != NVMTL_FUNCCONST_OK) return vst;
    }

    fc_sha256_ctx_t ctx;
    fc_sha256_init(&ctx);

    uint8_t hdr[FC_SPEC_HEADER_LEN];
    memcpy(hdr, FC_SPEC_DOMAIN, FC_SPEC_DOMAIN_LEN);
    fc_put_le32(hdr + FC_SPEC_DOMAIN_LEN, table->n_entries);
    fc_sha256_update(&ctx, hdr, sizeof(hdr));

    for (uint32_t i = 0u; i < table->n_entries; ++i) {
        const nvmtl_funcconst_entry_t *e = &table->entries[i];
        uint8_t ehdr[FC_ENTRY_HDR_LEN];
        fc_put_le16(ehdr + 0u, (uint16_t)e->index);
        fc_put_le16(ehdr + 2u, (uint16_t)e->type);
        fc_put_le32(ehdr + 4u, e->byte_size);
        fc_sha256_update(&ctx, ehdr, sizeof(ehdr));
        fc_sha256_update(&ctx, e->value, e->byte_size);
    }

    fc_sha256_final(&ctx, out_sha256);
    return NVMTL_FUNCCONST_OK;
}

nvmtl_funcconst_status_t nvmtl_funcconst_compute_isa_key(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_isa_entry_meta_t *base_meta,
    nvmtl_isa_entry_meta_t *out_specialized_meta,
    nvmtl_isa_cache_key_t *out_key)
{
    if (!table || !base_meta || !out_key) return NVMTL_FUNCCONST_ERR_ARG;

    uint8_t digest[NVMTL_FUNCCONST_SHA256_BYTES];
    const nvmtl_funcconst_status_t dst = nvmtl_funcconst_compute_digest(table, digest);
    if (dst != NVMTL_FUNCCONST_OK) return dst;

    nvmtl_isa_entry_meta_t spec_meta = *base_meta;
    memcpy(spec_meta.spec_constants_sha256, digest, NVMTL_ISA_SHA256_BYTES);

    if (nvmtl_isa_cache_compute_key(&spec_meta, out_key) != NVMTL_ISA_OK)
        return NVMTL_FUNCCONST_ERR_ARG;

    if (out_specialized_meta) *out_specialized_meta = spec_meta;
    return NVMTL_FUNCCONST_OK;
}

/* ---- Offline Dead-Branch & Active Resource Binding Evaluator ------------- */

static int extract_signed_i64(const nvmtl_funcconst_entry_t *e, int64_t *out)
{
    switch (e->type) {
    case NVMTL_FC_TYPE_INT8:
        *out = (int64_t)(int8_t)e->value[0];
        return 1;
    case NVMTL_FC_TYPE_INT16:
        *out = (int64_t)(int16_t)fc_get_le16(e->value);
        return 1;
    case NVMTL_FC_TYPE_INT32:
        *out = (int64_t)(int32_t)fc_get_le32(e->value);
        return 1;
    case NVMTL_FC_TYPE_UINT8:
        *out = (int64_t)e->value[0];
        return 1;
    case NVMTL_FC_TYPE_UINT16:
        *out = (int64_t)fc_get_le16(e->value);
        return 1;
    case NVMTL_FC_TYPE_UINT32:
        *out = (int64_t)fc_get_le32(e->value);
        return 1;
    default:
        return 0;
    }
}

static int extract_unsigned_u64(const nvmtl_funcconst_entry_t *e, uint64_t *out)
{
    switch (e->type) {
    case NVMTL_FC_TYPE_UINT8:
        *out = (uint64_t)e->value[0];
        return 1;
    case NVMTL_FC_TYPE_UINT16:
        *out = (uint64_t)fc_get_le16(e->value);
        return 1;
    case NVMTL_FC_TYPE_UINT32:
        *out = (uint64_t)fc_get_le32(e->value);
        return 1;
    default:
        return 0;
    }
}

static int extract_f32(const nvmtl_funcconst_entry_t *e, float *out)
{
    if (e->type != NVMTL_FC_TYPE_FLOAT32) return 0;
    const uint32_t bits = fc_get_le32(e->value);
    memcpy(out, &bits, sizeof(*out));
    return 1;
}

nvmtl_funcconst_status_t nvmtl_funcconst_eval_predicates(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_funcconst_predicate_t *preds,
    uint32_t n_preds,
    nvmtl_funcconst_eval_result_t *out_result)
{
    if (!table || !out_result) return NVMTL_FUNCCONST_ERR_ARG;
    if (n_preds > 0u && !preds) return NVMTL_FUNCCONST_ERR_ARG;
    if (n_preds > NVMTL_FUNCCONST_MAX_PREDICATES) return NVMTL_FUNCCONST_ERR_LIMIT;

    nvmtl_funcconst_eval_result_t res;
    memset(&res, 0, sizeof(res));

    for (uint32_t i = 0u; i < n_preds; ++i) {
        const nvmtl_funcconst_predicate_t *p = &preds[i];
        if (p->const_index > NVMTL_FUNCCONST_MAX_INDEX)
            return NVMTL_FUNCCONST_ERR_INDEX;
        if (p->branch_bit >= 64u)
            return NVMTL_FUNCCONST_ERR_PREDICATE;

        const nvmtl_funcconst_entry_t *e = nvmtl_funcconst_get(table, p->const_index);
        int cond = 0;

        if (p->op == NVMTL_FC_PRED_IS_DEFINED) {
            cond = (e != NULL) ? 1 : 0;
        } else if (!e) {
            /* Absent constant: fail closed if declared required in schema; otherwise use default. */
            if (table->n_decls > 0u) {
                const nvmtl_funcconst_decl_t *d = find_decl_by_index(
                    table->decls, table->n_decls, p->const_index);
                if (d && d->required) return NVMTL_FUNCCONST_ERR_MISSING_REQ;
            }
            cond = p->default_if_unset ? 1 : 0;
        } else {
            switch (p->op) {
            case NVMTL_FC_PRED_BOOL_TRUE:
                if (e->type != NVMTL_FC_TYPE_BOOL) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (e->value[0] != 0u) ? 1 : 0;
                break;

            case NVMTL_FC_PRED_BOOL_FALSE:
                if (e->type != NVMTL_FC_TYPE_BOOL) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (e->value[0] == 0u) ? 1 : 0;
                break;

            case NVMTL_FC_PRED_EQ_I64: {
                int64_t v = 0;
                if (!extract_signed_i64(e, &v)) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (v == p->cmp_a) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_NE_I64: {
                int64_t v = 0;
                if (!extract_signed_i64(e, &v)) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (v != p->cmp_a) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_RANGE_I64: {
                if (p->cmp_a > p->cmp_b) return NVMTL_FUNCCONST_ERR_PREDICATE;
                int64_t v = 0;
                if (!extract_signed_i64(e, &v)) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (v >= p->cmp_a && v <= p->cmp_b) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_EQ_U64: {
                uint64_t v = 0u;
                if (!extract_unsigned_u64(e, &v)) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (v == (uint64_t)p->cmp_a) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_RANGE_U64: {
                const uint64_t lo = (uint64_t)p->cmp_a;
                const uint64_t hi = (uint64_t)p->cmp_b;
                if (lo > hi) return NVMTL_FUNCCONST_ERR_PREDICATE;
                uint64_t v = 0u;
                if (!extract_unsigned_u64(e, &v)) return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (v >= lo && v <= hi) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_EQ_F32: {
                float v = 0.0f;
                if (!extract_f32(e, &v) || isnan(p->cmp_f32_a))
                    return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (!isnan(v) && v == p->cmp_f32_a) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_RANGE_F32: {
                float v = 0.0f;
                if (!extract_f32(e, &v) || isnan(p->cmp_f32_a) || isnan(p->cmp_f32_b) ||
                    p->cmp_f32_a > p->cmp_f32_b)
                    return NVMTL_FUNCCONST_ERR_PREDICATE;
                cond = (!isnan(v) && v >= p->cmp_f32_a && v <= p->cmp_f32_b) ? 1 : 0;
                break;
            }

            case NVMTL_FC_PRED_IS_DEFINED:
            default:
                return NVMTL_FUNCCONST_ERR_PREDICATE;
            }
        }

        const uint64_t bit = 1ull << p->branch_bit;
        res.evaluated_count++;
        if (cond) {
            res.active_branch_mask |= bit;
            res.dead_branch_mask &= ~bit;
            res.active_buffer_mask |= p->buffer_bind_mask;
            res.active_texture_mask |= p->texture_bind_mask;
            res.active_sampler_mask |= p->sampler_bind_mask;
            res.active_count++;
        } else {
            if ((res.active_branch_mask & bit) == 0ull)
                res.dead_branch_mask |= bit;
            res.dead_count++;
        }
    }

    *out_result = res;
    return NVMTL_FUNCCONST_OK;
}
