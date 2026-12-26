/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_gateway.c - Item 317/318: standalone and production-wired AIR
 * cold/warm byte-to-text gateway. Pure C11 over nvmtl_air_decode.{h,c} and
 * the established NVC1 record/atomic I/O helpers in nvmtl_cache_rec.h. No
 * environment/device/system-state access, no dynamic loader, no subprocess,
 * and no external tool or runtime fallback.
 */
#include "nvmtl_air_gateway.h"

#include "nvmtl_air_decode.h"
#include "nvmtl_cache_rec.h"

#include <errno.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(NVMTL_AIR_DECODE_CONTRACT_VERSION == 1u,
               "gateway decoder contract version changed; update decoder id/revision");
_Static_assert(NVMTL_AIR_DECODE_MAX_INPUT_BYTES == NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES,
               "gateway input bound must match the decoder input bound");
_Static_assert(NVMTL_AIR_SEM_MAX_TEXT == NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES + 1u,
               "gateway text bound must match the decoder canonical text buffer");
_Static_assert(NVMTL_AIR_SEM_MAX_NAME == NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u,
               "gateway entry-name bound must match the decoder name buffer");
_Static_assert(((NVMTL_AIR_DECODE_CONTRACT_VERSION << 16) |
                NVMTL_AIR_GATEWAY_DECODER_REVISION) == NVMTL_AIR_GATEWAY_DECODER_ID_V2,
               "gateway decoder id mismatch");
#endif

#define GW_DECODER_ID      NVMTL_AIR_GATEWAY_DECODER_ID_V2
#define GW_TEXT_OFFSET     NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES

/* Payload header layout (little endian, fixed 168-byte header). */
#define GW_PL_MAGIC        0u   /* 4 bytes "AGW2" */
#define GW_PL_VERSION      4u   /* u32 */
#define GW_PL_ABI          8u   /* u32 */
#define GW_PL_DECODER      12u  /* u32 */
#define GW_PL_STAGE        16u  /* u32 */
#define GW_PL_OPTIONS      20u  /* u32 */
#define GW_PL_SOURCE_SIZE  24u  /* u64 */
#define GW_PL_TEXT_LEN     32u  /* u32 */
#define GW_PL_RESERVED     36u  /* u32, must be 0 */
#define GW_PL_SOURCE_SHA   40u  /* 32 bytes */
#define GW_PL_TEXT_SHA     72u  /* 32 bytes */
#define GW_PL_ENTRY        104u /* 64 bytes, NUL padded with zero tail */
#define GW_PL_ENTRY_BYTES  64u

static const char *const k_key_domain = "nullarc-air-cache-gateway-key-v2";
static const char *const k_auto_key_domain = "nullarc-air-cache-gateway-auto-key-v2";

static uint32_t gw_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void gw_set_result_status(nvmtl_air_gateway_result_t *result,
                                 nvmtl_air_gateway_diag_t *diag, int status)
{
    if (result) memset(result, 0, sizeof *result);
    if (diag) diag->status = status;
}

static int gw_status_ok(int status)
{
    return status == NVMTL_AIR_GATEWAY_OK;
}

static int gw_stage_supported(uint32_t stage)
{
    return stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE ||
           stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
           stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
}

static void gw_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    if (len == 0u || !data) {
        memset(out, 0, 32);
        return;
    }
    CC_SHA256(data, (CC_LONG)len, out);
}

static void gw_hex(const uint8_t in[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        out[2u * i] = hex[in[i] >> 4];
        out[2u * i + 1u] = hex[in[i] & 0x0fu];
    }
    out[64] = 0;
}

static int gw_is_bare_name(const char *s, size_t max_len)
{
    if (!s || !s[0] || max_len == 0u) return 0;
    for (size_t i = 0; i <= max_len; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (c == 0u) return i > 0u;
        if (i == 0u) {
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'))
                return 0;
        } else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') || c == '_')) {
            return 0;
        }
    }
    return 0;
}

/* Conservative printable ASCII for triple/datalayout strings (no line breaks,
 * quotes or backslashes that could interact with the text frontend). */
static int gw_safe_module_string(const char *s, size_t max_len)
{
    if (!s || !s[0] || max_len == 0u) return 0;
    for (size_t i = 0; i <= max_len; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (c == 0u) return i > 0u;
        if (c < 0x20u || c > 0x7eu || c == '"' || c == '\\') return 0;
    }
    return 0;
}

/* Check only the bounded container framing (raw magic or wrapper header) so
 * malformed containers are refused before any cache record is considered. */
static int gw_check_container(const uint8_t *air, size_t air_size)
{
    if (!air || air_size < 4u) return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
    const uint32_t magic = gw_le32(air);
    if (magic == NVMTL_AIR_DECODE_RAW_MAGIC) return NVMTL_AIR_GATEWAY_OK;
    if (magic == NVMTL_AIR_DECODE_WRAPPER_MAGIC) {
        if (air_size < 20u) return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
        const uint32_t version = gw_le32(air + 4u);
        const uint32_t offset = gw_le32(air + 8u);
        const uint32_t size = gw_le32(air + 12u);
        if (version != 0u) return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
        if (offset < 20u || size < 4u || (uint64_t)offset > (uint64_t)air_size ||
            (uint64_t)size > (uint64_t)air_size - (uint64_t)offset)
            return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
        if ((uint64_t)offset + (uint64_t)size != (uint64_t)air_size)
            return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
        if (gw_le32(air + offset) != NVMTL_AIR_DECODE_RAW_MAGIC)
            return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
        return NVMTL_AIR_GATEWAY_OK;
    }
    return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
}

static int gw_derive_key(const uint8_t *air, size_t air_size,
                         const uint8_t source_sha[32],
                         uint32_t stage, const char *entry_name,
                         uint32_t options, uint8_t out[32])
{
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    nvmtl_cache_hash_str(&ctx, k_key_domain);
    nvmtl_cache_hash_u32(&ctx, NVMTL_AIR_GATEWAY_ABI_VERSION);
    nvmtl_cache_hash_u32(&ctx, GW_DECODER_ID);
    nvmtl_cache_hash_u32(&ctx, options);
    nvmtl_cache_hash_u32(&ctx, stage);
    nvmtl_cache_hash_str(&ctx, entry_name);
    nvmtl_cache_hash_u64(&ctx, (uint64_t)air_size);
    CC_SHA256_Update(&ctx, source_sha, 32u);
    CC_SHA256_Final(out, &ctx);
    (void)air;
    return NVMTL_AIR_GATEWAY_OK;
}

static int gw_derive_auto_key(const uint8_t *air, size_t air_size,
                              const uint8_t source_sha[32],
                              uint32_t options, uint8_t out[32])
{
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    nvmtl_cache_hash_str(&ctx, k_auto_key_domain);
    nvmtl_cache_hash_u32(&ctx, NVMTL_AIR_GATEWAY_ABI_VERSION);
    nvmtl_cache_hash_u32(&ctx, GW_DECODER_ID);
    nvmtl_cache_hash_u32(&ctx, options);
    nvmtl_cache_hash_u64(&ctx, (uint64_t)air_size);
    CC_SHA256_Update(&ctx, source_sha, 32u);
    CC_SHA256_Final(out, &ctx);
    (void)air;
    return NVMTL_AIR_GATEWAY_OK;
}

/* ---- Guard: only the proven lossless compute/VS/PS subsets ---- */

typedef struct {
    const nvmtl_air_sem_module_t *mod;
    uint8_t marked[NVMTL_AIR_SEM_MAX_METADATA];
} gw_guard_t;

