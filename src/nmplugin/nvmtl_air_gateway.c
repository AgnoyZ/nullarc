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
#include "nvmtl_air_nvsc.h"
#define GW_SEM_FLAG_CMP_SELECT_GEP_PHI (1u << 8)
#define GW_SEM_FLAG_TEX_CALL (1u << 9)
#define GW_SEM_FLAG_SCALABLE_CFG (1u << 12)
#define GW_SEM_FLAG_LOCAL_CONST_GEP (1u << 13)
/* Ordered definition storage budget (matches the decoder's 80-definition
 * table; kept as a gateway-local literal so the gateway decoder interface
 * allowlist stays unchanged). */
#define GW_MAX_MODULE_FUNCTIONS 80u

#include "nvmtl_air_decode.h"
#include "nvmtl_cache_rec.h"

#include <errno.h>
#include <ctype.h>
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
                NVMTL_AIR_GATEWAY_DECODER_REVISION) == NVMTL_AIR_GATEWAY_DECODER_ID_V3,
               "gateway decoder id mismatch");
_Static_assert(NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET +
                   sizeof(nvmtl_air_gateway_compute_t) <=
                   NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES,
               "compute summary must fit the payload header");
_Static_assert(sizeof(nvmtl_air_sem_module_t) <= (1280u * 1024u),
               "gateway module allocation must stay within the merged 1280 KiB ceiling");
#endif

/* Item 361: overflow-checked heap allocation for the cold-path semantic module
 * (Item 358 stack hardening kept intact: same malloc/free visibility, same
 * NOMEM contract, no new runtime imports).  Item 366: mirrors the merged
 * decoder's public resource threshold (1280 KiB, Item 363 shared metadata
 * tables) as a local literal, keeping the decoder interface allowlist
 * unchanged; heap allocation and the NOMEM path are unchanged. */
static nvmtl_air_sem_module_t *gw_alloc_sem_module(void)
{
    const size_t count = 1u;
    const size_t elem = sizeof(nvmtl_air_sem_module_t);
    if (elem == 0u || elem > (size_t)(1280u * 1024u))
        return NULL;
    if (count > SIZE_MAX / elem)
        return NULL;
    nvmtl_air_sem_module_t *mod = malloc(count * elem);
    if (mod) mod->cfg_storage = NULL;
    return mod;
}

static void gw_free_sem_module(nvmtl_air_sem_module_t *mod)
{
    if (mod) free(mod->cfg_storage);
    free(mod);
}

/* Release retained decoder CFG storage (if any) and reset a module in place. */
static void gw_reset_sem_module(nvmtl_air_sem_module_t *mod)
{
    if (!mod) return;
    free(mod->cfg_storage);
    mod->cfg_storage = NULL;
    memset(mod, 0, sizeof *mod);
}

#define GW_DECODER_ID      NVMTL_AIR_GATEWAY_DECODER_ID_V3
#define GW_TEXT_OFFSET     NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES
#define GW_COMPUTE_OFFSET  NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET
#define GW_MAX_GRAPHICS_BUFFER_BINDING 30u /* Metal buffer indices 0..30. */

/* Payload header layout (little endian, fixed 512-byte header). */
#define GW_PL_MAGIC        0u   /* 4 bytes "AGW3" */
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

static const char *const k_key_domain = "nullarc-air-cache-gateway-key-v3";
static const char *const k_auto_key_domain = "nullarc-air-cache-gateway-auto-key-v3";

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
        const uint64_t end = (uint64_t)offset + (uint64_t)size;
        const uint64_t pad = (uint64_t)air_size - end;
        if (pad != 0u) {
            if (pad >= 16u || ((uint64_t)air_size % 16u) != 0u)
                return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
            for (uint64_t i = end; i < (uint64_t)air_size; i++) {
                if (air[i] != 0u) return NVMTL_AIR_GATEWAY_ERR_CONTAINER;
            }
        }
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
    uint32_t entry_def;             /* resolved entry definition index */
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
    const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, m->value_id);
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return 0;
    if (v->index >= mod->const_count) return 0;
    const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, v->index);
    if ((c->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
         c->kind != NVMTL_AIR_SEM_CONST_NULL) || c->bit_width != 32u) return 0;
    if (c->type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *ct = &mod->types[c->type_id];
    if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER || ct->int_bits != 32u) return 0;
    if (m->value_type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *vt = &mod->types[m->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_INTEGER || vt->int_bits != 32u) return 0;
    if (v->type_id != m->value_type_id) return 0;
    const int64_t val = (c->kind == NVMTL_AIR_SEM_CONST_NULL) ? 0 : c->signed_value;
    if (val < INT32_MIN || val > INT32_MAX) return 0;
    if (out) *out = (int32_t)val;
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

/* Item 455: real Apple AIR item329_ps_interp (color_interp/fragment) decodes
 * as a fragment function with two <4 x float> parameters, one basic block, zero
 * instructions and RET of argument #1 (<4 x float>), the stage_in color. The
 * decoder validates the RET type against the signature and restores the module
 * value_count after the function block, so argument N has absolute value id
 * mod->value_count + N. Admit only this exact two-parameter/argument-#1 shape;
 * the existing single-parameter frag_interp path stays unchanged and every
 * other 2-parameter return (argument #0, wrong type, constant, instruction,
 * etc.) remains rejected with GUARD_RETURN. */
static int gw_fragment_returns_second_vec4f32(const nvmtl_air_sem_module_t *mod,
                                              const nvmtl_air_sem_function_t *fn)
{
    if (!mod || !fn) return 0;
    if (mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT) return 0;
    if (fn->param_count != 2u) return 0;
    if (fn->param_types[0] >= mod->type_count ||
        fn->param_types[1] >= mod->type_count) return 0;
    if (!gw_type_is_vec4f32(mod, fn->param_types[0]) ||
        !gw_type_is_vec4f32(mod, fn->param_types[1]) ||
        !gw_type_is_vec4f32(mod, fn->ret_type)) return 0;
    if (fn->return_void || fn->return_type_id != fn->ret_type ||
        fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->inst_count != 0u) return 0;
    if (fn->return_value_id < mod->value_count ||
        fn->return_value_id - mod->value_count != 1u) return 0;
    return 1;
}

/* Track D Step 2: mark the bounded type/constant closure used by the selected
 * graphics entry.  Invalid edges fail closed here, before a table entry can be
 * skipped by the policy loops below. */
/* Matches the decoder scalable constant ceiling (2048). */
#define GW_CONSTANT_CAP 2048u

typedef struct {
    uint8_t types[sizeof(((nvmtl_air_sem_module_t *)0)->types) /
                  sizeof(((nvmtl_air_sem_module_t *)0)->types[0])];
    uint8_t constants[GW_CONSTANT_CAP];
} gw_reachability_t;

static int gw_reach_type(const nvmtl_air_sem_module_t *mod, gw_reachability_t *r,
                         uint32_t type_id)
{
    if (type_id >= mod->type_count) return 0;
    uint32_t stack[sizeof(((nvmtl_air_sem_module_t *)0)->types) /
                   sizeof(((nvmtl_air_sem_module_t *)0)->types[0])];
    uint32_t count = 0u;
    if (!r->types[type_id]) { r->types[type_id] = 1u; stack[count++] = type_id; }
    while (count) {
        const nvmtl_air_sem_type_t *t = &mod->types[stack[--count]];
        uint32_t edges[NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS + NVMTL_AIR_SEM_MAX_TYPE_PARAMS + 2u];
        uint32_t edge_count = 0u;
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
            if (t->pointee_type != NVMTL_AIR_SEM_NO_INDEX) edges[edge_count++] = t->pointee_type;
            if (t->elem_type != NVMTL_AIR_SEM_NO_INDEX && t->elem_type != t->pointee_type)
                edges[edge_count++] = t->elem_type;
        } else if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR || t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            edges[edge_count++] = t->elem_type;
        } else if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS) return 0;
            for (uint32_t i = 0; i < t->field_count; i++) edges[edge_count++] = t->field_types[i];
        } else if (t->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
            if (t->param_count > NVMTL_AIR_SEM_MAX_TYPE_PARAMS) return 0;
            edges[edge_count++] = t->ret_type;
            for (uint32_t i = 0; i < t->param_count; i++) edges[edge_count++] = t->param_types[i];
        }
        for (uint32_t i = 0; i < edge_count; i++) {
            if (edges[i] >= mod->type_count) return 0;
            if (!r->types[edges[i]]) {
                if (count >= sizeof(((nvmtl_air_sem_module_t *)0)->types) /
                             sizeof(((nvmtl_air_sem_module_t *)0)->types[0])) return 0;
                r->types[edges[i]] = 1u; stack[count++] = edges[i];
            }
        }
    }
    return 1;
}

static int gw_reach_value(const nvmtl_air_sem_module_t *mod, gw_reachability_t *r,
                          uint32_t value_id)
{
    if (value_id >= mod->value_count) return value_id >= mod->value_count &&
        value_id < mod->value_count + NVMTL_AIR_SEM_MAX_PARAMS;
    const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, value_id);
    if (!gw_reach_type(mod, r, v->type_id)) return 0;
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (v->index >= mod->const_count) return 0;
        r->constants[v->index] = 1u;
    } else if (v->kind != NVMTL_AIR_SEM_VALUE_ARGUMENT &&
               v->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
               v->kind != NVMTL_AIR_SEM_VALUE_FUNCTION &&
               v->kind != 5u) return 0;
    return 1;
}

static int gw_graphics_reachability(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_function_t *fn,
                                    gw_reachability_t *r)
{
    memset(r, 0, sizeof *r);
    /* Validate every table edge before unreachable entries may be skipped. */
    if (mod->type_count > sizeof(mod->types) / sizeof(mod->types[0]) ||
        mod->const_count > GW_CONSTANT_CAP) return 0;
    for (uint32_t i = 0; i < mod->type_count; i++) {
        const nvmtl_air_sem_type_t *t = &mod->types[i];
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            ((t->pointee_type != NVMTL_AIR_SEM_NO_INDEX && t->pointee_type >= mod->type_count) ||
             (t->elem_type != NVMTL_AIR_SEM_NO_INDEX && t->elem_type >= mod->type_count))) return 0;
        if ((t->kind == NVMTL_AIR_SEM_TYPE_VECTOR || t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) &&
            t->elem_type >= mod->type_count) return 0;
        if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS) return 0;
            for (uint32_t j = 0; j < t->field_count; j++)
                if (t->field_types[j] >= mod->type_count) return 0;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
            if (t->ret_type >= mod->type_count || t->param_count > NVMTL_AIR_SEM_MAX_TYPE_PARAMS) return 0;
            for (uint32_t j = 0; j < t->param_count; j++)
                if (t->param_types[j] >= mod->type_count) return 0;
        }
    }
    for (uint32_t i = 0; i < mod->const_count; i++)
        if ((*nullarc_sem_module_const(mod, i)).type_id >= mod->type_count) return 0;
    if (!gw_reach_type(mod, r, fn->ret_type)) return 0;
    for (uint32_t i = 0; i < fn->param_count; i++)
        if (!gw_reach_type(mod, r, fn->param_types[i])) return 0;
    if (fn->return_type_id != NVMTL_AIR_SEM_NO_INDEX &&
        !gw_reach_type(mod, r, fn->return_type_id)) return 0;
    if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX) {
        if (fn->return_const_index >= mod->const_count) return 0;
        r->constants[fn->return_const_index] = 1u;
    }
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = &fn->insts[i];
        if (in->type_id != NVMTL_AIR_SEM_NO_INDEX && !gw_reach_type(mod, r, in->type_id)) return 0;
        if (in->elem_type_id != NVMTL_AIR_SEM_NO_INDEX &&
            !gw_reach_type(mod, r, in->elem_type_id)) return 0;
        if (in->operand_count > NVMTL_AIR_SEM_MAX_INST_OPERANDS) return 0;
        for (uint32_t j = 0; j < in->operand_count; j++)
            if (in->operands[j].kind != 0u) {
                if (!gw_reach_type(mod, r, in->operands[j].type_id)) return 0;
                if (in->operands[j].kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
                    !gw_reach_value(mod, r, in->operands[j].index)) return 0;
                if (in->operands[j].kind != NVMTL_AIR_SEM_VALUE_CONSTANT &&
                    in->operands[j].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT &&
                    in->operands[j].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
                    in->operands[j].kind != NVMTL_AIR_SEM_VALUE_FUNCTION &&
                    in->operands[j].kind != 5u) return 0;
            }
    }
    int changed;
    do {
        changed = 0;
        uint8_t constants_before[GW_CONSTANT_CAP];
        memcpy(constants_before, r->constants, sizeof constants_before);
        for (uint32_t i = 0; i < mod->const_count; i++) {
            if (!r->constants[i]) continue;
            const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, i);
            if (!gw_reach_type(mod, r, c->type_id)) return 0;
            if (c->elem_type != NVMTL_AIR_SEM_NO_INDEX && c->elem_type != 0u &&
                !gw_reach_type(mod, r, c->elem_type)) return 0;
            if (c->kind == 8u) {
                if (c->elem_count > sizeof(c->elem_bits) / sizeof(c->elem_bits[0])) return 0;
                for (uint32_t j = 0; j < c->elem_count; j++) {
                    const uint32_t value_id = (uint32_t)c->elem_bits[j];
                    if (value_id >= mod->value_count) return 0;
                    const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, value_id);
                    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count) return 0;
                    if (!r->constants[v->index]) { r->constants[v->index] = 1u; changed = 1; }
                }
            } else if (c->kind == 7u) {
                if (c->source_type_id != NVMTL_AIR_SEM_NO_INDEX &&
                    !gw_reach_type(mod, r, c->source_type_id)) return 0;
                if (c->source_value_id != NVMTL_AIR_SEM_NO_INDEX &&
                    !gw_reach_value(mod, r, c->source_value_id)) return 0;
            } else if (c->kind == 10u) {
                if (!gw_reach_type(mod, r, c->gep_source_type_id) ||
                    !gw_reach_type(mod, r, c->gep_base_type_id) ||
                    !gw_reach_type(mod, r, c->gep_pointee_type_id) ||
                    !gw_reach_value(mod, r, c->gep_base_value_id)) return 0;
            }
        }
        if (memcmp(constants_before, r->constants, sizeof constants_before) != 0) changed = 1;
    } while (changed);
    return 1;
}

/* Item 447: admit a METADATA type declaration only when it is a proven dead
 * primitive declaration: the decoder constructs it as zero-operand code 16
 * with every non-kind field at its default, and no type/value/constant/global
 * /function-signature/instruction/metadata-VALUE reference may name it. Any
 * reference (including a function-type parameter or metadata VALUE) keeps the
 * declaration rejected with GUARD_TYPE. The compute path stays unchanged and
 * continues to reject METADATA declarations. */
static int gw_metadata_type_is_unreferenced(const nvmtl_air_sem_module_t *mod,
                                            uint32_t type_id)
{
    if (!mod || type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_METADATA) return 0;
    if (t->int_bits != 0u || t->float_bits != 0u || t->addrspace != 0u ||
        t->ret_type != 0u || t->param_count != 0u || t->elem_type != 0u ||
        t->elem_count != 0u || t->pointee_type != NVMTL_AIR_SEM_NO_INDEX ||
        t->is_packed != 0u || t->is_named != 0u || t->field_count != 0u ||
        t->array_len != 0u)
        return 0;
    for (uint32_t i = 0; i < mod->type_count; i++) {
        const nvmtl_air_sem_type_t *u = &mod->types[i];
        if (u->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
            if (u->ret_type == type_id ||
                u->param_count > NVMTL_AIR_SEM_MAX_TYPE_PARAMS)
                return 0;
            for (uint32_t j = 0; j < u->param_count; j++)
                if (u->param_types[j] == type_id) return 0;
        } else if (u->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
            if (u->pointee_type == type_id) return 0;
        } else if (u->kind == NVMTL_AIR_SEM_TYPE_VECTOR ||
                   u->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            if (u->elem_type == type_id) return 0;
        } else if (u->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (u->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS) return 0;
            for (uint32_t j = 0; j < u->field_count; j++)
                if (u->field_types[j] == type_id) return 0;
        }
    }
    for (uint32_t i = 0; i < mod->value_count; i++)
        if ((*nullarc_sem_module_value(mod, i)).type_id == type_id) return 0;
    for (uint32_t i = 0; i < mod->const_count; i++) {
        const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, i);
        if (c->type_id == type_id || c->elem_type == type_id ||
            c->source_type_id == type_id || c->gep_source_type_id == type_id ||
            c->gep_base_type_id == type_id || c->gep_pointee_type_id == type_id)
            return 0;
    }
    for (uint32_t i = 0; i < mod->global_count; i++)
        if (mod->globals[i].type_id == type_id) return 0;
    for (uint32_t i = 0; i < mod->func_count; i++) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[i];
        if (fn->type_id == type_id || fn->ret_type == type_id ||
            fn->return_type_id == type_id)
            return 0;
        if (fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS) return 0;
        for (uint32_t j = 0; j < fn->param_count; j++)
            if (fn->param_types[j] == type_id) return 0;
        if (fn->arg_info_count > NVMTL_AIR_SEM_MAX_PARAMS) return 0;
        for (uint32_t j = 0; j < fn->arg_info_count; j++)
            if (fn->arg_info[j].type_id == type_id) return 0;
        if (fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
        for (uint32_t j = 0; j < fn->inst_count; j++) {
            const nvmtl_air_sem_inst_t *in = &fn->insts[j];
            if (in->type_id == type_id || in->elem_type_id == type_id) return 0;
            if (in->operand_count > NVMTL_AIR_SEM_MAX_INST_OPERANDS) return 0;
            for (uint32_t k = 0; k < in->operand_count; k++)
                if (in->operands[k].type_id == type_id) return 0;
        }
    }
    if (mod->md_count > NVMTL_AIR_SEM_MAX_METADATA) return 0;
    for (uint32_t i = 0; i < mod->md_count; i++) {
        const nvmtl_air_sem_md_t *m = &mod->metadata[i];
        if (m->kind == NVMTL_AIR_SEM_MD_VALUE && m->value_type_id == type_id)
            return 0;
    }
    if (mod->md_attachment_count > NVMTL_AIR_SEM_MAX_MD_ATTACHMENTS) return 0;
    return 1;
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
    const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, m->value_id);
    if (!v) return 0;
    if (v->kind != NVMTL_AIR_SEM_VALUE_FUNCTION) return 0;
    /* Track G20-B: the metadata entry must name the requested definition, not
     * hard-coded definition index 0. The decoder binds the actual definition
     * index into the module value; the guard resolves the requested entry name
     * across all definitions and requires the two to agree. */
    if (v->index != g->entry_def || v->index >= mod->func_count) return 0;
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

/* Compute buffer descriptor (the sixteen-operand shape from Item 312/319):
 * index, air.buffer, air.location_index loc/count, access,
 * air.address_space 1, air.arg_type_size/air.arg_type_align_size = 4/4,
 * air.arg_type_name/"uint", air.arg_name/<safe name>. Only the demonstrated
 * uint 4/4 descriptor is admitted; other sizes/alignments stay fail-closed.
 * Buffer locations must be contiguous from zero (buffer ordinal). */
static int gw_guard_buffer_desc_ex(gw_guard_t *g, int32_t idx, uint32_t param_index,
                                   uint32_t buffer_ordinal, int allow_write,
                                   uint32_t *out_access)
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
    uint32_t access = NVMTL_AIR_SEM_ACCESS_NONE;
    const nvmtl_air_sem_md_t *acc = gw_md_at(g, m->operands[5]);
    if (gw_md_string_is(acc, "air.read")) {
        access = NVMTL_AIR_SEM_ACCESS_READ;
    } else if (allow_write && gw_md_string_is(acc, "air.write")) {
        access = NVMTL_AIR_SEM_ACCESS_WRITE;
    } else if (allow_write && gw_md_string_is(acc, "air.read_write")) {
        access = NVMTL_AIR_SEM_ACCESS_READ_WRITE;
    } else {
        return 0;
    }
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
    if (out_access) *out_access = access;
    return 1;
}

/* BUFFER_OPS thread_position_in_grid descriptor (six operands, Item 319). */
static int gw_guard_threadpos_desc(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 6u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.thread_position_in_grid")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[3], "uint")) return 0;
    if (!gw_md_expect_string(g, m->operands[4], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[5])) return 0;
    return 1;
}

/* Fragment output descriptor (the four-operand shape from Item 312/316):
 * air.render_target 0, air.arg_type_name/"float4". Only RT0 is proven through
 * the real GFX11 layout gate; nonzero/multiple outputs stay fail-closed. */
static int gw_guard_fragment_output(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE) return 0;
    if (m->operand_count != 4u && m->operand_count != 5u) return 0;
    if (!gw_md_expect_string(g, m->operands[0], "air.render_target")) return 0;
    int32_t rt = 0;
    if (!gw_md_i32_value(g, m->operands[1], &rt) || rt != 0) return 0;
    uint32_t off = 2u;
    if (m->operand_count == 5u) {
        int32_t idx2 = 0;
        if (!gw_md_i32_value(g, m->operands[2], &idx2) || idx2 != 0) return 0;
        off = 3u;
    }
    if (!gw_md_expect_string(g, m->operands[off], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[off + 1u], "float4")) return 0;
    return 1;
}

/* Vertex constant-position output descriptor proven by Item 316:
 * air.arg_type_name "float4", air.position (or Apple AIR v2.8 order:
 * air.position, air.arg_type_name "float4"). */
static int gw_guard_vertex_output(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 3u) return 0;
    if (gw_md_expect_string(g, m->operands[0], "air.arg_type_name") &&
        gw_md_expect_string(g, m->operands[1], "float4") &&
        gw_md_expect_string(g, m->operands[2], "air.position"))
        return 1;
    if (gw_md_expect_string(g, m->operands[0], "air.position") &&
        gw_md_expect_string(g, m->operands[1], "air.arg_type_name") &&
        gw_md_expect_string(g, m->operands[2], "float4"))
        return 1;
    return 0;
}

static int32_t gw_md_op(const nvmtl_air_sem_module_t *mod,
                        const nvmtl_air_sem_md_t *m, uint32_t idx)
{
    if (!mod || !m || idx >= m->operand_count) return -1;
    if (idx < NVMTL_AIR_SEM_MAX_MD_OPERANDS) return m->operands[idx];
    if (m->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return -1;
    const uint32_t tail_idx = m->node_operand_offset + (idx - NVMTL_AIR_SEM_MAX_MD_OPERANDS);
    if (tail_idx >= mod->md_node_operand_pool_count) return -1;
    return mod->md_node_operand_pool[tail_idx];
}

/* Fragment constant-color buffer descriptor proven by Item 316: the same
 * sixteen-operand shape (or Apple AIR v2.8 eighteen-operand shape with
 * "air.buffer_size", i32 16) with air.read, address_space 1, size/align 16/16
 * and type_name "float4". Only one such input is admitted. */
static int gw_guard_fragment_buffer_desc(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE ||
        (m->operand_count != 16u && m->operand_count != 18u)) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, 0u), &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, 1u), "air.buffer")) return 0;
    uint32_t off = 2u;
    if (m->operand_count == 18u) {
        if (!gw_md_expect_string(g, gw_md_op(g->mod, m, 2u), "air.buffer_size")) return 0;
        int32_t bsz = 0;
        if (!gw_md_i32_value(g, gw_md_op(g->mod, m, 3u), &bsz) || bsz != 16) return 0;
        off = 4u;
    }
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 0u), "air.location_index")) return 0;
    int32_t loc = 0, count = 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, off + 1u), &loc) ||
        loc < 0 || (uint32_t)loc > GW_MAX_GRAPHICS_BUFFER_BINDING) return 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, off + 2u), &count) || count != 1) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 3u), "air.read")) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 4u), "air.address_space")) return 0;
    int32_t as = 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, off + 5u), &as) || as != 1) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 6u), "air.arg_type_size")) return 0;
    int32_t size = 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, off + 7u), &size) || size != 16) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 8u), "air.arg_type_align_size")) return 0;
    int32_t align = 0;
    if (!gw_md_i32_value(g, gw_md_op(g->mod, m, off + 9u), &align) || align != 16) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 10u), "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 11u), "float4")) return 0;
    if (!gw_md_expect_string(g, gw_md_op(g->mod, m, off + 12u), "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, gw_md_op(g->mod, m, off + 13u))) return 0;
    return 1;
}

static int gw_guard_fragment_unused_stage_input(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count < 6u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.position") &&
        !gw_md_expect_string(g, m->operands[1], "air.fragment_input"))
        return 0;
    if (!gw_md_expect_string(g, m->operands[m->operand_count - 1u], "air.arg_unused"))
        return 0;
    for (uint32_t k = 2u; k < m->operand_count - 1u; k++) {
        const nvmtl_air_sem_md_t *om = gw_md_at(g, m->operands[k]);
        if (!om || om->kind != NVMTL_AIR_SEM_MD_STRING) return 0;
    }
    return 1;
}