static const nvmtl_air_sem_md_t *gw_md_at(gw_guard_t *g, int32_t idx)
{
    if (!g || idx < 0 || (uint32_t)idx >= g->mod->md_count) return NULL;
    g->marked[idx] = 1u;
    return &g->mod->metadata[(uint32_t)idx];
}

static int gw_md_string_is(const nvmtl_air_sem_md_t *m, const char *text)
{
    return m && m->kind == NVMTL_AIR_SEM_MD_STRING && strcmp(m->string, text) == 0;
}

static int gw_md_i32_value(gw_guard_t *g, int32_t idx, int32_t *out)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_VALUE) return 0;
    const nvmtl_air_sem_module_t *mod = g->mod;
    if (m->value_id >= mod->value_count) return 0;
    const nvmtl_air_sem_value_t *v = &mod->values[m->value_id];
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return 0;
    if (v->index >= mod->const_count) return 0;
    const nvmtl_air_sem_const_t *c = &mod->constants[v->index];
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bit_width != 32u) return 0;
    if (c->type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *ct = &mod->types[c->type_id];
    if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER || ct->int_bits != 32u) return 0;
    if (m->value_type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *vt = &mod->types[m->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_INTEGER || vt->int_bits != 32u) return 0;
    if (v->type_id != m->value_type_id) return 0;
    if (c->signed_value < INT32_MIN || c->signed_value > INT32_MAX) return 0;
    if (out) *out = (int32_t)c->signed_value;
    return 1;
}

static int gw_md_expect_string(gw_guard_t *g, int32_t idx, const char *want)
{
    return gw_md_string_is(gw_md_at(g, idx), want);
}

static int gw_md_arg_name(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_STRING) return 0;
    return gw_is_bare_name(m->string, 63u);
}

static int gw_type_is_f32(const nvmtl_air_sem_module_t *mod, uint32_t type_id)
{
    if (!mod || type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    return t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u;
}

static int gw_type_is_vec4f32(const nvmtl_air_sem_module_t *mod, uint32_t type_id)
{
    if (!mod || type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != 4u) return 0;
    return gw_type_is_f32(mod, t->elem_type);
}

static int gw_const_is_vec4f32(const nvmtl_air_sem_module_t *mod,
                               const nvmtl_air_sem_const_t *c)
{
    if (!mod || !c || !gw_type_is_vec4f32(mod, c->type_id)) return 0;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) return c->bit_width == 128u;
    if (c->kind != NVMTL_AIR_SEM_CONST_VECTOR) return 0;
    return c->elem_count == 4u && gw_type_is_f32(mod, c->elem_type) &&
           c->bit_width == 128u;
}

static int gw_guard_entry_value(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_VALUE) return 0;
    const nvmtl_air_sem_module_t *mod = g->mod;
    if (m->value_type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *vt = &mod->types[m->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_POINTER && vt->kind != NVMTL_AIR_SEM_TYPE_FUNCTION)
        return 0;
    if (m->value_id >= mod->value_count) return 0;
    const nvmtl_air_sem_value_t *v = &mod->values[m->value_id];
    if (v->kind != NVMTL_AIR_SEM_VALUE_FUNCTION || v->index != 0u) return 0;
    if (g->mod->func_count != 1u) return 0;
    return 1;
}

/* Compute scalar descriptor (the five-operand shape from the Item 312
 * fixtures): index, air.arg_type_name/"uint", air.arg_name/<safe name>. */
static int gw_guard_scalar_desc(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 5u) return 0;
    int32_t value = 0;
    if (!gw_md_i32_value(g, m->operands[0], &value) ||
        value != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "uint")) return 0;
    if (!gw_md_expect_string(g, m->operands[3], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[4])) return 0;
    return 1;
}

/* Compute buffer descriptor (the sixteen-operand shape from Item 312):
 * index, air.buffer, air.location_index loc/count, air.read,
 * air.address_space 1, air.arg_type_size/air.arg_type_align_size = 4/4,
 * air.arg_type_name/"uint", air.arg_name/<safe name>. Only the demonstrated
 * uint 4/4 descriptor is admitted; other sizes/alignments stay fail-closed.
 * Buffer locations must be contiguous from zero (buffer ordinal). */
static int gw_guard_buffer_desc(gw_guard_t *g, int32_t idx, uint32_t param_index,
                                uint32_t buffer_ordinal)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 16u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.buffer")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.location_index")) return 0;
    int32_t loc = 0, count = 0;
    if (!gw_md_i32_value(g, m->operands[3], &loc) || loc != (int32_t)buffer_ordinal)
        return 0;
    if (!gw_md_i32_value(g, m->operands[4], &count) || count != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[5], "air.read")) return 0;
    if (!gw_md_expect_string(g, m->operands[6], "air.address_space")) return 0;
    int32_t as = 0;
    if (!gw_md_i32_value(g, m->operands[7], &as) || as != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[8], "air.arg_type_size")) return 0;
    int32_t size = 0;
    if (!gw_md_i32_value(g, m->operands[9], &size) || size != 4) return 0;
    if (!gw_md_expect_string(g, m->operands[10], "air.arg_type_align_size")) return 0;
    int32_t align = 0;
    if (!gw_md_i32_value(g, m->operands[11], &align) || align != 4) return 0;
    if (!gw_md_expect_string(g, m->operands[12], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[13], "uint")) return 0;
    if (!gw_md_expect_string(g, m->operands[14], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[15])) return 0;
    return 1;
}

/* Fragment output descriptor (the four-operand shape from Item 312/316):
 * air.render_target 0, air.arg_type_name/"float4". Only RT0 is proven through
 * the real GFX11 layout gate; nonzero/multiple outputs stay fail-closed. */
static int gw_guard_fragment_output(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 4u) return 0;
    if (!gw_md_expect_string(g, m->operands[0], "air.render_target")) return 0;
    int32_t rt = 0;
    if (!gw_md_i32_value(g, m->operands[1], &rt) || rt != 0) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[3], "float4")) return 0;
    return 1;
}

/* Vertex constant-position output descriptor proven by Item 316:
 * air.arg_type_name "float4", air.position. */
static int gw_guard_vertex_output(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 3u) return 0;
    if (!gw_md_expect_string(g, m->operands[0], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "float4")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.position")) return 0;
    return 1;
}

/* Fragment constant-color buffer descriptor proven by Item 316: the same
 * sixteen-operand shape with air.read, address_space 1, size/align 16/16 and
 * type_name "float4". Only one such input is admitted. */
static int gw_guard_fragment_buffer_desc(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 16u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.buffer")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.location_index")) return 0;
    int32_t loc = 0, count = 0;
    if (!gw_md_i32_value(g, m->operands[3], &loc) || loc < 0) return 0;
    if (!gw_md_i32_value(g, m->operands[4], &count) || count != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[5], "air.read")) return 0;
    if (!gw_md_expect_string(g, m->operands[6], "air.address_space")) return 0;
    int32_t as = 0;
    if (!gw_md_i32_value(g, m->operands[7], &as) || as != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[8], "air.arg_type_size")) return 0;
    int32_t size = 0;
    if (!gw_md_i32_value(g, m->operands[9], &size) || size != 16) return 0;
    if (!gw_md_expect_string(g, m->operands[10], "air.arg_type_align_size")) return 0;
    int32_t align = 0;
    if (!gw_md_i32_value(g, m->operands[11], &align) || align != 16) return 0;
    if (!gw_md_expect_string(g, m->operands[12], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[13], "float4")) return 0;
    if (!gw_md_expect_string(g, m->operands[14], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[15])) return 0;
    return 1;
}