static int gw_type_is_int_bits(const nvmtl_air_sem_module_t *mod, uint32_t type_id,
                               uint32_t bits)
{
    if (!mod || type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == bits;
}

/* ---- Item 327 interpolated vertex-color graphics subset ---- */

static int gw_type_is_packed_color_struct(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (!mod || tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count == 0u || t->field_count > 2u) return 0;
    for (uint32_t i = 0u; i < t->field_count; i++) {
        const uint32_t ftid = t->field_types[i];
        if (ftid >= mod->type_count) return 0;
        const nvmtl_air_sem_type_t *ft = &mod->types[ftid];
        if (ft->kind == NVMTL_AIR_SEM_TYPE_FLOAT && ft->float_bits == 32u) continue;
        if (ft->kind == NVMTL_AIR_SEM_TYPE_HALF && ft->float_bits == 16u) continue;
        if (gw_type_is_vec4f32(mod, ftid)) continue;
        if (ft->kind == NVMTL_AIR_SEM_TYPE_VECTOR && ft->elem_count == 4u &&
            ft->elem_type < mod->type_count &&
            mod->types[ft->elem_type].kind == NVMTL_AIR_SEM_TYPE_HALF &&
            mod->types[ft->elem_type].float_bits == 16u) continue;
        return 0;
    }
    return 1;
}

static int gw_type_is_struct2vec4f32(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (!mod || tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || t->field_count != 2u) return 0;
    return gw_type_is_vec4f32(mod, t->field_types[0]) &&
           gw_type_is_vec4f32(mod, t->field_types[1]);
}

/* Two vertex attributes and a read-only matrix, with a float4 varying. */
static int gw_attribute_vertex_signature(const nvmtl_air_sem_module_t *mod,
                                         const nvmtl_air_sem_function_t *fn)
{
    if (fn->param_count != 3u || !gw_type_is_struct2vec4f32(mod, fn->ret_type) ||
        !gw_type_is_vec4f32(mod, fn->param_types[0]) ||
        fn->param_types[1] >= mod->type_count || fn->param_types[2] >= mod->type_count)
        return 0;
    const nvmtl_air_sem_type_t *position = &mod->types[fn->param_types[1]];
    const nvmtl_air_sem_type_t *matrix = &mod->types[fn->param_types[2]];
    return position->kind == NVMTL_AIR_SEM_TYPE_VECTOR && position->elem_count == 2u &&
           gw_type_is_f32(mod, position->elem_type) &&
           matrix->kind == NVMTL_AIR_SEM_TYPE_POINTER && matrix->addrspace == 2u;
}

/* The direct three-buffer vertex ABI returns position and a float2 varying. */
#define GW_DIRECT_VS_MAX_INSTRUCTIONS 64u

static int gw_direct_vertex_signature(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_function_t *fn)
{
    if (fn->param_count != 4u || fn->ret_type >= mod->type_count ||
        !gw_type_is_int_bits(mod, fn->param_types[3], 32u)) return 0;
    for (uint32_t i = 0; i < 3u; i++) {
        if (fn->param_types[i] >= mod->type_count) return 0;
        const nvmtl_air_sem_type_t *t = &mod->types[fn->param_types[i]];
        if (t->kind != NVMTL_AIR_SEM_TYPE_POINTER || t->addrspace != 1u) return 0;
    }
    const nvmtl_air_sem_type_t *ret = &mod->types[fn->ret_type];
    if (ret->kind != NVMTL_AIR_SEM_TYPE_STRUCT || ret->field_count != 2u ||
        !gw_type_is_vec4f32(mod, ret->field_types[0]) ||
        ret->field_types[1] >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *varying = &mod->types[ret->field_types[1]];
    return varying->kind == NVMTL_AIR_SEM_TYPE_VECTOR && varying->elem_count == 2u &&
           gw_type_is_f32(mod, varying->elem_type);
}

/* Read-only vertex_id-indexed position, optionally with a float2 or float3
 * varying. The varying width also determines the buffer and return layouts. */
static int gw_readonly_vertex_signature(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_function_t *fn)
{
    if (fn->param_count != 2u && fn->param_count != 3u) return -1;
    const uint32_t buffers = fn->param_count - 1u;
    if (!gw_type_is_int_bits(mod, fn->param_types[buffers], 32u)) return -1;
    for (uint32_t i = 0; i < buffers; i++) {
        if (fn->param_types[i] >= mod->type_count) return -1;
        const nvmtl_air_sem_type_t *ptr = &mod->types[fn->param_types[i]];
        if (ptr->kind != NVMTL_AIR_SEM_TYPE_POINTER || ptr->addrspace != 2u) return -1;
    }
    if (buffers == 1u) return gw_type_is_vec4f32(mod, fn->ret_type) ? 0 : -1;
    if (fn->ret_type >= mod->type_count) return -1;
    const nvmtl_air_sem_type_t *ret = &mod->types[fn->ret_type];
    if (ret->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !ret->is_packed || ret->is_named ||
        ret->field_count != 2u || !gw_type_is_vec4f32(mod, ret->field_types[0]) ||
        ret->field_types[1] >= mod->type_count) return -1;
    const nvmtl_air_sem_type_t *varying = &mod->types[ret->field_types[1]];
    return varying->kind == NVMTL_AIR_SEM_TYPE_VECTOR && gw_type_is_f32(mod, varying->elem_type) &&
           (varying->elem_count == 2u || varying->elem_count == 3u) ? (int)varying->elem_count : -1;
}

static int gw_guard_vertex_buffer(gw_guard_t *g, int32_t id, uint32_t slot,
                                  uint32_t binding, uint32_t address_space)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    const int matrix = slot == 2u;
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE ||
        m->operand_count != (matrix ? 18u : 16u)) return 0;
    uint32_t i = 0u;
    int32_t v;
#define GW_DIRECT_MD_INT(want) (gw_md_i32_value(g, gw_md_op(g->mod, m, i++), &v) && v == (int32_t)(want))
#define GW_DIRECT_MD_STR(want) gw_md_expect_string(g, gw_md_op(g->mod, m, i++), (want))
    const int ok = GW_DIRECT_MD_INT(slot) && GW_DIRECT_MD_STR("air.buffer") &&
        (!matrix || (GW_DIRECT_MD_STR("air.buffer_size") && GW_DIRECT_MD_INT(64))) &&
        GW_DIRECT_MD_STR("air.location_index") && GW_DIRECT_MD_INT(binding) && GW_DIRECT_MD_INT(1) &&
        GW_DIRECT_MD_STR("air.read") && GW_DIRECT_MD_STR("air.address_space") && GW_DIRECT_MD_INT(address_space) &&
        GW_DIRECT_MD_STR("air.arg_type_size") && GW_DIRECT_MD_INT(matrix ? 64 : 8) &&
        GW_DIRECT_MD_STR("air.arg_type_align_size") && GW_DIRECT_MD_INT(matrix ? 16 : 4) &&
        GW_DIRECT_MD_STR("air.arg_type_name") && GW_DIRECT_MD_STR(matrix ? "float4x4" : "packed_float2") &&
        GW_DIRECT_MD_STR("air.arg_name");
#undef GW_DIRECT_MD_STR
#undef GW_DIRECT_MD_INT
    return ok && gw_md_arg_name(g, gw_md_op(g->mod, m, i));
}

static int gw_guard_direct_vertex_position(gw_guard_t *g, int32_t id)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    return m && m->kind == NVMTL_AIR_SEM_MD_NODE && m->operand_count == 5u &&
           gw_md_expect_string(g, m->operands[0], "air.position") &&
           gw_md_expect_string(g, m->operands[1], "air.arg_type_name") &&
           gw_md_expect_string(g, m->operands[2], "float4") &&
           gw_md_expect_string(g, m->operands[3], "air.arg_name") &&
           gw_md_arg_name(g, m->operands[4]);
}

static int gw_format_fragment_input_key(char key[96], const char *name);

static int gw_guard_vertex_varying(gw_guard_t *g, int32_t id, uint32_t generated_lanes)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 6u) return 0;
    const nvmtl_air_sem_md_t *key = gw_md_at(g, m->operands[1]);
    if (!key || key->kind != NVMTL_AIR_SEM_MD_STRING ||
        !gw_md_expect_string(g, m->operands[0], "air.vertex_output") ||
        !gw_md_expect_string(g, m->operands[2], "air.arg_type_name") ||
        !gw_md_expect_string(g, m->operands[3], generated_lanes == 4u ? "float4" :
                             generated_lanes == 3u ? "float3" : "float2") ||
        !gw_md_expect_string(g, m->operands[4], "air.arg_name") ||
        !gw_md_arg_name(g, m->operands[5])) return 0;
    if (generated_lanes == 0u) return strncmp(key->string, "user(", 5u) == 0;
    char expected[96];
    const char *name = gw_md_at(g, m->operands[5])->string;
    const int n = snprintf(expected, sizeof expected, "generated(%zu%sDv%u_f)",
                           strlen(name), name, generated_lanes);
    return n > 0 && (size_t)n < sizeof expected && strcmp(key->string, expected) == 0;
}

static int gw_guard_vertex_attribute(gw_guard_t *g, int32_t id, uint32_t slot,
                                     const char *type)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    int32_t param, location, count;
    return m && m->kind == NVMTL_AIR_SEM_MD_NODE && m->operand_count == 9u &&
           gw_md_i32_value(g, m->operands[0], &param) && param == (int32_t)slot &&
           gw_md_expect_string(g, m->operands[1], "air.vertex_input") &&
           gw_md_expect_string(g, m->operands[2], "air.location_index") &&
           gw_md_i32_value(g, m->operands[3], &location) && location == (int32_t)slot &&
           gw_md_i32_value(g, m->operands[4], &count) && count == 1 &&
           gw_md_expect_string(g, m->operands[5], "air.arg_type_name") &&
           gw_md_expect_string(g, m->operands[6], type) &&
           gw_md_expect_string(g, m->operands[7], "air.arg_name") &&
           gw_md_arg_name(g, m->operands[8]);
}

static int gw_value_is_i32_const(const nvmtl_air_sem_module_t *mod,
                                 const nvmtl_air_sem_value_t *v, int32_t want)
{
    if (!mod || !v || v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, v->index);
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bit_width != 32u ||
        c->signed_value != (int64_t)want)
        return 0;
    return gw_type_is_int_bits(mod, c->type_id, 32u) &&
           gw_type_is_int_bits(mod, v->type_id, 32u);
}

/* Interleaved vertex buffer descriptor (16 operands): air.read, address_space
 * 1, 32-byte float4x2 stride, align 16, Metal binding 0..30. */
static int gw_guard_vertex_interp_buffer_desc(gw_guard_t *g, int32_t idx,
                                              uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 16u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.buffer")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.location_index")) return 0;
    int32_t loc = 0, count = 0;
    if (!gw_md_i32_value(g, m->operands[3], &loc) || loc < 0 || loc > 30) return 0;
    if (!gw_md_i32_value(g, m->operands[4], &count) || count != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[5], "air.read")) return 0;
    if (!gw_md_expect_string(g, m->operands[6], "air.address_space")) return 0;
    int32_t as = 0;
    if (!gw_md_i32_value(g, m->operands[7], &as) || as != 1) return 0;
    if (!gw_md_expect_string(g, m->operands[8], "air.arg_type_size")) return 0;
    int32_t size = 0;
    if (!gw_md_i32_value(g, m->operands[9], &size) || size != 32) return 0;
    if (!gw_md_expect_string(g, m->operands[10], "air.arg_type_align_size")) return 0;
    int32_t align = 0;
    if (!gw_md_i32_value(g, m->operands[11], &align) || align != 16) return 0;
    if (!gw_md_expect_string(g, m->operands[12], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[13], "float4x2")) return 0;
    if (!gw_md_expect_string(g, m->operands[14], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[15])) return 0;
    return 1;
}

/* Vertex user varying output descriptor: air.vertex_output, arg_type_name
 * "float4", bare arg_name. */
static int gw_guard_vertex_output_color(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 5u) return 0;
    if (!gw_md_expect_string(g, m->operands[0], "air.vertex_output")) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "float4")) return 0;
    if (!gw_md_expect_string(g, m->operands[3], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[4])) return 0;
    return 1;
}

/* Fragment interpolated input descriptor (8 operands): only the perspective-
 * center float4 shape is proven; flat/linear/centroid/sample and every other
 * spelling or type fail closed. */
static int gw_format_fragment_input_key(char key[96], const char *name)
{
    const int n = snprintf(key, 96u, "generated(%zu%sDv4_f)", strlen(name), name);
    return n > 0 && n < 96;
}

static int gw_guard_fragment_input_desc(gw_guard_t *g, int32_t idx,
                                        uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE) return 0;
    const int generated = param_index == 1u;
    if (m->operand_count != (generated ? 9u : 8u)) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.fragment_input")) return 0;
    const uint32_t off = generated ? 3u : 2u;
    if (!gw_md_expect_string(g, m->operands[off], "air.center") ||
        !gw_md_expect_string(g, m->operands[off + 1u], "air.perspective") ||
        !gw_md_expect_string(g, m->operands[off + 2u], "air.arg_type_name") ||
        !gw_md_expect_string(g, m->operands[off + 3u], "float4") ||
        !gw_md_expect_string(g, m->operands[off + 4u], "air.arg_name") ||
        !gw_md_arg_name(g, m->operands[off + 5u]))
        return 0;
    if (generated) {
        const char *name = gw_md_at(g, m->operands[off + 5u])->string;
        char key[96];
        if (!gw_format_fragment_input_key(key, name) ||
            !gw_md_expect_string(g, m->operands[2], key)) return 0;
    }
    return 1;
}

static int gw_guard_fragment_unused_position(gw_guard_t *g, int32_t idx)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 9u) return 0;
    int32_t param;
    if (!gw_md_i32_value(g, m->operands[0], &param) || param != 0) return 0;
    return gw_md_expect_string(g, m->operands[1], "air.position") &&
           gw_md_expect_string(g, m->operands[2], "air.center") &&
           gw_md_expect_string(g, m->operands[3], "air.no_perspective") &&
           gw_md_expect_string(g, m->operands[4], "air.arg_type_name") &&
           gw_md_expect_string(g, m->operands[5], "float4") &&
           gw_md_expect_string(g, m->operands[6], "air.arg_name") &&
           gw_md_arg_name(g, m->operands[7]) &&
           gw_md_expect_string(g, m->operands[8], "air.arg_unused");
}

static int gw_sample_resource(gw_guard_t *g, int32_t id, int sampler)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    int32_t parameter, binding, count;
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != (sampler ? 9u : 10u) ||
        !gw_md_i32_value(g, m->operands[0], &parameter) || parameter != (sampler ? 3 : 2) ||
        !gw_md_expect_string(g, m->operands[1], sampler ? "air.sampler" : "air.texture") ||
        !gw_md_expect_string(g, m->operands[2], "air.location_index") ||
        !gw_md_i32_value(g, m->operands[3], &binding) || binding != 0 ||
        !gw_md_i32_value(g, m->operands[4], &count) || count != 1) return 0;
    const uint32_t i = sampler ? 5u : 6u;
    return (sampler || gw_md_expect_string(g, m->operands[5], "air.sample")) &&
           gw_md_expect_string(g, m->operands[i], "air.arg_type_name") &&
           (sampler ? gw_md_expect_string(g, m->operands[i + 1u], "sampler") :
             (gw_md_expect_string(g, m->operands[i + 1u], "texture2d<float, sample>") ||
              gw_md_expect_string(g, m->operands[i + 1u], "texture2d<float, access::sample>"))) &&
           gw_md_expect_string(g, m->operands[i + 2u], "air.arg_name") &&
           gw_md_arg_name(g, m->operands[i + 3u]);
}

static int gw_sample_io_guard(const nvmtl_air_sem_module_t *mod,
                              const nvmtl_air_sem_function_t *fn, char varying[64])
{
    gw_guard_t g = {.mod = mod};
    const nvmtl_air_sem_md_t *in = gw_md_at(&g, (int32_t)mod->air_inputs_node);
    const nvmtl_air_sem_md_t *out = gw_md_at(&g, (int32_t)mod->air_outputs_node);
    if (!in || !out || in->kind != NVMTL_AIR_SEM_MD_NODE || out->kind != NVMTL_AIR_SEM_MD_NODE ||
        in->operand_count != fn->param_count || in->operand_count < 2u || out->operand_count != 1u ||
        !gw_guard_fragment_output(&g, out->operands[0]) ||
        !gw_guard_fragment_unused_position(&g, in->operands[0])) return 0;
    const nvmtl_air_sem_md_t *m = gw_md_at(&g, in->operands[1]);
    int32_t param;
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 9u ||
        !gw_md_i32_value(&g, m->operands[0], &param) || param != 1 ||
        !gw_md_expect_string(&g, m->operands[1], "air.fragment_input") ||
        !gw_md_expect_string(&g, m->operands[3], "air.center") ||
        !gw_md_expect_string(&g, m->operands[4], "air.perspective") ||
        !gw_md_expect_string(&g, m->operands[5], "air.arg_type_name") ||
        !gw_md_expect_string(&g, m->operands[6], "float2") ||
        !gw_md_expect_string(&g, m->operands[7], "air.arg_name") ||
        !gw_md_arg_name(&g, m->operands[8])) return 0;
    const nvmtl_air_sem_md_t *key = gw_md_at(&g, m->operands[2]);
    if (!key || key->kind != NVMTL_AIR_SEM_MD_STRING || strncmp(key->string, "user(", 5u) != 0) return 0;
    const size_t len = strlen(key->string + 5u);
    if (len < 2u || len > 64u || key->string[4u + len] != ')') return 0;
    memcpy(varying, key->string + 5u, len - 1u);
    varying[len - 1u] = 0;
    return gw_is_bare_name(varying, 63u);
}

static uint32_t gw_sample_guard(const nvmtl_air_sem_module_t *mod, char varying[64])
{
    const int dynamic = mod->fragment_sample_mode == NVMTL_AIR_FRAGMENT_SAMPLE_BOUND;
    if (!mod->fragment_sample_mode || !gw_sample_io_guard(mod, &mod->functions[0], varying)) return 0;
    gw_guard_t g = {.mod = mod};
    const nvmtl_air_sem_md_t *in = gw_md_at(&g, (int32_t)mod->air_inputs_node);
    if (in->operand_count != (dynamic ? 4u : 3u) ||
        !gw_sample_resource(&g, in->operands[2], 0) ||
        (dynamic && !gw_sample_resource(&g, in->operands[3], 1))) return 0;
    return dynamic ? NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE : NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE;
}

/* Both modes use S0. Capture supplies the guarded static sampler when needed. */
static size_t gw_sample_text(const nvmtl_air_sem_module_t *mod, const char *entry,
                             char *text, size_t cap)
{
    char varying[64];
    const uint32_t mode = gw_sample_guard(mod, varying);
    if (!mode) return 0u;
    const int n = snprintf(text, cap,
        "%s\n"
        "define <4 x float> @%s(<4 x float> %%pos, <2 x float> %%uv, ptr addrspace(1) %%tex, ptr addrspace(2) %%samp) {\n"
        "  %%sample = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %%tex, ptr addrspace(2) %%samp, <2 x float> %%uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)\n"
        "  ret <4 x float> %%sample\n"
        "}\n"
        "declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @%s, !1, !3}\n"
        "!1 = !{!2}\n"
        "!2 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!3 = !{!4, !5, !6, !7}\n"
        "!4 = !{i32 0, !\"air.position\", !\"air.center\", !\"air.no_perspective\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\", !\"air.arg_unused\"}\n"
        "!5 = !{i32 1, !\"air.fragment_input\", !\"user(%s)\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n"
        "!6 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d<float, sample>\", !\"air.arg_name\", !\"tex\"}\n"
        "!7 = !{i32 3, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"samp\"}\n",
        mode == NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE ? NVMTL_AIR_NVSC_SAMPLE_PIXEL :
                                                       NVMTL_AIR_NVSC_SAMPLE_BOUND,
        entry, entry, varying);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0u;
}

/* Item 327 vertex-color VS chain: CAST zext vertex_id, two struct-field GEPs
 * (field 0 position, field 1 color) + two float4 LOADs, two INSERTVALUEs into
 * the two-field struct (0 then 1) and RET of the final aggregate. */
static int gw_guard_vertex_interp_ops(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_function_t *fn,
                                      uint32_t vid_param, uint32_t buf_param,
                                      uint32_t struct_type)
{
    if (!mod || !fn || fn->inst_count != 7u) return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST ||
        cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT || cast->operand_count != 1u ||
        cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != vid_param ||
        !gw_type_is_int_bits(mod, cast->type_id, 64u) ||
        !gw_type_is_int_bits(mod, fn->param_types[vid_param], 32u))
        return 0;
    for (uint32_t f = 0; f < 2u; f++) {
        const nvmtl_air_sem_inst_t *gep = &fn->insts[1u + f * 2u];
        const nvmtl_air_sem_inst_t *load = &fn->insts[2u + f * 2u];
        if (gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count != 3u ||
            gep->flags != NVMTL_AIR_SEM_INST_FLAG_INBOUNDS ||
            gep->elem_type_id != struct_type || gep->addrspace != 1u ||
            gep->opcode != f ||
            gep->type_id >= mod->type_count ||
            mod->types[gep->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            mod->types[gep->type_id].addrspace != 1u ||
            gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
            gep->operands[0].index != buf_param ||
            gep->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            gep->operands[1].index != 0u ||
            !gw_value_is_i32_const(mod, &gep->operands[2], (int32_t)f))
            return 0;
        if (load->kind != NVMTL_AIR_SEM_INST_LOAD || load->operand_count != 1u ||
            load->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            load->operands[0].index != 1u + f * 2u ||
            !gw_type_is_vec4f32(mod, load->type_id) || load->addrspace != 1u ||
            load->flags != 0u || load->align != 16u)
            return 0;
    }
    for (uint32_t f = 0; f < 2u; f++) {
        const nvmtl_air_sem_inst_t *ins = &fn->insts[5u + f];
        if (ins->kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
            ins->operand_count != 2u || ins->type_id != struct_type ||
            ins->opcode != f ||
            ins->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            ins->operands[1].index != 2u + f * 2u)
            return 0;
        if (f == 0u) {
            if (ins->operands[0].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                ins->operands[0].index >= mod->const_count ||
                (*nullarc_sem_module_const(mod, ins->operands[0].index)).kind !=
                    NVMTL_AIR_SEM_CONST_UNDEF ||
                (*nullarc_sem_module_const(mod, ins->operands[0].index)).type_id != struct_type)
                return 0;
        } else {
            if (ins->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
                ins->operands[0].index != 5u)
                return 0;
        }
    }
    if (fn->return_void || fn->return_type_id != struct_type ||
        fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != fn->insts[6].value_id)
        return 0;
    return 1;
}

/* ---- Item 326 vertex-buffer graphics subset ---- */

/* Vertex_id argument descriptor (six operands, canonical AIR shape):
 * index, air.vertex_id, air.arg_type_name/"uint", air.arg_name/<bare>. */
static int gw_guard_vertex_id_desc(gw_guard_t *g, int32_t idx, uint32_t param_index)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, idx);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 6u) return 0;
    int32_t v = 0;
    if (!gw_md_i32_value(g, m->operands[0], &v) || v != (int32_t)param_index) return 0;
    if (!gw_md_expect_string(g, m->operands[1], "air.vertex_id")) return 0;
    if (!gw_md_expect_string(g, m->operands[2], "air.arg_type_name")) return 0;
    if (!gw_md_expect_string(g, m->operands[3], "uint")) return 0;
    if (!gw_md_expect_string(g, m->operands[4], "air.arg_name")) return 0;
    if (!gw_md_arg_name(g, m->operands[5])) return 0;
    return 1;
}

/* Item 326 vertex-buffer VS chain: exactly CAST(zext i32->i64 vertex_id),
 * GEP(float4 element stride, buffer base, cast index) and LOAD(float4,
 * non-volatile, align 16) returning the loaded vector. Any other operand,
 * type, flag, alignment or extra instruction fails closed. */
static int gw_guard_vertex_vbo_ops(const nvmtl_air_sem_module_t *mod,
                                   const nvmtl_air_sem_function_t *fn,
                                   uint32_t vid_param, uint32_t buf_param,
                                   uint32_t ret_type)
{
    if (!mod || !fn || fn->inst_count != 3u) return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    const nvmtl_air_sem_inst_t *gep = &fn->insts[1];
    const nvmtl_air_sem_inst_t *load = &fn->insts[2];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST ||
        cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT ||
        cast->operand_count != 1u ||
        cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != vid_param ||
        !gw_type_is_int_bits(mod, cast->type_id, 64u))
        return 0;
    if (!gw_type_is_int_bits(mod, fn->param_types[vid_param], 32u)) return 0;
    if (gep->kind != NVMTL_AIR_SEM_INST_GEP ||
        gep->operand_count != 2u ||
        gep->flags != NVMTL_AIR_SEM_INST_FLAG_INBOUNDS ||
        gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        gep->operands[0].index != buf_param ||
        gep->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        gep->operands[1].index != 0u ||
        gep->elem_type_id != ret_type ||
        gep->addrspace != 1u)
        return 0;
    if (gep->type_id >= mod->type_count ||
        mod->types[gep->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        mod->types[gep->type_id].addrspace != 1u)
        return 0;
    if (load->kind != NVMTL_AIR_SEM_INST_LOAD ||
        load->operand_count != 1u ||
        load->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        load->operands[0].index != 1u ||
        load->type_id != ret_type ||
        load->addrspace != 1u ||
        load->flags != 0u ||
        load->align != 16u)
        return 0;
    if (fn->return_void || fn->return_type_id != ret_type ||
        fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != load->value_id)
        return 0;
    return 1;
}

static int gw_readonly_buffer_desc(gw_guard_t *g, int32_t id, uint32_t slot,
                                   uint32_t lanes, int32_t *binding)
{
    const nvmtl_air_sem_md_t *m = gw_md_at(g, id);
    if (!m || m->kind != NVMTL_AIR_SEM_MD_NODE || m->operand_count != 16u) return 0;
    int32_t v;
    const char *type = lanes == 4u ? "float4" : lanes == 3u ? "packed_float3" : "float2";
    return gw_md_i32_value(g, m->operands[0], &v) && v == (int32_t)slot &&
           gw_md_expect_string(g, m->operands[1], "air.buffer") &&
           gw_md_expect_string(g, m->operands[2], "air.location_index") &&
           gw_md_i32_value(g, m->operands[3], binding) && *binding >= 0 &&
           (uint32_t)*binding <= GW_MAX_GRAPHICS_BUFFER_BINDING &&
           gw_md_i32_value(g, m->operands[4], &v) && v == 1 &&
           gw_md_expect_string(g, m->operands[5], "air.read") &&
           gw_md_expect_string(g, m->operands[6], "air.address_space") &&
           gw_md_i32_value(g, m->operands[7], &v) && v == 2 &&
           gw_md_expect_string(g, m->operands[8], "air.arg_type_size") &&
           gw_md_i32_value(g, m->operands[9], &v) && v == (int32_t)(4u * lanes) &&
           gw_md_expect_string(g, m->operands[10], "air.arg_type_align_size") &&
           gw_md_i32_value(g, m->operands[11], &v) && v == (lanes == 3u ? 4 : (int32_t)(4u * lanes)) &&
           gw_md_expect_string(g, m->operands[12], "air.arg_type_name") &&
           gw_md_expect_string(g, m->operands[13], type) &&
           gw_md_expect_string(g, m->operands[14], "air.arg_name") &&
           gw_md_arg_name(g, m->operands[15]);
}

static int gw_readonly_vertex_metadata(gw_guard_t *g, const nvmtl_air_sem_md_t *inputs,
                                       const nvmtl_air_sem_md_t *outputs, int lanes)
{
    const uint32_t buffers = lanes ? 2u : 1u;
    int32_t position_binding, varying_binding;
    if (inputs->operand_count != buffers + 1u || outputs->operand_count != buffers ||
        !gw_guard_vertex_id_desc(g, inputs->operands[buffers], buffers) ||
        !gw_readonly_buffer_desc(g, inputs->operands[0], 0u, 4u, &position_binding)) return 0;
    if (!lanes) return gw_guard_vertex_output(g, outputs->operands[0]);
    return gw_guard_direct_vertex_position(g, outputs->operands[0]) &&
           gw_guard_vertex_varying(g, outputs->operands[1], (uint32_t)lanes) &&
           gw_readonly_buffer_desc(g, inputs->operands[1], 1u, (uint32_t)lanes, &varying_binding) &&
           position_binding != varying_binding;
}

static int gw_value_is_inst(const nvmtl_air_sem_value_t *v, uint32_t index)
{
    return v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION && v->index == index;
}

static int gw_value_is_i64_const(const nvmtl_air_sem_module_t *mod,
                                 const nvmtl_air_sem_value_t *v, uint32_t want)
{
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count) return 0;
    const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, v->index);
    return (c->kind == NVMTL_AIR_SEM_CONST_INTEGER || c->kind == NVMTL_AIR_SEM_CONST_NULL) &&
           c->type_id == v->type_id && gw_type_is_int_bits(mod, v->type_id, 64u) && c->bits == want;
}

static int gw_value_is_undef(const nvmtl_air_sem_module_t *mod,
                             const nvmtl_air_sem_value_t *v, uint32_t type)
{
    return v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v->type_id == type &&
           v->index < mod->const_count && (*nullarc_sem_module_const(mod, v->index)).type_id == type &&
           (*nullarc_sem_module_const(mod, v->index)).kind == NVMTL_AIR_SEM_CONST_UNDEF;
}

/* GEP and nonvolatile load from the given buffer at the zero-extended vertex
 * ID. Packed float3 is loaded one scalar at a time with a [3 x float] stride. */
static int gw_readonly_vertex_load(const nvmtl_air_sem_module_t *mod,
                                   const nvmtl_air_sem_function_t *fn, uint32_t index,
                                   uint32_t buffer, uint32_t type, uint32_t align, int lane)
{
    const nvmtl_air_sem_inst_t *gep = &fn->insts[index];
    const nvmtl_air_sem_inst_t *load = &fn->insts[index + 1u];
    if (gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count != (lane < 0 ? 2u : 3u) ||
        gep->flags != NVMTL_AIR_SEM_INST_FLAG_INBOUNDS || gep->addrspace != 2u ||
        gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT || gep->operands[0].index != buffer ||
        !gw_value_is_inst(&gep->operands[1], 0u) || gep->elem_type_id >= mod->type_count) return 0;
    if (lane < 0) {
        if (gep->elem_type_id != type) return 0;
    } else {
        const nvmtl_air_sem_type_t *src = &mod->types[gep->elem_type_id];
        if (src->kind != NVMTL_AIR_SEM_TYPE_ARRAY || src->array_len != 3u || src->elem_type != type ||
            !gw_value_is_i64_const(mod, &gep->operands[2], (uint32_t)lane)) return 0;
    }
    return load->kind == NVMTL_AIR_SEM_INST_LOAD && load->operand_count == 1u &&
           load->type_id == type && load->align == align && load->addrspace == 2u &&
           load->flags == 0u && gw_value_is_inst(&load->operands[0], index);
}

static int gw_guard_readonly_vertex_ops(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_function_t *fn, int lanes)
{
    const uint32_t count = lanes == 3 ? 14u : lanes == 2 ? 7u : 3u;
    _Static_assert(NVMTL_AIR_SEM_MAX_INSTRS >= 14u, "read-only vertex instructions must be inline");
    if (mod->declaration_count != 0u || fn->calling_conv != 0u || fn->inst_count != count ||
        fn->return_void || fn->return_type_id != fn->ret_type ||
        fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != fn->insts[count - 1u].value_id) return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST || cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT ||
        cast->operand_count != 1u || cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != fn->param_count - 1u ||
        !gw_type_is_int_bits(mod, cast->type_id, 64u)) return 0;
    const uint32_t position = lanes ? mod->types[fn->ret_type].field_types[0] : fn->ret_type;
    if (!gw_readonly_vertex_load(mod, fn, 1u, 0u, position, 16u, -1)) return 0;
    if (!lanes) return 1;

    const uint32_t varying = mod->types[fn->ret_type].field_types[1];
    if (lanes == 2) {
        if (!gw_readonly_vertex_load(mod, fn, 3u, 1u, varying, 8u, -1)) return 0;
    } else {
        for (uint32_t lane = 0; lane < 3u; lane++) {
            const uint32_t index = 3u + 3u * lane;
            const nvmtl_air_sem_inst_t *insert = &fn->insts[index + 2u];
            if (!gw_readonly_vertex_load(mod, fn, index, 1u, mod->types[varying].elem_type, 4u, (int)lane) ||
                insert->kind != NVMTL_AIR_SEM_INST_INSERTELT || insert->operand_count != 3u ||
                insert->type_id != varying || !gw_value_is_inst(&insert->operands[1], index + 1u) ||
                !gw_value_is_i64_const(mod, &insert->operands[2], lane) ||
                !(lane == 0u ? gw_value_is_undef(mod, &insert->operands[0], varying) :
                               gw_value_is_inst(&insert->operands[0], index - 1u))) return 0;
        }
    }
    const nvmtl_air_sem_inst_t *first = &fn->insts[count - 2u];
    const nvmtl_air_sem_inst_t *last = &fn->insts[count - 1u];
    return first->kind == NVMTL_AIR_SEM_INST_INSERTVALUE && first->operand_count == 2u &&
           first->type_id == fn->ret_type && first->opcode == 0u &&
           gw_value_is_undef(mod, &first->operands[0], fn->ret_type) &&
           gw_value_is_inst(&first->operands[1], 2u) &&
           last->kind == NVMTL_AIR_SEM_INST_INSERTVALUE && last->operand_count == 2u &&
           last->type_id == fn->ret_type && last->opcode == 1u &&
           gw_value_is_inst(&last->operands[0], count - 2u) &&
           gw_value_is_inst(&last->operands[1], count - 3u);
}

/* ---- Item 323 BUFFER_OPS instruction-shape checks ---- */

static int gw_ptr_root_arg(const nvmtl_air_sem_function_t *fn,
                           const nvmtl_air_sem_value_t *v, uint32_t depth,
                           uint32_t *root, int *via_gep)
{
    if (!fn || !v || depth > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
        if (v->index >= fn->param_count) return 0;
        if (root) *root = v->index;
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (v->index >= fn->inst_count) return 0;
        const nvmtl_air_sem_inst_t *in = &fn->insts[v->index];
        if (in->kind != NVMTL_AIR_SEM_INST_GEP || in->operand_count != 2u) return 0;
        if (via_gep) *via_gep = 1;
        return gw_ptr_root_arg(fn, &in->operands[0], depth + 1u, root, via_gep);
    }
    return 0;
}

static int gw_gep_index_is_threadpos(const nvmtl_air_sem_function_t *fn,
                                     const nvmtl_air_sem_value_t *idx,
                                     uint32_t tp_param)
{
    if (!fn || !idx || idx->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        idx->index >= fn->inst_count)
        return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[idx->index];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST || cast->operand_count != 1u)
        return 0;
    if (cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT &&
        cast->opcode != NVMTL_AIR_SEM_CAST_SEXT)
        return 0;
    return cast->operands[0].kind == NVMTL_AIR_SEM_VALUE_ARGUMENT &&
           cast->operands[0].index == tp_param;
}

static uint32_t gw_guard_buffer_ops_summary(gw_guard_t *g, uint32_t param_count,
                                            uint32_t n_buffers,
                                            const int32_t param_to_buf[NVMTL_AIR_SEM_MAX_PARAMS],
                                            uint32_t has_tp, uint32_t tp_param,
                                            nvmtl_air_gateway_compute_t *sum)
{
    const nvmtl_air_sem_module_t *mod = g->mod;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (!sum) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    uint32_t load_count = 0u, store_count = 0u;
    uint32_t accessed = 0u, extent = 0u;
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = &fn->insts[i];
        switch (in->kind) {
        case NVMTL_AIR_SEM_INST_GEP:
        case NVMTL_AIR_SEM_INST_CAST:
        case NVMTL_AIR_SEM_INST_ADD:
        case NVMTL_AIR_SEM_INST_MUL:
            break;
        case NVMTL_AIR_SEM_INST_LOAD:
        case NVMTL_AIR_SEM_INST_STORE: {
            const nvmtl_air_sem_value_t *ptr =
                in->kind == NVMTL_AIR_SEM_INST_LOAD ? &in->operands[0]
                                                    : &in->operands[1];
            uint32_t root = 0u;
            int via_gep = 0;
            if (!gw_ptr_root_arg(fn, ptr, 0u, &root, &via_gep) ||
                root >= param_count || param_to_buf[root] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            const uint32_t ordinal = (uint32_t)param_to_buf[root];
            if (ordinal >= n_buffers) return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            if (via_gep) {
                /* A GEP access is only bounded when its single index is the
                 * proved 32->64 cast of thread_position_in_grid and the
                 * dispatch is restricted to a 1-D grid at capture time. */
                if (!has_tp) return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                const nvmtl_air_sem_value_t *idx = NULL;
                const nvmtl_air_sem_value_t *cur = ptr;
                for (uint32_t d = 0; d <= NVMTL_AIR_SEM_MAX_INSTRS; d++) {
                    if (cur->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
                        cur->index >= fn->inst_count)
                        return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                    const nvmtl_air_sem_inst_t *gi = &fn->insts[cur->index];
                    if (gi->kind != NVMTL_AIR_SEM_INST_GEP ||
                        gi->operand_count != 2u)
                        return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                    if (gi->operands[0].kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
                        idx = &gi->operands[1];
                        break;
                    }
                    if (gi->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION)
                        return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                    /* only one GEP level is proved in the fixture subset */
                    return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                }
                if (!idx || !gw_gep_index_is_threadpos(fn, idx, tp_param))
                    return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                extent |= 1u << ordinal;
            }
            accessed |= 1u << ordinal;
            if (in->kind == NVMTL_AIR_SEM_INST_LOAD) load_count++;
            else store_count++;
            break;
        }
        default:
            return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
        }
    }
    if (load_count == 0u || store_count == 0u)
        return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
    const uint32_t all = n_buffers >= 32u ? 0xFFFFFFFFu : ((1u << n_buffers) - 1u);
    if (accessed != all) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    for (uint32_t i = 0; i < n_buffers; i++) {
        sum->buffer_flags[i] = NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED |
            ((extent & (1u << i)) ? NVMTL_AIR_GATEWAY_BUFFER_FLAG_THREAD_EXTENT : 0u);
    }
    return NVMTL_AIR_GATEWAY_GUARD_OK;
}

static int gw_compute_summary_valid(const nvmtl_air_gateway_compute_t *s, uint32_t stage)
{
    if (!s) return 0;
    if (stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
        if (s->present != 0u) return 0;
        const uint8_t *b = (const uint8_t *)s;
        for (size_t i = 0; i < sizeof *s; i++) if (b[i] != 0u) return 0;
        return 1;
    }
    if (s->present != 1u || s->reserved0 != 0u) return 0;
    if (s->mode != NVMTL_AIR_GATEWAY_COMPUTE_MODE_CLASSIC &&
        s->mode != NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS)
        return 0;
    if (s->param_count > NVMTL_AIR_SEM_MAX_PARAMS) return 0;
    if (s->n_buffers > NVMTL_AIR_GATEWAY_MAX_BUFFERS ||
        s->n_scalars > NVMTL_AIR_GATEWAY_MAX_SCALARS)
        return 0;
    if (s->n_buffers + s->n_scalars > s->param_count) return 0;
    uint32_t params_seen = 0u;
    for (uint32_t i = 0; i < s->n_buffers; i++) {
        if (s->buffer_param_index[i] >= s->param_count ||
            (params_seen & (1u << s->buffer_param_index[i])))
            return 0;
        params_seen |= 1u << s->buffer_param_index[i];
        if (s->buffer_binding[i] >= 32u) return 0;
        for (uint32_t j = i + 1u; j < s->n_buffers; j++)
            if (s->buffer_binding[j] == s->buffer_binding[i]) return 0;
        if (s->buffer_access[i] == NVMTL_AIR_SEM_ACCESS_NONE ||
            s->buffer_access[i] > NVMTL_AIR_SEM_ACCESS_READ_WRITE)
            return 0;
        if (s->buffer_type_size[i] != 4u || s->buffer_type_align[i] != 4u) return 0;
        if (s->buffer_flags[i] & ~(uint32_t)(NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED |
                                             NVMTL_AIR_GATEWAY_BUFFER_FLAG_THREAD_EXTENT))
            return 0;
        if ((s->buffer_flags[i] & NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED) == 0u) return 0;
    }
    for (uint32_t i = 0; i < s->n_scalars; i++) {
        if (s->scalar_param_index[i] >= s->param_count ||
            (params_seen & (1u << s->scalar_param_index[i])))
            return 0;
        params_seen |= 1u << s->scalar_param_index[i];
        if (s->scalar_binding[i] >= 32u || s->scalar_bytes[i] != 4u) return 0;
        for (uint32_t j = i + 1u; j < s->n_scalars; j++)
            if (s->scalar_binding[j] == s->scalar_binding[i]) return 0;
    }
    if (s->mode == NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS) {
        if (s->n_scalars != 0u || s->n_buffers == 0u) return 0;
        if (s->has_thread_position > 1u) return 0;
        if (s->has_thread_position) {
            if (s->thread_position_param_index >= s->param_count ||
                (params_seen & (1u << s->thread_position_param_index)))
                return 0;
            params_seen |= 1u << s->thread_position_param_index;
        } else if (s->thread_position_param_index != 0u) {
            return 0;
        }
    } else {
        if (s->has_thread_position != 0u || s->thread_position_param_index != 0u)
            return 0;
        for (uint32_t i = 0; i < s->n_buffers; i++) {
            if (s->buffer_access[i] != NVMTL_AIR_SEM_ACCESS_READ) return 0;
            if (s->buffer_flags[i] & NVMTL_AIR_GATEWAY_BUFFER_FLAG_THREAD_EXTENT) return 0;
        }
    }
    return params_seen == ((s->param_count == 32u) ? 0xFFFFFFFFu
                                                   : ((1u << s->param_count) - 1u));
}

/* Track G20-B: bounded multi-definition module helpers. The canonical AIR text
 * emitted for a multi-definition module is consumed by the Stage 3 front end,
 * which inlines pure helper definitions with its own fail-closed bounds. The
 * gateway validates the same bounds up front so malformed or cyclic helper
 * graphs fail closed with a guard reason before any text reaches the compiler.
 * Depth/call/instruction budgets mirror the front end (AIR_INLINE_MAX_DEPTH 8
 * and AIR_INLINE_MAX_CALLS 4096) with a conservative module-wide 65536
 * instruction ceiling. Scalable-CFG function bodies beyond the 16 inline
 * instruction slots live in decoder-private heap storage; the gateway scans
 * the inline slots and the Stage 3 front end enforces its own bounded helper
 * parsing/inlining over the complete emitted multi-definition text. */
#define GW_HELPER_MAX_DEPTH      8u
/* Track G20-D2: local copies of the scalable decoder bounds so the audited
 * gateway decoder-interface surface stays unchanged. */
#define GW_SCALABLE_HELPER_NAME_MAX 511u
#define GW_SCALABLE_MD_OPERANDS_MAX 255u
#define GW_SEM_VALUE_GLOBALVAR      5u
#define GW_HELPER_MAX_INSTS      65536u
#define GW_HELPER_MAX_CALLS      4096u

static const nvmtl_air_sem_inst_t *gw_fn_inst_at(const nvmtl_air_sem_module_t *mod,
                                                 uint32_t def_idx, uint32_t idx)
{
    /* Track G20-D2: resolve inline slots, the legacy inline overflow pool and
     * the SCALABLE_CFG heap overflow instruction pool through the shared
     * decoder accessor so the helper call graph is validated over the whole
     * function body, not only the first 16 inline slots. */
    return nullarc_sem_function_inst(mod, def_idx, idx);
}

static int gw_helper_name_ok(const char *name, size_t max_len)
{
    if (!name || !name[0]) return 0;
    for (size_t i = 0; i <= max_len; i++) {
        const unsigned char c = (unsigned char)name[i];
        if (c == 0u) return i > 0u;
        if (i == 0u) {
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$'))
                return 0;
        } else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$')) {
            return 0;
        }
    }
    return 0;
}

static int gw_helper_visit(const nvmtl_air_sem_module_t *mod, uint32_t def_idx,
                           uint8_t state[GW_MAX_MODULE_FUNCTIONS],
                           uint32_t depth, uint32_t *inst_budget, uint32_t *call_budget)
{
    if (!mod || def_idx >= mod->func_count) return 0;
    if (state[def_idx] == 1u) return 0; /* direct or indirect recursion */
    if (state[def_idx] == 2u) return 1;
    if (depth > GW_HELPER_MAX_DEPTH) return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[def_idx];
    if (fn->inst_count > *inst_budget) return 0;
    *inst_budget -= fn->inst_count;
    uint32_t scan = fn->inst_count;
    state[def_idx] = 1u;
    for (uint32_t i = 0; i < scan; i++) {
        const nvmtl_air_sem_inst_t *in = gw_fn_inst_at(mod, def_idx, i);
        if (!in) return 0;
        if (in->kind != NVMTL_AIR_SEM_INST_CALL) continue;
        const nvmtl_air_sem_value_t *callee_op =
            nullarc_sem_inst_operand(mod, in, 0);
        if (in->operand_count < 1u || !callee_op ||
            callee_op->kind != NVMTL_AIR_SEM_VALUE_FUNCTION)
            return 0;
        const uint32_t vid = callee_op->index;
        if (vid >= mod->value_count) return 0;
        const nvmtl_air_sem_value_t *callee = nullarc_sem_module_value(mod, vid);
        if (!callee || callee->kind != NVMTL_AIR_SEM_VALUE_FUNCTION) return 0;
        if (callee->index == NVMTL_AIR_SEM_NO_INDEX) continue; /* declaration/intrinsic */
        if (callee->index >= mod->func_count) return 0;
        if (*call_budget == 0u) return 0;
        (*call_budget)--;
        if (def_idx != mod->air_entry_function && callee->index == mod->air_entry_function)
            return 0; /* a helper may not re-enter the entry point */
        if (!gw_helper_visit(mod, callee->index, state, depth + 1u, inst_budget, call_budget))
            return 0;
    }
    state[def_idx] = 2u;
    return 1;
}

static int gw_guard_module_definitions(const nvmtl_air_sem_module_t *mod, uint32_t entry_def)
{
    if (!mod || mod->func_count == 0u ||
        mod->func_count > GW_MAX_MODULE_FUNCTIONS ||
        entry_def >= mod->func_count)
        return 0;
    const size_t name_max = mod->scalable_cfg ? GW_SCALABLE_HELPER_NAME_MAX
                                              : NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME;
    for (uint32_t fi = 0u; fi < mod->func_count; fi++) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
        const char *fname = nullarc_sem_function_name(mod, fi);
        if (!gw_helper_name_ok(fname, name_max)) return 0;
        if (fn->type_id >= mod->type_count ||
            mod->types[fn->type_id].kind != NVMTL_AIR_SEM_TYPE_FUNCTION ||
            mod->types[fn->type_id].ret_type != fn->ret_type ||
            mod->types[fn->type_id].param_count != fn->param_count ||
            fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
            return 0;
        if (fn->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL &&
            fn->linkage != NVMTL_AIR_SEM_LINK_INTERNAL)
            return 0;
        if (fn->calling_conv != 0u && fn->calling_conv != 8u) return 0;
        if (fn->inst_count > GW_HELPER_MAX_INSTS) return 0;
        for (uint32_t j = 0u; j < fn->param_count; j++) {
            if (mod->types[fn->type_id].param_types[j] != fn->param_types[j] ||
                fn->param_types[j] >= mod->type_count)
                return 0;
        }
        /* Duplicate definition names are ambiguous to the text inliner. */
        for (uint32_t fj = fi + 1u; fj < mod->func_count; fj++) {
            const char *other = nullarc_sem_function_name(mod, fj);
            if (other && fname && strcmp(fname, other) == 0) return 0;
        }
    }
    uint8_t state[GW_MAX_MODULE_FUNCTIONS];
    memset(state, 0, sizeof state);
    uint32_t inst_budget = GW_HELPER_MAX_INSTS;
    uint32_t call_budget = GW_HELPER_MAX_CALLS;
    for (uint32_t fi = 0u; fi < mod->func_count; fi++)
        if (!gw_helper_visit(mod, fi, state, 0u, &inst_budget, &call_budget))
            return 0;
    return 1;
}

static int gw_guard_entry_metadata_node(gw_guard_t *g)
{
    const nvmtl_air_sem_md_t *entry = gw_md_at(g, (int32_t)g->mod->air_entry_node);
    if (!entry || entry->kind != NVMTL_AIR_SEM_MD_NODE || entry->operand_count != 3u)
        return 0;
    if (entry->operands[0] < 0 || entry->operands[1] < 0 || entry->operands[2] < 0)
        return 0;
    if (!gw_guard_entry_value(g, entry->operands[0])) return 0;
    if ((uint32_t)entry->operands[1] != g->mod->air_outputs_node ||
        (uint32_t)entry->operands[2] != g->mod->air_inputs_node)
        return 0;
    return 1;
}

/* Track G20-D1: real QuartzCore vertex wrappers are static-initialized,
 * scalable-CFG functions returning the packed 13-field compositor vertex
 * output and taking a bounded set of vertex inputs / constant buffers /
 * vertex_id. These helpers validate that shape and its reachable metadata
 * graph; every other static-init shape stays fail-closed through the legacy
 * gw_static_vertex_signature_ok()/gw_sample_io_guard() checks below. */
#define GW_MD_STRING_CHARS_MAX 127u
#define GW_SCALABLE_BLOCKS_MAX 1024u
#define GW_SCALABLE_INSTRS_MAX 4096u

static int gw_md_string_safe_text(const char *s)
{
    if (!s || !s[0]) return 0;
    size_t n = 0u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++, n++) {
        if (n >= GW_MD_STRING_CHARS_MAX || *p < 0x20u || *p > 0x7eu ||
            *p == '"' || *p == '\\')
            return 0;
    }
    return 1;
}

static int gw_type_is_scalable_vertex_output(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (!mod || tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count == 0u || t->field_count > 16u)
        return 0;
    for (uint32_t i = 0u; i < t->field_count; i++) {
        uint32_t field = t->field_types[i];
        if (field >= mod->type_count) return 0;
        const nvmtl_air_sem_type_t *f = &mod->types[field];
        if (f->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            if (f->elem_count == 0u || f->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                f->elem_type >= mod->type_count)
                return 0;
            field = f->elem_type;
            f = &mod->types[field];
        }
        const int int_ok = f->kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                           (f->int_bits == 1u || f->int_bits == 8u ||
                            f->int_bits == 16u || f->int_bits == 32u ||
                            f->int_bits == 64u);
        if (!int_ok && !(f->kind == NVMTL_AIR_SEM_TYPE_FLOAT && f->float_bits == 32u) &&
            !(f->kind == NVMTL_AIR_SEM_TYPE_HALF && f->float_bits == 16u))
            return 0;
    }
    return 1;
}

static int gw_scalable_vertex_param_type_ok(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (!mod || tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT)
        return t->float_bits == 32u || t->float_bits == 16u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER)
        return t->int_bits == 1u || t->int_bits == 8u || t->int_bits == 16u ||
               t->int_bits == 32u || t->int_bits == 64u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
        return (e->kind == NVMTL_AIR_SEM_TYPE_FLOAT && e->float_bits == 32u) ||
               (e->kind == NVMTL_AIR_SEM_TYPE_HALF && e->float_bits == 16u) ||
               e->kind == NVMTL_AIR_SEM_TYPE_INTEGER;
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER)
        return t->addrspace == 1u || t->addrspace == 2u;
    return 0;
}

/* Validate every metadata node reachable from the entry node: bounded arity,
 * safe printable strings and in-range value references. */
static int gw_scalable_metadata_graph_ok(gw_guard_t *g)
{
    const nvmtl_air_sem_module_t *mod = g->mod;
    uint8_t seen[NVMTL_AIR_SEM_MAX_METADATA];
    uint32_t queue[NVMTL_AIR_SEM_MAX_METADATA];
    memset(seen, 0, sizeof seen);
    if (mod->air_entry_node >= mod->md_count) return 0;
    uint32_t end = 0u;
    seen[mod->air_entry_node] = 1u;
    queue[end++] = mod->air_entry_node;
    for (uint32_t n = 0u; n < end; n++) {
        const nvmtl_air_sem_md_t *m = gw_md_at(g, (int32_t)queue[n]);
        if (!m) return 0;
        if (m->kind == NVMTL_AIR_SEM_MD_STRING) {
            /* Track G20-D2: real compositor struct_type_info nodes carry one
             * empty anonymous field-name string; everything else stays
             * bounded printable text. */
            if (m->string[0] != 0 && !gw_md_string_safe_text(m->string)) return 0;
            continue;
        }
        if (m->kind == NVMTL_AIR_SEM_MD_VALUE) {
            if (m->value_id >= mod->value_count || m->value_type_id >= mod->type_count)
                return 0;
            const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, m->value_id);
            if (!v || v->kind == 0u) return 0; /* decoder VALUE_NONE sentinel */
            continue;
        }
        if (m->kind != NVMTL_AIR_SEM_MD_NODE ||
            m->operand_count > GW_SCALABLE_MD_OPERANDS_MAX)
            return 0;
        for (uint32_t j = 0u; j < m->operand_count; j++) {
            int32_t op = 0;
            if (!nullarc_sem_md_operand_at(mod, m, j, &op)) return 0;
            if (op < 0) continue;
            if ((uint32_t)op >= mod->md_count) return 0;
            if (!seen[op]) {
                if (end >= NVMTL_AIR_SEM_MAX_METADATA) return 0;
                seen[op] = 1u;
                queue[end++] = (uint32_t)op;
            }
        }
    }
    return 1;
}

static int gw_guard_scalable_static_vertex(const nvmtl_air_sem_module_t *mod,
                                           const nvmtl_air_sem_function_t *fn)
{
    if (!mod || !fn || !mod->scalable_cfg || !mod->has_static_init ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX || mod->fragment_sample_mode != 0u)
        return 0;
    if (!fn->has_return || !gw_type_is_scalable_vertex_output(mod, fn->ret_type))
        return 0;
    if (fn->block_count == 0u || fn->block_count > GW_SCALABLE_BLOCKS_MAX ||
        fn->inst_count == 0u || fn->inst_count > GW_SCALABLE_INSTRS_MAX ||
        fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
        return 0;
    for (uint32_t i = 0u; i < fn->param_count; i++) {
        if (!gw_scalable_vertex_param_type_ok(mod, fn->param_types[i])) return 0;
    }
    gw_guard_t g;
    memset(&g, 0, sizeof g);
    g.mod = mod;
    const nvmtl_air_sem_md_t *out = gw_md_at(&g, (int32_t)mod->air_outputs_node);
    const nvmtl_air_sem_md_t *in = gw_md_at(&g, (int32_t)mod->air_inputs_node);
    if (!out || out->kind != NVMTL_AIR_SEM_MD_NODE ||
        !in || in->kind != NVMTL_AIR_SEM_MD_NODE)
        return 0;
    const uint32_t nout = mod->types[fn->ret_type].field_count;
    if (out->operand_count != nout || nout == 0u || nout > 16u) return 0;
    if (in->operand_count != fn->param_count) return 0;
    uint32_t positions = 0u;
    for (uint32_t i = 0u; i < out->operand_count; i++) {
        const nvmtl_air_sem_md_t *d = gw_md_at(&g, out->operands[i]);
        if (!d || d->kind != NVMTL_AIR_SEM_MD_NODE ||
            d->operand_count < 5u || d->operand_count > 16u)
            return 0;
        uint32_t has_pos = 0u, has_point = 0u, has_vout = 0u;
        for (uint32_t j = 0u; j < d->operand_count; j++) {
            int32_t op = 0;
            if (!nullarc_sem_md_operand_at(mod, d, j, &op) || op < 0) return 0;
            const nvmtl_air_sem_md_t *m = gw_md_at(&g, op);
            if (!m) return 0;
            if (m->kind == NVMTL_AIR_SEM_MD_STRING) {
                if (!gw_md_string_safe_text(m->string)) return 0;
                if (strcmp(m->string, "air.position") == 0) has_pos++;
                else if (strcmp(m->string, "air.point_size") == 0) has_point++;
                else if (strcmp(m->string, "air.vertex_output") == 0) has_vout++;
            } else if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
                if (m->operand_count == 0u || m->operand_count > 8u) return 0;
            }
        }
        if (has_pos > 1u || has_point > 1u || has_vout > 1u ||
            has_pos + has_point + has_vout != 1u)
            return 0;
        if (has_pos) {
            if (i != 0u) return 0;
            positions++;
        }
    }
    if (positions != 1u) return 0;
    for (uint32_t i = 0u; i < in->operand_count; i++) {
        const nvmtl_air_sem_md_t *d = gw_md_at(&g, in->operands[i]);
        if (!d || d->kind != NVMTL_AIR_SEM_MD_NODE ||
            d->operand_count < 2u || d->operand_count > 32u)
            return 0;
        int32_t param = -1;
        if (!gw_md_i32_value(&g, d->operands[0], &param) || param != (int32_t)i) return 0;
        uint32_t kinds = 0u;
        for (uint32_t j = 1u; j < d->operand_count; j++) {
            int32_t op = 0;
            if (!nullarc_sem_md_operand_at(mod, d, j, &op) || op < 0) return 0;
            const nvmtl_air_sem_md_t *m = gw_md_at(&g, op);
            if (!m) return 0;
            if (m->kind == NVMTL_AIR_SEM_MD_STRING) {
                if (!gw_md_string_safe_text(m->string)) return 0;
                if (strcmp(m->string, "air.buffer") == 0 ||
                    strcmp(m->string, "air.vertex_input") == 0 ||
                    strcmp(m->string, "air.vertex_id") == 0)
                    kinds++;
                if (strcmp(m->string, "air.texture") == 0 ||
                    strcmp(m->string, "air.sampler") == 0 ||
                    strcmp(m->string, "air.imageblock") == 0 ||
                    strcmp(m->string, "air.indirect_buffer") == 0 ||
                    strcmp(m->string, "air.indirect_constant") == 0 ||
                    strcmp(m->string, "air.threadgroup_position_in_grid") == 0 ||
                    strcmp(m->string, "air.thread_position_in_grid") == 0)
                    return 0;
            } else if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
                /* function-constant predicate or nested struct_type_info node */
                if (m->operand_count == 0u || m->operand_count > 32u) return 0;
            } else if (m->kind != NVMTL_AIR_SEM_MD_VALUE) {
                return 0;
            }
        }
        if (kinds != 1u) return 0;
    }
    return gw_scalable_metadata_graph_ok(&g);
}