static uint32_t gw_guard_module(const nvmtl_air_sem_module_t *mod,
                                uint32_t stage, const char *entry_name)
{
    if (!mod || !entry_name) return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if (mod->func_count != NVMTL_AIR_SEM_MAX_FUNCTIONS ||
        mod->type_count == 0u || mod->md_count == 0u)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if (mod->has_triple && !gw_safe_module_string(mod->triple, NVMTL_AIR_SEM_MAX_TRIPLE - 1u))
        return NVMTL_AIR_GATEWAY_GUARD_STRING;
    if (mod->has_datalayout &&
        !gw_safe_module_string(mod->datalayout, NVMTL_AIR_SEM_MAX_DATALAYOUT - 1u))
        return NVMTL_AIR_GATEWAY_GUARD_STRING;

    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (!gw_is_bare_name(fn->name, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME))
        return NVMTL_AIR_GATEWAY_GUARD_NAME;
    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL) {
        if (stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE)
            return NVMTL_AIR_GATEWAY_GUARD_STAGE;
        if (strcmp(mod->air_entry_name, "air.kernel") != 0)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    } else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX) {
        if (stage != NVMTL_AIR_GATEWAY_STAGE_VERTEX)
            return NVMTL_AIR_GATEWAY_GUARD_STAGE;
        if (strcmp(mod->air_entry_name, "air.vertex") != 0)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    } else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT) {
        if (stage != NVMTL_AIR_GATEWAY_STAGE_FRAGMENT)
            return NVMTL_AIR_GATEWAY_GUARD_STAGE;
        if (strcmp(mod->air_entry_name, "air.fragment") != 0)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    } else {
        return NVMTL_AIR_GATEWAY_GUARD_STAGE;
    }
    if (strcmp(fn->name, entry_name) != 0)
        return NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH;

    if (fn->type_id >= mod->type_count ||
        mod->types[fn->type_id].kind != NVMTL_AIR_SEM_TYPE_FUNCTION ||
        mod->types[fn->type_id].ret_type != fn->ret_type ||
        mod->types[fn->type_id].param_count != fn->param_count ||
        fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (mod->types[fn->type_id].param_types[i] != fn->param_types[i])
            return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
        if (fn->param_types[i] >= mod->type_count)
            return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    }
    if (fn->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL &&
        fn->linkage != NVMTL_AIR_SEM_LINK_INTERNAL)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if (fn->block_count != 1u || !fn->has_return)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;

    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL) {
        if (fn->ret_type >= mod->type_count ||
            mod->types[fn->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID)
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        if (!fn->return_void || fn->return_value_id != NVMTL_AIR_SEM_NO_INDEX ||
            fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        /* Type guard: only the demonstrated i32/void/opaque-pointer subset. */
        for (uint32_t i = 0; i < mod->type_count; i++) {
            const nvmtl_air_sem_type_t *t = &mod->types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_VOID) continue;
            if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
                if (t->int_bits != 32u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
                if (t->addrspace > 1u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
                if (t->ret_type >= mod->type_count || t->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                for (uint32_t j = 0; j < t->param_count; j++)
                    if (t->param_types[j] >= mod->type_count)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
        for (uint32_t i = 0; i < mod->const_count; i++) {
            const nvmtl_air_sem_const_t *c = &mod->constants[i];
            if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bit_width != 32u ||
                c->type_id >= mod->type_count ||
                mod->types[c->type_id].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                mod->types[c->type_id].int_bits != 32u)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
        }
    } else {
        /* Graphics: only constant <4 x float> returns proven through Item 316. */
        if (fn->ret_type >= mod->type_count || !gw_type_is_vec4f32(mod, fn->ret_type))
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        if (fn->return_void || fn->return_type_id != fn->ret_type ||
            fn->return_const_index == NVMTL_AIR_SEM_NO_INDEX ||
            fn->return_const_index >= mod->const_count ||
            fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        /* The decoder restores value_count after leaving the function block,
         * so return_value_id may name a function-scope constant value ID; the
         * resolved return_const_index is the stable constant identity. */
        const nvmtl_air_sem_const_t *rc = &mod->constants[fn->return_const_index];
        if (rc->type_id != fn->ret_type || !gw_const_is_vec4f32(mod, rc))
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;

        for (uint32_t i = 0; i < mod->type_count; i++) {
            const nvmtl_air_sem_type_t *t = &mod->types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_VOID) continue;
            if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
                if (t->int_bits != 32u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
                if (t->float_bits != 32u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
                if (!gw_type_is_vec4f32(mod, i)) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
                if (t->addrspace > 1u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
                if (t->ret_type >= mod->type_count || t->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                for (uint32_t j = 0; j < t->param_count; j++)
                    if (t->param_types[j] >= mod->type_count)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
        for (uint32_t i = 0; i < mod->const_count; i++) {
            const nvmtl_air_sem_const_t *c = &mod->constants[i];
            if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
                if (c->bit_width != 32u || c->type_id >= mod->type_count ||
                    mod->types[c->type_id].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                    mod->types[c->type_id].int_bits != 32u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_FLOAT) {
                if (c->bit_width != 32u || !gw_type_is_f32(mod, c->type_id))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR ||
                       c->kind == NVMTL_AIR_SEM_CONST_NULL) {
                if (!gw_const_is_vec4f32(mod, c))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
    }

    gw_guard_t g;
    memset(&g, 0, sizeof g);
    g.mod = mod;
    const nvmtl_air_sem_md_t *entry = gw_md_at(&g, (int32_t)mod->air_entry_node);
    if (!entry || entry->kind != NVMTL_AIR_SEM_MD_NODE || entry->operand_count != 3u)
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    if (entry->operands[0] < 0 || entry->operands[1] < 0 || entry->operands[2] < 0)
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    if (!gw_guard_entry_value(&g, entry->operands[0]))
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    if ((uint32_t)entry->operands[1] != mod->air_outputs_node ||
        (uint32_t)entry->operands[2] != mod->air_inputs_node)
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    const nvmtl_air_sem_md_t *outputs = gw_md_at(&g, entry->operands[1]);
    const nvmtl_air_sem_md_t *inputs = gw_md_at(&g, entry->operands[2]);
    if (!outputs || outputs->kind != NVMTL_AIR_SEM_MD_NODE ||
        !inputs || inputs->kind != NVMTL_AIR_SEM_MD_NODE)
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;

    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL) {
        if (outputs->operand_count != 0u)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (inputs->operand_count == 0u || inputs->operand_count != fn->param_count)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        uint32_t buffers = 0u;
        for (uint32_t i = 0; i < fn->param_count; i++) {
            if (inputs->operands[i] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t ptype = fn->param_types[i];
            const nvmtl_air_sem_type_t *pt = &mod->types[ptype];
            if (pt->kind == NVMTL_AIR_SEM_TYPE_INTEGER && pt->int_bits == 32u) {
                if (!gw_guard_scalar_desc(&g, inputs->operands[i], i))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            } else if (pt->kind == NVMTL_AIR_SEM_TYPE_POINTER && pt->addrspace == 1u) {
                if (!gw_guard_buffer_desc(&g, inputs->operands[i], i, buffers))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                buffers++;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
    } else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX) {
        if (fn->param_count != 0u || inputs->operand_count != 0u)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (outputs->operand_count != 1u || outputs->operands[0] < 0)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (!gw_guard_vertex_output(&g, outputs->operands[0]))
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    } else { /* fragment */
        if (fn->param_count > 1u || inputs->operand_count != fn->param_count)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (fn->param_count == 1u) {
            if (inputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t ptype = fn->param_types[0];
            const nvmtl_air_sem_type_t *pt = &mod->types[ptype];
            if (pt->kind != NVMTL_AIR_SEM_TYPE_POINTER || pt->addrspace != 1u)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            if (!gw_guard_fragment_buffer_desc(&g, inputs->operands[0], 0u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        }
        if (outputs->operand_count != 1u || outputs->operands[0] < 0)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (!gw_guard_fragment_output(&g, outputs->operands[0]))
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    }

    /* All metadata records must belong to the reachable demonstrated graph. */
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (!g.marked[i]) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    }
    return NVMTL_AIR_GATEWAY_GUARD_OK;
}

/* ---- Cached-text structural validation (never invokes the decoder) ---- */

static int gw_line_matches_named(const char *p, size_t len, const char *key)
{
    const size_t klen = strlen(key);
    if (len < klen + 8u) return 0;
    if (memcmp(p, key, klen) != 0) return 0;
    if (p[klen] != ' ' || p[klen + 1u] != '=' || p[klen + 2u] != ' ' ||
        p[klen + 3u] != '!' || p[klen + 4u] != '{' || p[klen + 5u] != '!') return 0;
    size_t i = klen + 6u;
    if (i >= len || p[i] < '0' || p[i] > '9') return 0;
    while (i < len && p[i] >= '0' && p[i] <= '9') i++;
    if (i + 2u != len) return 0;
    return p[i] == '}' && p[i + 1u] == '\n';
}

static int gw_hex8(const char *p)
{
    for (size_t i = 0; i < 8u; i++) {
        if (!isxdigit((unsigned char)p[i])) return 0;
    }
    return 1;
}

static int gw_validate_graphics_ret(const char *p, size_t llen)
{
    static const char pre[] = "  ret <4 x float> ";
    const size_t plen = sizeof pre - 1u;
    if (llen <= plen || memcmp(p, pre, plen) != 0) return 0;
    const char *q = p + plen;
    const size_t rem = llen - plen;
    static const char zero[] = "zeroinitializer\n";
    if (rem == sizeof zero - 1u && memcmp(q, zero, rem) == 0) return 1;
    static const char lane[] = "float 0x";
    const size_t lane_len = sizeof lane - 1u;
    /* exact: "<float 0xXXXXXXXX, float 0xXXXXXXXX, float 0xXXXXXXXX, float 0xXXXXXXXX>\n" */
    size_t need = 1u; /* '<' */
    for (size_t i = 0; i < 4u; i++) need += lane_len + 8u + (i + 1u < 4u ? 2u : 0u);
    need += 2u; /* ">\n" */
    if (rem != need) return 0;
    if (*q++ != '<') return 0;
    for (size_t i = 0; i < 4u; i++) {
        if (memcmp(q, lane, lane_len) != 0) return 0;
        q += lane_len;
        if (!gw_hex8(q)) return 0;
        q += 8u;
        if (i + 1u < 4u) {
            if (q[0] != ',' || q[1] != ' ') return 0;
            q += 2u;
        }
    }
    return q[0] == '>' && q[1] == '\n';
}

static int gw_validate_cached_text(const uint8_t *text, size_t len,
                                   uint32_t stage, const char *entry_name)
{
    if (!text || len == 0u || len > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES) return 0;
    if (!gw_stage_supported(stage)) return 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] < 0x20u || text[i] > 0x7eu) {
            if (text[i] != '\n') return 0;
        }
    }
    if (text[len - 1u] != '\n') return 0;

    const char *ret_kw = stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE ? "void" : "<4 x float>";
    char want_def[160];
    char want_int[168];
    int n = snprintf(want_def, sizeof want_def, "define %s @%s(", ret_kw, entry_name);
    int n2 = snprintf(want_int, sizeof want_int, "define internal %s @%s(", ret_kw, entry_name);
    if (n <= 0 || (size_t)n >= sizeof want_def || n2 <= 0 || (size_t)n2 >= sizeof want_int)
        return 0;

    static const char frag_param[] = "ptr addrspace(1) %0) {\n";
    int define_count = 0;
    int have_entry = 0;
    int have_ret = 0;
    int have_named = 0;
    size_t pos = 0u;
    while (pos < len) {
        const char *p = (const char *)text + pos;
        const char *nl = memchr(p, '\n', len - pos);
        if (!nl) return 0;
        const size_t llen = (size_t)(nl - p) + 1u;
        if (llen >= 7u && memcmp(p, "define ", 7u) == 0) {
            define_count++;
            size_t prefix = 0u;
            int style = 0;
            if (llen >= (size_t)n && memcmp(p, want_def, (size_t)n) == 0) {
                prefix = (size_t)n;
                style = 1;
            } else if (llen >= (size_t)n2 && memcmp(p, want_int, (size_t)n2) == 0) {
                prefix = (size_t)n2;
                style = 1;
            }
            if (!style) return 0;
            if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
                if (llen < prefix + 4u || memcmp(p + llen - 4u, ") {\n", 4u) != 0)
                    return 0;
            } else {
                const char *rest = p + prefix;
                const size_t rlen = llen - prefix;
                if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX) {
                    if (rlen != 4u || memcmp(rest, ") {\n", 4u) != 0) return 0;
                } else if (!((rlen == 4u && memcmp(rest, ") {\n", 4u) == 0) ||
                             (rlen == sizeof frag_param - 1u &&
                              memcmp(rest, frag_param, rlen) == 0))) {
                    return 0;
                }
            }
        } else if (llen == 7u && memcmp(p, "entry:\n", 7u) == 0) {
            have_entry = 1;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                   llen == 11u && memcmp(p, "  ret void\n", 11u) == 0) {
            have_ret++;
        } else if (stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                   gw_validate_graphics_ret(p, llen)) {
            have_ret++;
        } else if (llen == 2u && p[0] == '}' && p[1] == '\n') {
            /* function closing brace */
        } else if (llen >= 2u && p[0] == '!') {
            const char *key = stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE ? "!air.kernel"
                            : stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ? "!air.vertex"
                            : "!air.fragment";
            if (memcmp(p, key, strlen(key)) == 0 &&
                gw_line_matches_named(p, llen, key)) {
                have_named++;
            } else if (p[1] >= '0' && p[1] <= '9') {
                /* node definition line: !N = !{...}\n */
                const char *eq = memchr(p, '=', llen);
                const size_t tail = (size_t)((p + llen) - (eq ? eq : p));
                if (!eq || tail < 6u || memcmp(eq, "= !{", 4u) != 0) return 0;
                if (p[llen - 2u] != '}' || p[llen - 1u] != '\n') return 0;
            } else {
                return 0;
            }
        } else if (llen >= 14u && memcmp(p, "target triple ", 14u) == 0) {
            if (p[llen - 2u] != '"' || p[llen - 1u] != '\n') return 0;
        } else if (llen >= 17u && memcmp(p, "target datalayout ", 17u) == 0) {
            if (p[llen - 2u] != '"' || p[llen - 1u] != '\n') return 0;
        } else if (llen == 1u && p[0] == '\n') {
            /* separator line */
        } else {
            return 0;
        }
        pos += llen;
    }
    return define_count == 1 && have_entry && have_ret == 1 && have_named == 1;
}

/* ---- Payload encode/validate ---- */

static void gw_payload_encode(uint8_t *pl, size_t plen,
                              const uint8_t source_sha[32], size_t air_size,
                              uint32_t stage, const char *entry_name, uint32_t options,
                              const char *text, size_t text_len,
                              const uint8_t text_sha[32])
{
    memset(pl, 0, plen);
    memcpy(pl + GW_PL_MAGIC, NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC, 4u);
    nvmtl_cache_put32(pl + GW_PL_VERSION, NVMTL_AIR_GATEWAY_PAYLOAD_VERSION);
    nvmtl_cache_put32(pl + GW_PL_ABI, NVMTL_AIR_GATEWAY_ABI_VERSION);
    nvmtl_cache_put32(pl + GW_PL_DECODER, GW_DECODER_ID);
    nvmtl_cache_put32(pl + GW_PL_STAGE, stage);
    nvmtl_cache_put32(pl + GW_PL_OPTIONS, options);
    nvmtl_cache_put64(pl + GW_PL_SOURCE_SIZE, (uint64_t)air_size);
    nvmtl_cache_put32(pl + GW_PL_TEXT_LEN, (uint32_t)text_len);
    nvmtl_cache_put32(pl + GW_PL_RESERVED, 0u);
    memcpy(pl + GW_PL_SOURCE_SHA, source_sha, 32u);
    memcpy(pl + GW_PL_TEXT_SHA, text_sha, 32u);
    const size_t elen = strlen(entry_name);
    memcpy(pl + GW_PL_ENTRY, entry_name, elen);
    memcpy(pl + GW_TEXT_OFFSET, text, text_len);
}

static uint32_t gw_payload_validate(const uint8_t *pl, size_t plen,
                                    const uint8_t source_sha[32], size_t air_size,
                                    uint32_t stage, const char *entry_name,
                                    uint32_t options,
                                    size_t *out_text_len, uint8_t out_text_sha[32])
{
    if (!pl || plen < NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES ||
        plen > NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
    if (memcmp(pl + GW_PL_MAGIC, NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC, 4u) != 0 ||
        nvmtl_cache_get32(pl + GW_PL_VERSION) != NVMTL_AIR_GATEWAY_PAYLOAD_VERSION ||
        nvmtl_cache_get32(pl + GW_PL_ABI) != NVMTL_AIR_GATEWAY_ABI_VERSION ||
        nvmtl_cache_get32(pl + GW_PL_RESERVED) != 0u)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
    const uint64_t tlen64 = (uint64_t)nvmtl_cache_get32(pl + GW_PL_TEXT_LEN);
    if (tlen64 == 0u || tlen64 > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES ||
        (uint64_t)NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES + tlen64 != (uint64_t)plen)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
    const size_t tlen = (size_t)tlen64;

    if (nvmtl_cache_get32(pl + GW_PL_DECODER) != GW_DECODER_ID ||
        nvmtl_cache_get32(pl + GW_PL_STAGE) != stage ||
        nvmtl_cache_get32(pl + GW_PL_OPTIONS) != options ||
        nvmtl_cache_get64(pl + GW_PL_SOURCE_SIZE) != (uint64_t)air_size ||
        memcmp(pl + GW_PL_SOURCE_SHA, source_sha, 32u) != 0)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY;

    const uint8_t *eb = pl + GW_PL_ENTRY;
    size_t elen = 0u;
    while (elen < GW_PL_ENTRY_BYTES && eb[elen] != 0u) elen++;
    if (elen >= GW_PL_ENTRY_BYTES) return NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY;
    for (size_t i = elen + 1u; i < GW_PL_ENTRY_BYTES; i++) {
        if (eb[i] != 0u) return NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY;
    }
    if (strlen(entry_name) != elen || memcmp(eb, entry_name, elen) != 0)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY;

    uint8_t text_sha[32];
    gw_sha256(pl + GW_TEXT_OFFSET, tlen, text_sha);
    if (memcmp(text_sha, pl + GW_PL_TEXT_SHA, 32u) != 0)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH;
    if (!gw_validate_cached_text(pl + GW_TEXT_OFFSET, tlen, stage, entry_name))
        return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
    if (out_text_len) *out_text_len = tlen;
    if (out_text_sha) memcpy(out_text_sha, text_sha, 32u);
    return NVMTL_AIR_GATEWAY_CACHE_REASON_NONE;
}

/* Parse only the payload stage/entry identity header (used by auto mode before
 * full validation). Returns 0 on malformed identity. */
static int gw_payload_peek_identity(const uint8_t *pl, size_t plen,
                                    uint32_t *out_stage, char out_entry[GW_PL_ENTRY_BYTES])
{
    if (!pl || plen < NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES) return 0;
    if (memcmp(pl + GW_PL_MAGIC, NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC, 4u) != 0 ||
        nvmtl_cache_get32(pl + GW_PL_VERSION) != NVMTL_AIR_GATEWAY_PAYLOAD_VERSION ||
        nvmtl_cache_get32(pl + GW_PL_ABI) != NVMTL_AIR_GATEWAY_ABI_VERSION ||
        nvmtl_cache_get32(pl + GW_PL_RESERVED) != 0u)
        return 0;
    const uint32_t stage = nvmtl_cache_get32(pl + GW_PL_STAGE);
    if (!gw_stage_supported(stage)) return 0;
    const uint8_t *eb = pl + GW_PL_ENTRY;
    size_t elen = 0u;
    while (elen < GW_PL_ENTRY_BYTES && eb[elen] != 0u) elen++;
    if (elen == 0u || elen >= GW_PL_ENTRY_BYTES) return 0;
    for (size_t i = elen + 1u; i < GW_PL_ENTRY_BYTES; i++) {
        if (eb[i] != 0u) return 0;
    }
    memcpy(out_entry, eb, elen);
    out_entry[elen] = 0;
    if (!gw_is_bare_name(out_entry, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME)) return 0;
    if (out_stage) *out_stage = stage;
    return 1;
}

/* ---- Cache path / I/O ---- */

static int gw_cache_paths(const char *cache_dir, const char key_hex[65],
                          char *ns, size_t ns_cap, char *path, size_t path_cap)
{
    const int a = snprintf(ns, ns_cap, "%s/%s", cache_dir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
    if (a < 0 || (size_t)a >= ns_cap) return 0;
    const int b = snprintf(path, path_cap, "%s/%s%s", ns, key_hex, NVMTL_AIR_GATEWAY_CACHE_EXT);
    if (b < 0 || (size_t)b >= path_cap) return 0;
    return 1;
}

/* Resolve namespace/path and check that the root and namespace (if present)
 * are real directories, not symlinks. The namespace directory is created
 * lazily only when a cold result is stored, so rejected inputs leave the
 * cache root untouched. Returns 1 when paths are usable; *ns_exists reports
 * whether the namespace directory already exists. */
static int gw_cache_resolve(const char *cache_dir, const char key_hex[65],
                            char *ns, size_t ns_cap, char *path, size_t path_cap,
                            int *ns_exists)
{
    if (ns_exists) *ns_exists = 0;
    if (!cache_dir || !cache_dir[0]) return 0;
    struct stat st;
    if (lstat(cache_dir, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode))
        return 0;
    if (!gw_cache_paths(cache_dir, key_hex, ns, ns_cap, path, path_cap)) return 0;
    if (lstat(ns, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return 0;
        if (ns_exists) *ns_exists = 1;
        return 1;
    }
    if (errno != ENOENT) return 0;
    return 1;
}

static int gw_cache_ensure_ns(const char *ns)
{
    struct stat st;
    if (lstat(ns, &st) == 0)
        return !S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode);
    if (errno != ENOENT) return 0;
    if (mkdir(ns, 0700) != 0) {
        if (errno != EEXIST) return 0;
        if (lstat(ns, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode))
            return 0;
    }
    return 1;
}

static void gw_cache_discard(const char *path)
{
    if (!path || !path[0]) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) return;
    (void)unlink(path);
}

typedef struct {
    int  requested;
    int  usable;
    int  ns_exists;
    char ns[PATH_MAX];
    char path[PATH_MAX];
} gw_cache_ctx_t;

/* Prepare cache lookup state for one request key. Returns 1 when a valid NVC1
 * record payload was read (caller owns *file_buf), 0 otherwise (miss,
 * disabled, unavailable, read failure or rejected record; diagnostics already
 * reflect it). */
static int gw_cache_prepare(const char *cache_dir, const char key_hex[65],
                            gw_cache_ctx_t *ctx,
                            const uint8_t **out_payload, size_t *out_payload_len,
                            uint8_t **out_file_buf, nvmtl_air_gateway_diag_t *d)
{
    memset(ctx, 0, sizeof *ctx);
    if (out_payload) *out_payload = NULL;
    if (out_payload_len) *out_payload_len = 0u;
    if (out_file_buf) *out_file_buf = NULL;
    ctx->requested = (cache_dir && cache_dir[0]) ? 1 : 0;
    if (!ctx->requested) return 0;
    ctx->usable = gw_cache_resolve(cache_dir, key_hex, ctx->ns, sizeof ctx->ns,
                                   ctx->path, sizeof ctx->path, &ctx->ns_exists);
    if (!ctx->usable) {
        ctx->ns_exists = 0;
        d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE;
        d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE;
        return 0;
    }
    d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS;
    if (!ctx->ns_exists) return 0;

    struct stat st;
    if (lstat(ctx->path, &st) != 0) {
        if (errno != ENOENT)
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_READ_FAILED;
        return 0;
    }
    if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES) {
        d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED;
        d->cache_reason = NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT;
        gw_cache_discard(ctx->path);
        return 0;
    }
    size_t file_len = 0u;
    uint8_t *file_buf = nvmtl_cache_read_file(ctx->path, NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES,
                                              &file_len);
    if (!file_buf) {
        d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_READ_FAILED;
        return 0;
    }
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    const int dec = nvmtl_cache_decode(file_buf, file_len,
                                       NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                       NVMTL_AIR_GATEWAY_RECORD_KIND,
                                       &payload, &payload_len);
    if (dec != NVMTL_CACHE_OK) {
        d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED;
        d->cache_reason = NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT;
        gw_cache_discard(ctx->path);
        free(file_buf);
        return 0;
    }
    if (out_payload) *out_payload = payload;
    if (out_payload_len) *out_payload_len = payload_len;
    if (out_file_buf) *out_file_buf = file_buf; else free(file_buf);
    return 1;
}

static void gw_cache_store_text(gw_cache_ctx_t *ctx,
                                const uint8_t source_sha[32], size_t air_size,
                                uint32_t stage, const char *entry_name, uint32_t options,
                                const char *text, size_t text_len,
                                const uint8_t text_sha[32],
                                nvmtl_air_gateway_diag_t *d)
{
    if (!ctx->requested) return;
    if (!ctx->usable) {
        if (d->cache_store == NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED)
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE;
        return;
    }
    if (!ctx->ns_exists && !gw_cache_ensure_ns(ctx->ns)) {
        d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED;
        ctx->usable = 0;
        return;
    }
    const size_t payload_len = NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES + text_len;
    uint8_t *payload = (uint8_t *)malloc(payload_len);
    uint8_t *record = (uint8_t *)malloc(nvmtl_cache_encoded_size(payload_len));
    if (!payload || !record) {
        free(payload);
        free(record);
        d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED;
        return;
    }
    gw_payload_encode(payload, payload_len, source_sha, air_size, stage,
                      entry_name, options, text, text_len, text_sha);
    const size_t rec_len = nvmtl_cache_encoded_size(payload_len);
    if (nvmtl_cache_encode(record, rec_len, payload, payload_len,
                           NVMTL_AIR_GATEWAY_RECORD_KIND) != 0) {
        d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED;
    } else {
        const char *step = NULL;
        if (nvmtl_cache_write_atomic(ctx->path, record, rec_len, &step) == 0)
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_STORED;
        else
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED;
    }
    free(payload);
    free(record);
}

/* ---- Decode / guard / emit helpers ---- */

static int gw_decode_stage(const uint8_t *air, size_t air_size, uint32_t stage,
                           nvmtl_air_sem_module_t *mod,
                           nvmtl_air_gateway_diag_t *d)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    const int drc = (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE)
        ? nvmtl_air_decode_semantic(air, air_size, &info, mod, &derr)
        : nvmtl_air_decode_semantic_ex(air, air_size,
                                       NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                       &info, mod, &derr);
    d->decode_status = drc;
    d->decode_block_id = derr.block_id;
    d->decode_record_code = derr.record_code;
    d->decode_byte_offset = derr.byte_offset;
    return drc;
}

static int gw_decode_any(const uint8_t *air, size_t air_size,
                         nvmtl_air_sem_module_t *mod,
                         nvmtl_air_gateway_diag_t *d)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    const int drc = nvmtl_air_decode_semantic_ex(air, air_size,
                                                 NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                                 &info, mod, &derr);
    d->decode_status = drc;
    d->decode_block_id = derr.block_id;
    d->decode_record_code = derr.record_code;
    d->decode_byte_offset = derr.byte_offset;
    return drc;
}

static int gw_emit_text(const nvmtl_air_sem_module_t *mod, uint32_t stage,
                        const char *entry_name, char *text, size_t text_cap,
                        size_t *out_len, uint8_t text_sha[32],
                        nvmtl_air_gateway_diag_t *d)
{
    nvmtl_air_decode_error_t terr;
    memset(&terr, 0, sizeof terr);
    size_t text_len = 0u;
    const int trc = nvmtl_air_decode_to_text(mod, text, text_cap, &text_len, &terr);
    if (trc != NVMTL_AIR_DECODE_OK || text_len == 0u ||
        text_len > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES ||
        text[text_len] != 0 || strlen(text) != text_len) {
        d->decode_status = trc;
        d->decode_block_id = terr.block_id;
        d->decode_record_code = terr.record_code;
        d->decode_byte_offset = terr.byte_offset;
        return NVMTL_AIR_GATEWAY_ERR_INTERNAL;
    }
    if (!gw_validate_cached_text((const uint8_t *)text, text_len, stage, entry_name))
        return NVMTL_AIR_GATEWAY_ERR_INTERNAL;
    gw_sha256((const uint8_t *)text, text_len, text_sha);
    if (out_len) *out_len = text_len;
    return NVMTL_AIR_GATEWAY_OK;
}

static void gw_fill_result(nvmtl_air_gateway_result_t *result, uint32_t source,
                           uint32_t stage, const char *entry_name,
                           const uint8_t source_sha[32], const uint8_t text_sha[32],
                           char *text, size_t text_len)
{
    result->text = text;
    result->text_len = text_len;
    result->source = source;
    result->stage = stage;
    result->decoder_id = GW_DECODER_ID;
    memcpy(result->source_sha256, source_sha, 32u);
    memcpy(result->text_sha256, text_sha, 32u);
    memcpy(result->entry_name, entry_name, strlen(entry_name) + 1u);
}

/* ---- Public ABI strings ---- */

NVMTL_AIR_GATEWAY_API uint32_t nullarc_air_gateway_abi_version(void)
{
    return NVMTL_AIR_GATEWAY_ABI_VERSION;
}

NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_status_str(int status)
{
    switch (status) {
    case NVMTL_AIR_GATEWAY_OK: return "ok";
    case NVMTL_AIR_GATEWAY_ERR_ARG: return "invalid argument";
    case NVMTL_AIR_GATEWAY_ERR_OVERSIZE: return "input over the bound";
    case NVMTL_AIR_GATEWAY_ERR_CONTAINER: return "malformed or unsupported container";
    case NVMTL_AIR_GATEWAY_ERR_DECODE: return "decoder refused the input";
    case NVMTL_AIR_GATEWAY_ERR_GUARD: return "decoded module outside the lossless subset";
    case NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE: return "unsupported stage";
    case NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS: return "unsupported options";
    case NVMTL_AIR_GATEWAY_ERR_NOMEM: return "out of memory";
    case NVMTL_AIR_GATEWAY_ERR_INTERNAL: return "internal gateway error";
    default: return "unknown";
    }
}

NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_guard_reason_str(int reason)
{
    switch (reason) {
    case NVMTL_AIR_GATEWAY_GUARD_OK: return "ok";
    case NVMTL_AIR_GATEWAY_GUARD_NAME: return "unsafe function/argument name";
    case NVMTL_AIR_GATEWAY_GUARD_STAGE: return "stage mismatch or unsupported stage";
    case NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH: return "entry name mismatch";
    case NVMTL_AIR_GATEWAY_GUARD_RETURN: return "unsupported or dropped return";
    case NVMTL_AIR_GATEWAY_GUARD_TYPE: return "unsupported type width or address space";
    case NVMTL_AIR_GATEWAY_GUARD_FUNCTION: return "unsupported function shape";
    case NVMTL_AIR_GATEWAY_GUARD_METADATA: return "unsupported or unreachable metadata";
    case NVMTL_AIR_GATEWAY_GUARD_STRING: return "unsafe module string";
    default: return "unknown";
    }
}

NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_lookup_str(int lookup)
{
    switch (lookup) {
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED: return "disabled";
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT: return "hit";
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS: return "miss";
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED: return "rejected";
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_READ_FAILED: return "read failed";
    case NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE: return "unavailable";
    default: return "unknown";
    }
}

NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_store_str(int store)
{
    switch (store) {
    case NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED: return "skipped";
    case NVMTL_AIR_GATEWAY_CACHE_STORE_STORED: return "stored";
    case NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED: return "failed";
    case NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE: return "unavailable";
    default: return "unknown";
    }
}

NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_reason_str(int reason)
{
    switch (reason) {
    case NVMTL_AIR_GATEWAY_CACHE_REASON_NONE: return "none";
    case NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT: return "record format";
    case NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT: return "payload format";
    case NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY: return "identity mismatch";
    case NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH: return "text hash mismatch";
    case NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT: return "cached text format";
    default: return "unknown";
    }
}

NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_cache_key(
    const uint8_t *air, size_t air_size,
    uint32_t stage, const char *entry_name,
    uint32_t options, char out_hex[65])
{
    if (!air || !out_hex || air_size > NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES ||
        !gw_is_bare_name(entry_name, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME))
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    uint8_t source_sha[32], key[32];
    gw_sha256(air, air_size, source_sha);
    gw_derive_key(air, air_size, source_sha, stage, entry_name, options, key);
    gw_hex(key, out_hex);
    return NVMTL_AIR_GATEWAY_OK;
}

NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_cache_key_auto(
    const uint8_t *air, size_t air_size,
    uint32_t options, char out_hex[65])
{
    if (!air || !out_hex || air_size > NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES)
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    uint8_t source_sha[32], key[32];
    gw_sha256(air, air_size, source_sha);
    gw_derive_auto_key(air, air_size, source_sha, options, key);
    gw_hex(key, out_hex);
    return NVMTL_AIR_GATEWAY_OK;
}

NVMTL_AIR_GATEWAY_API void nullarc_air_gateway_free(nvmtl_air_gateway_result_t *result)
{
    if (!result) return;
    free(result->text);
    memset(result, 0, sizeof *result);
}

NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_bytes_to_text(
    const uint8_t *air, size_t air_size,
    uint32_t stage, const char *entry_name,
    const char *cache_dir, uint32_t options,
    nvmtl_air_gateway_result_t *result,
    nvmtl_air_gateway_diag_t *diag)
{
    nvmtl_air_gateway_diag_t local_diag;
    memset(&local_diag, 0, sizeof local_diag);
    if (diag) memset(diag, 0, sizeof *diag);
    nvmtl_air_gateway_diag_t *d = diag ? diag : &local_diag;
    d->decoder_id = GW_DECODER_ID;
    d->stage = stage;
    d->options = options;
    d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED;
    d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED;
    d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_OK;

    if (result) memset(result, 0, sizeof *result);
    if (!result) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    }
    if (!air || !entry_name) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    }
    if (air_size > NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_OVERSIZE);
        return NVMTL_AIR_GATEWAY_ERR_OVERSIZE;
    }
    if (!gw_is_bare_name(entry_name, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME)) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_NAME;
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    }
    if (!gw_stage_supported(stage)) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
        return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
    }
    if (options != NVMTL_AIR_GATEWAY_OPTIONS_V1) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
        return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS;
    }
    if (air_size == 0u) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_CONTAINER);
        return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
    }
    const int container_rc = gw_check_container(air, air_size);
    if (!gw_status_ok(container_rc)) {
        gw_set_result_status(result, d, container_rc);
        return container_rc;
    }

    uint8_t source_sha[32];
    gw_sha256(air, air_size, source_sha);
    memcpy(d->source_sha256, source_sha, 32u);
    char key_hex[65];
    uint8_t key_bytes[32];
    gw_derive_key(air, air_size, source_sha, stage, entry_name, options, key_bytes);
    gw_hex(key_bytes, key_hex);

    gw_cache_ctx_t cctx;
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    uint8_t *file_buf = NULL;
    if (gw_cache_prepare(cache_dir, key_hex, &cctx, &payload, &payload_len, &file_buf, d)) {
        size_t text_len = 0u;
        uint8_t text_sha[32];
        const uint32_t reason = gw_payload_validate(
            payload, payload_len, source_sha, air_size, stage,
            entry_name, options, &text_len, text_sha);
        if (reason != NVMTL_AIR_GATEWAY_CACHE_REASON_NONE) {
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED;
            d->cache_reason = reason;
            gw_cache_discard(cctx.path);
            free(file_buf);
        } else {
            char *copy = (char *)malloc(text_len + 1u);
            if (!copy) {
                free(file_buf);
                gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
                return NVMTL_AIR_GATEWAY_ERR_NOMEM;
            }
            memcpy(copy, payload + GW_TEXT_OFFSET, text_len);
            copy[text_len] = 0;
            gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_WARM, stage, entry_name,
                           source_sha, text_sha, copy, text_len);
            d->status = NVMTL_AIR_GATEWAY_OK;
            d->source = NVMTL_AIR_GATEWAY_SOURCE_WARM;
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT;
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED;
            memcpy(d->text_sha256, text_sha, 32u);
            free(file_buf);
            return NVMTL_AIR_GATEWAY_OK;
        }
    }

    /* Cold path: decode + guard + emit canonical text. */
    nvmtl_air_sem_module_t mod;
    memset(&mod, 0, sizeof mod);
    if (gw_decode_stage(air, air_size, stage, &mod, d) != NVMTL_AIR_DECODE_OK) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_DECODE);
        return NVMTL_AIR_GATEWAY_ERR_DECODE;
    }
    const uint32_t guard = gw_guard_module(&mod, stage, entry_name);
    d->guard_reason = guard;
    if (guard != NVMTL_AIR_GATEWAY_GUARD_OK) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len = 0u;
    uint8_t text_sha[32];
    const int emit_rc = gw_emit_text(&mod, stage, entry_name, text, sizeof text,
                                     &text_len, text_sha, d);
    if (emit_rc != NVMTL_AIR_GATEWAY_OK) {
        gw_set_result_status(result, d, emit_rc);
        return emit_rc;
    }
    char *copy = (char *)malloc(text_len + 1u);
    if (!copy) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memcpy(copy, text, text_len);
    copy[text_len] = 0;
    gw_cache_store_text(&cctx, source_sha, air_size, stage, entry_name, options,
                        text, text_len, text_sha, d);
    gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_COLD, stage, entry_name,
                   source_sha, text_sha, copy, text_len);
    d->status = NVMTL_AIR_GATEWAY_OK;
    d->source = NVMTL_AIR_GATEWAY_SOURCE_COLD;
    memcpy(d->text_sha256, text_sha, 32u);
    return NVMTL_AIR_GATEWAY_OK;
}

NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_bytes_to_text_auto(
    const uint8_t *air, size_t air_size,
    uint32_t expected_stage, const char *expected_entry,
    const char *cache_dir, uint32_t options,
    nvmtl_air_gateway_result_t *result,
    nvmtl_air_gateway_diag_t *diag)
{
    nvmtl_air_gateway_diag_t local_diag;
    memset(&local_diag, 0, sizeof local_diag);
    if (diag) memset(diag, 0, sizeof *diag);
    nvmtl_air_gateway_diag_t *d = diag ? diag : &local_diag;
    d->decoder_id = GW_DECODER_ID;
    d->stage = expected_stage;
    d->options = options;
    d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED;
    d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED;
    d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_OK;

    if (result) memset(result, 0, sizeof *result);
    if (!result || !air) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    }
    if (expected_entry) {
        if (!gw_is_bare_name(expected_entry, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME)) {
            d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_NAME;
            gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
            return NVMTL_AIR_GATEWAY_ERR_ARG;
        }
        if (expected_stage == 0u) {
            gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
            return NVMTL_AIR_GATEWAY_ERR_ARG;
        }
        if (!gw_stage_supported(expected_stage)) {
            gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
            return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
        }
    } else if (expected_stage != 0u) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_ARG);
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    }
    if (air_size > NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_OVERSIZE);
        return NVMTL_AIR_GATEWAY_ERR_OVERSIZE;
    }
    if (options != NVMTL_AIR_GATEWAY_OPTIONS_V1) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
        return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS;
    }
    if (air_size == 0u) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_CONTAINER);
        return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
    }
    const int container_rc = gw_check_container(air, air_size);
    if (!gw_status_ok(container_rc)) {
        gw_set_result_status(result, d, container_rc);
        return container_rc;
    }

    uint8_t source_sha[32];
    gw_sha256(air, air_size, source_sha);
    memcpy(d->source_sha256, source_sha, 32u);
    char key_hex[65];
    uint8_t key_bytes[32];
    gw_derive_auto_key(air, air_size, source_sha, options, key_bytes);
    gw_hex(key_bytes, key_hex);

    gw_cache_ctx_t cctx;
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    uint8_t *file_buf = NULL;
    if (gw_cache_prepare(cache_dir, key_hex, &cctx, &payload, &payload_len, &file_buf, d)) {
        uint32_t pstage = 0u;
        char pentry[GW_PL_ENTRY_BYTES];
        memset(pentry, 0, sizeof pentry);
        size_t text_len = 0u;
        uint8_t text_sha[32];
        uint32_t reason = NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
        if (gw_payload_peek_identity(payload, payload_len, &pstage, pentry)) {
            reason = gw_payload_validate(payload, payload_len, source_sha, air_size,
                                         pstage, pentry, options, &text_len, text_sha);
        }
        if (reason != NVMTL_AIR_GATEWAY_CACHE_REASON_NONE) {
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED;
            d->cache_reason = reason;
            gw_cache_discard(cctx.path);
            free(file_buf);
        } else if (expected_entry &&
                   (pstage != expected_stage || strcmp(pentry, expected_entry) != 0)) {
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT;
            d->guard_reason = pstage != expected_stage
                ? NVMTL_AIR_GATEWAY_GUARD_STAGE
                : NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH;
            gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
            free(file_buf);
            return NVMTL_AIR_GATEWAY_ERR_GUARD;
        } else {
            char *copy = (char *)malloc(text_len + 1u);
            if (!copy) {
                free(file_buf);
                gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
                return NVMTL_AIR_GATEWAY_ERR_NOMEM;
            }
            memcpy(copy, payload + GW_TEXT_OFFSET, text_len);
            copy[text_len] = 0;
            gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_WARM, pstage, pentry,
                           source_sha, text_sha, copy, text_len);
            d->stage = pstage;
            d->status = NVMTL_AIR_GATEWAY_OK;
            d->source = NVMTL_AIR_GATEWAY_SOURCE_WARM;
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT;
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED;
            memcpy(d->text_sha256, text_sha, 32u);
            free(file_buf);
            return NVMTL_AIR_GATEWAY_OK;
        }
    }

    /* Cold path: decode once with the Item 316 FLOAT_VECTOR opt-in, derive
     * stage/entry (or require expected), guard strictly and emit text. */
    nvmtl_air_sem_module_t mod;
    memset(&mod, 0, sizeof mod);
    if (gw_decode_any(air, air_size, &mod, d) != NVMTL_AIR_DECODE_OK) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_DECODE);
        return NVMTL_AIR_GATEWAY_ERR_DECODE;
    }
    uint32_t actual_stage = 0u;
    if (mod.air_stage == NVMTL_AIR_SEM_STAGE_KERNEL)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    else if (mod.air_stage == NVMTL_AIR_SEM_STAGE_VERTEX)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    else if (mod.air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    if (!gw_stage_supported(actual_stage)) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_STAGE;
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
        return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
    }
    if (mod.func_count != NVMTL_AIR_SEM_MAX_FUNCTIONS) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    const char *actual_entry = mod.functions[0].name;
    if (!gw_is_bare_name(actual_entry, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME)) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_NAME;
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    const uint32_t guard = gw_guard_module(
        &mod, expected_entry ? expected_stage : actual_stage,
        expected_entry ? expected_entry : actual_entry);
    d->guard_reason = guard;
    if (guard != NVMTL_AIR_GATEWAY_GUARD_OK) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    d->stage = actual_stage;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len = 0u;
    uint8_t text_sha[32];
    const int emit_rc = gw_emit_text(&mod, actual_stage, actual_entry, text,
                                     sizeof text, &text_len, text_sha, d);
    if (emit_rc != NVMTL_AIR_GATEWAY_OK) {
        gw_set_result_status(result, d, emit_rc);
        return emit_rc;
    }
    char *copy = (char *)malloc(text_len + 1u);
    if (!copy) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memcpy(copy, text, text_len);
    copy[text_len] = 0;
    gw_cache_store_text(&cctx, source_sha, air_size, actual_stage, actual_entry, options,
                        text, text_len, text_sha, d);
    gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_COLD, actual_stage, actual_entry,
                   source_sha, text_sha, copy, text_len);
    d->status = NVMTL_AIR_GATEWAY_OK;
    d->source = NVMTL_AIR_GATEWAY_SOURCE_COLD;
    memcpy(d->text_sha256, text_sha, 32u);
    return NVMTL_AIR_GATEWAY_OK;
}