/* Track G20-D2: real QuartzCore compositor fragments return a packed struct of
 * 1..8 <4 x float> render targets (MRT0..7), take up to 64 scalar/vector/
 * buffer/texture/sampler parameters, declare up to 128 function constants and
 * optional air.sampler_states metadata. These helpers validate that bounded
 * shape and its metadata graph; every other static-init fragment shape stays
 * fail-closed through the legacy single-RT gw_sample_io_guard() path. */
#define GW_SCALABLE_FRAGMENT_MAX_PARAMS   64u
#define GW_SCALABLE_FRAGMENT_MAX_FC       128u
#define GW_SCALABLE_FRAGMENT_MAX_SAMPLERS 16u
#define GW_SCALABLE_FRAGMENT_MAX_RT       8u

static int gw_type_is_scalable_fragment_output(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (!mod || tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count == 0u || t->field_count > GW_SCALABLE_FRAGMENT_MAX_RT)
        return 0;
    for (uint32_t i = 0u; i < t->field_count; i++) {
        if (t->field_types[i] >= mod->type_count ||
            !gw_type_is_vec4f32(mod, t->field_types[i]))
            return 0;
    }
    return 1;
}

static int gw_fragment_air_key_allowed(const char *s)
{
    static const char *const keys[] = {
        "air.function_constant", "air.position", "air.fragment_input", "air.buffer",
        "air.texture", "air.sampler", "air.render_target", "air.point_coord",
        "air.front_facing", "air.sample_mask_in", "air.arg_unused",
        "air.center", "air.perspective", "air.no_perspective", "air.flat",
        "air.read", "air.write", "air.read_write", "air.sample",
        "air.address_space", "air.location_index", "air.buffer_size",
        "air.struct_type_info", "air.arg_type_size", "air.arg_type_align_size",
        "air.arg_type_name", "air.arg_name",
    };
    for (size_t i = 0u; i < sizeof keys / sizeof keys[0]; i++)
        if (strcmp(s, keys[i]) == 0) return 1;
    return 0;
}

static int gw_fragment_kind_key(const char *s)
{
    static const char *const kinds[] = {
        "air.position", "air.fragment_input", "air.buffer", "air.texture",
        "air.sampler", "air.render_target", "air.point_coord", "air.front_facing",
        "air.sample_mask_in", "air.arg_unused",
    };
    for (size_t i = 0u; i < sizeof kinds / sizeof kinds[0]; i++)
        if (strcmp(s, kinds[i]) == 0) return 1;
    return 0;
}

static int gw_fragment_fc_type_ok(const char *s)
{
    static const char *const types[] = {
        "bool", "char", "uchar", "short", "ushort", "int", "uint", "half", "float",
        "uchar2", "uchar3", "uchar4", "char2", "char4", "short2", "short4",
        "ushort2", "ushort4", "int2", "int4", "uint2", "uint4", "half2", "half4",
        "float2", "float4",
    };
    for (size_t i = 0u; i < sizeof types / sizeof types[0]; i++)
        if (strcmp(s, types[i]) == 0) return 1;
    return 0;
}

static int gw_scalable_fragment_descriptor_ok(gw_guard_t *g,
                                              const nvmtl_air_sem_md_t *d,
                                              uint32_t expect_index, int is_output,
                                              int32_t *rt_out)
{
    const nvmtl_air_sem_module_t *mod = g->mod;
    if (!d || d->kind != NVMTL_AIR_SEM_MD_NODE || d->operand_count < 2u ||
        d->operand_count > GW_SCALABLE_MD_OPERANDS_MAX)
        return 0;
    uint32_t j = 0u;
    if (!is_output) {
        int32_t idx = -1;
        int32_t op0 = -1;
        if (!nullarc_sem_md_operand_at(mod, d, 0, &op0) ||
            !gw_md_i32_value(g, op0, &idx) || idx != (int32_t)expect_index)
            return 0;
        j = 1u;
    }
    uint32_t kinds = 0u, rt_count = 0u, type_name = 0u, arg_name = 0u;
    int32_t rt_value = -1;
    for (; j < d->operand_count; j++) {
        int32_t op = -1;
        if (!nullarc_sem_md_operand_at(mod, d, j, &op) || op < 0) return 0;
        const nvmtl_air_sem_md_t *m = gw_md_at(g, op);
        if (!m) return 0;
        if (m->kind == NVMTL_AIR_SEM_MD_STRING) {
            if (!gw_md_string_safe_text(m->string)) return 0;
            if (strncmp(m->string, "air.", 4) != 0) continue; /* type/field name */
            if (!gw_fragment_air_key_allowed(m->string)) return 0;
            if (strcmp(m->string, "air.function_constant") == 0) {
                if (j + 1u >= d->operand_count) return 0;
                int32_t pop = -1, gop = -1, tstr = -1, nstr = -1;
                if (!nullarc_sem_md_operand_at(mod, d, j + 1u, &pop) || pop < 0)
                    return 0;
                const nvmtl_air_sem_md_t *p = gw_md_at(g, pop);
                if (!p || p->kind != NVMTL_AIR_SEM_MD_NODE || p->operand_count != 3u)
                    return 0;
                if (!nullarc_sem_md_operand_at(mod, p, 0, &gop) ||
                    !nullarc_sem_md_operand_at(mod, p, 1, &tstr) ||
                    !nullarc_sem_md_operand_at(mod, p, 2, &nstr))
                    return 0;
                const nvmtl_air_sem_md_t *gm = gw_md_at(g, gop);
                if (!gm || gm->kind != NVMTL_AIR_SEM_MD_VALUE ||
                    gm->value_id >= mod->value_count) return 0;
                const nvmtl_air_sem_value_t *gv =
                    nullarc_sem_module_value(mod, gm->value_id);
                if (!gv || gv->kind != GW_SEM_VALUE_GLOBALVAR ||
                    gv->index >= mod->global_count) return 0;
                if (!gw_md_expect_string(g, tstr, "bool")) return 0;
                const nvmtl_air_sem_md_t *nm = gw_md_at(g, nstr);
                if (!nm || nm->kind != NVMTL_AIR_SEM_MD_STRING ||
                    !gw_md_string_safe_text(nm->string)) return 0;
                j++; /* consumed the predicate node */
                continue;
            }
            if (strcmp(m->string, "air.render_target") == 0) {
                rt_count++;
                /* A fragment input descriptor may fetch a render target
                 * (framebuffer fetch); for outputs it is the output kind. */
                if (!is_output) kinds++;
                if (j + 1u >= d->operand_count) return 0;
                int32_t vop = -1;
                if (!nullarc_sem_md_operand_at(mod, d, j + 1u, &vop) ||
                    !gw_md_i32_value(g, vop, &rt_value))
                    return 0;
                if (rt_value < 0 || rt_value >= (int32_t)GW_SCALABLE_FRAGMENT_MAX_RT)
                    return 0;
            } else if (strcmp(m->string, "air.arg_type_name") == 0) {
                type_name++;
                if (j + 1u >= d->operand_count) return 0;
                int32_t vop = -1;
                if (!nullarc_sem_md_operand_at(mod, d, j + 1u, &vop)) return 0;
                const nvmtl_air_sem_md_t *tm = gw_md_at(g, vop);
                if (!tm || tm->kind != NVMTL_AIR_SEM_MD_STRING ||
                    !gw_md_string_safe_text(tm->string)) return 0;
            } else if (strcmp(m->string, "air.arg_name") == 0) {
                arg_name++;
                if (j + 1u >= d->operand_count) return 0;
                int32_t vop = -1;
                if (!nullarc_sem_md_operand_at(mod, d, j + 1u, &vop) ||
                    !gw_md_arg_name(g, vop))
                    return 0;
            } else if (gw_fragment_kind_key(m->string)) {
                kinds++;
            }
            continue;
        }
        if (m->kind == NVMTL_AIR_SEM_MD_VALUE) {
            if (m->value_id >= mod->value_count || m->value_type_id >= mod->type_count)
                return 0;
            const nvmtl_air_sem_value_t *v = nullarc_sem_module_value(mod, m->value_id);
            if (!v || v->kind == 0u) return 0;
            continue;
        }
        if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
            if (m->operand_count == 0u ||
                m->operand_count > GW_SCALABLE_MD_OPERANDS_MAX)
                return 0;
            continue;
        }
        return 0;
    }
    if (is_output) {
        if (kinds != 0u || rt_count != 1u || type_name != 1u || arg_name != 1u) return 0;
        if (rt_out) *rt_out = rt_value;
    } else if (kinds != 1u || type_name != 1u || arg_name != 1u) {
        return 0;
    }
    return 1;
}

static int gw_guard_scalable_static_fragment(const nvmtl_air_sem_module_t *mod,
                                             const nvmtl_air_sem_function_t *fn)
{
    if (!mod || !fn || !mod->scalable_cfg || !mod->has_static_init ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT || mod->fragment_sample_mode != 0u)
        return 0;
    if (!fn->has_return || !gw_type_is_scalable_fragment_output(mod, fn->ret_type))
        return 0;
    if (fn->block_count == 0u || fn->block_count > GW_SCALABLE_BLOCKS_MAX ||
        fn->inst_count == 0u || fn->inst_count > GW_SCALABLE_INSTRS_MAX ||
        fn->param_count == 0u || fn->param_count > GW_SCALABLE_FRAGMENT_MAX_PARAMS ||
        fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
        return 0;
    for (uint32_t i = 0u; i < fn->param_count; i++) {
        if (!gw_scalable_vertex_param_type_ok(mod, fn->param_types[i])) return 0;
    }
    gw_guard_t g;
    memset(&g, 0, sizeof g);
    g.mod = mod;
    g.entry_def = mod->air_entry_function;
    const nvmtl_air_sem_md_t *out = gw_md_at(&g, (int32_t)mod->air_outputs_node);
    const nvmtl_air_sem_md_t *in = gw_md_at(&g, (int32_t)mod->air_inputs_node);
    if (!out || out->kind != NVMTL_AIR_SEM_MD_NODE ||
        !in || in->kind != NVMTL_AIR_SEM_MD_NODE)
        return 0;
    const uint32_t nout = mod->types[fn->ret_type].field_count;
    if (out->operand_count != nout || in->operand_count != fn->param_count)
        return 0;
    uint32_t rt_seen = 0u;
    for (uint32_t i = 0u; i < out->operand_count; i++) {
        int32_t oid = -1;
        int32_t rt = -1;
        if (!nullarc_sem_md_operand_at(mod, out, i, &oid) || oid < 0) return 0;
        const nvmtl_air_sem_md_t *d = gw_md_at(&g, oid);
        if (!gw_scalable_fragment_descriptor_ok(&g, d, i, 1, &rt)) return 0;
        if (rt_seen & (1u << (uint32_t)rt)) return 0;
        rt_seen |= 1u << (uint32_t)rt;
    }
    if (rt_seen != ((1u << nout) - 1u)) return 0;
    for (uint32_t i = 0u; i < in->operand_count; i++) {
        int32_t did = -1;
        if (!nullarc_sem_md_operand_at(mod, in, i, &did) || did < 0) return 0;
        const nvmtl_air_sem_md_t *d = gw_md_at(&g, did);
        if (!gw_scalable_fragment_descriptor_ok(&g, d, i, 0, NULL)) return 0;
    }
    uint32_t fc_total = 0u;
    uint8_t fc_index_seen[256];
    memset(fc_index_seen, 0, sizeof fc_index_seen);
    for (uint32_t b = 0u; b < mod->md_named_count; b++) {
        const char *nm_name = mod->md_named[b].name;
        const uint32_t nm_off = mod->md_named[b].ref_offset;
        const uint32_t nm_count = mod->md_named[b].ref_count;
        if (strcmp(nm_name, "air.function_constants") == 0) {
            if (nm_count == 0u || nm_count > GW_SCALABLE_FRAGMENT_MAX_FC ||
                (uint64_t)nm_off + nm_count > mod->md_named_ref_count)
                return 0;
            for (uint32_t j = 0u; j < nm_count; j++) {
                const nvmtl_air_sem_md_t *n =
                    gw_md_at(&g, (int32_t)mod->md_named_refs[nm_off + j]);
                if (!n || n->kind != NVMTL_AIR_SEM_MD_NODE || n->operand_count != 5u)
                    return 0;
                int32_t o0 = -1, o1 = -1, o2 = -1, o3 = -1, o4 = -1;
                if (!nullarc_sem_md_operand_at(mod, n, 0, &o0) ||
                    !nullarc_sem_md_operand_at(mod, n, 1, &o1) ||
                    !nullarc_sem_md_operand_at(mod, n, 2, &o2) ||
                    !nullarc_sem_md_operand_at(mod, n, 3, &o3) ||
                    !nullarc_sem_md_operand_at(mod, n, 4, &o4))
                    return 0;
                const nvmtl_air_sem_md_t *g0 = gw_md_at(&g, o0);
                if (!g0 || g0->kind != NVMTL_AIR_SEM_MD_VALUE ||
                    g0->value_id >= mod->value_count) return 0;
                const nvmtl_air_sem_value_t *gv =
                    nullarc_sem_module_value(mod, g0->value_id);
                if (!gv || gv->kind != GW_SEM_VALUE_GLOBALVAR ||
                    gv->index >= mod->global_count) return 0;
                const nvmtl_air_sem_md_t *t1 = gw_md_at(&g, o1);
                const nvmtl_air_sem_md_t *t2 = gw_md_at(&g, o2);
                /* FC metadata node: [ptr @g, "type", "name", i32 index, i1 required]. */
                if (!t1 || t1->kind != NVMTL_AIR_SEM_MD_STRING ||
                    !gw_fragment_fc_type_ok(t1->string) ||
                    !t2 || t2->kind != NVMTL_AIR_SEM_MD_STRING ||
                    !gw_md_string_safe_text(t2->string))
                    return 0;
                int32_t index = -1;
                if (!gw_md_i32_value(&g, o3, &index) || index < 0 || index >= 256)
                    return 0;
                if (fc_index_seen[index]) return 0;
                fc_index_seen[index] = 1u;
                const nvmtl_air_sem_md_t *rq = gw_md_at(&g, o4);
                if (!rq || rq->kind != NVMTL_AIR_SEM_MD_VALUE ||
                    rq->value_id >= mod->value_count ||
                    rq->value_type_id >= mod->type_count ||
                    !gw_type_is_int_bits(mod, rq->value_type_id, 1u))
                    return 0;
                const nvmtl_air_sem_value_t *rv =
                    nullarc_sem_module_value(mod, rq->value_id);
                if (!rv || rv->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                    rv->index >= mod->const_count) return 0;
                const nvmtl_air_sem_const_t *rc =
                    nullarc_sem_module_const(mod, rv->index);
                if (!rc || ((rc->kind != NVMTL_AIR_SEM_CONST_INTEGER || rc->bits > 1u) &&
                            rc->kind != NVMTL_AIR_SEM_CONST_NULL))
                    return 0;
                fc_total++;
            }
        } else if (strcmp(nm_name, "air.sampler_states") == 0) {
            if (nm_count == 0u || nm_count > GW_SCALABLE_FRAGMENT_MAX_SAMPLERS ||
                (uint64_t)nm_off + nm_count > mod->md_named_ref_count)
                return 0;
            for (uint32_t j = 0u; j < nm_count; j++) {
                const nvmtl_air_sem_md_t *n =
                    gw_md_at(&g, (int32_t)mod->md_named_refs[nm_off + j]);
                if (!n || n->kind != NVMTL_AIR_SEM_MD_NODE || n->operand_count != 2u)
                    return 0;
                int32_t s0 = -1, s1 = -1;
                if (!nullarc_sem_md_operand_at(mod, n, 0, &s0) ||
                    !gw_md_expect_string(&g, s0, "air.sampler_state") ||
                    !nullarc_sem_md_operand_at(mod, n, 1, &s1))
                    return 0;
                const nvmtl_air_sem_md_t *sv = gw_md_at(&g, s1);
                if (!sv || sv->kind != NVMTL_AIR_SEM_MD_VALUE ||
                    sv->value_id >= mod->value_count) return 0;
                const nvmtl_air_sem_value_t *v =
                    nullarc_sem_module_value(mod, sv->value_id);
                if (!v || v->kind != GW_SEM_VALUE_GLOBALVAR ||
                    v->index >= mod->global_count) return 0;
            }
        }
    }
    if (fc_total == 0u) return 0;
    return gw_scalable_metadata_graph_ok(&g);
}

/* Track G20-B vertex static-init signature set: the static-initialized entry
 * may use the same guarded vertex ABI shapes already proven by the regular
 * vertex paths (direct/attribute/read-only, vertex-buffer, vertex_id and
 * constant-position). Any other shape stays fail-closed. */
static int gw_static_vertex_signature_ok(const nvmtl_air_sem_module_t *mod,
                                         const nvmtl_air_sem_function_t *fn)
{
    if (gw_direct_vertex_signature(mod, fn) ||
        gw_attribute_vertex_signature(mod, fn) ||
        gw_readonly_vertex_signature(mod, fn) >= 0)
        return 1;
    if (!fn || fn->ret_type >= mod->type_count) return 0;
    if (fn->param_count == 2u) {
        if (fn->param_types[0] >= mod->type_count || fn->param_types[1] >= mod->type_count)
            return 0;
        const nvmtl_air_sem_type_t *p0 = &mod->types[fn->param_types[0]];
        if (p0->kind == NVMTL_AIR_SEM_TYPE_POINTER && p0->addrspace == 1u &&
            gw_type_is_int_bits(mod, fn->param_types[1], 32u) &&
            (gw_type_is_vec4f32(mod, fn->ret_type) ||
             gw_type_is_struct2vec4f32(mod, fn->ret_type)))
            return 1;
    }
    if (fn->param_count == 1u && fn->param_types[0] < mod->type_count &&
        gw_type_is_int_bits(mod, fn->param_types[0], 32u) &&
        gw_type_is_vec4f32(mod, fn->ret_type))
        return 1;
    if (fn->param_count == 0u && gw_type_is_vec4f32(mod, fn->ret_type))
        return 1;
    return 0;
}

static uint32_t gw_guard_module(const nvmtl_air_sem_module_t *mod,
                                uint32_t stage, const char *entry_name,
                                uint32_t mode, nvmtl_air_gateway_compute_t *summary)
{
    if (summary) memset(summary, 0, sizeof *summary);
    const int buffer_ops = (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                            mode == NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
    if (!mod || !entry_name) return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if ((mod->has_static_init ? mod->func_count < 2u : mod->func_count < 1u) ||
        mod->func_count > GW_MAX_MODULE_FUNCTIONS ||
        mod->air_entry_function >= mod->func_count ||
        mod->type_count == 0u || mod->md_count == 0u)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if (mod->has_triple && !gw_safe_module_string(mod->triple, NVMTL_AIR_SEM_MAX_TRIPLE - 1u))
        return NVMTL_AIR_GATEWAY_GUARD_STRING;
    if (mod->has_datalayout &&
        !gw_safe_module_string(mod->datalayout, NVMTL_AIR_SEM_MAX_DATALAYOUT - 1u))
        return NVMTL_AIR_GATEWAY_GUARD_STRING;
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

    /* Resolve the requested entry by name across every decoded definition.
     * Real QuartzCore modules place the static constructor at definition 0
     * and the named entry later (typically index 1); multi-definition modules
     * may also carry bounded helper definitions. Missing or duplicate names
     * and a disagreement with the metadata entry definition fail closed. */
    if (!gw_is_bare_name(nullarc_sem_function_name(mod, mod->air_entry_function),
                         NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME))
        return NVMTL_AIR_GATEWAY_GUARD_NAME;
    uint32_t entry_def = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t i = 0u; i < mod->func_count; i++) {
        const char *fname = nullarc_sem_function_name(mod, i);
        if (!fname || strcmp(fname, entry_name) != 0) continue;
        if (!gw_is_bare_name(fname, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME))
            return NVMTL_AIR_GATEWAY_GUARD_NAME;
        if (entry_def != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_GATEWAY_GUARD_ENTRY_AMBIGUOUS;
        entry_def = i;
    }
    if (entry_def == NVMTL_AIR_SEM_NO_INDEX)
        return NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH;
    if (entry_def != mod->air_entry_function)
        return NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH;

    const nvmtl_air_sem_function_t *fn = &mod->functions[entry_def];
    if (!gw_guard_module_definitions(mod, entry_def))
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;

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

    gw_guard_t g;
    memset(&g, 0, sizeof g);
    g.mod = mod;
    g.entry_def = entry_def;
    if (!gw_guard_entry_metadata_node(&g))
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;

    if (mod->has_static_init) {
        if (!fn->has_return) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
            /* Track G20-D2: QuartzCore compositor multi-RT fragment shape. */
            if (gw_guard_scalable_static_fragment(mod, fn))
                return NVMTL_AIR_GATEWAY_GUARD_OK;
            if (!gw_type_is_vec4f32(mod, fn->ret_type))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            char varying[64];
            return gw_sample_io_guard(mod, fn, varying)
                ? NVMTL_AIR_GATEWAY_GUARD_OK : NVMTL_AIR_GATEWAY_GUARD_METADATA;
        }
        if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX) {
            /* Track G20-D1: QuartzCore compositor vertex wrapper shape. */
            if (gw_guard_scalable_static_vertex(mod, fn))
                return NVMTL_AIR_GATEWAY_GUARD_OK;
            if (gw_type_is_vec4f32(mod, fn->ret_type) &&
                gw_static_vertex_signature_ok(mod, fn))
                return NVMTL_AIR_GATEWAY_GUARD_OK;
        }
        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    }
    if (fn->block_count != 1u || !fn->has_return)
        return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && mod->fragment_sample_mode) {
        char varying[64];
        return gw_sample_guard(mod, varying) ? NVMTL_AIR_GATEWAY_GUARD_OK :
                                              NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
    }
    const int vertex_direct = mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
                              gw_direct_vertex_signature(mod, fn);
    const int vertex_attributes = mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
                                  gw_attribute_vertex_signature(mod, fn);
    const int readonly_lanes = stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                             ? gw_readonly_vertex_signature(mod, fn) : -1;
    /* The existing graphics guards inspect only the inline instruction
     * array. The direct vertex subset checks the bounded canonical SSA body
     * produced by the decoder's inline-and-overflow walker. */
    if (!vertex_direct && !vertex_attributes && readonly_lanes < 0 &&
        stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
        fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS)
        return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX)
        if (fn->param_count > 2u && !vertex_direct && !vertex_attributes && readonly_lanes < 0)
            return NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
    const int frag_interp_arg1 = gw_fragment_returns_second_vec4f32(mod, fn);

    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL) {
        if (fn->ret_type >= mod->type_count ||
            mod->types[fn->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID)
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        if (!fn->return_void || fn->return_value_id != NVMTL_AIR_SEM_NO_INDEX ||
            fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        if (!buffer_ops) {
            if (fn->inst_count != 0u || fn->arg_info_count != 0u)
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
        } else {
            if (fn->inst_count == 0u || fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS ||
                fn->arg_info_count != fn->param_count)
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
        }
        /* Type guard: classic i32/void/opaque-pointer; BUFFER_OPS also i64
         * integer values/casts but pointer address space 1 only. */
        for (uint32_t i = 0; i < mod->type_count; i++) {
            const nvmtl_air_sem_type_t *t = &mod->types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_VOID) continue;
            if (t->kind == NVMTL_AIR_SEM_TYPE_METADATA) continue;
            if (buffer_ops && t->kind == NVMTL_AIR_SEM_TYPE_LABEL) continue;
            if (buffer_ops && t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
                if (t->elem_type >= mod->type_count || t->array_len == 0u ||
                    t->array_len > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                    mod->types[t->elem_type].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                    mod->types[t->elem_type].int_bits != 32u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                continue;
            }
            if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
                if (buffer_ops) {
                    if (t->int_bits != 32u && t->int_bits != 64u)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                } else if (t->int_bits != 32u) {
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                }
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
                /* Compute modules may carry the default-address-space pointer
                 * used to describe AIR intrinsic declarations. Keep kernel data
                 * pointers restricted to addrspace(1), and admit addrspace(0)
                 * only when it points at a validated function type. */
                if (buffer_ops) {
                    if (t->addrspace != 1u &&
                        !(t->addrspace == 0u && t->elem_type < mod->type_count &&
                          mod->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_FUNCTION))
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                } else if (t->addrspace > 1u) {
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                }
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
            const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, i);
            if (c->type_id >= mod->type_count)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            const nvmtl_air_sem_type_t *ct = &mod->types[c->type_id];
            if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER ||
                (buffer_ops && c->kind == NVMTL_AIR_SEM_CONST_NULL)) {
                if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                if (buffer_ops) {
                    if ((c->bit_width != 32u && c->bit_width != 64u) ||
                        ct->int_bits != c->bit_width)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                } else if (c->bit_width != 32u || ct->int_bits != 32u) {
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                }
            } else if (buffer_ops && c->kind == NVMTL_AIR_SEM_CONST_DATA) {
                if (ct->kind != NVMTL_AIR_SEM_TYPE_ARRAY ||
                    ct->elem_type >= mod->type_count ||
                    ct->array_len == 0u ||
                    ct->array_len > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                    mod->types[ct->elem_type].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                    mod->types[ct->elem_type].int_bits != 32u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
    } else if (readonly_lanes >= 0) {
        if (!gw_guard_readonly_vertex_ops(mod, fn, readonly_lanes))
            return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
    } else if (vertex_direct || vertex_attributes) {
        if (fn->inst_count == 0u || fn->inst_count > GW_DIRECT_VS_MAX_INSTRUCTIONS ||
            fn->return_void || fn->return_type_id != fn->ret_type ||
            fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
            fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
    } else {
        /* Graphics: constant <4 x float> returns proven through Item 316,
         * (Item 326) the vertex-buffer VS returning its loaded <4 x float>, or
         * (Item 327) the interpolated-color VS returning its two-field
         * <{ <4 x float>, <4 x float> }> aggregate. */
        const int vertex_interp = (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
                                   gw_type_is_struct2vec4f32(mod, fn->ret_type));
        const int fragment_struct_zero =
            (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT && fn->param_count == 0u &&
             gw_type_is_packed_color_struct(mod, fn->ret_type) &&
             fn->return_const_index < mod->const_count &&
             (*nullarc_sem_module_const(mod, fn->return_const_index)).kind == NVMTL_AIR_SEM_CONST_NULL);
        const int vertex_vbo = (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
                                fn->param_count == 2u && !vertex_interp &&
                                fn->ret_type < mod->type_count &&
                                gw_type_is_vec4f32(mod, fn->ret_type));
        const int frag_interp = (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT &&
                                 fn->param_count == 1u &&
                                 fn->param_types[0] < mod->type_count &&
                                 gw_type_is_vec4f32(mod, fn->param_types[0]));
        gw_reachability_t reachable;
        if (!gw_graphics_reachability(mod, fn, &reachable))
            return NVMTL_AIR_GATEWAY_GUARD_TYPE;
        const int vertex_vid = (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
                                fn->param_count == 1u &&
                                gw_type_is_int_bits(mod, fn->param_types[0], 32u) &&
                                gw_type_is_vec4f32(mod, fn->ret_type));
        const int frag_buf = (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT &&
                              fn->inst_count == 1u &&
                              fn->insts[0].kind == NVMTL_AIR_SEM_INST_LOAD &&
                              gw_type_is_vec4f32(mod, fn->ret_type));
        if (vertex_interp) {
            if (mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX ||
                fn->return_void || fn->return_type_id != fn->ret_type ||
                fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX ||
                fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                fn->inst_count != 7u)
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        } else {
            if (fn->ret_type >= mod->type_count ||
                (!gw_type_is_vec4f32(mod, fn->ret_type) && !fragment_struct_zero))
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            if (fn->return_void || fn->return_type_id != fn->ret_type ||
                fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX)
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            if (vertex_vbo) {
                if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->inst_count != 3u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            } else if (vertex_vid) {
                if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->inst_count == 0u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            } else if (frag_buf) {
                if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->inst_count != 1u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            } else if (frag_interp) {
                if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->inst_count != 0u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            } else if (frag_interp_arg1) {
                /* gw_fragment_returns_second_vec4f32 already proved the exact
                 * two-vec4f32-parameter / argument-#1 / zero-instruction return. */
                if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->inst_count != 0u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            } else {
                if (fn->return_const_index == NVMTL_AIR_SEM_NO_INDEX ||
                    fn->return_const_index >= mod->const_count ||
                    fn->inst_count != 0u)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
                /* The decoder restores value_count after leaving the function block,
                 * so return_value_id may name a function-scope constant value ID; the
                 * resolved return_const_index is the stable constant identity. */
                const nvmtl_air_sem_const_t *rc = nullarc_sem_module_const(mod, fn->return_const_index);
                if (rc->type_id != fn->ret_type ||
                    (!gw_const_is_vec4f32(mod, rc) &&
                     !(fragment_struct_zero && rc->kind == NVMTL_AIR_SEM_CONST_NULL &&
                       rc->bits == 0u)))
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            }
        }
        uint32_t struct_types = 0u;
        for (uint32_t i = 0; i < mod->type_count; i++) {
            if (!reachable.types[i]) continue;
            const nvmtl_air_sem_type_t *t = &mod->types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_VOID ||
                t->kind == NVMTL_AIR_SEM_TYPE_LABEL) continue;
            if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
                if (t->int_bits != 32u &&
                    !((vertex_vbo || vertex_interp || vertex_vid || frag_buf) &&
                      t->int_bits == 64u) &&
                    !((frag_buf || fragment_struct_zero) && t->int_bits == 8u))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
                if (t->float_bits != 32u) return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_HALF) {
                if (!fragment_struct_zero || t->float_bits != 16u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
                const int is_v2f32 = (t->elem_count == 2u &&
                                      t->elem_type < mod->type_count &&
                                      gw_type_is_f32(mod, t->elem_type));
                if (!gw_type_is_vec4f32(mod, i) && !(frag_buf && is_v2f32) &&
                    !(fragment_struct_zero && t->elem_type < mod->type_count &&
                      mod->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_HALF))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
                if (fragment_struct_zero && i == fn->ret_type &&
                    gw_type_is_packed_color_struct(mod, i)) continue;
                if (fragment_struct_zero && i != fn->ret_type &&
                    t->field_count == 3u && gw_type_is_int_bits(mod, t->field_types[0], 32u) &&
                    t->field_types[1] < mod->type_count &&
                    mod->types[t->field_types[1]].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                    t->field_types[2] < mod->type_count &&
                    mod->types[t->field_types[2]].kind == NVMTL_AIR_SEM_TYPE_POINTER) continue;
                if (fragment_struct_zero && i != fn->ret_type &&
                    t->field_count == 3u && t->field_types[0] < mod->type_count &&
                    mod->types[t->field_types[0]].kind == NVMTL_AIR_SEM_TYPE_VOID &&
                    t->field_types[1] < mod->type_count &&
                    mod->types[t->field_types[1]].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                    t->field_types[2] < mod->type_count &&
                    mod->types[t->field_types[2]].kind == NVMTL_AIR_SEM_TYPE_POINTER) continue;
                const int is_ctor_struct = ((frag_buf || fragment_struct_zero) && t->field_count == 3u &&
                                            gw_type_is_int_bits(mod, t->field_types[0], 32u) &&
                                            t->field_types[1] < mod->type_count &&
                                            mod->types[t->field_types[1]].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                                            t->field_types[2] < mod->type_count &&
                                            mod->types[t->field_types[2]].kind == NVMTL_AIR_SEM_TYPE_POINTER);
                if (is_ctor_struct) continue;
                if (!vertex_interp || i != fn->ret_type ||
                    !gw_type_is_struct2vec4f32(mod, i) || struct_types != 0u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                struct_types++;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
                if (t->addrspace > 1u ||
                    ((vertex_vbo || vertex_interp) && t->addrspace != 1u))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
                if (t->ret_type >= mod->type_count || t->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                for (uint32_t j = 0; j < t->param_count; j++)
                    if (t->param_types[j] >= mod->type_count)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
                /* AIR carries an unused [3 x void] sentinel type in the
                 * constant-zero fragment modules. It is not render data and
                 * must remain unreferenced to stay inside this subset. */
                if (fragment_struct_zero && t->array_len == 3u &&
                    t->elem_type == 0u && i != fn->ret_type)
                    continue;
                if ((frag_buf || fragment_struct_zero) && t->array_len == 0u &&
                    t->elem_type < mod->type_count &&
                    (mod->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_STRUCT ||
                     (fragment_struct_zero &&
                      mod->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                      mod->types[t->elem_type].int_bits == 8u)))
                    continue;
                if (t->elem_type >= mod->type_count || t->array_len == 0u ||
                    t->array_len > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                    mod->types[t->elem_type].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                    mod->types[t->elem_type].int_bits != 32u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (t->kind == NVMTL_AIR_SEM_TYPE_METADATA) {
                if (!gw_metadata_type_is_unreferenced(mod, i))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
        for (uint32_t i = 0; i < mod->const_count; i++) {
            if (!reachable.constants[i]) continue;
            const nvmtl_air_sem_const_t *c = nullarc_sem_module_const(mod, i);
            if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
                const int ok_i32 = (c->bit_width == 32u && c->type_id < mod->type_count &&
                                    mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                                    mod->types[c->type_id].int_bits == 32u);
                const int ok_i64 = ((vertex_vid || frag_buf) &&
                                    c->bit_width == 64u && c->type_id < mod->type_count &&
                                    mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                                    mod->types[c->type_id].int_bits == 64u);
                if (!ok_i32 && !ok_i64)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_FLOAT) {
                if (c->bit_width != 32u || !gw_type_is_f32(mod, c->type_id))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_POISON) {
                if (!vertex_vid || !gw_type_is_f32(mod, c->type_id))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR) {
                if (!gw_const_is_vec4f32(mod, c) &&
                    !(vertex_vid && gw_type_is_vec4f32(mod, c->type_id)))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
                if (fragment_struct_zero && c->type_id < mod->type_count &&
                    c->bits == 0u &&
                    ((mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                      mod->types[c->type_id].int_bits == 32u) ||
                     (mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                      mod->types[c->type_id].addrspace <= 1u)))
                    continue;
                const int ok_i32 = (c->bit_width == 32u && c->type_id < mod->type_count &&
                                    mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                                    mod->types[c->type_id].int_bits == 32u);
                const int ok_i64 = ((vertex_vid || frag_buf) &&
                                    c->bit_width == 64u && c->type_id < mod->type_count &&
                                    mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                                    mod->types[c->type_id].int_bits == 64u);
                const int ok_f32 = (vertex_vid && c->bit_width == 32u &&
                                    gw_type_is_f32(mod, c->type_id));
                const int ok_empty_arr = ((frag_buf || fragment_struct_zero) &&
                                          c->type_id < mod->type_count &&
                                          mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_ARRAY &&
                                          mod->types[c->type_id].array_len == 0u);
                const int ok_null_ptr = (fragment_struct_zero && c->bits == 0u &&
                                         c->type_id < mod->type_count &&
                                         mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                                         mod->types[c->type_id].addrspace <= 1u);
                const int ok_dead_data = (fragment_struct_zero &&
                                          c->type_id < mod->type_count &&
                                          mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_ARRAY &&
                                          mod->types[c->type_id].array_len == 3u &&
                                          mod->types[c->type_id].elem_type == 0u &&
                                          c->elem_count == 3u && c->elem_type == 0u &&
                                          c->elem_bits[0] == 26u && c->elem_bits[1] == 7u &&
                                          c->elem_bits[2] == 2u);
                const int ok_packed_null = (fragment_struct_zero &&
                                            c->type_id == fn->ret_type &&
                                            c->bits == 0u);
                if (!gw_const_is_vec4f32(mod, c) && !ok_i32 && !ok_i64 && !ok_f32 &&
                    !ok_empty_arr && !ok_null_ptr && !ok_dead_data && !ok_packed_null)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (c->kind == NVMTL_AIR_SEM_CONST_DATA) {
                if (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT &&
                    fn->param_count == 0u && fn->inst_count == 0u &&
                    c->type_id < mod->type_count &&
                    mod->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_ARRAY &&
                    mod->types[c->type_id].array_len == 3u &&
                    mod->types[c->type_id].elem_type == 0u && c->elem_count == 3u &&
                    c->elem_type == 0u)
                    continue;
                if (c->type_id >= mod->type_count)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                const nvmtl_air_sem_type_t *ct = &mod->types[c->type_id];
                if (ct->kind != NVMTL_AIR_SEM_TYPE_ARRAY ||
                    ct->elem_type >= mod->type_count ||
                    ct->array_len == 0u ||
                    ct->array_len > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                    mod->types[ct->elem_type].kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
                    mod->types[ct->elem_type].int_bits != 32u)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else if (fragment_struct_zero && c->kind == NVMTL_AIR_SEM_CONST_NULL &&
                       c->type_id == fn->ret_type && c->bits == 0u) {
                /* bounded packed color null aggregate, validated above */
            } else if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
                if (!vertex_interp || c->bit_width != 256u ||
                    c->type_id != fn->ret_type ||
                    !gw_type_is_struct2vec4f32(mod, c->type_id))
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }

    }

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
        nvmtl_air_gateway_compute_t sum;
        memset(&sum, 0, sizeof sum);
        sum.present = 1u;
        sum.mode = mode;
        sum.param_count = fn->param_count;
        int32_t param_to_buf[NVMTL_AIR_SEM_MAX_PARAMS];
        for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_PARAMS; i++) param_to_buf[i] = -1;
        uint32_t buffers = 0u;
        uint32_t scalars = 0u;
        uint32_t has_tp = 0u, tp_param = 0u;
        for (uint32_t i = 0; i < fn->param_count; i++) {
            if (inputs->operands[i] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t ptype = fn->param_types[i];
            if (ptype >= mod->type_count)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            const nvmtl_air_sem_type_t *pt = &mod->types[ptype];
            if (!buffer_ops && pt->kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                pt->int_bits == 32u) {
                if (!gw_guard_scalar_desc(&g, inputs->operands[i], i))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                if (scalars >= NVMTL_AIR_GATEWAY_MAX_SCALARS)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                sum.scalar_param_index[scalars] = i;
                sum.scalar_binding[scalars] = i;
                sum.scalar_bytes[scalars] = 4u;
                scalars++;
            } else if (pt->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                       pt->addrspace == 1u) {
                uint32_t access = NVMTL_AIR_SEM_ACCESS_NONE;
                if (!gw_guard_buffer_desc_ex(&g, inputs->operands[i], i, buffers,
                                             buffer_ops ? 1 : 0, &access))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                if (buffers >= NVMTL_AIR_GATEWAY_MAX_BUFFERS)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                if (buffer_ops) {
                    if (fn->arg_info[i].kind != NVMTL_AIR_SEM_ARG_KIND_BUFFER ||
                        fn->arg_info[i].param_index != i ||
                        fn->arg_info[i].location_index != buffers ||
                        fn->arg_info[i].location_count != 1u ||
                        fn->arg_info[i].access != access ||
                        fn->arg_info[i].address_space != 1u ||
                        fn->arg_info[i].type_size != 4u ||
                        fn->arg_info[i].type_align != 4u)
                        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                }
                sum.buffer_param_index[buffers] = i;
                sum.buffer_binding[buffers] = buffers;
                sum.buffer_access[buffers] = access;
                sum.buffer_type_size[buffers] = 4u;
                sum.buffer_type_align[buffers] = 4u;
                sum.buffer_flags[buffers] = NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED;
                param_to_buf[i] = (int32_t)buffers;
                buffers++;
            } else if (buffer_ops && pt->kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
                       pt->int_bits == 32u) {
                if (has_tp ||
                    !gw_guard_threadpos_desc(&g, inputs->operands[i], i))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                if (fn->arg_info[i].kind != NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID ||
                    fn->arg_info[i].param_index != i ||
                    fn->arg_info[i].access != NVMTL_AIR_SEM_ACCESS_NONE)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                has_tp = 1u;
                tp_param = i;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        }
        sum.n_buffers = buffers;
        sum.n_scalars = scalars;
        sum.has_thread_position = has_tp;
        sum.thread_position_param_index = has_tp ? tp_param : 0u;
        if (buffer_ops) {
            if (buffers == 0u) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t irc = gw_guard_buffer_ops_summary(&g, fn->param_count,
                                                             buffers, param_to_buf,
                                                             has_tp, tp_param, &sum);
            if (irc != NVMTL_AIR_GATEWAY_GUARD_OK) return irc;
        }
        if (!gw_compute_summary_valid(&sum, stage))
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (summary) *summary = sum;
    } else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX) {
        const int vertex_interp = gw_type_is_struct2vec4f32(mod, fn->ret_type);
        const int vertex_vbo = (fn->param_count == 2u && !vertex_interp &&
                                fn->ret_type < mod->type_count &&
                                gw_type_is_vec4f32(mod, fn->ret_type));
        if (readonly_lanes >= 0) {
            if (!gw_readonly_vertex_metadata(&g, inputs, outputs, readonly_lanes))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (vertex_direct) {
            if (inputs->operand_count != 4u || outputs->operand_count != 2u ||
                !gw_guard_direct_vertex_position(&g, outputs->operands[0]) ||
                !gw_guard_vertex_varying(&g, outputs->operands[1], 0) ||
                !gw_guard_vertex_id_desc(&g, inputs->operands[3], 3u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            for (uint32_t i = 0; i < 3u; i++)
                if (!gw_guard_vertex_buffer(&g, inputs->operands[i], i, i, 1u))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (vertex_attributes) {
            if (inputs->operand_count != 3u || outputs->operand_count != 2u ||
                !gw_guard_direct_vertex_position(&g, outputs->operands[0]) ||
                !gw_guard_vertex_varying(&g, outputs->operands[1], 4u) ||
                !gw_guard_vertex_attribute(&g, inputs->operands[0], 0u, "float4") ||
                !gw_guard_vertex_attribute(&g, inputs->operands[1], 1u, "float2") ||
                !gw_guard_vertex_buffer(&g, inputs->operands[2], 2u, 1u, 2u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (vertex_interp) {
            if (fn->param_count != 2u || inputs->operand_count != 2u ||
                outputs->operand_count != 2u || outputs->operands[0] < 0 ||
                outputs->operands[1] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t p0 = fn->param_types[0];
            const uint32_t p1 = fn->param_types[1];
            if (p0 >= mod->type_count || p1 >= mod->type_count)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            const nvmtl_air_sem_type_t *t0 = &mod->types[p0];
            if (t0->kind != NVMTL_AIR_SEM_TYPE_POINTER || t0->addrspace != 1u ||
                !gw_type_is_int_bits(mod, p1, 32u))
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            if (inputs->operands[0] < 0 || inputs->operands[1] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_interp_buffer_desc(&g, inputs->operands[0], 0u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_id_desc(&g, inputs->operands[1], 1u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_interp_ops(mod, fn, 1u, 0u, fn->ret_type))
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            if (!gw_guard_vertex_output(&g, outputs->operands[0]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_output_color(&g, outputs->operands[1]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (vertex_vbo) {
            if (inputs->operand_count != 2u ||
                outputs->operand_count != 1u || outputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t p0 = fn->param_types[0];
            const uint32_t p1 = fn->param_types[1];
            if (p0 >= mod->type_count || p1 >= mod->type_count)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            const nvmtl_air_sem_type_t *t0 = &mod->types[p0];
            if (t0->kind != NVMTL_AIR_SEM_TYPE_POINTER || t0->addrspace != 1u ||
                !gw_type_is_int_bits(mod, p1, 32u))
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            if (inputs->operands[0] < 0 || inputs->operands[1] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_fragment_buffer_desc(&g, inputs->operands[0], 0u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_id_desc(&g, inputs->operands[1], 1u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_vbo_ops(mod, fn, 1u, 0u, fn->ret_type))
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            if (!gw_guard_vertex_output(&g, outputs->operands[0]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (fn->param_count == 1u &&
                   fn->ret_type < mod->type_count &&
                   gw_type_is_vec4f32(mod, fn->ret_type) &&
                   gw_type_is_int_bits(mod, fn->param_types[0], 32u)) {
            /* Procedural vertex_id-only vertex shader (e.g. @position):
             * takes i32 vertex_id, computes float4 position via AND/LSHR/
             * CALL(@air.convert.*)/INSERTELT. */
            if (inputs->operand_count != 1u || inputs->operands[0] < 0 ||
                outputs->operand_count != 1u || outputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_id_desc(&g, inputs->operands[0], 0u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_output(&g, outputs->operands[0]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (fn->inst_count == 0u || fn->return_void ||
                fn->return_type_id != fn->ret_type ||
                fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX)
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            int ret_found = 0;
            for (uint32_t ii = 0u; ii < fn->inst_count; ii++) {
                const nvmtl_air_sem_inst_t *in = &fn->insts[ii];
                if (in->kind != NVMTL_AIR_SEM_INST_AND &&
                    in->kind != NVMTL_AIR_SEM_INST_LSHR &&
                    in->kind != NVMTL_AIR_SEM_INST_CALL &&
                    in->kind != NVMTL_AIR_SEM_INST_INSERTELT)
                    return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
                if (in->value_id == fn->return_value_id &&
                    in->type_id == fn->ret_type)
                    ret_found = 1;
            }
            if (!ret_found) return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        } else {
            if (fn->param_count != 0u || inputs->operand_count != 0u ||
                fn->inst_count != 0u)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (outputs->operand_count != 1u || outputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_vertex_output(&g, outputs->operands[0]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        }
    } else { /* fragment */
        const int fragment_struct_zero =
            fn->param_count == 0u && fn->inst_count == 0u &&
            gw_type_is_packed_color_struct(mod, fn->ret_type) &&
            fn->return_const_index < mod->const_count &&
            (*nullarc_sem_module_const(mod, fn->return_const_index)).kind == NVMTL_AIR_SEM_CONST_NULL;
        if (fragment_struct_zero) {
            for (uint32_t i = 0u; i < mod->md_count; i++) g.marked[i] = 1u;
        }
        if (fn->param_count > 4u || inputs->operand_count != fn->param_count)
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        if (fn->param_count == 0u && fn->inst_count == 0u &&
            fn->return_const_index < mod->const_count &&
            gw_type_is_packed_color_struct(mod, fn->ret_type)) {
            if (inputs->operand_count != 0u || fn->return_void ||
                fn->return_type_id != fn->ret_type ||
                (*nullarc_sem_module_const(mod, fn->return_const_index)).kind != NVMTL_AIR_SEM_CONST_NULL)
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        } else if (fn->inst_count == 1u) {
            /* Fragment shader loading a single <4 x float> from a read-only
             * addrspace(1) buffer (e.g. CoreDisplay ColorFill), with optional
             * unused stage-in position/texCoord parameters. */
            const nvmtl_air_sem_inst_t *ld = &fn->insts[0];
            if (ld->kind != NVMTL_AIR_SEM_INST_LOAD ||
                !gw_type_is_vec4f32(mod, ld->type_id) ||
                ld->operand_count != 1u ||
                ld->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
                ld->operands[0].index >= fn->param_count)
                return NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION;
            if (fn->return_void || fn->return_type_id != fn->ret_type ||
                fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                fn->return_value_id != ld->value_id)
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
            const uint32_t buf_param = ld->operands[0].index;
            uint32_t buf_count = 0u;
            for (uint32_t pi = 0u; pi < fn->param_count; pi++) {
                if (inputs->operands[pi] < 0)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                const uint32_t ptype = fn->param_types[pi];
                if (ptype >= mod->type_count)
                    return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                const nvmtl_air_sem_type_t *pt = &mod->types[ptype];
                if (pi == buf_param) {
                    if (pt->kind != NVMTL_AIR_SEM_TYPE_POINTER || pt->addrspace != 1u)
                        return NVMTL_AIR_GATEWAY_GUARD_TYPE;
                    if (!gw_guard_fragment_buffer_desc(&g, inputs->operands[pi], pi))
                        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                    buf_count++;
                } else {
                    if (!gw_guard_fragment_unused_stage_input(&g, inputs->operands[pi], pi))
                        return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                }
            }
            if (buf_count != 1u) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (fn->inst_count != 0u) {
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (frag_interp_arg1) {
            if (!gw_guard_fragment_unused_position(&g, inputs->operands[0]) ||
                !gw_guard_fragment_input_desc(&g, inputs->operands[1], 1u))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (fn->param_count > 1u) {
            return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        } else if (fn->param_count == 1u) {
            if (inputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            const uint32_t ptype = fn->param_types[0];
            if (ptype >= mod->type_count)
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            const nvmtl_air_sem_type_t *pt = &mod->types[ptype];
            if (gw_type_is_vec4f32(mod, ptype)) {
                if (fn->return_void || fn->return_type_id != fn->ret_type ||
                    fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
                    fn->return_value_id != mod->value_count)
                    return NVMTL_AIR_GATEWAY_GUARD_RETURN;
                if (!gw_guard_fragment_input_desc(&g, inputs->operands[0], 0u))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            } else if (pt->kind == NVMTL_AIR_SEM_TYPE_POINTER && pt->addrspace == 1u) {
                if (!gw_guard_fragment_buffer_desc(&g, inputs->operands[0], 0u))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            } else {
                return NVMTL_AIR_GATEWAY_GUARD_TYPE;
            }
        } else if (fragment_struct_zero) {
            if (fn->return_void || fn->return_type_id != fn->ret_type ||
                fn->return_const_index >= mod->const_count ||
                (*nullarc_sem_module_const(mod, fn->return_const_index)).type_id != fn->ret_type ||
                (*nullarc_sem_module_const(mod, fn->return_const_index)).kind != NVMTL_AIR_SEM_CONST_NULL ||
                (*nullarc_sem_module_const(mod, fn->return_const_index)).bits != 0u)
                return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        } else if (fn->return_void || fn->return_type_id != fn->ret_type ||
                   fn->return_const_index == NVMTL_AIR_SEM_NO_INDEX ||
                   fn->return_const_index >= mod->const_count ||
                   !gw_type_is_vec4f32(mod, fn->ret_type) ||
                   !gw_const_is_vec4f32(mod, nullarc_sem_module_const(mod, fn->return_const_index))) {
            return NVMTL_AIR_GATEWAY_GUARD_RETURN;
        }
        if (fragment_struct_zero) {
            const uint32_t want_outs = mod->types[fn->ret_type].field_count;
            if (outputs->operand_count != want_outs || want_outs == 0u || want_outs > 2u)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            for (uint32_t oi = 0u; oi < want_outs; oi++) {
                if (outputs->operands[oi] < 0)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                const nvmtl_air_sem_md_t *om = gw_md_at(&g, outputs->operands[oi]);
                if (!om || om->kind != NVMTL_AIR_SEM_MD_NODE || om->operand_count < 3u ||
                    !gw_md_string_is(gw_md_at(&g, om->operands[0]), "air.render_target"))
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
                int32_t rt_idx = -1;
                if (!gw_md_i32_value(&g, om->operands[1], &rt_idx) || rt_idx < 0 || rt_idx > 7)
                    return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            }
        } else {
            if (outputs->operand_count != 1u || outputs->operands[0] < 0)
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
            if (!gw_guard_fragment_output(&g, outputs->operands[0]))
                return NVMTL_AIR_GATEWAY_GUARD_METADATA;
        }
    }

    /* Mark benign module-level named metadata roots (already name-validated by
     * the decoder, e.g. llvm.module.flags, air.compile_options, air.version)
     * and instruction metadata attachments (tbaa / alias.scope / noalias). */
    for (uint32_t i = 0; i < mod->md_named_ref_count; i++) {
        uint32_t stack[NVMTL_AIR_SEM_MAX_METADATA];
        uint32_t sp = 0u;
        if (mod->md_named_refs[i] < mod->md_count && !g.marked[mod->md_named_refs[i]]) {
            g.marked[mod->md_named_refs[i]] = 1u;
            stack[sp++] = mod->md_named_refs[i];
        }
        while (sp > 0u) {
            const uint32_t cur = stack[--sp];
            const nvmtl_air_sem_md_t *cm = &mod->metadata[cur];
            if (cm->kind == NVMTL_AIR_SEM_MD_NODE) {
                for (uint32_t k = 0; k < cm->operand_count; k++) {
                    const int32_t op = gw_md_op(mod, cm, k);
                    if (op >= 0 && (uint32_t)op < mod->md_count && !g.marked[(uint32_t)op]) {
                        g.marked[(uint32_t)op] = 1u;
                        stack[sp++] = (uint32_t)op;
                    }
                }
            }
        }
    }
    for (uint32_t i = 0; i < mod->md_attachment_count; i++) {
        const nvmtl_air_sem_md_attachment_t *at = &mod->md_attachments[i];
        uint32_t roots[2];
        uint32_t nroots = 0u;
        if (at->metadata_index < mod->md_count)
            roots[nroots++] = at->metadata_index;
        if (at->kind_id < mod->metadata_kind_count &&
            (strcmp(mod->metadata_kind_names[at->kind_id], "tbaa") == 0 ||
             strcmp(mod->metadata_kind_names[at->kind_id], "alias.scope") == 0 ||
             strcmp(mod->metadata_kind_names[at->kind_id], "noalias") == 0) &&
            at->metadata_index + 1u < mod->md_count)
            roots[nroots++] = at->metadata_index + 1u;
        for (uint32_t r = 0; r < nroots; r++) {
            uint32_t stack[NVMTL_AIR_SEM_MAX_METADATA];
            uint32_t sp = 0u;
            if (!g.marked[roots[r]]) {
                g.marked[roots[r]] = 1u;
                stack[sp++] = roots[r];
            }
            while (sp > 0u) {
                const uint32_t cur = stack[--sp];
                const nvmtl_air_sem_md_t *cm = &mod->metadata[cur];
                if (cm->kind == NVMTL_AIR_SEM_MD_NODE) {
                    for (uint32_t k = 0; k < cm->operand_count; k++) {
                        const int32_t op = gw_md_op(mod, cm, k);
                        if (op >= 0 && (uint32_t)op < mod->md_count && !g.marked[(uint32_t)op]) {
                            g.marked[(uint32_t)op] = 1u;
                            stack[sp++] = (uint32_t)op;
                        }
                    }
                }
            }
        }
    }

    /* All metadata records must belong to the reachable demonstrated graph. */
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (!g.marked[i]) return NVMTL_AIR_GATEWAY_GUARD_METADATA;
    }
    return NVMTL_AIR_GATEWAY_GUARD_OK;
}

/* ---- Cached-text structural validation (never invokes the decoder) ---- */

static int gw_line_matches_named_list(const char *p, size_t len, const char *key)
{
    const size_t klen = strlen(key);
    if (len < klen + 8u) return 0;
    if (memcmp(p, key, klen) != 0) return 0;
    if (p[klen] != ' ' || p[klen + 1u] != '=' || p[klen + 2u] != ' ' ||
        p[klen + 3u] != '!' || p[klen + 4u] != '{') return 0;
    size_t i = klen + 5u;
    int count = 0;
    for (;;) {
        if (i >= len || p[i] != '!') return 0;
        i++;
        if (i >= len || p[i] < '0' || p[i] > '9') return 0;
        while (i < len && p[i] >= '0' && p[i] <= '9') i++;
        count++;
        if (i + 2u == len && p[i] == '}' && p[i + 1u] == '\n') return count > 0;
        if (i + 2u < len && p[i] == ',' && p[i + 1u] == ' ') {
            i += 2u;
            continue;
        }
        return 0;
    }
}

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

static int gw_take(const char **pp, const char *end, const char *lit)
{
    const size_t n = strlen(lit);
    if ((size_t)(end - *pp) < n || memcmp(*pp, lit, n) != 0) return 0;
    *pp += n;
    return 1;
}

static int gw_take_vreg(const char **pp, const char *end)
{
    const char *p = *pp;
    if (p >= end || *p != '%') return 0;
    p++;
    if (p >= end || *p < '0' || *p > '9') return 0;
    while (p < end && *p >= '0' && *p <= '9') p++;
    if (p < end && *p >= 'A' && *p <= 'Z') return 0;
    *pp = p;
    return 1;
}

static int gw_take_i32_lit(const char **pp, const char *end)
{
    const char *p = *pp;
    if (p < end && *p == '-') p++;
    if (p >= end || *p < '0' || *p > '9') return 0;
    while (p < end && *p >= '0' && *p <= '9') p++;
    *pp = p;
    return 1;
}

static int gw_take_align_opt(const char **pp, const char *end)
{
    const char *p = *pp;
    if ((size_t)(end - p) < 8u || memcmp(p, ", align ", 8u) != 0) return 1;
    p += 8u;
    if (p >= end || *p < '0' || *p > '9') return 0;
    uint32_t v = 0u;
    while (p < end && *p >= '0' && *p <= '9') {
        const uint32_t d = (uint32_t)(*p - '0');
        if (v > 100000u) return 0;
        v = v * 10u + d;
        p++;
    }
    if (v == 0u || (v & (v - 1u)) != 0u) return 0;
    *pp = p;
    return 1;
}

/* Validate one canonical Item 319 compute instruction line (including the
 * trailing '\n'). Recognises only the exact GEP/CAST/LOAD/ADD/STORE subset
 * printed by nvmtl_air_decode_to_text(). */
static int gw_validate_compute_inst_line(const char *p, size_t llen,
                                         uint32_t *out_kind)
{
    const char *end = p + llen;
    if (llen < 4u || p[0] != ' ' || p[1] != ' ') return 0;
    const char *q = p + 2u;
    if (gw_take(&q, end, "store ")) {
        if (gw_take(&q, end, "volatile ")) { /* optional */ }
        if (!gw_take(&q, end, "i32 ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (!gw_take(&q, end, ", ptr addrspace(1) ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (!gw_take_align_opt(&q, end)) return 0;
        if (q != end - 1 || *q != '\n') return 0;
        if (out_kind) *out_kind = NVMTL_AIR_SEM_INST_STORE;
        return 1;
    }
    if (!gw_take_vreg(&q, end)) return 0;
    if (!gw_take(&q, end, " = ")) return 0;
    if (gw_take(&q, end, "zext ") || gw_take(&q, end, "sext ")) {
        if (!gw_take(&q, end, "i32 ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (!gw_take(&q, end, " to i64\n")) return 0;
        if (q != end) return 0;
        if (out_kind) *out_kind = NVMTL_AIR_SEM_INST_CAST;
        return 1;
    }
    if (gw_take(&q, end, "getelementptr ")) {
        if (gw_take(&q, end, "inbounds ")) { /* optional */ }
        if (gw_take(&q, end, "nuw ")) { /* optional */ }
        if (!gw_take(&q, end, "i32, ptr addrspace(1) ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (!gw_take(&q, end, ", i64 ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (q != end - 1 || *q != '\n') return 0;
        if (out_kind) *out_kind = NVMTL_AIR_SEM_INST_GEP;
        return 1;
    }
    if (gw_take(&q, end, "load ")) {
        if (gw_take(&q, end, "volatile ")) { /* optional */ }
        if (!gw_take(&q, end, "i32, ptr addrspace(1) ")) return 0;
        if (!gw_take_vreg(&q, end)) return 0;
        if (!gw_take_align_opt(&q, end)) return 0;
        if (q != end - 1 || *q != '\n') return 0;
        if (out_kind) *out_kind = NVMTL_AIR_SEM_INST_LOAD;
        return 1;
    }
    if (gw_take(&q, end, "add ") || gw_take(&q, end, "mul ")) {
        const int is_mul = (q - p >= 4 && memcmp(q - 4, "mul ", 4) == 0);
        if (gw_take(&q, end, "nuw ")) { /* optional */ }
        if (gw_take(&q, end, "nsw ")) { /* optional */ }
        if (!gw_take(&q, end, "i32 ")) return 0;
        if (!gw_take_vreg(&q, end) && !gw_take_i32_lit(&q, end)) return 0;
        if (!gw_take(&q, end, ", ")) return 0;
        if (!gw_take_vreg(&q, end) && !gw_take_i32_lit(&q, end)) return 0;
        if (q != end - 1 || *q != '\n') return 0;
        if (out_kind) *out_kind = is_mul ? NVMTL_AIR_SEM_INST_MUL : NVMTL_AIR_SEM_INST_ADD;
        return 1;
    }
    return 0;
}

static int gw_compute_param_signature(const nvmtl_air_gateway_compute_t *s,
                                      char *out, size_t cap)
{
    size_t off = 0u;
    char types[NVMTL_AIR_SEM_MAX_PARAMS];
    for (uint32_t i = 0; i < s->param_count; i++) types[i] = 0;
    for (uint32_t i = 0; i < s->n_buffers; i++) {
        if (s->buffer_param_index[i] >= s->param_count) return 0;
        types[s->buffer_param_index[i]] = 'p';
    }
    for (uint32_t i = 0; i < s->n_scalars; i++) {
        if (s->scalar_param_index[i] >= s->param_count) return 0;
        types[s->scalar_param_index[i]] = 'i';
    }
    if (s->has_thread_position) {
        if (s->thread_position_param_index >= s->param_count) return 0;
        types[s->thread_position_param_index] = 'i';
    }
    out[0] = 0;
    for (uint32_t i = 0; i < s->param_count; i++) {
        const char *t = types[i] == 'p' ? "ptr addrspace(1) %" :
                        types[i] == 'i' ? "i32 %" : NULL;
        if (!t) return 0;
        const int w = snprintf(out + off, cap - off, "%s%s%u%s",
                               i ? ", " : "", t, i,
                               i + 1u == s->param_count ? ") {\n" : "");
        if (w <= 0 || (size_t)w >= cap - off) return 0;
        off += (size_t)w;
    }
    if (s->param_count == 0u) {
        const int w = snprintf(out, cap, ") {\n");
        if (w <= 0 || (size_t)w >= cap) return 0;
    }
    return 1;
}

static int gw_line_has(const char *p, size_t llen, const char *needle)
{
    const size_t n = strlen(needle);
    if (n == 0u || llen < n) return 0;
    for (size_t i = 0; i + n <= llen; i++)
        if (memcmp(p + i, needle, n) == 0) return 1;
    return 0;
}

static int gw_validate_vertex_vbo_step(const char *p, size_t llen, int step)
{
    static const char *const lines[4] = {
        "  %2 = zext i32 %1 to i64\n",
        "  %3 = getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64 %2\n",
        "  %4 = load <4 x float>, ptr addrspace(1) %3, align 16\n",
        "  ret <4 x float> %4\n",
    };
    if (step < 0 || step >= 4) return 0;
    const size_t want = strlen(lines[step]);
    return llen == want && memcmp(p, lines[step], want) == 0;
}

/* Item 327 interpolated vertex-color VS: exact canonical decoded instruction
 * sequence; step 7 (the struct return) is counted as the function ret line. */
static int gw_validate_vertex_interp_step(const char *p, size_t llen, int step)
{
    static const char *const lines[8] = {
        "  %2 = zext i32 %1 to i64\n",
        "  %3 = getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 0\n",
        "  %4 = load <4 x float>, ptr addrspace(1) %3, align 16\n",
        "  %5 = getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 1\n",
        "  %6 = load <4 x float>, ptr addrspace(1) %5, align 16\n",
        "  %7 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %4, i32 0\n",
        "  %8 = insertvalue <{ <4 x float>, <4 x float> }> %7, <4 x float> %6, i32 1\n",
        "  ret <{ <4 x float>, <4 x float> }> %8\n",
    };
    if (step < 0 || step >= 8) return 0;
    const size_t want = strlen(lines[step]);
    return llen == want && memcmp(p, lines[step], want) == 0;
}

static int gw_take_md_ref(const char **p, const char *end, uint32_t *id)
{
    if (!gw_take(p, end, "!") || *p == end || **p < '0' || **p > '9') return 0;
    uint32_t n = 0u;
    do {
        n = 10u * n + (uint32_t)(**p - '0');
        ++*p;
        if (n >= NVMTL_AIR_SEM_MAX_METADATA) return 0;
    } while (*p < end && **p >= '0' && **p <= '9');
    *id = n;
    return 1;
}

enum gw_direct_type {
    GW_DIRECT_VERTEX_INDEX, GW_DIRECT_FLOAT, GW_DIRECT_FLOAT2, GW_DIRECT_FLOAT4,
    GW_DIRECT_FLOAT_PTR, GW_DIRECT_FLOAT4_PTR, GW_DIRECT_POSITION, GW_DIRECT_RESULT
};

typedef struct {
    enum gw_direct_type type;
    unsigned lanes;
} gw_direct_value_t;

typedef struct {
    gw_direct_value_t values[4u + GW_DIRECT_VS_MAX_INSTRUCTIONS];
    uint32_t first;
    uint32_t next;
    uint32_t read_buffers;
    int phase; /* 0: before entry, 1: instructions, 2: returned, 3: closed */
} gw_direct_vertex_t;

static int gw_take_direct_number(const char **p, const char *end, uint32_t max, uint32_t *out)
{
    if (*p == end || **p < '0' || **p > '9') return 0;
    uint32_t n = 0u;
    do {
        n = n * 10u + (uint32_t)(**p - '0');
        if (n > max) return 0;
        ++*p;
    } while (*p < end && **p >= '0' && **p <= '9');
    *out = n;
    return 1;
}

/* Apply the graphics buffer binding and count bounds to canonical cache text. */
static int gw_validate_graphics_buffer_location(const char *p, const char *end)
{
    uint32_t value;
    if (!gw_take(&p, end, "i32 ") || !gw_take_i32_lit(&p, end) ||
        !gw_take(&p, end, ", !\"air.buffer\", ")) return 1;
    if (gw_take(&p, end, "!\"air.buffer_size\", i32 ") &&
        (!gw_take_i32_lit(&p, end) || !gw_take(&p, end, ", "))) return 0;
    return gw_take(&p, end, "!\"air.location_index\", i32 ") &&
           gw_take_direct_number(&p, end, GW_MAX_GRAPHICS_BUFFER_BINDING, &value) &&
           gw_take(&p, end, ", i32 1, ");
}

static int gw_direct_ref(const char **p, const char *end, const gw_direct_vertex_t *vs,
                         enum gw_direct_type type, unsigned *lanes)
{
    uint32_t id;
    if (!gw_take(p, end, "%") || !gw_take_direct_number(p, end, vs->next - 1u, &id) ||
        id < vs->first || vs->values[id].type != type) return 0;
    *lanes = vs->values[id].lanes;
    return 1;
}

#define GW_DIRECT_VERTEX_RETURN "<{ <4 x float>, <2 x float> }>"
#define GW_DIRECT_VERTEX_PARAMS "ptr addrspace(1) %0, ptr addrspace(1) %1, ptr addrspace(1) %2, i32 %3)"
#define GW_ATTRIBUTE_VERTEX_RETURN "<{ <4 x float>, <4 x float> }>"
#define GW_ATTRIBUTE_VERTEX_PARAMS "<4 x float> %0, <2 x float> %1, ptr addrspace(2) %2)"

/* The only memory operations read aligned columns of the 64-byte matrix. */
static int gw_validate_attribute_vertex_line(const char *p, const char *end,
                                             gw_direct_vertex_t *vs)
{
    if (vs->phase != 1 || !gw_take(&p, end, "  ")) return 0;
    unsigned lanes;
    if (gw_take(&p, end, "ret " GW_ATTRIBUTE_VERTEX_RETURN " ")) {
        if (!vs->read_buffers || !gw_direct_ref(&p, end, vs, GW_DIRECT_RESULT, &lanes) ||
            !gw_take(&p, end, "\n") || p != end) return 0;
        vs->phase = 2;
        return 1;
    }
    uint32_t id, column;
    if (vs->next - vs->first >= NVMTL_AIR_SEM_MAX_INSTRS ||
        !gw_take(&p, end, "%") || !gw_take_direct_number(&p, end, vs->next, &id) ||
        id != vs->next || !gw_take(&p, end, " = ")) return 0;
    enum gw_direct_type type;
    if (gw_take(&p, end, "getelementptr inbounds { [4 x <4 x float>] }, ptr addrspace(2) %2, i64 0, i32 0, i64 ")) {
        if (!gw_take_direct_number(&p, end, 3u, &column)) return 0;
        type = GW_DIRECT_FLOAT4_PTR;
    } else if (gw_take(&p, end, "load <4 x float>, ptr addrspace(2) ")) {
        if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4_PTR, &lanes) ||
            !gw_take(&p, end, ", align 16")) return 0;
        vs->read_buffers = 1u;
        type = GW_DIRECT_FLOAT4;
    } else if (gw_take(&p, end, "shufflevector <2 x float> %1, <2 x float> ")) {
        if ((!gw_take(&p, end, "undef") && !gw_take(&p, end, "poison")) ||
            !gw_take(&p, end, ", <4 x i32> ") ||
            (!gw_take(&p, end, "zeroinitializer") &&
             !gw_take(&p, end, "<i32 1, i32 1, i32 1, i32 1>"))) return 0;
        type = GW_DIRECT_FLOAT4;
    } else if (gw_take(&p, end, "fmul ") || gw_take(&p, end, "fadd ")) {
        (void)gw_take(&p, end, "fast ");
        if (!gw_take(&p, end, "<4 x float> ") || !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &lanes) ||
            !gw_take(&p, end, ", ") || !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &lanes)) return 0;
        type = GW_DIRECT_FLOAT4;
    } else if (gw_take(&p, end, "insertvalue " GW_ATTRIBUTE_VERTEX_RETURN " ")) {
        if (gw_take(&p, end, "undef, <4 x float> ")) {
            if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &lanes) ||
                !gw_take(&p, end, ", i32 0")) return 0;
            type = GW_DIRECT_POSITION;
        } else {
            if (!gw_direct_ref(&p, end, vs, GW_DIRECT_POSITION, &lanes) ||
                !gw_take(&p, end, ", <4 x float> %0, i32 1")) return 0;
            type = GW_DIRECT_RESULT;
        }
    } else {
        return 0;
    }
    if (!gw_take(&p, end, "\n") || p != end) return 0;
    vs->values[vs->next++] = (gw_direct_value_t){.type = type};
    return 1;
}

static int gw_validate_direct_vertex_line(const char *p, const char *end, gw_direct_vertex_t *vs)
{
    if (vs->phase != 1 || !gw_take(&p, end, "  ")) return 0;
    gw_direct_value_t value = {0};
    uint32_t id, index;
    unsigned a, b;
    if (gw_take(&p, end, "ret " GW_DIRECT_VERTEX_RETURN " ")) {
        if (!gw_direct_ref(&p, end, vs, GW_DIRECT_RESULT, &a) ||
            vs->read_buffers != 7u || !gw_take(&p, end, "\n") || p != end) return 0;
        vs->phase = 2;
        return 1;
    }
    if (vs->next >= sizeof vs->values / sizeof vs->values[0] ||
        !gw_take(&p, end, "%") || !gw_take_direct_number(&p, end, vs->next, &id) ||
        id != vs->next || !gw_take(&p, end, " = ")) return 0;
    if (gw_take(&p, end, "zext i32 %3 to i64")) {
        value.type = GW_DIRECT_VERTEX_INDEX;
    } else if (gw_take(&p, end, "getelementptr inbounds [2 x float], ptr addrspace(1) %")) {
        if (!gw_take_direct_number(&p, end, 1u, &index) || !gw_take(&p, end, ", i64 ") ||
            !gw_direct_ref(&p, end, vs, GW_DIRECT_VERTEX_INDEX, &a) ||
            !gw_take(&p, end, ", i64 ") || !gw_take_direct_number(&p, end, 1u, &id)) return 0;
        value.type = GW_DIRECT_FLOAT_PTR;
        value.lanes = 1u << index; /* Track the originating address slot. */
    } else if (gw_take(&p, end, "getelementptr inbounds { [4 x <4 x float>] }, ptr addrspace(1) %2, i64 0, i32 0, i64 ")) {
        if (!gw_take_direct_number(&p, end, 3u, &index)) return 0;
        value.type = GW_DIRECT_FLOAT4_PTR;
        value.lanes = 4u;
    } else if (gw_take(&p, end, "load float, ptr addrspace(1) ")) {
        if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT_PTR, &a) ||
            !gw_take(&p, end, ", align 4")) return 0;
        vs->read_buffers |= a;
        value = (gw_direct_value_t){GW_DIRECT_FLOAT, 1u};
    } else if (gw_take(&p, end, "load <4 x float>, ptr addrspace(1) ")) {
        if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4_PTR, &a) ||
            !gw_take(&p, end, ", align 16")) return 0;
        vs->read_buffers |= a;
        value = (gw_direct_value_t){GW_DIRECT_FLOAT4, 15u};
    } else if (gw_take(&p, end, "insertelement ")) {
        const int vec2 = gw_take(&p, end, "<2 x float> ");
        if (!vec2 && !gw_take(&p, end, "<4 x float> ")) return 0;
        value.type = vec2 ? GW_DIRECT_FLOAT2 : GW_DIRECT_FLOAT4;
        if (!gw_take(&p, end, "undef") && !gw_take(&p, end, "poison") &&
            !gw_direct_ref(&p, end, vs, value.type, &value.lanes)) return 0;
        if (!gw_take(&p, end, ", float ") || !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT, &a) ||
            (!gw_take(&p, end, ", i64 ") && !gw_take(&p, end, ", i32 ")) ||
            !gw_take_direct_number(&p, end, vec2 ? 1u : 3u, &index)) return 0;
        value.lanes |= 1u << index;
    } else if (gw_take(&p, end, "shufflevector <4 x float> ")) {
        if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &a) || (a & 1u) == 0u ||
            !gw_take(&p, end, ", <4 x float> poison, <4 x i32> zeroinitializer")) return 0;
        value = (gw_direct_value_t){GW_DIRECT_FLOAT4, 15u};
    } else if (gw_take(&p, end, "fadd ") || gw_take(&p, end, "fmul ")) {
        (void)gw_take(&p, end, "fast ");
        if (!gw_take(&p, end, "<4 x float> ") || !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &a) ||
            !gw_take(&p, end, ", ") || !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &b) ||
            (a & b) != 15u) return 0;
        value = (gw_direct_value_t){GW_DIRECT_FLOAT4, 15u};
    } else if (gw_take(&p, end, "insertvalue " GW_DIRECT_VERTEX_RETURN " ")) {
        if (gw_take(&p, end, "undef, <4 x float> ")) {
            if (!gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT4, &a) || a != 15u ||
                !gw_take(&p, end, ", i32 0")) return 0;
            value.type = GW_DIRECT_POSITION;
        } else {
            if (!gw_direct_ref(&p, end, vs, GW_DIRECT_POSITION, &a) ||
                !gw_take(&p, end, ", <2 x float> ") ||
                !gw_direct_ref(&p, end, vs, GW_DIRECT_FLOAT2, &b) || b != 3u ||
                !gw_take(&p, end, ", i32 1")) return 0;
            value.type = GW_DIRECT_RESULT;
        }
    } else {
        return 0;
    }
    if (!gw_take(&p, end, "\n") || p != end) return 0;
    vs->values[vs->next++] = value;
    return 1;
}

static const char *gw_find_md_node(const char *text, size_t len, uint32_t id,
                                   const char **end)
{
    const char *node = NULL;
    for (const char *p = text; p < text + len;) {
        const char *line_end = memchr(p, '\n', (size_t)(text + len - p));
        if (!line_end) return NULL;
        const char *q = p;
        uint32_t found;
        if (gw_take_md_ref(&q, line_end, &found) && found == id) {
            if (node || !gw_take(&q, line_end, " = !{")) return NULL;
            node = q;
            *end = line_end;
        }
        p = line_end + 1;
    }
    return node;
}

static int gw_take_md_arg_name(const char **p, const char *end, char name[64])
{
    if (!gw_take(p, end, "!\"")) return 0;
    const char *quote = memchr(*p, '"', (size_t)(end - *p));
    if (!quote || quote - *p >= 64) return 0;
    const size_t len = (size_t)(quote - *p);
    memcpy(name, *p, len);
    name[len] = 0;
    *p = quote + 1;
    return gw_is_bare_name(name, 63u);
}

static int gw_direct_md_list(const char *text, size_t len, uint32_t id,
                             uint32_t *ids, size_t count)
{
    const char *end;
    const char *p = gw_find_md_node(text, len, id, &end);
    if (!p) return 0;
    for (size_t i = 0; i < count; i++)
        if ((i != 0u && !gw_take(&p, end, ", ")) || !gw_take_md_ref(&p, end, &ids[i]))
            return 0;
    return gw_take(&p, end, "}") && p == end;
}

static int gw_validate_vertex_metadata(const char *text, size_t len, const char *entry,
                                       uint32_t root, int attributes)
{
    const char *end;
    const char *p = gw_find_md_node(text, len, root, &end);
    uint32_t outputs, inputs, out[2], in[4];
    if (!p || !gw_take(&p, end, "ptr @") || !gw_take(&p, end, entry) ||
        !gw_take(&p, end, ", ") || !gw_take_md_ref(&p, end, &outputs) ||
        !gw_take(&p, end, ", ") || !gw_take_md_ref(&p, end, &inputs) ||
        !gw_take(&p, end, "}") || p != end ||
        !gw_direct_md_list(text, len, outputs, out, 2u) ||
        !gw_direct_md_list(text, len, inputs, in, attributes ? 3u : 4u)) return 0;

    static const char typed[] = "!\"air.arg_type_name\", ";
    static const char named[] = ", !\"air.arg_name\", ";
    char name[64];
    p = gw_find_md_node(text, len, out[0], &end);
    if (!p || !gw_take(&p, end, "!\"air.position\", ") || !gw_take(&p, end, typed) ||
        !gw_take(&p, end, "!\"float4\"") || !gw_take(&p, end, named) ||
        !gw_take_md_arg_name(&p, end, name) || !gw_take(&p, end, "}") || p != end) return 0;

    p = gw_find_md_node(text, len, out[1], &end);
    if (attributes) {
        if (!p || !gw_take(&p, end, "!\"air.vertex_output\", !\"")) return 0;
        const char *key = p;
        const char *quote = memchr(key, '"', (size_t)(end - key));
        char expected[96];
        if (!quote) return 0;
        p = quote + 1;
        if (!gw_take(&p, end, ", ") || !gw_take(&p, end, typed) ||
            !gw_take(&p, end, "!\"float4\"") || !gw_take(&p, end, named) ||
            !gw_take_md_arg_name(&p, end, name) || !gw_take(&p, end, "}") || p != end ||
            !gw_format_fragment_input_key(expected, name) ||
            strlen(expected) != (size_t)(quote - key) || memcmp(key, expected, strlen(expected)) != 0)
            return 0;
        static const char *const input_prefix[3] = {
            "i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
            "!\"air.arg_type_name\", !\"float4\"",
            "i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, i32 1, "
            "!\"air.arg_type_name\", !\"float2\"",
            "i32 2, !\"air.buffer\", !\"air.buffer_size\", i32 64, !\"air.location_index\", i32 1, i32 1, "
            "!\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 64, "
            "!\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"float4x4\"",
        };
        for (uint32_t i = 0; i < 3u; i++) {
            p = gw_find_md_node(text, len, in[i], &end);
            if (!p || !gw_take(&p, end, input_prefix[i]) || !gw_take(&p, end, named) ||
                !gw_take_md_arg_name(&p, end, name) || !gw_take(&p, end, "}") || p != end) return 0;
        }
        return 1;
    }
    if (!p || !gw_take(&p, end, "!\"air.vertex_output\", !\"user(")) return 0;
    const char *close = memchr(p, ')', (size_t)(end - p));
    if (!close || close == p || close - p >= (ptrdiff_t)sizeof name) return 0;
    memcpy(name, p, (size_t)(close - p));
    name[close - p] = 0;
    p = close;
    if (!gw_is_bare_name(name, sizeof name - 1u) || !gw_take(&p, end, ")\", ") ||
        !gw_take(&p, end, typed) || !gw_take(&p, end, "!\"float2\"") || !gw_take(&p, end, named) ||
        !gw_take_md_arg_name(&p, end, name) || !gw_take(&p, end, "}") || p != end) return 0;

    for (uint32_t i = 0; i < 3u; i++) {
        char prefix[96];
        const int matrix = i == 2u;
        const int n = snprintf(prefix, sizeof prefix,
                               "i32 %u, !\"air.buffer\", %s!\"air.location_index\", i32 %u, i32 1, ",
                               i, matrix ? "!\"air.buffer_size\", i32 64, " : "", i);
        const char *layout = matrix ? "i32 64, !\"air.arg_type_align_size\", i32 16, "
                                    : "i32 8, !\"air.arg_type_align_size\", i32 4, ";
        p = gw_find_md_node(text, len, in[i], &end);
        if (!p || n <= 0 || (size_t)n >= sizeof prefix || !gw_take(&p, end, prefix) ||
            !gw_take(&p, end, "!\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", ") ||
            !gw_take(&p, end, layout) || !gw_take(&p, end, typed) ||
            !gw_take(&p, end, matrix ? "!\"float4x4\"" : "!\"packed_float2\"") ||
            !gw_take(&p, end, named) || !gw_take_md_arg_name(&p, end, name) ||
            !gw_take(&p, end, "}") || p != end) return 0;
    }
    p = gw_find_md_node(text, len, in[3], &end);
    return p && gw_take(&p, end, "i32 3, !\"air.vertex_id\", ") && gw_take(&p, end, typed) &&
           gw_take(&p, end, "!\"uint\"") && gw_take(&p, end, named) &&
           gw_take_md_arg_name(&p, end, name) && gw_take(&p, end, "}") && p == end;
}

static int gw_vertex_definition(const char *p, const char *end, const char *entry, int attributes)
{
    if (!gw_take(&p, end, "define ")) return 0;
    (void)gw_take(&p, end, "internal " );
    return gw_take(&p, end, attributes ? GW_ATTRIBUTE_VERTEX_RETURN " @" : GW_DIRECT_VERTEX_RETURN " @") &&
           gw_take(&p, end, entry) &&
           gw_take(&p, end, attributes ? "(" GW_ATTRIBUTE_VERTEX_PARAMS : "(" GW_DIRECT_VERTEX_PARAMS) &&
           (gw_take(&p, end, " {\n") || gw_take(&p, end, " local_unnamed_addr {\n")) && p == end;
}

/* Select the source-backed cache check using only a bounded signature match.
 * The match itself never admits cached text. */
static int gw_readonly_vertex_text_signature(const char *text, size_t len, const char *entry)
{
    const char *end = text + len;
    for (const char *p = text; p < end;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) return 0;
        const char *q = p;
        p = nl + 1;
        if (!gw_take(&q, nl, "define ")) continue;
        (void)gw_take(&q, nl, "internal ");
        int aggregate = 0;
        if (!gw_take(&q, nl, "<4 x float> @")) {
            aggregate = 1;
            if (!gw_take(&q, nl, "<{ <4 x float>, ") ||
                (!gw_take(&q, nl, "<2 x float> }> @") && !gw_take(&q, nl, "<3 x float> }> @"))) return 0;
        }
        if (!gw_take(&q, nl, entry) || !gw_take(&q, nl, "(ptr addrspace(2) %0, ")) return 0;
        return (aggregate ? gw_take(&q, nl, "ptr addrspace(2) %1, i32 %2)") :
                            gw_take(&q, nl, "i32 %1)")) &&
               (gw_take(&q, nl, " {") || gw_take(&q, nl, " local_unnamed_addr {")) && q == nl;
    }
    return 0;
}

/* Follow the selected fragment entry on the cold and warm paths. In this
 * form no-perspective is allowed only on the unread position descriptor. */
static int gw_validate_fragment_position_text(const char *text, size_t len,
                                              const char *entry_name, uint32_t root)
{
    const char *end;
    const char *p = gw_find_md_node(text, len, root, &end);
    uint32_t outputs, inputs, rt, position, varying;
    if (!p || !gw_take(&p, end, "ptr @") || !gw_take(&p, end, entry_name) ||
        !gw_take(&p, end, ", ") || !gw_take_md_ref(&p, end, &outputs) ||
        !gw_take(&p, end, ", ") || !gw_take_md_ref(&p, end, &inputs) ||
        !gw_take(&p, end, "}") || p != end) return 0;

    p = gw_find_md_node(text, len, outputs, &end);
    if (!p || !gw_take_md_ref(&p, end, &rt) || !gw_take(&p, end, "}") || p != end) return 0;
    p = gw_find_md_node(text, len, rt, &end);
    if (!p || !gw_take(&p, end, "!\"air.render_target\", i32 0, ")) return 0;
    (void)gw_take(&p, end, "i32 0, "); /* Older AIR omits the second index. */
    if (!gw_take(&p, end, "!\"air.arg_type_name\", !\"float4\"}") || p != end) return 0;

    p = gw_find_md_node(text, len, inputs, &end);
    if (!p || !gw_take_md_ref(&p, end, &position) || !gw_take(&p, end, ", ") ||
        !gw_take_md_ref(&p, end, &varying) || !gw_take(&p, end, "}") || p != end) return 0;
    char name[64];
    p = gw_find_md_node(text, len, position, &end);
    if (!p || !gw_take(&p, end, "i32 0, !\"air.position\", !\"air.center\", !\"air.no_perspective\", "
                               "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", ") ||
        !gw_take_md_arg_name(&p, end, name) ||
        !gw_take(&p, end, ", !\"air.arg_unused\"}") || p != end) return 0;

    p = gw_find_md_node(text, len, varying, &end);
    if (!p || !gw_take(&p, end, "i32 1, !\"air.fragment_input\", !\"")) return 0;
    const char *key = p;
    const char *quote = memchr(p, '"', (size_t)(end - p));
    if (!quote) return 0;
    p = quote + 1;
    char expected_key[96];
    return gw_take(&p, end, ", !\"air.center\", !\"air.perspective\", "
                            "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", ") &&
           gw_take_md_arg_name(&p, end, name) && gw_take(&p, end, "}") && p == end &&
           gw_format_fragment_input_key(expected_key, name) &&
           (size_t)(quote - key) == strlen(expected_key) &&
           memcmp(key, expected_key, (size_t)(quote - key)) == 0;
}

static int gw_decode_static_init(const uint8_t *air, size_t air_size,
                                 nvmtl_air_decode_info_t *info, nvmtl_air_sem_module_t *mod,
                                 nvmtl_air_decode_error_t *err)
{
    nvmtl_air_decode_info_t info1 = {0}, info2 = {0};
    nvmtl_air_decode_error_t err1 = {0}, err2 = {0};
    memset(mod, 0, sizeof *mod);
    const int rc1 = nvmtl_air_fragment_static_init_decode(air, air_size, &info1, mod, &err1);
    if (rc1 == NVMTL_AIR_DECODE_OK) {
        if (info) *info = info1;
        if (err) *err = err1;
        return rc1;
    }
    gw_reset_sem_module(mod);
    /* Track G20-B: every static-init retry may escalate once to the bounded
     * scalable-CFG + local-constant-GEP decoder mode (the real wrappers
     * declare more than 12 basic blocks and local constant GEPs). */
    const int rc2 = nvmtl_air_fragment_static_init_decode_ex(
        air, air_size, GW_SEM_FLAG_SCALABLE_CFG | GW_SEM_FLAG_LOCAL_CONST_GEP,
        &info2, mod, &err2);
    if (rc2 == NVMTL_AIR_DECODE_OK) {
        if (info) *info = info2;
        if (err) *err = err2;
        return rc2;
    }
    gw_reset_sem_module(mod);
    /* Report the attempt that progressed further: a non-limit first failure
     * keeps its own diagnostic, otherwise the scalable retry's. */
    if (rc1 != NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT) {
        if (info) *info = info1;
        if (err) *err = err1;
        return rc1;
    }
    if (info) *info = info2;
    if (err) *err = err2;
    return rc2;
}

/* Fresh static-init decode attempt after the regular graphics decode failed.
 * Accepts only a module that decoded with has_static_init set and matches the
 * requested gateway stage (0 = either vertex or fragment for auto mode). */
static int gw_decode_static_init_retry(const uint8_t *air, size_t air_size,
                                       uint32_t want_stage, uint32_t options,
                                       nvmtl_air_sem_module_t *mod,
                                       nvmtl_air_gateway_diag_t *d)
{
    if (options != 0u) return 0;
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    gw_reset_sem_module(mod);
    const int rc = gw_decode_static_init(air, air_size, &info, mod, &err);
    const int stage_ok = want_stage == 0u
        ? (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX ||
           mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT)
        : (want_stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
               ? mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX
               : mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT);
    if (rc == NVMTL_AIR_DECODE_OK && mod->has_static_init && stage_ok) {
        if (d) {
            d->decode_status = rc;
            d->decode_block_id = err.block_id;
            d->decode_record_code = err.record_code;
            d->decode_byte_offset = err.byte_offset;
        }
        return 1;
    }
    gw_reset_sem_module(mod);
    return 0;
}

static size_t gw_static_init_text(const nvmtl_air_sem_module_t *mod, char *text, size_t cap,
                                  nvmtl_air_decode_error_t *err)
{
    static const char prefix[] = NVMTL_AIR_NVSC_STATIC_INIT "\n";
    const size_t prefix_len = sizeof prefix - 1u;
    size_t body_len = 0u;
    if (!mod->has_static_init || cap <= prefix_len) return 0u;
    if (mod->scalable_cfg) {
        /* The cache revalidates the marker against the source module. The
         * body enters the compiler only after binding function constants. */
        memcpy(text, prefix, sizeof prefix);
        return prefix_len;
    }
    if (nvmtl_air_decode_to_text(mod, text + prefix_len, cap - prefix_len, &body_len, err) !=
            NVMTL_AIR_DECODE_OK || !body_len) return 0u;
    memcpy(text, prefix, prefix_len);
    return prefix_len + body_len;
}

static int gw_text_bytes_valid(const uint8_t *text, size_t len);

static int gw_specialize_fragment_specs(const uint8_t *air, size_t air_size,
                                        const nvmtl_air_static_spec_t *specs,
                                        uint32_t count,
                                        nvmtl_air_gateway_result_t *result)
{
    if (!air || (count && !specs) || count > NVMTL_AIR_STATIC_MAX_SPECS || !result ||
        (result->stage != NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
         result->stage != NVMTL_AIR_GATEWAY_STAGE_VERTEX) ||
        !nvmtl_air_nvsc_has_static_init(result->text, result->text_len))
        return NVMTL_AIR_GATEWAY_ERR_ARG;

    nvmtl_air_sem_module_t *mod = gw_alloc_sem_module();
    char *text = malloc(NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES + 1u);
    int rc = NVMTL_AIR_GATEWAY_ERR_INTERNAL;
    if (mod && text) {
        nvmtl_air_decode_info_t info = {0};
        nvmtl_air_decode_error_t err = {0};
        const char *prefix = "";
        if (result->stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
            prefix = strcmp(result->entry_name, "fixed_frag_lpf_cpf") == 0
                ? NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR "\n"
                : NVMTL_AIR_NVSC_SAMPLE_BOUND "\n";
        }
        const size_t prefix_len = strlen(prefix);
        size_t body_len = 0u;
        rc = NVMTL_AIR_GATEWAY_ERR_GUARD;
        if (gw_decode_static_init(air, air_size, &info, mod, &err) == NVMTL_AIR_DECODE_OK &&
            gw_guard_module(mod, result->stage, result->entry_name, 0u, NULL) == NVMTL_AIR_GATEWAY_GUARD_OK) {
            mod->static_specs = specs;
            mod->static_spec_count = (uint8_t)count;
            if (nvmtl_air_decode_to_text(mod, text + prefix_len,
                    NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES + 1u - prefix_len, &body_len, &err) == NVMTL_AIR_DECODE_OK &&
                body_len > 0u &&
                body_len <= NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES - prefix_len &&
                gw_text_bytes_valid((const uint8_t *)(text + prefix_len), body_len))
                rc = NVMTL_AIR_GATEWAY_OK;
        }
        if (rc == NVMTL_AIR_GATEWAY_OK) {
            memcpy(text, prefix, prefix_len);
            free(result->text);
            result->text = text;
            result->text_len = prefix_len + body_len;
            gw_sha256((const uint8_t *)text, result->text_len, result->text_sha256);
            text = NULL;
        }
    }
    free(text);
    gw_free_sem_module(mod);
    return rc;
}

int nvmtl_air_gateway_specialize_fragment(const uint8_t *air, size_t air_size,
                                          const uint32_t *indices, const uint32_t *values,
                                          uint32_t count, nvmtl_air_gateway_result_t *result)
{
    if (!indices || !values || !count || count > NVMTL_AIR_STATIC_MAX_SPECS)
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    nvmtl_air_static_spec_t specs[NVMTL_AIR_STATIC_MAX_SPECS];
    memset(specs, 0, (size_t)count * sizeof *specs);
    for (uint32_t i = 0u; i < count; i++) {
        specs[i].index = indices[i];
        specs[i].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
        specs[i].byte_size = sizeof values[i];
        memcpy(specs[i].value, &values[i], sizeof values[i]);
    }
    return gw_specialize_fragment_specs(air, air_size, specs, count, result);
}

int nvmtl_air_gateway_specialize_fragment_fc(
    const uint8_t *air, size_t air_size,
    const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t count,
    nvmtl_air_gateway_result_t *result)
{
    if (count > NVMTL_AIR_STATIC_MAX_SPECS || (count && !fc_specs))
        return NVMTL_AIR_GATEWAY_ERR_ARG;
    nvmtl_air_static_spec_t specs[NVMTL_AIR_STATIC_MAX_SPECS];
    memset(specs, 0, (size_t)count * sizeof *specs);
    for (uint32_t i = 0u; i < count; i++) {
        const nullarc_air_nir_fc_spec_t *in = &fc_specs[i];
        if (in->reserved != 0u || in->byte_size == 0u || in->byte_size > sizeof in->value)
            return NVMTL_AIR_GATEWAY_ERR_ARG;
        specs[i].index = in->index;
        specs[i].data_type = in->data_type;
        specs[i].byte_size = in->byte_size;
        memcpy(specs[i].value, in->value, in->byte_size);
    }
    return gw_specialize_fragment_specs(air, air_size, specs, count, result);
}

static int gw_text_bytes_valid(const uint8_t *text, size_t len)
{
    if (!text || len == 0u || len > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES) return 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] < 0x20u || text[i] > 0x7eu) {
            if (text[i] != '\n') return 0;
        }
    }
    return text[len - 1u] == '\n';
}

static int gw_validate_cached_text(const uint8_t *text, size_t len,
                                   uint32_t stage, const char *entry_name,
                                   const nvmtl_air_gateway_compute_t *compute)
{
    if (!gw_stage_supported(stage) || !gw_text_bytes_valid(text, len)) return 0;

    const int buffer_ops = stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE && compute &&
                           compute->present == 1u &&
                           compute->mode == NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS;
    char want_params[320];
    want_params[0] = 0;
    if (buffer_ops) {
        if (!gw_compute_param_signature(compute, want_params, sizeof want_params))
            return 0;
    }

    const char *ret_kw = stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE ? "void" : "<4 x float>";
    const char *struct_ret_kw = "<{ <4 x float>, <4 x float> }>";
    const char *struct1_ret_kw = "<{ <4 x float> }>";
    char want_def[200];
    char want_int[208];
    char want_struct_def[240];
    char want_struct_int[248];
    char want_struct1_def[240];
    char want_struct1_int[248];
    int n = snprintf(want_def, sizeof want_def, "define %s @%s(", ret_kw, entry_name);
    int n2 = snprintf(want_int, sizeof want_int, "define internal %s @%s(", ret_kw, entry_name);
    int ns = snprintf(want_struct_def, sizeof want_struct_def, "define %s @%s(",
                      struct_ret_kw, entry_name);
    int ns2 = snprintf(want_struct_int, sizeof want_struct_int, "define internal %s @%s(",
                       struct_ret_kw, entry_name);
    int ns3 = snprintf(want_struct1_def, sizeof want_struct1_def, "define %s @%s(",
                       struct1_ret_kw, entry_name);
    int ns4 = snprintf(want_struct1_int, sizeof want_struct1_int, "define internal %s @%s(",
                       struct1_ret_kw, entry_name);
    if (n <= 0 || (size_t)n >= sizeof want_def || n2 <= 0 || (size_t)n2 >= sizeof want_int ||
        ns <= 0 || (size_t)ns >= sizeof want_struct_def ||
        ns2 <= 0 || (size_t)ns2 >= sizeof want_struct_int ||
        ns3 <= 0 || (size_t)ns3 >= sizeof want_struct1_def ||
        ns4 <= 0 || (size_t)ns4 >= sizeof want_struct1_int)
        return 0;

    static const char frag_param[] = "ptr addrspace(1) %0) {\n";
    static const char vbo_param[] = "ptr addrspace(1) %0, i32 %1) {\n";
    static const char interp_ps_param[] = "<4 x float> %0) {\n";
    static const char interp_ps_ret[] = "  ret <4 x float> %0\n";
    static const char pos_interp_ps_params[] = "<4 x float> %0, <4 x float> %1";
    static const char pos_interp_ps_ret[] = "  ret <4 x float> %1\n";
    int define_count = 0;
    int helper_defines = 0;
    int helper_lines = 0;
    int in_helper = 0;
    char helper_names[GW_MAX_MODULE_FUNCTIONS][NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u];
    int have_entry = 0;
    int have_ret = 0;
    int have_named = 0;
    int have_load = 0;
    int have_store = 0;
    int vbo_vs = 0;
    int vbo_step = 0;
    int vid_vs = 0;
    int interp_vs = 0;
    int interp_step = 0;
    int direct_vs = 0;
    int attribute_vs = 0;
    gw_direct_vertex_t direct = {0};
    uint32_t vertex_root = NVMTL_AIR_SEM_MAX_METADATA;
    int ps_mode = -1; /* 0 const, 1 const+buffer, 2 interpolated, 3 buffer-load,
                        * 4 struct zero, 5 interpolated with unused position */
    uint32_t fragment_root = NVMTL_AIR_SEM_MAX_METADATA;
    int saw_vo = 0, saw_pos = 0, saw_vid = 0, saw_buf = 0;
    int saw_fi = 0, saw_center = 0, saw_persp = 0, saw_rt = 0, saw_bad_mode = 0;
    size_t pos = 0u;
    while (pos < len) {
        const char *p = (const char *)text + pos;
        const char *nl = memchr(p, '\n', len - pos);
        if (!nl) return 0;
        const size_t llen = (size_t)(nl - p) + 1u;
        /* Track G20-B: bounded helper definition bodies (multi-definition
         * modules). The entry body is still validated line by line below; a
         * helper body is skipped structurally (balanced closing brace, no
         * nested define/metadata lines, bounded total lines). The Stage 3
         * front end enforces its own exact helper parsing/inlining bounds. */
        if (in_helper) {
            if (llen == 2u && p[0] == '}' && p[1] == '\n') {
                in_helper = 0;
            } else {
                if ((p[0] == '!' || (llen >= 7u && memcmp(p, "define ", 7u) == 0)) ||
                    ++helper_lines > 2048)
                    return 0;
            }
            pos += llen;
            continue;
        }
        if (gw_line_has(p, llen, "!\"air.vertex_output\"")) saw_vo = 1;
        if (gw_line_has(p, llen, "!\"air.position\"")) saw_pos = 1;
        if (gw_line_has(p, llen, "!\"air.vertex_id\"")) saw_vid = 1;
        if (gw_line_has(p, llen, "!\"air.buffer\"")) saw_buf = 1;
        if (gw_line_has(p, llen, "!\"air.fragment_input\"")) saw_fi = 1;
        if (gw_line_has(p, llen, "!\"air.center\"")) saw_center = 1;
        if (gw_line_has(p, llen, "!\"air.perspective\"")) saw_persp = 1;
        if (gw_line_has(p, llen, "!\"air.render_target\"")) saw_rt = 1;
        if (gw_line_has(p, llen, "!\"air.flat\"") ||
            gw_line_has(p, llen, "!\"air.no_perspective\"") ||
            gw_line_has(p, llen, "!\"air.centroid\"") ||
            gw_line_has(p, llen, "!\"air.sample\"") ||
            gw_line_has(p, llen, "!\"air.pull_model\""))
            saw_bad_mode = 1;
        if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX && !direct_vs && !attribute_vs &&
            (gw_vertex_definition(p, nl + 1, entry_name, 0) ||
             (attribute_vs = gw_vertex_definition(p, nl + 1, entry_name, 1)))) {
            if (define_count != 0 || have_entry) return 0;
            define_count++;
            direct_vs = !attribute_vs;
            direct.first = direct.next = attribute_vs ? 3u : 4u;
        } else if ((direct_vs || attribute_vs) && direct.phase < 3) {
            if (direct.phase == 0 && llen == 7u && memcmp(p, "entry:\n", 7u) == 0) {
                direct.phase = 1;
                have_entry = 1;
            } else if (direct.phase == 2 && llen == 2u && p[0] == '}') {
                direct.phase = 3;
                have_ret = 1;
            } else if (!(attribute_vs ? gw_validate_attribute_vertex_line(p, nl + 1, &direct)
                                      : gw_validate_direct_vertex_line(p, nl + 1, &direct))) {
                return 0;
            }
        } else if (llen >= 7u && memcmp(p, "define ", 7u) == 0) {
            define_count++;
            size_t prefix = 0u;
            int style = 0;
            int struct_ret = 0;
            if (llen >= (size_t)n && memcmp(p, want_def, (size_t)n) == 0) {
                prefix = (size_t)n;
                style = 1;
            } else if (llen >= (size_t)n2 && memcmp(p, want_int, (size_t)n2) == 0) {
                prefix = (size_t)n2;
                style = 1;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX &&
                       llen >= (size_t)ns && memcmp(p, want_struct_def, (size_t)ns) == 0) {
                prefix = (size_t)ns;
                style = 1;
                struct_ret = 1;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX &&
                       llen >= (size_t)ns2 && memcmp(p, want_struct_int, (size_t)ns2) == 0) {
                prefix = (size_t)ns2;
                style = 1;
                struct_ret = 1;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
                       gw_line_has(p, llen, "define <{ ") &&
                       gw_line_has(p, llen, entry_name) &&
                       gw_line_has(p, llen, " zeroinitializer")) {
                prefix = (size_t)(strstr(p, ") {") - p + 1u);
                style = 1;
                struct_ret = 2;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
                       llen >= (size_t)ns3 && memcmp(p, want_struct1_def, (size_t)ns3) == 0) {
                prefix = (size_t)ns3;
                style = 1;
                struct_ret = 2;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
                       llen >= (size_t)ns4 && memcmp(p, want_struct1_int, (size_t)ns4) == 0) {
                prefix = (size_t)ns4;
                style = 1;
                struct_ret = 2;
            } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
                       llen > 7u && memcmp(p, "define <{ ", 9u) == 0 &&
                       gw_line_has(p, llen, entry_name)) {
                const char *sig_end = strstr(p, " {");
                if (!sig_end) return 0;
                prefix = (size_t)(sig_end - p + 1u);
                style = 1;
                struct_ret = 2;
            }
            if (!style) {
                if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) return 0;
                /* Track G20-B: bounded non-entry helper definition header. */
                if (helper_defines >= (int)GW_MAX_MODULE_FUNCTIONS ||
                    llen < 10u || p[llen - 2u] != '{' || p[llen - 1u] != '\n')
                    return 0;
                const char *at = memchr(p, '@', llen);
                if (!at || at + 1u >= p + llen) return 0;
                const char *name_s = at + 1u;
                const char *paren = memchr(name_s, '(', (size_t)(p + llen - name_s));
                if (!paren || paren == name_s) return 0;
                const size_t namelen = (size_t)(paren - name_s);
                if (namelen > NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME) return 0;
                char hname[NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u];
                memcpy(hname, name_s, namelen);
                hname[namelen] = 0;
                if (!gw_helper_name_ok(hname, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME) || strcmp(hname, entry_name) == 0)
                    return 0;
                for (int h = 0; h < helper_defines; h++)
                    if (strcmp(helper_names[h], hname) == 0) return 0;
                memcpy(helper_names[helper_defines], hname, namelen + 1u);
                helper_defines++;
                in_helper = 1;
                pos += llen;
                continue;
            }
            if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
                const char *rest = p + prefix;
                size_t rlen = llen - prefix;
                static const char kLocalUnnamed[] = " local_unnamed_addr {\n";
                if (buffer_ops) {
                    const size_t wlen = strlen(want_params);
                    if (rlen == wlen && memcmp(rest, want_params, rlen) == 0) {
                        /* exact */
                    } else if (wlen >= 3u &&
                               rlen == wlen - 3u + (sizeof kLocalUnnamed - 1u) &&
                               memcmp(rest, want_params, wlen - 3u) == 0 &&
                               memcmp(rest + (wlen - 3u), kLocalUnnamed, sizeof kLocalUnnamed - 1u) == 0) {
                        /* exact with local_unnamed_addr */
                    } else {
                        return 0;
                    }
                } else if (rlen < 4u || memcmp(p + llen - 4u, ") {\n", 4u) != 0) {
                    if (rlen < sizeof kLocalUnnamed - 1u ||
                        memcmp(p + llen - (sizeof kLocalUnnamed - 1u), kLocalUnnamed, sizeof kLocalUnnamed - 1u) != 0)
                        return 0;
                }
            } else {
                const char *rest = p + prefix;
                const size_t rlen = llen - prefix;
                static const char kLocalUnnamed[] = ") local_unnamed_addr {\n";
                if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX) {
                    if (struct_ret) {
                        if (rlen != sizeof vbo_param - 1u ||
                            memcmp(rest, vbo_param, rlen) != 0)
                            return 0;
                        interp_vs = 1;
                    } else if ((rlen == 4u && memcmp(rest, ") {\n", 4u) == 0) ||
                               (rlen == sizeof kLocalUnnamed - 1u &&
                                memcmp(rest, kLocalUnnamed, rlen) == 0)) {
                        /* constant-position VS */
                    } else if (rlen == sizeof vbo_param - 1u &&
                               memcmp(rest, vbo_param, rlen) == 0) {
                        vbo_vs = 1;
                    } else if ((rlen == 10u && memcmp(rest, "i32 %0) {\n", 10u) == 0) ||
                               (rlen == 29u && memcmp(rest, "i32 %0) local_unnamed_addr {\n", 29u) == 0)) {
                        vid_vs = 1;
                    } else {
                        return 0;
                    }
                } else if (struct_ret == 2) {
                    if (rlen != 2u || memcmp(rest, "{\n", 2u) != 0) return 0;
                    ps_mode = 4;
                } else {
                    if ((rlen == 4u && memcmp(rest, ") {\n", 4u) == 0) ||
                        (rlen == sizeof kLocalUnnamed - 1u &&
                         memcmp(rest, kLocalUnnamed, rlen) == 0)) {
                        ps_mode = 0;
                    } else if (rlen == sizeof frag_param - 1u &&
                               memcmp(rest, frag_param, rlen) == 0) {
                        ps_mode = 1;
                    } else if (rlen == sizeof interp_ps_param - 1u &&
                               memcmp(rest, interp_ps_param, rlen) == 0) {
                        ps_mode = 2;
                    } else if (rlen >= sizeof pos_interp_ps_params - 1u &&
                               memcmp(rest, pos_interp_ps_params, sizeof pos_interp_ps_params - 1u) == 0) {
                        const char *suffix = rest + sizeof pos_interp_ps_params - 1u;
                        const char *end = p + llen;
                        if ((!gw_take(&suffix, end, ") {\n") &&
                             !gw_take(&suffix, end, kLocalUnnamed)) || suffix != end) return 0;
                        ps_mode = 5;
                    } else if (gw_line_has(rest, rlen, "ptr addrspace(1) %") &&
                               ((rlen >= 4u && memcmp(rest + rlen - 4u, ") {\n", 4u) == 0) ||
                                (rlen >= sizeof kLocalUnnamed - 1u &&
                                 memcmp(rest + rlen - (sizeof kLocalUnnamed - 1u), kLocalUnnamed, sizeof kLocalUnnamed - 1u) == 0))) {
                        ps_mode = 3;
                    } else {
                        return 0;
                    }
                }
            }
        } else if (llen == 7u && memcmp(p, "entry:\n", 7u) == 0) {
            have_entry = 1;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                   llen == 11u && memcmp(p, "  ret void\n", 11u) == 0) {
            have_ret++;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                   llen >= 13u && p[0] == ' ' && p[1] == ' ' &&
                   p[2] == '%' && p[3] >= '0' && p[3] <= '9') {
            if (!buffer_ops) return 0;
            uint32_t kind = 0u;
            if (!gw_validate_compute_inst_line(p, llen, &kind)) return 0;
            if (kind == NVMTL_AIR_SEM_INST_LOAD) have_load = 1;
            else if (kind == NVMTL_AIR_SEM_INST_STORE) have_store = 1;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                   llen >= 15u && p[0] == ' ' && p[1] == ' ' &&
                   memcmp(p, "  store ", 8u) == 0) {
            if (!buffer_ops) return 0;
            uint32_t kind = 0u;
            if (!gw_validate_compute_inst_line(p, llen, &kind)) return 0;
            if (kind == NVMTL_AIR_SEM_INST_STORE) have_store = 1;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX && interp_vs &&
                   p[0] == ' ') {
            if (!gw_validate_vertex_interp_step(p, llen, interp_step)) return 0;
            if (interp_step == 7) have_ret++;
            interp_step++;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX && vbo_vs &&
                   p[0] == ' ') {
            if (!gw_validate_vertex_vbo_step(p, llen, vbo_step)) return 0;
            if (vbo_step == 3) have_ret++;
            vbo_step++;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX && vid_vs &&
                   p[0] == ' ') {
            if (llen >= 19u && memcmp(p, "  ret <4 x float> %", 19u) == 0) {
                have_ret++;
            } else if (llen >= 10u && p[0] == ' ' && p[1] == ' ' && p[2] == '%' &&
                       (gw_line_has(p, llen, " = and i32 ") ||
                        gw_line_has(p, llen, " = lshr i32 ") ||
                        gw_line_has(p, llen, " = tail call float @air.convert.") ||
                        gw_line_has(p, llen, " = call float @air.convert.") ||
                        gw_line_has(p, llen, " = insertelement <4 x float> "))) {
                /* guarded procedural vertex_id ops */
            } else {
                return 0;
            }
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && ps_mode == 4 &&
                   p[0] == ' ') {
            if (!gw_line_has(p, llen, "  ret <{ " ) ||
                !gw_line_has(p, llen, " }> zeroinitializer\n")) return 0;
            have_ret++;
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && ps_mode == 3 &&
                   p[0] == ' ') {
            if (llen >= 19u && memcmp(p, "  ret <4 x float> %", 19u) == 0) {
                have_ret++;
            } else if (llen >= 20u && p[0] == ' ' && p[1] == ' ' && p[2] == '%' &&
                       gw_line_has(p, llen, " = load <4 x float>, ptr addrspace(1) %")) {
                /* guarded fragment buffer load */
            } else {
                return 0;
            }
        } else if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && (ps_mode == 2 || ps_mode == 5) &&
                   p[0] == ' ') {
            const char *ret = ps_mode == 5 ? pos_interp_ps_ret : interp_ps_ret;
            if (llen != strlen(ret) || memcmp(p, ret, llen) != 0)
                return 0;
            have_ret++;
        } else if (stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE && !vbo_vs && !vid_vs && !interp_vs &&
                   ps_mode != 2 && ps_mode != 3 && gw_validate_graphics_ret(p, llen)) {
            have_ret++;
        } else if (llen == 2u && p[0] == '}' && p[1] == '\n') {
            /* function closing brace */
        } else if (llen >= 2u && p[0] == '!') {
            const char *key = stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE ? "!air.kernel"
                            : stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ? "!air.vertex"
                            : "!air.fragment";
            if (gw_line_matches_named(p, llen, key)) {
                have_named++;
                if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
                    const char *ref = p + strlen(key) + 5u;
                    (void)gw_take_md_ref(&ref, p + llen, &fragment_root);
                }
                if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX) {
                    const char *ref = p + strlen(key) + 5u;
                    (void)gw_take_md_ref(&ref, p + llen, &vertex_root);
                }
            } else if (p[1] >= '0' && p[1] <= '9') {
                /* node definition line: !N = !{...}\n */
                const char *eq = memchr(p, '=', llen);
                const size_t tail = (size_t)((p + llen) - (eq ? eq : p));
                if (!eq || tail < 6u || memcmp(eq, "= !{", 4u) != 0) return 0;
                if (p[llen - 2u] != '}' || p[llen - 1u] != '\n') return 0;
                if (stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE &&
                    !gw_validate_graphics_buffer_location(eq + 4u, p + llen - 2u)) return 0;
            } else if (gw_line_matches_named_list(p, llen, "!llvm.module.flags") ||
                       gw_line_matches_named_list(p, llen, "!air.compile_options") ||
                       gw_line_matches_named_list(p, llen, "!llvm.ident") ||
                       gw_line_matches_named_list(p, llen, "!air.version") ||
                       gw_line_matches_named_list(p, llen, "!air.language_version") ||
                       gw_line_matches_named_list(p, llen, "!air.source_file_name")) {
                /* benign module-level named metadata already validated by decoder */
            } else {
                return 0;
            }
        } else if (llen >= 18u && memcmp(p, "source_filename = ", 18u) == 0) {
            if (p[llen - 2u] != '"' || p[llen - 1u] != '\n') return 0;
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
    if (buffer_ops && (!have_load || !have_store)) return 0;
    if ((direct_vs || attribute_vs) && (direct.phase != 3 || vertex_root == NVMTL_AIR_SEM_MAX_METADATA ||
        !gw_validate_vertex_metadata((const char *)text, len, entry_name, vertex_root, attribute_vs))) return 0;
    if (vbo_vs && vbo_step != 4) return 0;
    if (interp_vs) {
        if (interp_step != 8 || !saw_vo || !saw_pos || !saw_vid || !saw_buf) return 0;
    }
    if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && ps_mode == 2) {
        if (!saw_fi || !saw_center || !saw_persp || !saw_rt || saw_bad_mode) return 0;
    }
    if (ps_mode == 5 && (fragment_root == NVMTL_AIR_SEM_MAX_METADATA ||
        !gw_validate_fragment_position_text((const char *)text, len, entry_name, fragment_root)))
        return 0;
    return define_count == 1 + helper_defines && have_entry && have_ret == 1 && have_named == 1;
}

/* ---- Payload encode/validate ---- */

static void gw_payload_encode(uint8_t *pl, size_t plen,
                              const uint8_t source_sha[32], size_t air_size,
                              uint32_t stage, const char *entry_name, uint32_t options,
                              const nvmtl_air_gateway_compute_t *compute,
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
    if (compute) memcpy(pl + GW_COMPUTE_OFFSET, compute, sizeof *compute);
    memcpy(pl + GW_TEXT_OFFSET, text, text_len);
}

static uint32_t gw_payload_validate(const uint8_t *pl, size_t plen, const uint8_t *air,
                                    const uint8_t source_sha[32], size_t air_size,
                                    uint32_t stage, const char *entry_name,
                                    uint32_t options,
                                    size_t *out_text_len, uint8_t out_text_sha[32],
                                    nvmtl_air_gateway_compute_t *out_compute)
{
    if (out_compute) memset(out_compute, 0, sizeof *out_compute);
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

    nvmtl_air_gateway_compute_t compute;
    memcpy(&compute, pl + GW_COMPUTE_OFFSET, sizeof compute);
    if (!gw_compute_summary_valid(&compute, stage))
        return NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;

    uint8_t text_sha[32];
    gw_sha256(pl + GW_TEXT_OFFSET, tlen, text_sha);
    if (memcmp(text_sha, pl + GW_PL_TEXT_SHA, 32u) != 0)
        return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH;
    const char *cached_text = (const char *)pl + GW_TEXT_OFFSET;
    const int static_init = nvmtl_air_nvsc_has_static_init(cached_text, tlen);
    if (static_init || nvmtl_air_nvsc_sample_mode(cached_text, tlen)) {
        /* Revalidate globals, code, and binding metadata against source AIR.
         * Track G20-B static-init entries cover vertex and fragment stages;
         * sampled fragments remain fragment-only. */
        const int stage_ok = static_init
            ? (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
               stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT)
            : (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
        if (!stage_ok || options != 0u)
            return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
        nvmtl_air_sem_module_t *mod = gw_alloc_sem_module();
        if (!mod) return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
        nvmtl_air_decode_info_t info = {0};
        nvmtl_air_decode_error_t err = {0};
        char canonical[NVMTL_AIR_SEM_MAX_TEXT];
        size_t canonical_len = 0u;
        const int rc = static_init ? gw_decode_static_init(air, air_size, &info, mod, &err) :
                                     nvmtl_air_fragment_sample_decode(air, air_size, &info, mod, &err);
        if (rc == NVMTL_AIR_DECODE_OK &&
            gw_guard_module(mod, stage, entry_name, 0u, NULL) == NVMTL_AIR_GATEWAY_GUARD_OK)
            canonical_len = static_init ? gw_static_init_text(mod, canonical, sizeof canonical, &err) :
                                          gw_sample_text(mod, entry_name, canonical, sizeof canonical);
        gw_free_sem_module(mod);
        if (canonical_len != tlen || memcmp(canonical, pl + GW_TEXT_OFFSET, tlen) != 0)
            return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
    } else if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX &&
               gw_readonly_vertex_text_signature(cached_text, tlen, entry_name)) {
        /* Rebuild the validated vertex body and descriptors from the AIR. */
        nvmtl_air_sem_module_t *mod = gw_alloc_sem_module();
        if (!mod) return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
        nvmtl_air_decode_info_t info = {0};
        nvmtl_air_decode_error_t err = {0};
        const uint32_t flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                               NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO | GW_SEM_FLAG_CMP_SELECT_GEP_PHI;
        const int rc = nvmtl_air_decode_semantic_ex(air, air_size, flags, &info, mod, &err);
        char canonical[NVMTL_AIR_SEM_MAX_TEXT];
        size_t canonical_len = 0u;
        const int ok = rc == NVMTL_AIR_DECODE_OK && mod->air_entry_function < mod->func_count &&
            gw_readonly_vertex_signature(mod, &mod->functions[mod->air_entry_function]) >= 0 &&
            gw_guard_module(mod, stage, entry_name, 0u, NULL) == NVMTL_AIR_GATEWAY_GUARD_OK &&
            nvmtl_air_decode_to_text(mod, canonical, sizeof canonical, &canonical_len, &err) == NVMTL_AIR_DECODE_OK &&
            canonical_len == tlen && memcmp(canonical, cached_text, tlen) == 0 &&
            gw_text_bytes_valid((const uint8_t *)canonical, canonical_len);
        gw_free_sem_module(mod);
        if (!ok) return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
    } else if (!gw_validate_cached_text(pl + GW_TEXT_OFFSET, tlen, stage, entry_name, &compute))
        return NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT;
    /* Reserved bytes after the compute summary must be zero. */
    for (size_t i = GW_COMPUTE_OFFSET + sizeof compute;
         i < NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES; i++) {
        if (pl[i] != 0u) return NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
    }
    if (out_text_len) *out_text_len = tlen;
    if (out_text_sha) memcpy(out_text_sha, text_sha, 32u);
    if (out_compute) *out_compute = compute;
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
                                const nvmtl_air_gateway_compute_t *compute,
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
                      entry_name, options, compute, text, text_len, text_sha);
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

static void gw_diag_copy_decode(nvmtl_air_gateway_diag_t *d, int status,
                                const nvmtl_air_decode_error_t *e)
{
    if (!d || !e) return;
    d->decode_status = status;
    d->decode_block_id = e->block_id;
    d->decode_record_code = e->record_code;
    d->decode_byte_offset = e->byte_offset;
}

/* Function-local UNDEF and SETTYPE can require the extended type/constant
 * tables. Accept a retry only for its matching guarded vertex signature. */
static int gw_decode_extended_vertex(const uint8_t *air, size_t air_size,
                                     uint32_t flags, int status,
                                     const nvmtl_air_decode_error_t *previous,
                                     nvmtl_air_sem_module_t *mod,
                                     nvmtl_air_gateway_diag_t *d)
{
    const uint32_t extended = flags | GW_SEM_FLAG_CMP_SELECT_GEP_PHI | GW_SEM_FLAG_TEX_CALL;
    const int gep = previous->block_id == 12u && previous->record_code == 43u;
    const int settype = previous->record_code == 1u;
    if (extended == flags || status != NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE ||
        (!gep && (previous->block_id != 11u || (!settype && previous->record_code != 3u))))
        return 0;
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    memset(mod, 0, sizeof *mod);
    const int rc = nvmtl_air_decode_semantic_ex(air, air_size, extended, &info, mod, &err);
    if (rc != NVMTL_AIR_DECODE_OK || mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX ||
        mod->func_count == 0u || mod->air_entry_function >= mod->func_count) return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
    if (gw_readonly_vertex_signature(mod, fn) < 0 &&
        (gep || (!gw_attribute_vertex_signature(mod, fn) && (settype || fn->param_count != 4u)))) return 0;
    gw_diag_copy_decode(d, rc, &err);
    return 1;
}

static int gw_decode_with_flags(const uint8_t *air, size_t air_size, uint32_t flags,
                                uint32_t stage,
                                nvmtl_air_sem_module_t *mod,
                                nvmtl_air_gateway_diag_t *d)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    memset(mod, 0, sizeof *mod);
    const int drc = nvmtl_air_decode_semantic_ex(air, air_size, flags, &info, mod, &derr);
    if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX &&
        gw_decode_extended_vertex(air, air_size, flags, drc, &derr, mod, d))
        return NVMTL_AIR_DECODE_OK;
    gw_diag_copy_decode(d, drc, &derr);
    return drc;
}

static int gw_decode_fragment_sample(const uint8_t *air, size_t air_size,
                                     uint32_t options, int status, uint32_t block, uint32_t record,
                                     nvmtl_air_sem_module_t *mod, nvmtl_air_gateway_diag_t *d)
{
    if (options != 0u || (block != 12u && !(block == 11u && record == 20u))) return 0;
    const int static_init = ((record == 44u && block == 12u) &&
        (status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC ||
         status == NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE)) ||
        (record == 12u && block == 12u && status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC) ||
        (record == 1u && block == 12u && status == NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT) ||
        (record == 20u && block == 11u && status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    if (!static_init && (record != 34u || status != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC))
        return 0;
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = static_init ? gw_decode_static_init(air, air_size, &info, mod, &err) :
                                 nvmtl_air_fragment_sample_decode(air, air_size, &info, mod, &err);
    if (rc != NVMTL_AIR_DECODE_OK) return 0;
    if (mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT) {
        free(mod->cfg_storage);
        mod->cfg_storage = NULL;
        return 0;
    }
    gw_diag_copy_decode(d, rc, &err);
    return 1;
}

static int gw_buffer_ops_retry_needed(int status, const nvmtl_air_decode_error_t *e)
{
    /* Only a function-body instruction record that the classic flags=0 subset
     * rejects, or the classic metadata-array cap hit while decoding a larger
     * AIR metadata graph, can be an Item 319 BUFFER_OPS module. */
    if (!e) return 0;
    if (status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC &&
        e->block_id == 12u) {
        return e->record_code == 2u || e->record_code == 3u ||
               e->record_code == 20u || e->record_code == 43u ||
               e->record_code == 44u;
    }
    return status == NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT && e->block_id == 15u;
}

static int gw_decode_compute(const uint8_t *air, size_t air_size,
                             uint32_t options,
                             nvmtl_air_sem_module_t *mod, uint32_t *mode,
                             nvmtl_air_gateway_diag_t *d)
{
    if (mode) *mode = NVMTL_AIR_GATEWAY_COMPUTE_MODE_CLASSIC;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr, first_err;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    memset(mod, 0, sizeof *mod);
    uint32_t opt_flags = 0u;
    if (options & NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI) opt_flags |= GW_SEM_FLAG_CMP_SELECT_GEP_PHI;
    if (options & NVMTL_AIR_GATEWAY_OPTION_TEX_CALL) opt_flags |= GW_SEM_FLAG_TEX_CALL;
    int drc = opt_flags == 0u
        ? nvmtl_air_decode_semantic(air, air_size, &info, mod, &derr)
        : nvmtl_air_decode_semantic_ex(air, air_size, opt_flags, &info, mod, &derr);
    if (drc == NVMTL_AIR_DECODE_OK) {
        gw_diag_copy_decode(d, drc, &derr);
        return drc;
    }
    first_err = derr;
    const int first_status = drc;
    if (gw_buffer_ops_retry_needed(drc, &derr)) {
        memset(&info, 0, sizeof info);
        memset(&derr, 0, sizeof derr);
        memset(mod, 0, sizeof *mod);
        drc = nvmtl_air_decode_semantic_ex(air, air_size,
                                           opt_flags | NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                           NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                                           &info, mod, &derr);
        if (drc == NVMTL_AIR_DECODE_OK) {
            if (mode) *mode = NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS;
            gw_diag_copy_decode(d, drc, &derr);
            return drc;
        }
    }
    memset(mod, 0, sizeof *mod);
    gw_diag_copy_decode(d, first_status, &first_err);
    return first_status;
}

static int gw_vertex_vbo_retry_needed(int status, const nvmtl_air_decode_error_t *e)
{
    if (!e) return 0;
    if (status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC) {
        if (e->block_id == 12u)
            return e->record_code == 3u || e->record_code == 10u ||
                   e->record_code == 20u ||
                   e->record_code == 43u || e->record_code == 27u;
        if (e->block_id == 17u) return e->record_code == 18u; /* struct anon */
        if (e->block_id == 11u) return e->record_code == 3u;  /* undef */
    }
    /* Item 384: the Item 339 generic type table accepts the guarded STRUCT_ANON
     * declaration under FLOAT_VECTOR, while function-local SETTYPE rejects it
     * without VERTEX_VBO; retry the guarded vertex subset on that exact first
     * error so pre-existing bytes remain fail-closed. */
    if (status == NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE &&
        ((e->block_id == 11u && e->record_code == 1u) ||
         (e->block_id == 12u && e->record_code == 10u)))
        return 1;
    return 0;
}

static int gw_decode_stage(const uint8_t *air, size_t air_size, uint32_t stage, uint32_t options,
                           nvmtl_air_sem_module_t *mod, uint32_t *mode,
                           nvmtl_air_gateway_diag_t *d)
{
    if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE)
        return gw_decode_compute(air, air_size, options, mod, mode, d);
    if (mode) *mode = 0u;
    uint32_t flags = (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
                      stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT)
                               ? (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                  NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)
                               : NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    if (options & NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI) flags |= GW_SEM_FLAG_CMP_SELECT_GEP_PHI;
    if (options & NVMTL_AIR_GATEWAY_OPTION_TEX_CALL) flags |= GW_SEM_FLAG_TEX_CALL;
    const int rc = gw_decode_with_flags(air, air_size, flags, stage, mod, d);
    if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT &&
        gw_decode_fragment_sample(air, air_size, options, rc, d->decode_block_id,
                                  d->decode_record_code, mod, d)) return NVMTL_AIR_DECODE_OK;
    /* Track G20-B: vertex and fragment static-init/scalable retry. A module
     * whose global constructor stores are rejected by the regular graphics
     * pass is re-decoded with the STATIC_INIT flag (and SCALABLE_CFG on the
     * bounded escalation inside gw_decode_static_init). */
    if (rc != NVMTL_AIR_DECODE_OK &&
        (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
         stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) &&
        gw_decode_static_init_retry(air, air_size, stage, options, mod, d))
        return NVMTL_AIR_DECODE_OK;
    return rc;
}

static int gw_decode_any(const uint8_t *air, size_t air_size, uint32_t options,
                         nvmtl_air_sem_module_t *mod, uint32_t *mode,
                         nvmtl_air_gateway_diag_t *d)
{
    if (mode) *mode = 0u;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    memset(mod, 0, sizeof *mod);
    uint32_t opt_flags = 0u;
    if (options & NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI) opt_flags |= GW_SEM_FLAG_CMP_SELECT_GEP_PHI;
    if (options & NVMTL_AIR_GATEWAY_OPTION_TEX_CALL) opt_flags |= GW_SEM_FLAG_TEX_CALL;
    uint32_t any_flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | opt_flags;
    int drc = nvmtl_air_decode_semantic_ex(air, air_size, any_flags,
                                           &info, mod, &derr);
    if (drc == NVMTL_AIR_DECODE_OK) {
        if (mode && mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL)
            *mode = NVMTL_AIR_GATEWAY_COMPUTE_MODE_CLASSIC;
        gw_diag_copy_decode(d, drc, &derr);
        return drc;
    }
    const nvmtl_air_decode_error_t first_err = derr;
    const int first_status = drc;
    if (gw_decode_fragment_sample(air, air_size, options, first_status, first_err.block_id,
                                  first_err.record_code, mod, d)) return NVMTL_AIR_DECODE_OK;
    if (gw_buffer_ops_retry_needed(drc, &derr)) {
        memset(&info, 0, sizeof info);
        memset(&derr, 0, sizeof derr);
        memset(mod, 0, sizeof *mod);
        drc = nvmtl_air_decode_semantic_ex(air, air_size,
                                           opt_flags | NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                           NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                                           &info, mod, &derr);
        if (drc == NVMTL_AIR_DECODE_OK) {
            if (mode) *mode = NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS;
            gw_diag_copy_decode(d, drc, &derr);
            return drc;
        }
    }
    if (gw_vertex_vbo_retry_needed(first_status, &first_err)) {
        const uint32_t flags = opt_flags | NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                               NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO;
        memset(&info, 0, sizeof info);
        memset(&derr, 0, sizeof derr);
        memset(mod, 0, sizeof *mod);
        drc = nvmtl_air_decode_semantic_ex(air, air_size, flags, &info, mod, &derr);
        if (drc == NVMTL_AIR_DECODE_OK &&
            (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX ||
             mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT)) {
            if (mode) *mode = 0u;
            gw_diag_copy_decode(d, drc, &derr);
            return drc;
        }
        if (gw_decode_extended_vertex(air, air_size, flags, drc, &derr, mod, d))
            return NVMTL_AIR_DECODE_OK;
    }
    if (gw_decode_static_init_retry(air, air_size, 0u, options, mod, d)) {
        if (mode) *mode = 0u;
        return NVMTL_AIR_DECODE_OK;
    }
    memset(mod, 0, sizeof *mod);
    gw_diag_copy_decode(d, first_status, &first_err);
    return first_status;
}

static int gw_emit_text(const nvmtl_air_sem_module_t *mod, uint32_t stage,
                        const char *entry_name,
                        const nvmtl_air_gateway_compute_t *compute,
                        char *text, size_t text_cap,
                        size_t *out_len, uint8_t text_sha[32],
                        nvmtl_air_gateway_diag_t *d)
{
    nvmtl_air_decode_error_t terr;
    memset(&terr, 0, sizeof terr);
    size_t text_len = 0u;
    if (mod->has_static_init) {
        text_len = gw_static_init_text(mod, text, text_cap, &terr);
        if (!text_len) return NVMTL_AIR_GATEWAY_ERR_INTERNAL;
        gw_sha256((const uint8_t *)text, text_len, text_sha);
        if (out_len) *out_len = text_len;
        return NVMTL_AIR_GATEWAY_OK;
    }
    if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && mod->fragment_sample_mode) {
        text_len = gw_sample_text(mod, entry_name, text, text_cap);
        if (!text_len) return NVMTL_AIR_GATEWAY_ERR_INTERNAL;
        gw_sha256((const uint8_t *)text, text_len, text_sha);
        if (out_len) *out_len = text_len;
        return NVMTL_AIR_GATEWAY_OK;
    }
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
    const int readonly_vertex = stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX &&
        gw_readonly_vertex_signature(mod, &mod->functions[mod->air_entry_function]) >= 0;
    if (readonly_vertex ? (!gw_text_bytes_valid((const uint8_t *)text, text_len) ||
                           !gw_readonly_vertex_text_signature(text, text_len, entry_name)) :
                          !gw_validate_cached_text((const uint8_t *)text, text_len, stage, entry_name, compute))
        return NVMTL_AIR_GATEWAY_ERR_INTERNAL;
    gw_sha256((const uint8_t *)text, text_len, text_sha);
    if (out_len) *out_len = text_len;
    return NVMTL_AIR_GATEWAY_OK;
}

static void gw_fill_result(nvmtl_air_gateway_result_t *result, uint32_t source,
                           uint32_t stage, const char *entry_name,
                           const uint8_t source_sha[32], const uint8_t text_sha[32],
                           const nvmtl_air_gateway_compute_t *compute,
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
    if (compute) result->compute = *compute;
    else memset(&result->compute, 0, sizeof result->compute);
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
    case NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION: return "unsupported instruction or memory access shape";
    case NVMTL_AIR_GATEWAY_GUARD_ENTRY_AMBIGUOUS: return "ambiguous duplicate entry name";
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
    if ((options & ~NVMTL_AIR_GATEWAY_OPTIONS_KNOWN) ||
        (options != 0u && options != NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI &&
         options != NVMTL_AIR_GATEWAY_OPTION_TEX_CALL &&
         options != (NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI | NVMTL_AIR_GATEWAY_OPTION_TEX_CALL))) {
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
        nvmtl_air_gateway_compute_t warm_compute;
        const uint32_t reason = gw_payload_validate(
            payload, payload_len, air, source_sha, air_size, stage,
            entry_name, options, &text_len, text_sha, &warm_compute);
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
                           source_sha, text_sha, &warm_compute, copy, text_len);
            d->status = NVMTL_AIR_GATEWAY_OK;
            d->source = NVMTL_AIR_GATEWAY_SOURCE_WARM;
            d->cache_lookup = NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT;
            d->cache_store = NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED;
            memcpy(d->text_sha256, text_sha, 32u);
            free(file_buf);
            return NVMTL_AIR_GATEWAY_OK;
        }
    }

    /* Cold path: decode + guard + emit canonical text.  The semantic module
     * storage (sizeof(nvmtl_air_sem_module_t), 866672 bytes with the Item 361
     * derived 384-entry value table) is heap-allocated per call with an
     * explicit overflow-checked allocation and NOMEM path instead of living in
     * an 872 KiB stack frame; the public API/ABI is unchanged and no new
     * runtime import is added. */
    nvmtl_air_sem_module_t *mod = gw_alloc_sem_module();
    if (!mod) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memset(mod, 0, sizeof *mod);
    uint32_t decode_mode = 0u;
    if (gw_decode_stage(air, air_size, stage, options, mod, &decode_mode, d) != NVMTL_AIR_DECODE_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_DECODE);
        return NVMTL_AIR_GATEWAY_ERR_DECODE;
    }
    nvmtl_air_gateway_compute_t compute;
    const uint32_t guard = gw_guard_module(mod, stage, entry_name, decode_mode, &compute);
    d->guard_reason = guard;
    if (guard != NVMTL_AIR_GATEWAY_GUARD_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len = 0u;
    uint8_t text_sha[32];
    const int emit_rc = gw_emit_text(mod, stage, entry_name, &compute, text, sizeof text,
                                     &text_len, text_sha, d);
    if (emit_rc != NVMTL_AIR_GATEWAY_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, emit_rc);
        return emit_rc;
    }
    char *copy = (char *)malloc(text_len + 1u);
    if (!copy) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memcpy(copy, text, text_len);
    copy[text_len] = 0;
    gw_cache_store_text(&cctx, source_sha, air_size, stage, entry_name, options,
                        &compute, text, text_len, text_sha, d);
    gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_COLD, stage, entry_name,
                   source_sha, text_sha, &compute, copy, text_len);
    d->status = NVMTL_AIR_GATEWAY_OK;
    d->source = NVMTL_AIR_GATEWAY_SOURCE_COLD;
    memcpy(d->text_sha256, text_sha, 32u);
    gw_free_sem_module(mod);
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
    if ((options & ~NVMTL_AIR_GATEWAY_OPTIONS_KNOWN) ||
        (options != 0u && options != NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI &&
         options != NVMTL_AIR_GATEWAY_OPTION_TEX_CALL &&
         options != (NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI | NVMTL_AIR_GATEWAY_OPTION_TEX_CALL))) {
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
        nvmtl_air_gateway_compute_t warm_compute;
        uint32_t reason = NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT;
        if (gw_payload_peek_identity(payload, payload_len, &pstage, pentry)) {
            reason = gw_payload_validate(payload, payload_len, air, source_sha, air_size,
                                         pstage, pentry, options, &text_len, text_sha,
                                         &warm_compute);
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
                           source_sha, text_sha, &warm_compute, copy, text_len);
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

    /* Cold path: decode once with the Item 316 FLOAT_VECTOR opt-in (or Item
     * 319 BUFFER_OPS compute), derive stage/entry (or require expected), guard
     * strictly and emit text.  The 866672-byte semantic module storage is
     * heap-allocated through the overflow-checked helper with an explicit
     * NOMEM path and freed on every exit; no new runtime import is added
     * (malloc/memset are already used by gateway). */
    nvmtl_air_sem_module_t *mod = gw_alloc_sem_module();
    if (!mod) {
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memset(mod, 0, sizeof *mod);
    uint32_t decode_mode = 0u;
    if (gw_decode_any(air, air_size, options, mod, &decode_mode, d) != NVMTL_AIR_DECODE_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_DECODE);
        return NVMTL_AIR_GATEWAY_ERR_DECODE;
    }
    uint32_t actual_stage = 0u;
    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    else if (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT)
        actual_stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    if (!gw_stage_supported(actual_stage)) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_STAGE;
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
        return NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
    }
    if (actual_stage != NVMTL_AIR_GATEWAY_STAGE_COMPUTE) decode_mode = 0u;
    if ((mod->has_static_init ? mod->func_count < 2u : mod->func_count < 1u) ||
        mod->func_count > GW_MAX_MODULE_FUNCTIONS ||
        mod->air_entry_function >= mod->func_count) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_FUNCTION;
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    const char *actual_entry = nullarc_sem_function_name(mod, mod->air_entry_function);
    if (!gw_is_bare_name(actual_entry, NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME)) {
        d->guard_reason = NVMTL_AIR_GATEWAY_GUARD_NAME;
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    nvmtl_air_gateway_compute_t compute;
    const uint32_t guard = gw_guard_module(
        mod, expected_entry ? expected_stage : actual_stage,
        expected_entry ? expected_entry : actual_entry, decode_mode, &compute);
    d->guard_reason = guard;
    if (guard != NVMTL_AIR_GATEWAY_GUARD_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_GUARD);
        return NVMTL_AIR_GATEWAY_ERR_GUARD;
    }
    d->stage = actual_stage;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len = 0u;
    uint8_t text_sha[32];
    const int emit_rc = gw_emit_text(mod, actual_stage, actual_entry, &compute, text,
                                     sizeof text, &text_len, text_sha, d);
    if (emit_rc != NVMTL_AIR_GATEWAY_OK) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, emit_rc);
        return emit_rc;
    }
    char *copy = (char *)malloc(text_len + 1u);
    if (!copy) {
        gw_free_sem_module(mod);
        gw_set_result_status(result, d, NVMTL_AIR_GATEWAY_ERR_NOMEM);
        return NVMTL_AIR_GATEWAY_ERR_NOMEM;
    }
    memcpy(copy, text, text_len);
    copy[text_len] = 0;
    gw_cache_store_text(&cctx, source_sha, air_size, actual_stage, actual_entry, options,
                        &compute, text, text_len, text_sha, d);
    gw_fill_result(result, NVMTL_AIR_GATEWAY_SOURCE_COLD, actual_stage, actual_entry,
                   source_sha, text_sha, &compute, copy, text_len);
    d->status = NVMTL_AIR_GATEWAY_OK;
    d->source = NVMTL_AIR_GATEWAY_SOURCE_COLD;
    memcpy(d->text_sha256, text_sha, 32u);
    gw_free_sem_module(mod);
    return NVMTL_AIR_GATEWAY_OK;
}
