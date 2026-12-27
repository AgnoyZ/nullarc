/*
 * NullArc - 3F native unified immutable command plan (core implementation).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Pure C11. The immutable plan is one self-contained value allocation with no
 * pointer fields: resource references are opaque generated handles, and the
 * source PM4/AIR encoding is represented only by summary/digest values.
 */
#include "nvmtl_native_plan.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NVMTL_NATIVE_PLAN_MAGIC       0x4E504C33u /* "NPL3" */
#define NVMTL_NATIVE_PLAN_LAYOUT_U32  3u          /* header + aligned arrays */
#define NVMTL_NATIVE_PLAN_ENC_COMPUTE_MAX 512u
#define NVMTL_NATIVE_PLAN_ENC_RENDER_MAX  4096u
#define NVMTL_NATIVE_PLAN_MAX_USER_DATA   16u

struct nvmtl_native_plan {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t resource_count;
    uint32_t layout_version;
    uint64_t passes_off;
    uint64_t ops_off;
    uint64_t resources_off;
    uint64_t total_bytes;
    uint64_t total_encoding_dwords;
    uint64_t digest;
    nvmtl_native_plan_limits_t limits;
};

struct nvmtl_native_plan_builder {
    uint32_t magic;
    uint32_t abi_version;
    nvmtl_native_plan_limits_t limits;
    nvmtl_native_resource_ops_t resource_ops;
    uint32_t has_resource_ops;
    uint32_t reserved;
    nvmtl_native_plan_pass_info_t *passes;
    uint32_t pass_count;
    uint32_t pass_cap;
    nvmtl_native_plan_op_t *ops;
    uint32_t op_count;
    uint32_t op_cap;
    nvmtl_native_plan_resource_info_t *resources;
    uint32_t resource_count;
    uint32_t resource_cap;
    uint64_t total_encoding_dwords;
    int pass_open;
    uint32_t open_pass_kind;
    nvmtl_native_plan_pass_info_t open_pass_info;
    nvmtl_native_plan_op_t *staged_ops;
    uint32_t staged_count;
    uint32_t staged_cap;
    uint64_t staged_encoding_dwords;
};

static void plan_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static uint64_t plan_align8(uint64_t v)
{
    return (v + 7u) & ~(uint64_t)7u;
}

static uint64_t plan_mul_u64(uint64_t a, uint64_t b, int *ok)
{
    if (a != 0u && b > UINT64_MAX / a) {
        *ok = 0;
        return 0u;
    }
    *ok = 1;
    return a * b;
}

static int plan_bare_name(const char *s)
{
    if (!s || !s[0]) return 0;
    const unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
        return 0;
    for (size_t i = 1; s[i]; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

static int plan_entry_name_ok(const char name[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u])
{
    if (name[NVMTL_NATIVE_PLAN_MAX_ENTRY] != '\0') return 0;
    size_t n = 0u;
    while (n <= NVMTL_NATIVE_PLAN_MAX_ENTRY && name[n] != '\0') n++;
    if (n == 0u || n > NVMTL_NATIVE_PLAN_MAX_ENTRY) return 0;
    return plan_bare_name(name);
}

/* ---- Callback table validation ------------------------------------------ */
int nvmtl_native_plan_resource_ops_check(const nvmtl_native_resource_ops_t *ops,
                                         char *err, size_t err_len)
{
    if (!ops) {
        plan_err(err, err_len, "resource ops table is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (ops->abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION ||
        ops->struct_size != (uint32_t)sizeof(*ops)) {
        plan_err(err, err_len, "resource ops ABI/struct size mismatch");
        return NVMTL_NATIVE_PLAN_ERR_ABI;
    }
    if (!ops->query) {
        plan_err(err, err_len, "resource ops query callback is null");
        return NVMTL_NATIVE_PLAN_ERR_OPS;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if (ops->reserved[i] != 0u) {
            plan_err(err, err_len, "resource ops reserved word %u is non-zero", i);
            return NVMTL_NATIVE_PLAN_ERR_OPS;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_queue_ops_check(const nvmtl_native_queue_ops_t *ops,
                                      char *err, size_t err_len)
{
    if (!ops) {
        plan_err(err, err_len, "queue ops table is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (ops->abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION ||
        ops->struct_size != (uint32_t)sizeof(*ops)) {
        plan_err(err, err_len, "queue ops ABI/struct size mismatch");
        return NVMTL_NATIVE_PLAN_ERR_ABI;
    }
    if (!ops->submit) {
        plan_err(err, err_len, "queue ops submit callback is null");
        return NVMTL_NATIVE_PLAN_ERR_OPS;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if (ops->reserved[i] != 0u) {
            plan_err(err, err_len, "queue ops reserved word %u is non-zero", i);
            return NVMTL_NATIVE_PLAN_ERR_OPS;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_completion_ops_check(
    const nvmtl_native_completion_ops_t *ops, char *err, size_t err_len)
{
    if (!ops) {
        plan_err(err, err_len, "completion ops table is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (ops->abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION ||
        ops->struct_size != (uint32_t)sizeof(*ops)) {
        plan_err(err, err_len, "completion ops ABI/struct size mismatch");
        return NVMTL_NATIVE_PLAN_ERR_ABI;
    }
    if (!ops->notify) {
        plan_err(err, err_len, "completion ops notify callback is null");
        return NVMTL_NATIVE_PLAN_ERR_OPS;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if (ops->reserved[i] != 0u) {
            plan_err(err, err_len, "completion ops reserved word %u is non-zero", i);
            return NVMTL_NATIVE_PLAN_ERR_OPS;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

/* ---- Limits -------------------------------------------------------------- */
int nvmtl_native_plan_limits_default(nvmtl_native_plan_limits_t *out)
{
    if (!out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    out->max_passes = NVMTL_NATIVE_PLAN_MAX_PASSES;
    out->max_ops = NVMTL_NATIVE_PLAN_MAX_OPS;
    out->max_ops_per_pass = NVMTL_NATIVE_PLAN_MAX_OPS_PER_PASS;
    out->max_resources = NVMTL_NATIVE_PLAN_MAX_RESOURCES;
    out->max_total_encoding_dwords = NVMTL_NATIVE_PLAN_DEFAULT_ENCODING_BUDGET;
    out->max_bindings_per_op = NVMTL_NATIVE_PLAN_MAX_BINDINGS;
    return NVMTL_NATIVE_PLAN_OK;
}

static int limits_valid(const nvmtl_native_plan_limits_t *l, char *err, size_t err_len)
{
    if (!l) {
        plan_err(err, err_len, "limits table is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (l->max_passes == 0u || l->max_passes > NVMTL_NATIVE_PLAN_MAX_PASSES) {
        plan_err(err, err_len, "max_passes is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES;
    }
    if (l->max_ops == 0u || l->max_ops > NVMTL_NATIVE_PLAN_MAX_OPS) {
        plan_err(err, err_len, "max_ops is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS;
    }
    if (l->max_ops_per_pass == 0u ||
        l->max_ops_per_pass > NVMTL_NATIVE_PLAN_MAX_OPS_PER_PASS ||
        l->max_ops_per_pass > l->max_ops) {
        plan_err(err, err_len, "max_ops_per_pass is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS;
    }
    if (l->max_resources == 0u || l->max_resources > NVMTL_NATIVE_PLAN_MAX_RESOURCES) {
        plan_err(err, err_len, "max_resources is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES;
    }
    if (l->max_total_encoding_dwords == 0u ||
        l->max_total_encoding_dwords > NVMTL_NATIVE_PLAN_HARD_ENCODING_BUDGET) {
        plan_err(err, err_len, "max_total_encoding_dwords is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING;
    }
    if (l->max_bindings_per_op == 0u ||
        l->max_bindings_per_op > NVMTL_NATIVE_PLAN_MAX_BINDINGS) {
        plan_err(err, err_len, "max_bindings_per_op is out of range");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_limits_validate(const nvmtl_native_plan_limits_t *limits,
                                      char *err, size_t err_len)
{
    return limits_valid(limits, err, err_len);
}

/* ---- Canonical normalization (zeroes every padding byte) ---------------- */
static void ref_norm(nvmtl_native_plan_resource_ref_t *dst,
                     const nvmtl_native_plan_resource_ref_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->handle = src->handle;
    dst->role = src->role;
    dst->stage = src->stage;
    dst->binding = src->binding;
    dst->access = src->access;
    dst->flags = src->flags;
    dst->reserved = 0u;
    dst->offset = src->offset;
    dst->length = src->length;
    dst->required = src->required;
}

static void stage_id_norm(nvmtl_native_plan_stage_id_t *dst,
                          const nvmtl_native_plan_stage_id_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->stage = src->stage;
    dst->native_kind = src->native_kind;
    memcpy(dst->entry_name, src->entry_name, sizeof dst->entry_name);
    dst->isa_bytes = src->isa_bytes;
    dst->instructions = src->instructions;
    dst->vgprs = src->vgprs;
    dst->sgprs = src->sgprs;
    dst->rsrc1 = src->rsrc1;
    dst->rsrc2 = src->rsrc2;
    dst->rsrc3 = src->rsrc3;
    dst->rsrc4 = src->rsrc4;
    dst->wave_size = src->wave_size;
    dst->exec_size = src->exec_size;
    dst->user_sgprs = src->user_sgprs;
    dst->arg_abi = src->arg_abi;
    dst->isa_fnv1a64 = src->isa_fnv1a64;
}

static void encoding_ref_norm(nvmtl_native_plan_encoding_ref_t *dst,
                              const nvmtl_native_plan_encoding_ref_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->dwords = src->dwords;
    dst->first = src->first;
    dst->last = src->last;
    dst->reserved = 0u;
    dst->fnv1a64 = src->fnv1a64;
}

static void compute_op_norm(nvmtl_native_plan_compute_dispatch_t *dst,
                            const nvmtl_native_plan_compute_dispatch_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->source_index = src->source_index;
    for (uint32_t i = 0; i < 3u; i++) {
        dst->grid[i] = src->grid[i];
        dst->tg[i] = src->tg[i];
    }
    dst->x_threads = src->x_threads;
    dst->total_threads = src->total_threads;
    stage_id_norm(&dst->pipeline, &src->pipeline);
    encoding_ref_norm(&dst->encoding, &src->encoding);
    dst->n_user_data = src->n_user_data;
    dst->buffer_count = src->buffer_count;
    for (uint32_t i = 0; i < src->buffer_count && i < NVMTL_NATIVE_PLAN_MAX_BINDINGS; i++)
        ref_norm(&dst->buffers[i], &src->buffers[i]);
    dst->scalar_count = src->scalar_count;
    for (uint32_t i = 0; i < src->scalar_count && i < NVMTL_NATIVE_PLAN_MAX_SCALARS; i++) {
        dst->scalars[i].binding = src->scalars[i].binding;
        dst->scalars[i].value = src->scalars[i].value;
    }
}

static void render_op_norm(nvmtl_native_plan_render_draw_t *dst,
                           const nvmtl_native_plan_render_draw_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->source_index = src->source_index;
    dst->primitive_type = src->primitive_type;
    dst->vertex_start = src->vertex_start;
    dst->vertex_count = src->vertex_count;
    dst->instance_count = src->instance_count;
    dst->base_instance = src->base_instance;
    dst->has_viewport = src->has_viewport;
    for (uint32_t i = 0; i < 6u; i++) dst->viewport[i] = src->viewport[i];
    dst->has_scissor = src->has_scissor;
    for (uint32_t i = 0; i < 4u; i++) dst->scissor[i] = src->scissor[i];
    ref_norm(&dst->target, &src->target);
    dst->vertex_buffer_count = src->vertex_buffer_count;
    ref_norm(&dst->vertex_buffer, &src->vertex_buffer);
    dst->fragment_buffer_count = src->fragment_buffer_count;
    for (uint32_t i = 0; i < src->fragment_buffer_count &&
         i < NVMTL_NATIVE_PLAN_MAX_BINDINGS; i++)
        ref_norm(&dst->fragment_buffers[i], &src->fragment_buffers[i]);
    stage_id_norm(&dst->vs, &src->vs);
    stage_id_norm(&dst->ps, &src->ps);
    memset(&dst->pipeline, 0, sizeof dst->pipeline);
    dst->pipeline.has_vertex_buffer = src->pipeline.has_vertex_buffer;
    dst->pipeline.vertex_buffer_binding = src->pipeline.vertex_buffer_binding;
    dst->pipeline.has_fragment_buffer = src->pipeline.has_fragment_buffer;
    dst->pipeline.fragment_buffer_binding = src->pipeline.fragment_buffer_binding;
    dst->pipeline.color_write_mask = src->pipeline.color_write_mask;
    dst->pipeline.reserved = 0u;
    encoding_ref_norm(&dst->encoding, &src->encoding);
    dst->g1_draws_emitted = src->g1_draws_emitted;
    dst->g1_emitted_attr_ring = src->g1_emitted_attr_ring;
    dst->g1_emitted_clear_quad = src->g1_emitted_clear_quad;
    dst->g1_barrier_count = src->g1_barrier_count;
    dst->g1_fallback_mask = src->g1_fallback_mask;
}

static void pass_info_norm(nvmtl_native_plan_pass_info_t *dst,
                           const nvmtl_native_plan_pass_info_t *src)
{
    memset(dst, 0, sizeof *dst);
    dst->kind = src->kind;
    dst->op_count = src->op_count;
    dst->first_op = src->first_op;
    dst->width = src->width;
    dst->height = src->height;
    dst->pitch = src->pitch;
    dst->format = src->format;
    dst->load_action = src->load_action;
    dst->store_action = src->store_action;
    for (uint32_t i = 0; i < 4u; i++) dst->clear_color[i] = src->clear_color[i];
    ref_norm(&dst->target, &src->target);
}

/* ---- Field validators ---------------------------------------------------- */
static int ref_bounds_ok(uint64_t offset, uint64_t length, uint64_t required)
{
    if (length == 0u || required == 0u) return 0;
    if (offset > length) return 0;
    if (required > length - offset) return 0;
    return 1;
}

static int validate_ref(const nvmtl_native_plan_resource_ref_t *r, uint32_t role,
                        char *err, size_t err_len, const char *label)
{
    if (r->reserved != 0u) {
        plan_err(err, err_len, "%s reserved field must be zero", label);
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (!nvmtl_native_resource_handle_valid(r->handle)) {
        plan_err(err, err_len, "%s handle is not a non-zero generated handle", label);
        return NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION;
    }
    if (r->role != role) {
        plan_err(err, err_len, "%s role %u does not match expected role %u",
                 label, r->role, role);
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (r->binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX) {
        plan_err(err, err_len, "%s binding index %u is out of range", label, r->binding);
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (!ref_bounds_ok(r->offset, r->length, r->required)) {
        plan_err(err, err_len,
                 "%s range [%llu,+%llu) exceeds extent %llu", label,
                 (unsigned long long)r->offset, (unsigned long long)r->required,
                 (unsigned long long)r->length);
        return NVMTL_NATIVE_PLAN_ERR_BOUNDS;
    }
    switch (role) {
    case NVMTL_NATIVE_PLAN_ROLE_TARGET:
        if (r->stage != 0u || r->binding != 0u ||
            r->access != NVMTL_NATIVE_PLAN_ACCESS_WRITE || r->flags != 0u ||
            r->offset != 0u) {
            plan_err(err, err_len, "%s target reference fields are invalid", label);
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
        break;
    case NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER:
        if (r->stage != NVMTL_NATIVE_PLAN_STAGE_VERTEX ||
            r->access != NVMTL_NATIVE_PLAN_ACCESS_READ || r->flags != 0u) {
            plan_err(err, err_len, "%s vertex buffer reference fields are invalid", label);
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
        break;
    case NVMTL_NATIVE_PLAN_ROLE_FRAGMENT_BUFFER:
        if (r->stage != NVMTL_NATIVE_PLAN_STAGE_FRAGMENT ||
            r->access != NVMTL_NATIVE_PLAN_ACCESS_READ || r->flags != 0u) {
            plan_err(err, err_len, "%s fragment buffer reference fields are invalid", label);
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
        break;
    case NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER:
        if (r->stage != 0u ||
            r->access < NVMTL_NATIVE_PLAN_ACCESS_READ ||
            r->access > NVMTL_NATIVE_PLAN_ACCESS_READ_WRITE ||
            (r->flags & ~(uint32_t)(NVMTL_NATIVE_PLAN_BUFFER_FLAG_ACCESSED |
                                    NVMTL_NATIVE_PLAN_BUFFER_FLAG_THREAD_EXTENT)) != 0u ||
            (r->flags & NVMTL_NATIVE_PLAN_BUFFER_FLAG_ACCESSED) == 0u) {
            plan_err(err, err_len, "%s compute buffer reference fields are invalid", label);
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
        break;
    default:
        plan_err(err, err_len, "%s unknown resource role", label);
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int validate_stage_id(const nvmtl_native_plan_stage_id_t *s, uint32_t stage,
                             uint32_t native_kind, char *err, size_t err_len,
                             const char *label)
{
    if (s->stage != stage || s->native_kind != native_kind) {
        plan_err(err, err_len, "%s stage/native kind mismatch", label);
        return NVMTL_NATIVE_PLAN_ERR_PIPELINE;
    }
    if (!plan_entry_name_ok(s->entry_name)) {
        plan_err(err, err_len, "%s entry name is invalid", label);
        return NVMTL_NATIVE_PLAN_ERR_PIPELINE;
    }
    if (s->isa_bytes < 4u || s->wave_size != 32u) {
        plan_err(err, err_len, "%s ISA size or wave size is invalid", label);
        return NVMTL_NATIVE_PLAN_ERR_PIPELINE;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int validate_encoding(const nvmtl_native_plan_encoding_ref_t *e,
                             uint32_t max_dwords, char *err, size_t err_len,
                             const char *label)
{
    if (e->reserved != 0u) {
        plan_err(err, err_len, "%s encoding reserved field is non-zero", label);
        return NVMTL_NATIVE_PLAN_ERR_ENCODING;
    }
    if (e->dwords == 0u || e->dwords > max_dwords) {
        plan_err(err, err_len, "%s encoding dword count %u is out of range",
                 label, e->dwords);
        return NVMTL_NATIVE_PLAN_ERR_ENCODING;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int validate_pass_metadata(const nvmtl_native_plan_pass_info_t *p,
                                  char *err, size_t err_len)
{
    if (p->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
        if (p->width != 0u || p->height != 0u || p->pitch != 0u ||
            p->format != 0u || p->load_action != 0u || p->store_action != 0u) {
            plan_err(err, err_len, "compute pass has non-zero render metadata");
            return NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
        }
        for (uint32_t i = 0; i < 4u; i++) {
            uint32_t bits = 0u;
            memcpy(&bits, &p->clear_color[i], sizeof bits);
            if (bits != 0u) {
                plan_err(err, err_len, "compute pass has non-zero clear color");
                return NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
            }
        }
        nvmtl_native_plan_resource_ref_t zero;
        memset(&zero, 0, sizeof zero);
        if (memcmp(&p->target, &zero, sizeof zero) != 0) {
            plan_err(err, err_len, "compute pass has a render target reference");
            return NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
        }
        return NVMTL_NATIVE_PLAN_OK;
    }
    if (p->kind != NVMTL_NATIVE_PLAN_PASS_RENDER) {
        plan_err(err, err_len, "unknown pass kind %u", p->kind);
        return NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
    }
    if (p->format != NVMTL_NATIVE_PLAN_FMT_BGRA8_UNORM &&
        p->format != NVMTL_NATIVE_PLAN_FMT_BGRA8_SRGB &&
        p->format != NVMTL_NATIVE_PLAN_FMT_RGBA8_UNORM &&
        p->format != NVMTL_NATIVE_PLAN_FMT_RGBA8_SRGB) {
        plan_err(err, err_len, "render pass format %u is outside the guarded subset", p->format);
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (p->width == 0u || p->height == 0u || p->pitch == 0u || p->pitch < p->width) {
        plan_err(err, err_len, "render pass dimensions/pitch are invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (p->load_action > NVMTL_NATIVE_PLAN_LOAD_CLEAR ||
        p->store_action > NVMTL_NATIVE_PLAN_STORE_STORE) {
        plan_err(err, err_len, "render pass load/store action is invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    int rc = validate_ref(&p->target, NVMTL_NATIVE_PLAN_ROLE_TARGET, err, err_len,
                          "render pass target");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    int ok = 1;
    uint64_t want = plan_mul_u64((uint64_t)p->pitch, (uint64_t)p->height, &ok);
    if (!ok || want != p->target.required) {
        plan_err(err, err_len, "render pass target required bytes are inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_BOUNDS;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int validate_compute_fields(const nvmtl_native_plan_compute_dispatch_t *op,
                                   char *err, size_t err_len)
{
    for (uint32_t i = 0; i < 3u; i++) {
        if (op->grid[i] == 0u || op->tg[i] == 0u) {
            plan_err(err, err_len, "compute dispatch grid/threadgroup is zero");
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
    }
    int ok = 1;
    const uint64_t x_threads = plan_mul_u64(op->grid[0], op->tg[0], &ok);
    if (!ok || x_threads != op->x_threads || x_threads > UINT32_MAX) {
        plan_err(err, err_len, "compute dispatch x_threads is inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    const uint64_t tg_total = plan_mul_u64(plan_mul_u64(op->tg[0], op->tg[1], &ok),
                                           op->tg[2], &ok);
    if (!ok || tg_total > 1024u) {
        plan_err(err, err_len, "compute dispatch threadgroup exceeds 1024 invocations");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    const uint64_t total = plan_mul_u64(
        plan_mul_u64(x_threads, op->grid[1], &ok), op->grid[2], &ok);
    if (!ok || total != op->total_threads) {
        plan_err(err, err_len, "compute dispatch total_threads is inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    int rc = validate_stage_id(&op->pipeline, NVMTL_NATIVE_PLAN_STAGE_COMPUTE,
                               NVMTL_NATIVE_PLAN_NATIVE_COMPUTE, err, err_len,
                               "compute pipeline");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    rc = validate_encoding(&op->encoding, NVMTL_NATIVE_PLAN_ENC_COMPUTE_MAX,
                           err, err_len, "compute dispatch");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (op->n_user_data > NVMTL_NATIVE_PLAN_MAX_USER_DATA) {
        plan_err(err, err_len, "compute dispatch user data count is out of range");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->buffer_count == 0u || op->buffer_count > NVMTL_NATIVE_PLAN_MAX_BINDINGS) {
        plan_err(err, err_len, "compute dispatch buffer count is out of range");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    for (uint32_t i = 0; i < op->buffer_count; i++) {
        rc = validate_ref(&op->buffers[i], NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER,
                          err, err_len, "compute buffer");
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        for (uint32_t j = i + 1u; j < op->buffer_count; j++) {
            if (op->buffers[j].binding == op->buffers[i].binding) {
                plan_err(err, err_len, "compute buffer bindings are duplicated");
                return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
            }
        }
    }
    if (op->scalar_count > NVMTL_NATIVE_PLAN_MAX_SCALARS) {
        plan_err(err, err_len, "compute dispatch scalar count is out of range");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    for (uint32_t i = 0; i < op->scalar_count; i++) {
        if (op->scalars[i].binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX) {
            plan_err(err, err_len, "compute scalar binding is out of range");
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
        for (uint32_t j = i + 1u; j < op->scalar_count; j++) {
            if (op->scalars[j].binding == op->scalars[i].binding) {
                plan_err(err, err_len, "compute scalar bindings are duplicated");
                return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
            }
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int ref_equal(const nvmtl_native_plan_resource_ref_t *a,
                     const nvmtl_native_plan_resource_ref_t *b)
{
    return a->handle == b->handle && a->role == b->role && a->stage == b->stage &&
           a->binding == b->binding && a->access == b->access &&
           a->flags == b->flags && a->reserved == b->reserved &&
           a->offset == b->offset && a->length == b->length &&
           a->required == b->required;
}

static int validate_render_fields(const nvmtl_native_plan_render_draw_t *op,
                                  char *err, size_t err_len)
{
    if (op->primitive_type != NVMTL_NATIVE_PLAN_PRIM_TRIANGLE ||
        op->vertex_start != 0u || op->vertex_count != 3u ||
        op->instance_count != 1u || op->base_instance != 0u) {
        plan_err(err, err_len, "render draw is outside the guarded three-vertex triangle subset");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->has_viewport > 1u || op->has_scissor > 1u) {
        plan_err(err, err_len, "render draw viewport/scissor presence flag is invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    int rc = validate_ref(&op->target, NVMTL_NATIVE_PLAN_ROLE_TARGET, err, err_len,
                          "render draw target");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (op->vertex_buffer_count > 1u) {
        plan_err(err, err_len, "render draw vertex buffer count is invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->vertex_buffer_count == 1u) {
        rc = validate_ref(&op->vertex_buffer, NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER,
                          err, err_len, "render vertex buffer");
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    if (op->fragment_buffer_count > 1u) {
        plan_err(err, err_len, "render draw fragment buffer count is invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    for (uint32_t i = 0; i < op->fragment_buffer_count; i++) {
        rc = validate_ref(&op->fragment_buffers[i],
                          NVMTL_NATIVE_PLAN_ROLE_FRAGMENT_BUFFER, err, err_len,
                          "render fragment buffer");
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    rc = validate_stage_id(&op->vs, NVMTL_NATIVE_PLAN_STAGE_VERTEX,
                           NVMTL_NATIVE_PLAN_NATIVE_GRAPHICS, err, err_len,
                           "render VS");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    rc = validate_stage_id(&op->ps, NVMTL_NATIVE_PLAN_STAGE_FRAGMENT,
                           NVMTL_NATIVE_PLAN_NATIVE_GRAPHICS, err, err_len,
                           "render PS");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (op->pipeline.has_vertex_buffer > 1u || op->pipeline.has_fragment_buffer > 1u ||
        op->pipeline.reserved != 0u) {
        plan_err(err, err_len, "render pipeline identity flags are invalid");
        return NVMTL_NATIVE_PLAN_ERR_PIPELINE;
    }
    if (op->pipeline.vertex_buffer_binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX ||
        op->pipeline.fragment_buffer_binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX) {
        plan_err(err, err_len, "render pipeline buffer binding is out of range");
        return NVMTL_NATIVE_PLAN_ERR_PIPELINE;
    }
    if (op->pipeline.has_vertex_buffer != op->vertex_buffer_count) {
        plan_err(err, err_len, "render vertex buffer binding disagrees with pipeline identity");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->vertex_buffer_count == 1u &&
        op->pipeline.vertex_buffer_binding != op->vertex_buffer.binding) {
        plan_err(err, err_len, "render vertex buffer binding index mismatch");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->pipeline.has_fragment_buffer != op->fragment_buffer_count) {
        plan_err(err, err_len, "render fragment buffer binding disagrees with pipeline identity");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    if (op->fragment_buffer_count == 1u &&
        op->pipeline.fragment_buffer_binding != op->fragment_buffers[0].binding) {
        plan_err(err, err_len, "render fragment buffer binding index mismatch");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    rc = validate_encoding(&op->encoding, NVMTL_NATIVE_PLAN_ENC_RENDER_MAX,
                           err, err_len, "render draw");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (op->g1_fallback_mask != 0u || op->g1_draws_emitted == 0u) {
        plan_err(err, err_len, "render draw G1 preparation summary is invalid");
        return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

/* ---- Resource lookup / reference accounting ----------------------------- */
static const nvmtl_native_plan_resource_info_t *res_find(
    const nvmtl_native_plan_resource_info_t *res, uint32_t count,
    nvmtl_native_resource_handle_t handle)
{
    for (uint32_t i = 0; i < count; i++)
        if (res[i].handle == handle) return &res[i];
    return NULL;
}

static uint32_t ref_expected_kind(uint32_t role)
{
    switch (role) {
    case NVMTL_NATIVE_PLAN_ROLE_TARGET: return NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET;
    case NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER:
    case NVMTL_NATIVE_PLAN_ROLE_FRAGMENT_BUFFER:
    case NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER:
        return NVMTL_NATIVE_RESOURCE_KIND_BUFFER;
    default: return NVMTL_NATIVE_RESOURCE_KIND_UNKNOWN;
    }
}

static int account_ref(const nvmtl_native_plan_resource_ref_t *ref,
                       const nvmtl_native_plan_resource_info_t *res, uint32_t res_count,
                       uint32_t *ref_counts, uint64_t *max_ends, uint32_t *used_count,
                       int *used_flag, char *err, size_t err_len, const char *label)
{
    const nvmtl_native_plan_resource_info_t *r = res_find(res, res_count, ref->handle);
    if (!r) {
        plan_err(err, err_len, "%s references undeclared resource handle", label);
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
    }
    if (r->kind != ref_expected_kind(ref->role)) {
        plan_err(err, err_len, "%s resource kind does not match reference role", label);
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
    }
    if (r->length != ref->length) {
        plan_err(err, err_len, "%s resource extent disagrees with declared extent", label);
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT;
    }
    uint32_t idx = 0u;
    for (; idx < res_count; idx++)
        if (res[idx].handle == ref->handle) break;
    if (idx == res_count) return NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
    if (!used_flag[idx]) {
        used_flag[idx] = 1;
        (*used_count)++;
    }
    ref_counts[idx]++;
    const uint64_t end = ref->offset + ref->required;
    if (end > max_ends[idx]) max_ends[idx] = end;
    return NVMTL_NATIVE_PLAN_OK;
}

static int account_op_resources(const nvmtl_native_plan_op_t *op,
                                const nvmtl_native_plan_resource_info_t *res,
                                uint32_t res_count, uint32_t *ref_counts,
                                uint64_t *max_ends, uint32_t *used_count,
                                int *used_flag, char *err, size_t err_len)
{
    if (op->kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH) {
        for (uint32_t i = 0; i < op->u.compute.buffer_count; i++) {
            int rc = account_ref(&op->u.compute.buffers[i], res, res_count,
                                 ref_counts, max_ends, used_count, used_flag,
                                 err, err_len, "compute buffer");
            if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        }
        return NVMTL_NATIVE_PLAN_OK;
    }
    if (op->kind == NVMTL_NATIVE_PLAN_OP_RENDER_DRAW) {
        int rc = account_ref(&op->u.render.target, res, res_count, ref_counts,
                             max_ends, used_count, used_flag, err, err_len,
                             "render target");
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        if (op->u.render.vertex_buffer_count == 1u) {
            rc = account_ref(&op->u.render.vertex_buffer, res, res_count,
                             ref_counts, max_ends, used_count, used_flag,
                             err, err_len, "render vertex buffer");
            if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        }
        for (uint32_t i = 0; i < op->u.render.fragment_buffer_count; i++) {
            rc = account_ref(&op->u.render.fragment_buffers[i], res, res_count,
                             ref_counts, max_ends, used_count, used_flag,
                             err, err_len, "render fragment buffer");
            if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        }
        return NVMTL_NATIVE_PLAN_OK;
    }
    plan_err(err, err_len, "unknown operation kind %u", op->kind);
    return NVMTL_NATIVE_PLAN_ERR_OP_KIND;
}

/* ---- Canonical digest ---------------------------------------------------- */
static uint64_t fnv_init(void)
{
    return 14695981039346656037ull;
}

static void fnv_bytes(uint64_t *h, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        *h ^= (uint64_t)p[i];
        *h *= 1099511628211ull;
    }
}

static void fnv_u32(uint64_t *h, uint32_t v)
{
    uint8_t b[4];
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
    fnv_bytes(h, b, sizeof b);
}

static void fnv_u64(uint64_t *h, uint64_t v)
{
    fnv_u32(h, (uint32_t)v);
    fnv_u32(h, (uint32_t)(v >> 32));
}

static void fnv_f32(uint64_t *h, float f)
{
    uint32_t bits = 0u;
    memcpy(&bits, &f, sizeof bits);
    fnv_u32(h, bits);
}

static void fnv_ref(uint64_t *h, const nvmtl_native_plan_resource_ref_t *r)
{
    fnv_u64(h, r->handle);
    fnv_u32(h, r->role);
    fnv_u32(h, r->stage);
    fnv_u32(h, r->binding);
    fnv_u32(h, r->access);
    fnv_u32(h, r->flags);
    fnv_u32(h, r->reserved);
    fnv_u64(h, r->offset);
    fnv_u64(h, r->length);
    fnv_u64(h, r->required);
}

static void fnv_stage_id(uint64_t *h, const nvmtl_native_plan_stage_id_t *s)
{
    fnv_u32(h, s->stage);
    fnv_u32(h, s->native_kind);
    fnv_bytes(h, s->entry_name, sizeof s->entry_name);
    fnv_u32(h, s->isa_bytes);
    fnv_u32(h, s->instructions);
    fnv_u32(h, s->vgprs);
    fnv_u32(h, s->sgprs);
    fnv_u32(h, s->rsrc1);
    fnv_u32(h, s->rsrc2);
    fnv_u32(h, s->rsrc3);
    fnv_u32(h, s->rsrc4);
    fnv_u32(h, s->wave_size);
    fnv_u32(h, s->exec_size);
    fnv_u32(h, s->user_sgprs);
    fnv_u32(h, s->arg_abi);
    fnv_u64(h, s->isa_fnv1a64);
}

static void fnv_encoding(uint64_t *h, const nvmtl_native_plan_encoding_ref_t *e)
{
    fnv_u32(h, e->dwords);
    fnv_u32(h, e->first);
    fnv_u32(h, e->last);
    fnv_u32(h, e->reserved);
    fnv_u64(h, e->fnv1a64);
}

static void fnv_pass(uint64_t *h, const nvmtl_native_plan_pass_info_t *p)
{
    fnv_u32(h, p->kind);
    fnv_u32(h, p->op_count);
    fnv_u32(h, p->first_op);
    fnv_u32(h, p->width);
    fnv_u32(h, p->height);
    fnv_u32(h, p->pitch);
    fnv_u32(h, p->format);
    fnv_u32(h, p->load_action);
    fnv_u32(h, p->store_action);
    for (uint32_t i = 0; i < 4u; i++) fnv_f32(h, p->clear_color[i]);
    fnv_ref(h, &p->target);
}

static void fnv_op(uint64_t *h, const nvmtl_native_plan_op_t *op)
{
    fnv_u32(h, op->kind);
    fnv_u32(h, op->pass_index);
    fnv_u32(h, op->op_index);
    fnv_u32(h, op->reserved);
    if (op->kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH) {
        const nvmtl_native_plan_compute_dispatch_t *c = &op->u.compute;
        fnv_u32(h, c->source_index);
        for (uint32_t i = 0; i < 3u; i++) fnv_u32(h, c->grid[i]);
        for (uint32_t i = 0; i < 3u; i++) fnv_u32(h, c->tg[i]);
        fnv_u64(h, c->x_threads);
        fnv_u64(h, c->total_threads);
        fnv_stage_id(h, &c->pipeline);
        fnv_encoding(h, &c->encoding);
        fnv_u32(h, c->n_user_data);
        fnv_u32(h, c->buffer_count);
        for (uint32_t i = 0; i < c->buffer_count; i++) fnv_ref(h, &c->buffers[i]);
        fnv_u32(h, c->scalar_count);
        for (uint32_t i = 0; i < c->scalar_count; i++) {
            fnv_u32(h, c->scalars[i].binding);
            fnv_u32(h, c->scalars[i].value);
        }
    } else {
        const nvmtl_native_plan_render_draw_t *r = &op->u.render;
        fnv_u32(h, r->source_index);
        fnv_u32(h, r->primitive_type);
        fnv_u32(h, r->vertex_start);
        fnv_u32(h, r->vertex_count);
        fnv_u32(h, r->instance_count);
        fnv_u32(h, r->base_instance);
        fnv_u32(h, r->has_viewport);
        for (uint32_t i = 0; i < 6u; i++) fnv_f32(h, r->viewport[i]);
        fnv_u32(h, r->has_scissor);
        for (uint32_t i = 0; i < 4u; i++) fnv_u32(h, r->scissor[i]);
        fnv_ref(h, &r->target);
        fnv_u32(h, r->vertex_buffer_count);
        fnv_ref(h, &r->vertex_buffer);
        fnv_u32(h, r->fragment_buffer_count);
        for (uint32_t i = 0; i < r->fragment_buffer_count; i++)
            fnv_ref(h, &r->fragment_buffers[i]);
        fnv_stage_id(h, &r->vs);
        fnv_stage_id(h, &r->ps);
        fnv_u32(h, r->pipeline.has_vertex_buffer);
        fnv_u32(h, r->pipeline.vertex_buffer_binding);
        fnv_u32(h, r->pipeline.has_fragment_buffer);
        fnv_u32(h, r->pipeline.fragment_buffer_binding);
        fnv_u32(h, r->pipeline.color_write_mask);
        fnv_u32(h, r->pipeline.reserved);
        fnv_encoding(h, &r->encoding);
        fnv_u32(h, r->g1_draws_emitted);
        fnv_u32(h, r->g1_emitted_attr_ring);
        fnv_u32(h, r->g1_emitted_clear_quad);
        fnv_u32(h, r->g1_barrier_count);
        fnv_u32(h, r->g1_fallback_mask);
    }
}

static uint64_t plan_compute_digest(const struct nvmtl_native_plan *p,
                                    const nvmtl_native_plan_pass_info_t *passes,
                                    const nvmtl_native_plan_op_t *ops,
                                    const nvmtl_native_plan_resource_info_t *res)
{
    uint64_t h = fnv_init();
    fnv_bytes(&h, "NVMTL_NATIVE_PLAN_V1", 20u);
    fnv_u32(&h, NVMTL_NATIVE_PLAN_ABI_VERSION);
    fnv_u32(&h, NVMTL_NATIVE_PLAN_LAYOUT_U32);
    fnv_u32(&h, p->pass_count);
    fnv_u32(&h, p->op_count);
    fnv_u32(&h, p->resource_count);
    fnv_u64(&h, p->total_encoding_dwords);
    fnv_u32(&h, p->limits.max_passes);
    fnv_u32(&h, p->limits.max_ops);
    fnv_u32(&h, p->limits.max_ops_per_pass);
    fnv_u32(&h, p->limits.max_resources);
    fnv_u32(&h, p->limits.max_total_encoding_dwords);
    fnv_u32(&h, p->limits.max_bindings_per_op);
    for (uint32_t i = 0; i < p->resource_count; i++) {
        fnv_u64(&h, res[i].handle);
        fnv_u32(&h, res[i].kind);
        fnv_u32(&h, res[i].ref_count);
        fnv_u64(&h, res[i].length);
        fnv_u64(&h, res[i].max_end);
    }
    for (uint32_t i = 0; i < p->pass_count; i++) fnv_pass(&h, &passes[i]);
    for (uint32_t i = 0; i < p->op_count; i++) fnv_op(&h, &ops[i]);
    return h;
}

/* ---- Immutable plan layout ---------------------------------------------- */
static int plan_layout(uint32_t pass_count, uint32_t op_count, uint32_t res_count,
                       uint64_t *passes_off, uint64_t *ops_off,
                       uint64_t *resources_off, uint64_t *total_bytes)
{
    uint64_t off = plan_align8(sizeof(struct nvmtl_native_plan));
    *passes_off = off;
    int ok = 1;
    uint64_t size = plan_mul_u64(pass_count, sizeof(nvmtl_native_plan_pass_info_t), &ok);
    if (!ok) return 0;
    off = plan_align8(off + size);
    *ops_off = off;
    size = plan_mul_u64(op_count, sizeof(nvmtl_native_plan_op_t), &ok);
    if (!ok) return 0;
    off = plan_align8(off + size);
    *resources_off = off;
    size = plan_mul_u64(res_count, sizeof(nvmtl_native_plan_resource_info_t), &ok);
    if (!ok) return 0;
    off = plan_align8(off + size);
    *total_bytes = off;
    return 1;
}

static const nvmtl_native_plan_pass_info_t *plan_passes(const nvmtl_native_plan_t *p)
{
    return (const nvmtl_native_plan_pass_info_t *)((const uint8_t *)p + p->passes_off);
}

static nvmtl_native_plan_pass_info_t *plan_passes_mut(nvmtl_native_plan_t *p)
{
    return (nvmtl_native_plan_pass_info_t *)((uint8_t *)p + p->passes_off);
}

static const nvmtl_native_plan_op_t *plan_ops(const nvmtl_native_plan_t *p)
{
    return (const nvmtl_native_plan_op_t *)((const uint8_t *)p + p->ops_off);
}

static nvmtl_native_plan_op_t *plan_ops_mut(nvmtl_native_plan_t *p)
{
    return (nvmtl_native_plan_op_t *)((uint8_t *)p + p->ops_off);
}

static const nvmtl_native_plan_resource_info_t *plan_resources(
    const nvmtl_native_plan_t *p)
{
    return (const nvmtl_native_plan_resource_info_t *)((const uint8_t *)p +
                                                       p->resources_off);
}

static nvmtl_native_plan_resource_info_t *plan_resources_mut(nvmtl_native_plan_t *p)
{
    return (nvmtl_native_plan_resource_info_t *)((uint8_t *)p + p->resources_off);
}

/* ---- Builder ------------------------------------------------------------- */
static int builder_magic_ok(const nvmtl_native_plan_builder_t *b)
{
    return b && b->magic == NVMTL_NATIVE_PLAN_MAGIC &&
           b->abi_version == NVMTL_NATIVE_PLAN_ABI_VERSION;
}

int nvmtl_native_plan_builder_create(const nvmtl_native_plan_limits_t *limits,
                                     const nvmtl_native_resource_ops_t *resource_ops,
                                     nvmtl_native_plan_builder_t **out,
                                     char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    nvmtl_native_plan_limits_t lim;
    int rc;
    if (limits) {
        rc = limits_valid(limits, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        lim = *limits;
    } else {
        nvmtl_native_plan_limits_default(&lim);
    }
    if (resource_ops) {
        rc = nvmtl_native_plan_resource_ops_check(resource_ops, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    nvmtl_native_plan_builder_t *b =
        (nvmtl_native_plan_builder_t *)calloc(1u, sizeof *b);
    if (!b) {
        plan_err(err, err_len, "out of memory allocating plan builder");
        return NVMTL_NATIVE_PLAN_ERR_NOMEM;
    }
    b->magic = NVMTL_NATIVE_PLAN_MAGIC;
    b->abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    b->limits = lim;
    if (resource_ops) {
        b->resource_ops = *resource_ops;
        b->has_resource_ops = 1u;
    }
    *out = b;
    return NVMTL_NATIVE_PLAN_OK;
}

static void builder_free_arrays(nvmtl_native_plan_builder_t *b)
{
    free(b->passes);
    free(b->ops);
    free(b->resources);
    free(b->staged_ops);
    b->passes = NULL;
    b->ops = NULL;
    b->resources = NULL;
    b->staged_ops = NULL;
    b->pass_count = b->pass_cap = 0u;
    b->op_count = b->op_cap = 0u;
    b->resource_count = b->resource_cap = 0u;
    b->staged_count = b->staged_cap = 0u;
    b->total_encoding_dwords = 0u;
    b->staged_encoding_dwords = 0u;
    b->pass_open = 0;
    b->open_pass_kind = 0u;
    memset(&b->open_pass_info, 0, sizeof b->open_pass_info);
}

void nvmtl_native_plan_builder_destroy(nvmtl_native_plan_builder_t *b)
{
    if (!b) return;
    if (b->magic == NVMTL_NATIVE_PLAN_MAGIC) builder_free_arrays(b);
    b->magic = 0u;
    free(b);
}

static int grow_ops(nvmtl_native_plan_op_t **arr, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return 1;
    uint32_t next = *cap ? *cap * 2u : 8u;
    while (next < need) {
        if (next > NVMTL_NATIVE_PLAN_MAX_OPS) {
            next = NVMTL_NATIVE_PLAN_MAX_OPS;
            break;
        }
        next *= 2u;
    }
    if (next < need) next = need;
    nvmtl_native_plan_op_t *p =
        (nvmtl_native_plan_op_t *)realloc(*arr, (size_t)next * sizeof **arr);
    if (!p) return 0;
    *arr = p;
    *cap = next;
    return 1;
}

int nvmtl_native_plan_builder_mark(const nvmtl_native_plan_builder_t *b,
                                   nvmtl_native_plan_builder_mark_t *out_mark)
{
    if (!builder_magic_ok(b) || !out_mark) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (b->pass_open) return NVMTL_NATIVE_PLAN_ERR_BUILDER_STATE;
    memset(out_mark, 0, sizeof *out_mark);
    out_mark->pass_count = b->pass_count;
    out_mark->op_count = b->op_count;
    out_mark->resource_count = b->resource_count;
    out_mark->pass_open = 0u;
    out_mark->total_encoding_dwords = b->total_encoding_dwords;
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_builder_rollback(nvmtl_native_plan_builder_t *b,
                                       const nvmtl_native_plan_builder_mark_t *mark)
{
    if (!builder_magic_ok(b) || !mark) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (mark->pass_count > b->pass_count || mark->op_count > b->op_count ||
        mark->resource_count > b->resource_count ||
        mark->total_encoding_dwords > b->total_encoding_dwords)
        return NVMTL_NATIVE_PLAN_ERR_BUILDER_STATE;
    b->pass_count = mark->pass_count;
    b->op_count = mark->op_count;
    b->resource_count = mark->resource_count;
    b->total_encoding_dwords = mark->total_encoding_dwords;
    b->staged_count = 0u;
    b->staged_encoding_dwords = 0u;
    b->pass_open = 0;
    b->open_pass_kind = 0u;
    memset(&b->open_pass_info, 0, sizeof b->open_pass_info);
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_builder_add_resource(nvmtl_native_plan_builder_t *b,
                                           nvmtl_native_resource_handle_t handle,
                                           uint32_t kind, uint64_t length,
                                           char *err, size_t err_len)
{
    if (!builder_magic_ok(b)) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (!nvmtl_native_resource_handle_valid(handle)) {
        plan_err(err, err_len, "resource handle is not non-zero with a generation");
        return NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION;
    }
    if (kind != NVMTL_NATIVE_RESOURCE_KIND_BUFFER &&
        kind != NVMTL_NATIVE_RESOURCE_KIND_TEXTURE &&
        kind != NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET) {
        plan_err(err, err_len, "resource kind %u is invalid", kind);
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (length == 0u) {
        plan_err(err, err_len, "resource extent must be non-zero");
        return NVMTL_NATIVE_PLAN_ERR_BOUNDS;
    }
    for (uint32_t i = 0; i < b->resource_count; i++) {
        if (b->resources[i].handle != handle) continue;
        if (b->resources[i].kind != kind) {
            plan_err(err, err_len, "resource handle kind conflicts with existing declaration");
            return NVMTL_NATIVE_PLAN_ERR_RESOURCE_DUPLICATE;
        }
        if (b->resources[i].length != length) {
            plan_err(err, err_len, "resource handle extent conflicts with existing declaration");
            return NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT;
        }
        return NVMTL_NATIVE_PLAN_OK;
    }
    if (b->resource_count >= b->limits.max_resources) {
        plan_err(err, err_len, "resource budget %u exceeded", b->limits.max_resources);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES;
    }
    if (b->resource_count == b->resource_cap) {
        uint32_t next = b->resource_cap ? b->resource_cap * 2u : 8u;
        if (next > NVMTL_NATIVE_PLAN_MAX_RESOURCES)
            next = NVMTL_NATIVE_PLAN_MAX_RESOURCES;
        nvmtl_native_plan_resource_info_t *p =
            (nvmtl_native_plan_resource_info_t *)realloc(
                b->resources, (size_t)next * sizeof *b->resources);
        if (!p) {
            plan_err(err, err_len, "out of memory growing resource table");
            return NVMTL_NATIVE_PLAN_ERR_NOMEM;
        }
        b->resources = p;
        b->resource_cap = next;
    }
    nvmtl_native_plan_resource_info_t *e = &b->resources[b->resource_count++];
    memset(e, 0, sizeof *e);
    e->handle = handle;
    e->kind = kind;
    e->length = length;
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_builder_begin_pass(
    nvmtl_native_plan_builder_t *b, uint32_t kind,
    const nvmtl_native_plan_pass_info_t *render_info, char *err, size_t err_len)
{
    if (!builder_magic_ok(b)) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (b->pass_open) {
        plan_err(err, err_len, "a pass is already open");
        return NVMTL_NATIVE_PLAN_ERR_PASS_STATE;
    }
    if (kind != NVMTL_NATIVE_PLAN_PASS_COMPUTE && kind != NVMTL_NATIVE_PLAN_PASS_RENDER) {
        plan_err(err, err_len, "unknown pass kind %u", kind);
        return NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
    }
    if (b->pass_count + 1u > b->limits.max_passes) {
        plan_err(err, err_len, "pass budget %u exceeded", b->limits.max_passes);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES;
    }
    nvmtl_native_plan_pass_info_t info;
    memset(&info, 0, sizeof info);
    info.kind = kind;
    if (kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
        if (render_info) {
            plan_err(err, err_len, "compute pass must not carry render metadata");
            return NVMTL_NATIVE_PLAN_ERR_ARG;
        }
    } else {
        if (!render_info) {
            plan_err(err, err_len, "render pass requires render metadata");
            return NVMTL_NATIVE_PLAN_ERR_ARG;
        }
        info.width = render_info->width;
        info.height = render_info->height;
        info.pitch = render_info->pitch;
        info.format = render_info->format;
        info.load_action = render_info->load_action;
        info.store_action = render_info->store_action;
        for (uint32_t i = 0; i < 4u; i++) info.clear_color[i] = render_info->clear_color[i];
        ref_norm(&info.target, &render_info->target);
    }
    int rc = validate_pass_metadata(&info, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
        const nvmtl_native_plan_resource_info_t *r =
            res_find(b->resources, b->resource_count, info.target.handle);
        if (!r) {
            plan_err(err, err_len, "render pass target handle is undeclared");
            return NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
        }
        if (r->kind != NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET) {
            plan_err(err, err_len, "render pass target resource kind is not a render target");
            return NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
        }
        if (r->length != info.target.length) {
            plan_err(err, err_len, "render pass target extent disagrees with resource declaration");
            return NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT;
        }
    }
    b->open_pass_info = info;
    b->open_pass_kind = kind;
    b->pass_open = 1;
    b->staged_count = 0u;
    b->staged_encoding_dwords = 0u;
    return NVMTL_NATIVE_PLAN_OK;
}

static int op_binding_count(const nvmtl_native_plan_op_t *op)
{
    if (op->kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH)
        return (int)op->u.compute.buffer_count;
    if (op->kind == NVMTL_NATIVE_PLAN_OP_RENDER_DRAW) {
        const nvmtl_native_plan_render_draw_t *r = &op->u.render;
        return 1 + (r->vertex_buffer_count ? 1 : 0) +
               (int)r->fragment_buffer_count;
    }
    return -1;
}

static int builder_add_op(nvmtl_native_plan_builder_t *b,
                          nvmtl_native_plan_op_t *op_norm, uint32_t expected_kind,
                          const nvmtl_native_plan_compute_dispatch_t *cop,
                          const nvmtl_native_plan_render_draw_t *rop,
                          char *err, size_t err_len)
{
    if (!b->pass_open) {
        plan_err(err, err_len, "operation requires an open pass");
        return NVMTL_NATIVE_PLAN_ERR_PASS_STATE;
    }
    if (b->open_pass_kind != expected_kind) {
        plan_err(err, err_len, "operation kind does not match open pass kind");
        return NVMTL_NATIVE_PLAN_ERR_OP_KIND;
    }
    /* Normalize to zero padding, then validate. */
    memset(op_norm, 0, sizeof *op_norm);
    op_norm->kind = expected_kind;
    op_norm->op_index = b->staged_count;
    int rc = NVMTL_NATIVE_PLAN_OK;
    if (expected_kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH) {
        compute_op_norm(&op_norm->u.compute, cop);
        if (op_norm->u.compute.source_index != b->staged_count) {
            plan_err(err, err_len, "compute source_index %u does not match pass order %u",
                     op_norm->u.compute.source_index, b->staged_count);
            return NVMTL_NATIVE_PLAN_ERR_ORDER;
        }
        rc = validate_compute_fields(&op_norm->u.compute, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    } else {
        render_op_norm(&op_norm->u.render, rop);
        if (op_norm->u.render.source_index != b->staged_count) {
            plan_err(err, err_len, "render source_index %u does not match pass order %u",
                     op_norm->u.render.source_index, b->staged_count);
            return NVMTL_NATIVE_PLAN_ERR_ORDER;
        }
        rc = validate_render_fields(&op_norm->u.render, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        if (!ref_equal(&op_norm->u.render.target, &b->open_pass_info.target)) {
            plan_err(err, err_len, "render draw target disagrees with render pass target");
            return NVMTL_NATIVE_PLAN_ERR_OP_INVALID;
        }
    }
    const int bindings = op_binding_count(op_norm);
    if (bindings < 0 || (uint32_t)bindings > b->limits.max_bindings_per_op) {
        plan_err(err, err_len, "operation binding budget %u exceeded",
                 b->limits.max_bindings_per_op);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS;
    }
    if (b->op_count + b->staged_count + 1u > b->limits.max_ops) {
        plan_err(err, err_len, "total op budget %u exceeded", b->limits.max_ops);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS;
    }
    if (b->staged_count + 1u > b->limits.max_ops_per_pass) {
        plan_err(err, err_len, "per-pass op budget %u exceeded",
                 b->limits.max_ops_per_pass);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS;
    }
    const uint64_t dwords = expected_kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH
                                ? op_norm->u.compute.encoding.dwords
                                : op_norm->u.render.encoding.dwords;
    const uint64_t budget = b->limits.max_total_encoding_dwords;
    if (b->total_encoding_dwords > budget ||
        b->staged_encoding_dwords > budget - b->total_encoding_dwords ||
        dwords > budget - b->total_encoding_dwords - b->staged_encoding_dwords) {
        plan_err(err, err_len, "encoding dword budget %llu exceeded",
                 (unsigned long long)budget);
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING;
    }
    /* Every referenced resource must be declared with a matching extent/kind. */
    uint32_t ref_counts[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    uint64_t max_ends[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    int used[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    memset(ref_counts, 0, sizeof ref_counts);
    memset(max_ends, 0, sizeof max_ends);
    memset(used, 0, sizeof used);
    uint32_t used_count = 0u;
    rc = account_op_resources(op_norm, b->resources, b->resource_count,
                              ref_counts, max_ends, &used_count, used,
                              err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (!grow_ops(&b->staged_ops, &b->staged_cap, b->staged_count + 1u)) {
        plan_err(err, err_len, "out of memory growing staged operations");
        return NVMTL_NATIVE_PLAN_ERR_NOMEM;
    }
    b->staged_ops[b->staged_count++] = *op_norm;
    b->staged_encoding_dwords += dwords;
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_builder_add_compute(
    nvmtl_native_plan_builder_t *b, const nvmtl_native_plan_compute_dispatch_t *op,
    char *err, size_t err_len)
{
    if (!builder_magic_ok(b)) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (!op) {
        plan_err(err, err_len, "compute operation is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    nvmtl_native_plan_op_t norm;
    return builder_add_op(b, &norm, NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH, op, NULL,
                          err, err_len);
}

int nvmtl_native_plan_builder_add_render(
    nvmtl_native_plan_builder_t *b, const nvmtl_native_plan_render_draw_t *op,
    char *err, size_t err_len)
{
    if (!builder_magic_ok(b)) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (!op) {
        plan_err(err, err_len, "render operation is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    nvmtl_native_plan_op_t norm;
    return builder_add_op(b, &norm, NVMTL_NATIVE_PLAN_OP_RENDER_DRAW, NULL, op,
                          err, err_len);
}

int nvmtl_native_plan_builder_end_pass(nvmtl_native_plan_builder_t *b,
                                       char *err, size_t err_len)
{
    if (!builder_magic_ok(b)) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (!b->pass_open) {
        plan_err(err, err_len, "no pass is open");
        return NVMTL_NATIVE_PLAN_ERR_PASS_STATE;
    }
    if (b->staged_count == 0u) {
        plan_err(err, err_len, "pass has no operations");
        return NVMTL_NATIVE_PLAN_ERR_PASS_STATE;
    }
    const uint32_t need_ops = b->op_count + b->staged_count;
    if (need_ops > NVMTL_NATIVE_PLAN_MAX_OPS ||
        need_ops > b->limits.max_ops) {
        plan_err(err, err_len, "total op budget exceeded");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS;
    }
    if (b->staged_count > b->limits.max_ops_per_pass) {
        plan_err(err, err_len, "per-pass op budget exceeded");
        return NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS;
    }
    if (!grow_ops(&b->ops, &b->op_cap, need_ops)) {
        plan_err(err, err_len, "out of memory growing committed operations");
        return NVMTL_NATIVE_PLAN_ERR_NOMEM;
    }
    if (b->pass_count + 1u > b->pass_cap) {
        uint32_t next = b->pass_cap ? b->pass_cap * 2u : 4u;
        if (next > NVMTL_NATIVE_PLAN_MAX_PASSES) next = NVMTL_NATIVE_PLAN_MAX_PASSES;
        nvmtl_native_plan_pass_info_t *p =
            (nvmtl_native_plan_pass_info_t *)realloc(
                b->passes, (size_t)next * sizeof *b->passes);
        if (!p) {
            plan_err(err, err_len, "out of memory growing pass table");
            return NVMTL_NATIVE_PLAN_ERR_NOMEM;
        }
        b->passes = p;
        b->pass_cap = next;
    }
    for (uint32_t i = 0; i < b->staged_count; i++) {
        nvmtl_native_plan_op_t op = b->staged_ops[i];
        op.pass_index = b->pass_count;
        op.op_index = i;
        b->ops[b->op_count + i] = op;
    }
    nvmtl_native_plan_pass_info_t info;
    pass_info_norm(&info, &b->open_pass_info);
    info.op_count = b->staged_count;
    info.first_op = b->op_count;
    b->passes[b->pass_count] = info;
    b->op_count = need_ops;
    b->pass_count++;
    b->total_encoding_dwords += b->staged_encoding_dwords;
    b->staged_count = 0u;
    b->staged_encoding_dwords = 0u;
    b->pass_open = 0;
    b->open_pass_kind = 0u;
    memset(&b->open_pass_info, 0, sizeof b->open_pass_info);
    return NVMTL_NATIVE_PLAN_OK;
}

uint32_t nvmtl_native_plan_builder_pass_count(const nvmtl_native_plan_builder_t *b)
{
    if (!builder_magic_ok(b)) return 0u;
    return b->pass_count;
}

/* ---- Plan validation shared by finalize and validate --------------------- */
static int plan_check_content(const struct nvmtl_native_plan *p,
                              const nvmtl_native_plan_pass_info_t *passes,
                              const nvmtl_native_plan_op_t *ops,
                              const nvmtl_native_plan_resource_info_t *res,
                              char *err, size_t err_len)
{
    int rc = limits_valid(&p->limits, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    if (p->pass_count == 0u || p->pass_count > p->limits.max_passes ||
        p->pass_count > NVMTL_NATIVE_PLAN_MAX_PASSES) {
        plan_err(err, err_len, "plan pass count is outside the budget");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    if (p->op_count == 0u || p->op_count > p->limits.max_ops ||
        p->op_count > NVMTL_NATIVE_PLAN_MAX_OPS) {
        plan_err(err, err_len, "plan op count is outside the budget");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    if (p->resource_count > p->limits.max_resources ||
        p->resource_count > NVMTL_NATIVE_PLAN_MAX_RESOURCES) {
        plan_err(err, err_len, "plan resource count is outside the budget");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    uint32_t ref_counts[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    uint64_t max_ends[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    int used[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    memset(ref_counts, 0, sizeof ref_counts);
    memset(max_ends, 0, sizeof max_ends);
    memset(used, 0, sizeof used);
    uint32_t used_count = 0u;
    uint32_t op_cursor = 0u;
    uint64_t dword_sum = 0u;
    for (uint32_t pi = 0; pi < p->pass_count; pi++) {
        const nvmtl_native_plan_pass_info_t *pass = &passes[pi];
        rc = validate_pass_metadata(pass, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        if (pass->op_count == 0u || pass->op_count > p->limits.max_ops_per_pass) {
            plan_err(err, err_len, "pass %u op count %u is outside the budget",
                     pi, pass->op_count);
            return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
        if (pass->first_op != op_cursor) {
            plan_err(err, err_len, "pass %u first_op %u is not contiguous (%u)",
                     pi, pass->first_op, op_cursor);
            return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
        op_cursor += pass->op_count;
        if (op_cursor > p->op_count) {
            plan_err(err, err_len, "pass %u op range exceeds plan op count", pi);
            return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
        if (pass->kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
            const nvmtl_native_plan_resource_info_t *r =
                res_find(res, p->resource_count, pass->target.handle);
            if (!r) {
                plan_err(err, err_len, "pass %u target handle is undeclared", pi);
                return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            }
            if (r->kind != NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET ||
                r->length != pass->target.length) {
                plan_err(err, err_len, "pass %u target resource declaration mismatch", pi);
                return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            }
        }
        for (uint32_t oi = 0; oi < pass->op_count; oi++) {
            const nvmtl_native_plan_op_t *op = &ops[pass->first_op + oi];
            if (op->pass_index != pi || op->op_index != oi || op->reserved != 0u) {
                plan_err(err, err_len, "op %u/%u index fields are inconsistent", pi, oi);
                return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            }
            if (pass->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
                if (op->kind != NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH) {
                    plan_err(err, err_len, "compute pass %u contains non-compute op", pi);
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                if (op->u.compute.source_index != oi) {
                    plan_err(err, err_len, "compute op order source_index mismatch");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                rc = validate_compute_fields(&op->u.compute, err, err_len);
                if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                if (op_binding_count(op) > (int)p->limits.max_bindings_per_op) {
                    plan_err(err, err_len, "compute op binding budget exceeded");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                if (op->u.compute.encoding.dwords >
                    p->limits.max_total_encoding_dwords - dword_sum) {
                    plan_err(err, err_len, "plan encoding budget exceeded");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                dword_sum += op->u.compute.encoding.dwords;
            } else {
                if (op->kind != NVMTL_NATIVE_PLAN_OP_RENDER_DRAW) {
                    plan_err(err, err_len, "render pass %u contains non-render op", pi);
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                if (op->u.render.source_index != oi) {
                    plan_err(err, err_len, "render op order source_index mismatch");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                rc = validate_render_fields(&op->u.render, err, err_len);
                if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                if (!ref_equal(&op->u.render.target, &pass->target)) {
                    plan_err(err, err_len, "render op target disagrees with pass target");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                if (op_binding_count(op) > (int)p->limits.max_bindings_per_op) {
                    plan_err(err, err_len, "render op binding budget exceeded");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                if (op->u.render.encoding.dwords >
                    p->limits.max_total_encoding_dwords - dword_sum) {
                    plan_err(err, err_len, "plan encoding budget exceeded");
                    return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                }
                dword_sum += op->u.render.encoding.dwords;
            }
            rc = account_op_resources(op, res, p->resource_count, ref_counts,
                                      max_ends, &used_count, used, err, err_len);
            if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
    }
    if (op_cursor != p->op_count) {
        plan_err(err, err_len, "pass op ranges do not cover plan ops");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    if (dword_sum != p->total_encoding_dwords ||
        dword_sum > p->limits.max_total_encoding_dwords) {
        plan_err(err, err_len, "plan encoding dword total is inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    for (uint32_t i = 0; i < p->resource_count; i++) {
        if (!nvmtl_native_resource_handle_valid(res[i].handle) ||
            res[i].length == 0u ||
            res[i].kind < NVMTL_NATIVE_RESOURCE_KIND_BUFFER ||
            res[i].kind > NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET) {
            plan_err(err, err_len, "resource %u declaration is invalid", i);
            return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
        for (uint32_t j = i + 1u; j < p->resource_count; j++) {
            if (res[j].handle == res[i].handle) {
                plan_err(err, err_len, "resource handles are duplicated");
                return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            }
        }
        if (res[i].ref_count != ref_counts[i] || ref_counts[i] == 0u ||
            res[i].max_end != max_ends[i] || res[i].max_end > res[i].length) {
            plan_err(err, err_len, "resource %u reference accounting mismatch", i);
            return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int plan_layout_matches(const struct nvmtl_native_plan *p)
{
    uint64_t po = 0u, oo = 0u, ro = 0u, total = 0u;
    if (!plan_layout(p->pass_count, p->op_count, p->resource_count,
                     &po, &oo, &ro, &total))
        return 0;
    return p->passes_off == po && p->ops_off == oo &&
           p->resources_off == ro && p->total_bytes == total;
}

static int plan_represents(const struct nvmtl_native_plan *p,
                           const nvmtl_native_plan_pass_info_t *passes,
                           const nvmtl_native_plan_op_t *ops,
                           const nvmtl_native_plan_resource_info_t *res,
                           char *err, size_t err_len)
{
    if (!p || !passes || !ops || !res) {
        plan_err(err, err_len, "plan is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    if (p->magic != NVMTL_NATIVE_PLAN_MAGIC ||
        p->abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION ||
        p->layout_version != NVMTL_NATIVE_PLAN_LAYOUT_U32 ||
        !plan_layout_matches(p)) {
        plan_err(err, err_len, "plan header or layout is invalid");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    int rc = plan_check_content(p, passes, ops, res, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    const uint64_t digest = plan_compute_digest(p, passes, ops, res);
    if (digest != p->digest) {
        plan_err(err, err_len, "plan digest mismatch");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_builder_finalize(nvmtl_native_plan_builder_t *b,
                                       nvmtl_native_plan_t **out_plan,
                                       char *err, size_t err_len)
{
    if (out_plan) *out_plan = NULL;
    if (err && err_len) err[0] = 0;
    if (!builder_magic_ok(b) || !out_plan) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (b->pass_open) {
        plan_err(err, err_len, "cannot finalize with an open pass");
        return NVMTL_NATIVE_PLAN_ERR_PASS_STATE;
    }
    if (b->pass_count == 0u || b->op_count == 0u) {
        plan_err(err, err_len, "plan has no passes or operations");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_EMPTY;
    }
    if (b->resource_count == 0u) {
        plan_err(err, err_len, "plan has no resources");
        return NVMTL_NATIVE_PLAN_ERR_PLAN_EMPTY;
    }
    /* Validate content on the builder arrays (temporary resource accounting). */
    nvmtl_native_plan_resource_info_t res_tmp[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    if (b->resource_count > NVMTL_NATIVE_PLAN_MAX_RESOURCES)
        return NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
    for (uint32_t i = 0; i < b->resource_count; i++) {
        res_tmp[i] = b->resources[i];
        res_tmp[i].ref_count = 0u;
        res_tmp[i].max_end = 0u;
    }
    uint32_t ref_counts[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    uint64_t max_ends[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    int used[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    memset(ref_counts, 0, sizeof ref_counts);
    memset(max_ends, 0, sizeof max_ends);
    memset(used, 0, sizeof used);
    uint32_t used_count = 0u;
    uint64_t dword_sum = 0u;
    int rc = NVMTL_NATIVE_PLAN_OK;
    uint32_t op_cursor = 0u;
    for (uint32_t pi = 0; pi < b->pass_count; pi++) {
        const nvmtl_native_plan_pass_info_t *pass = &b->passes[pi];
        rc = validate_pass_metadata(pass, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) goto fail;
        if (pass->op_count == 0u ||
            pass->op_count > b->limits.max_ops_per_pass ||
            pass->first_op != op_cursor) {
            plan_err(err, err_len, "pass %u range is invalid", pi);
            rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            goto fail;
        }
        op_cursor += pass->op_count;
        if (op_cursor > b->op_count) {
            plan_err(err, err_len, "pass %u range exceeds op count", pi);
            rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
            goto fail;
        }
        for (uint32_t oi = 0; oi < pass->op_count; oi++) {
            const nvmtl_native_plan_op_t *op = &b->ops[pass->first_op + oi];
            if (op->pass_index != pi || op->op_index != oi ||
                op->kind != (pass->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE
                                 ? NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH
                                 : NVMTL_NATIVE_PLAN_OP_RENDER_DRAW)) {
                plan_err(err, err_len, "op %u/%u kind/index mismatch", pi, oi);
                rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                goto fail;
            }
            if (pass->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
                if (op->u.compute.source_index != oi ||
                    op_binding_count(op) > (int)b->limits.max_bindings_per_op) {
                    plan_err(err, err_len, "compute op order/budget invalid");
                    rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                    goto fail;
                }
                if (op->u.compute.encoding.dwords >
                    b->limits.max_total_encoding_dwords - dword_sum) {
                    plan_err(err, err_len, "encoding budget exceeded");
                    rc = NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING;
                    goto fail;
                }
                dword_sum += op->u.compute.encoding.dwords;
            } else {
                if (op->u.render.source_index != oi ||
                    !ref_equal(&op->u.render.target, &pass->target) ||
                    op_binding_count(op) > (int)b->limits.max_bindings_per_op) {
                    plan_err(err, err_len, "render op order/target/budget invalid");
                    rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
                    goto fail;
                }
                if (op->u.render.encoding.dwords >
                    b->limits.max_total_encoding_dwords - dword_sum) {
                    plan_err(err, err_len, "encoding budget exceeded");
                    rc = NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING;
                    goto fail;
                }
                dword_sum += op->u.render.encoding.dwords;
            }
            rc = account_op_resources(op, res_tmp, b->resource_count,
                                      ref_counts, max_ends, &used_count, used,
                                      err, err_len);
            if (rc != NVMTL_NATIVE_PLAN_OK) goto fail;
        }
    }
    if (op_cursor != b->op_count || dword_sum != b->total_encoding_dwords) {
        plan_err(err, err_len, "pass/op ranges or dword total are inconsistent");
        rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        goto fail;
    }
    for (uint32_t i = 0; i < b->resource_count; i++) {
        if (ref_counts[i] == 0u) {
            plan_err(err, err_len, "resource handle is declared but never referenced");
            rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNUSED;
            goto fail;
        }
        res_tmp[i].ref_count = ref_counts[i];
        res_tmp[i].max_end = max_ends[i];
    }
    /* 3E resource liveness/generation/extent query (optional). */
    if (b->has_resource_ops) {
        rc = nvmtl_native_plan_resource_ops_check(&b->resource_ops, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) goto fail;
        for (uint32_t i = 0; i < b->resource_count; i++) {
            nvmtl_native_resource_info_t info;
            memset(&info, 0, sizeof info);
            int qrc = b->resource_ops.query(b->resource_ops.ctx, res_tmp[i].handle, &info);
            if (qrc != 0) {
                plan_err(err, err_len, "3E resource query failed for handle");
                rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME;
                goto fail;
            }
            if (info.abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION ||
                info.reserved != 0u) {
                plan_err(err, err_len, "3E resource info ABI/reserved mismatch");
                rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
                goto fail;
            }
            if (info.live != 1u || info.handle != res_tmp[i].handle) {
                plan_err(err, err_len, "3E resource handle is stale or not live");
                rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME;
                goto fail;
            }
            if (info.kind != res_tmp[i].kind) {
                plan_err(err, err_len, "3E resource kind mismatch");
                rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
                goto fail;
            }
            if (info.length < res_tmp[i].length || info.length < res_tmp[i].max_end) {
                plan_err(err, err_len, "3E resource extent is shorter than required");
                rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT;
                goto fail;
            }
        }
    }
    uint64_t passes_off = 0u, ops_off = 0u, resources_off = 0u, total_bytes = 0u;
    if (!plan_layout(b->pass_count, b->op_count, b->resource_count,
                     &passes_off, &ops_off, &resources_off, &total_bytes) ||
        total_bytes > (uint64_t)SIZE_MAX) {
        plan_err(err, err_len, "plan size overflows");
        rc = NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID;
        goto fail;
    }
    struct nvmtl_native_plan *plan =
        (struct nvmtl_native_plan *)calloc(1u, (size_t)total_bytes);
    if (!plan) {
        plan_err(err, err_len, "out of memory allocating immutable plan");
        rc = NVMTL_NATIVE_PLAN_ERR_NOMEM;
        goto fail;
    }
    plan->magic = NVMTL_NATIVE_PLAN_MAGIC;
    plan->abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    plan->pass_count = b->pass_count;
    plan->op_count = b->op_count;
    plan->resource_count = b->resource_count;
    plan->layout_version = NVMTL_NATIVE_PLAN_LAYOUT_U32;
    plan->passes_off = passes_off;
    plan->ops_off = ops_off;
    plan->resources_off = resources_off;
    plan->total_bytes = total_bytes;
    plan->total_encoding_dwords = dword_sum;
    plan->limits = b->limits;
    nvmtl_native_plan_pass_info_t *pp = plan_passes_mut(plan);
    nvmtl_native_plan_op_t *op = plan_ops_mut(plan);
    nvmtl_native_plan_resource_info_t *rp = plan_resources_mut(plan);
    memcpy(pp, b->passes, (size_t)b->pass_count * sizeof *pp);
    memcpy(op, b->ops, (size_t)b->op_count * sizeof *op);
    memcpy(rp, res_tmp, (size_t)b->resource_count * sizeof *rp);
    plan->digest = plan_compute_digest(plan, pp, op, rp);
    rc = plan_represents(plan, pp, op, rp, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        free(plan);
        goto fail;
    }
    *out_plan = plan;
    builder_free_arrays(b);
    return NVMTL_NATIVE_PLAN_OK;

fail:
    return rc;
}

/* ---- Immutable accessors / validation ----------------------------------- */
static int plan_basic_ok(const nvmtl_native_plan_t *plan)
{
    return plan && plan->magic == NVMTL_NATIVE_PLAN_MAGIC &&
           plan->abi_version == NVMTL_NATIVE_PLAN_ABI_VERSION;
}

void nvmtl_native_plan_destroy(nvmtl_native_plan_t *plan)
{
    if (!plan) return;
    if (plan->magic == NVMTL_NATIVE_PLAN_MAGIC) {
        plan->magic = 0u;
        free(plan);
    }
}

uint32_t nvmtl_native_plan_pass_count(const nvmtl_native_plan_t *plan)
{
    return plan_basic_ok(plan) ? plan->pass_count : 0u;
}

uint32_t nvmtl_native_plan_op_count(const nvmtl_native_plan_t *plan)
{
    return plan_basic_ok(plan) ? plan->op_count : 0u;
}

uint32_t nvmtl_native_plan_resource_count(const nvmtl_native_plan_t *plan)
{
    return plan_basic_ok(plan) ? plan->resource_count : 0u;
}

int nvmtl_native_plan_get_pass(const nvmtl_native_plan_t *plan, uint32_t pass_index,
                               nvmtl_native_plan_pass_info_t *out)
{
    if (!plan_basic_ok(plan) || !out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (pass_index >= plan->pass_count) return NVMTL_NATIVE_PLAN_ERR_ARG;
    pass_info_norm(out, &plan_passes(plan)[pass_index]);
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_get_op(const nvmtl_native_plan_t *plan, uint32_t pass_index,
                             uint32_t op_index, nvmtl_native_plan_op_t *out)
{
    if (!plan_basic_ok(plan) || !out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (pass_index >= plan->pass_count) return NVMTL_NATIVE_PLAN_ERR_ARG;
    const nvmtl_native_plan_pass_info_t *pass = &plan_passes(plan)[pass_index];
    if (op_index >= pass->op_count) return NVMTL_NATIVE_PLAN_ERR_ARG;
    const nvmtl_native_plan_op_t *src = &plan_ops(plan)[pass->first_op + op_index];
    memset(out, 0, sizeof *out);
    out->kind = src->kind;
    out->pass_index = src->pass_index;
    out->op_index = src->op_index;
    out->reserved = 0u;
    if (src->kind == NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH)
        compute_op_norm(&out->u.compute, &src->u.compute);
    else
        render_op_norm(&out->u.render, &src->u.render);
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_get_resource(const nvmtl_native_plan_t *plan,
                                   uint32_t resource_index,
                                   nvmtl_native_plan_resource_info_t *out)
{
    if (!plan_basic_ok(plan) || !out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    if (resource_index >= plan->resource_count) return NVMTL_NATIVE_PLAN_ERR_ARG;
    *out = plan_resources(plan)[resource_index];
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_find_resource(const nvmtl_native_plan_t *plan,
                                    nvmtl_native_resource_handle_t handle,
                                    nvmtl_native_plan_resource_info_t *out)
{
    if (!plan_basic_ok(plan) || !out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    const nvmtl_native_plan_resource_info_t *r =
        res_find(plan_resources(plan), plan->resource_count, handle);
    if (!r) return NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
    *out = *r;
    return NVMTL_NATIVE_PLAN_OK;
}

uint64_t nvmtl_native_plan_digest(const nvmtl_native_plan_t *plan)
{
    return plan_basic_ok(plan) ? plan->digest : 0ull;
}

int nvmtl_native_plan_validate(const nvmtl_native_plan_t *plan,
                               char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!plan) {
        plan_err(err, err_len, "plan is null");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    return plan_represents(plan, plan_passes(plan), plan_ops(plan),
                           plan_resources(plan), err, err_len);
}

/* ---- Submission boundary ------------------------------------------------- */
static int check_resource_handle_3e(const nvmtl_native_resource_ops_t *ops,
                                    const nvmtl_native_plan_resource_info_t *res,
                                    char *err, size_t err_len)
{
    nvmtl_native_resource_info_t info;
    memset(&info, 0, sizeof info);
    if (ops->query(ops->ctx, res->handle, &info) != 0) {
        plan_err(err, err_len, "3E resource query failed for handle");
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME;
    }
    if (info.abi_version != NVMTL_NATIVE_PLAN_ABI_VERSION || info.reserved != 0u) {
        plan_err(err, err_len, "3E resource info ABI/reserved mismatch");
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
    }
    if (info.live != 1u || info.handle != res->handle) {
        plan_err(err, err_len, "3E resource handle is stale or not live");
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME;
    }
    if (info.kind != res->kind) {
        plan_err(err, err_len, "3E resource kind mismatch");
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH;
    }
    if (info.length < res->length || info.length < res->max_end) {
        plan_err(err, err_len, "3E resource extent is shorter than required");
        return NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_submit(const nvmtl_native_plan_t *plan,
                             const nvmtl_native_plan_submit_request_t *req,
                             nvmtl_native_submission_t *out_submission,
                             char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (out_submission) {
        out_submission->queue_id = 0u;
        out_submission->sequence = 0u;
    }
    if (!plan || !req || !out_submission) {
        plan_err(err, err_len, "null plan, request or submission output");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    int rc = nvmtl_native_plan_validate(plan, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (req->queue_id == 0u) {
        plan_err(err, err_len, "queue_id must be non-zero");
        return NVMTL_NATIVE_PLAN_ERR_QUEUE;
    }
    rc = nvmtl_native_plan_queue_ops_check(req->queue_ops, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    rc = nvmtl_native_plan_completion_ops_check(req->completion_ops, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (req->resource_ops) {
        rc = nvmtl_native_plan_resource_ops_check(req->resource_ops, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        const nvmtl_native_plan_resource_info_t *res = plan_resources(plan);
        for (uint32_t i = 0; i < plan->resource_count; i++) {
            rc = check_resource_handle_3e(req->resource_ops, &res[i], err, err_len);
            if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        }
    }
    uint64_t prior = 0u;
    int have_prior = 0;
    if (req->queue_ops->last_sequence) {
        if (req->queue_ops->last_sequence(req->queue_ops->ctx, req->queue_id, &prior) != 0) {
            plan_err(err, err_len, "3D last_sequence query failed");
            return NVMTL_NATIVE_PLAN_ERR_QUEUE;
        }
        have_prior = 1;
    }
    nvmtl_native_submission_t sub;
    memset(&sub, 0, sizeof sub);
    if (req->queue_ops->submit(req->queue_ops->ctx, req->queue_id, plan,
                               req->completion_ops, &sub) != 0) {
        plan_err(err, err_len, "3D queue submit callback rejected the plan");
        return NVMTL_NATIVE_PLAN_ERR_SUBMIT;
    }
    if (sub.queue_id != req->queue_id || sub.queue_id == 0u || sub.sequence == 0u) {
        plan_err(err, err_len, "3D submission identity is non-zero/inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_SEQUENCE;
    }
    if (have_prior && sub.sequence <= prior) {
        plan_err(err, err_len,
                 "3D queue sequence %llu is not greater than prior %llu",
                 (unsigned long long)sub.sequence, (unsigned long long)prior);
        return NVMTL_NATIVE_PLAN_ERR_SEQUENCE;
    }
    *out_submission = sub;
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_completion_init(const nvmtl_native_plan_t *plan,
                                      const nvmtl_native_submission_t *submission,
                                      int32_t status,
                                      nvmtl_native_completion_t *out)
{
    if (!out) return NVMTL_NATIVE_PLAN_ERR_ARG;
    memset(out, 0, sizeof *out);
    if (!plan || !submission) return NVMTL_NATIVE_PLAN_ERR_ARG;
    int rc = nvmtl_native_plan_validate(plan, NULL, 0u);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (submission->queue_id == 0u || submission->sequence == 0u)
        return NVMTL_NATIVE_PLAN_ERR_SEQUENCE;
    out->queue_id = submission->queue_id;
    out->sequence = submission->sequence;
    out->plan_digest = plan->digest;
    out->status = status;
    out->reserved = 0u;
    return NVMTL_NATIVE_PLAN_OK;
}

const char *nvmtl_native_plan_status_str(int status)
{
    switch (status) {
    case NVMTL_NATIVE_PLAN_OK: return "ok";
    case NVMTL_NATIVE_PLAN_ERR_ARG: return "invalid argument";
    case NVMTL_NATIVE_PLAN_ERR_NOMEM: return "out of memory";
    case NVMTL_NATIVE_PLAN_ERR_ABI: return "callback ABI mismatch";
    case NVMTL_NATIVE_PLAN_ERR_OPS: return "malformed callback table";
    case NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION: return "invalid resource handle generation";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_DUPLICATE: return "conflicting resource declaration";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN: return "undeclared resource handle";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNUSED: return "declared resource is unused";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT: return "resource extent mismatch";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME: return "resource lifetime invalid";
    case NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH: return "resource declaration mismatch";
    case NVMTL_NATIVE_PLAN_ERR_BOUNDS: return "resource bounds exceeded";
    case NVMTL_NATIVE_PLAN_ERR_PASS_STATE: return "pass state invalid";
    case NVMTL_NATIVE_PLAN_ERR_PASS_KIND: return "pass kind invalid";
    case NVMTL_NATIVE_PLAN_ERR_OP_KIND: return "operation kind does not match pass";
    case NVMTL_NATIVE_PLAN_ERR_ORDER: return "command order invariant violated";
    case NVMTL_NATIVE_PLAN_ERR_OP_INVALID: return "operation field invalid";
    case NVMTL_NATIVE_PLAN_ERR_PIPELINE: return "pipeline identity invalid";
    case NVMTL_NATIVE_PLAN_ERR_ENCODING: return "encoding summary invalid";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES: return "pass budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS: return "operation budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS: return "per-pass operation budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES: return "resource budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING: return "encoding dword budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS: return "binding budget exceeded";
    case NVMTL_NATIVE_PLAN_ERR_BUILDER_STATE: return "builder transaction state invalid";
    case NVMTL_NATIVE_PLAN_ERR_PLAN_EMPTY: return "plan empty";
    case NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID: return "immutable plan invalid";
    case NVMTL_NATIVE_PLAN_ERR_SOURCE: return "source capture invalid";
    case NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH: return "source capture mapping mismatch";
    case NVMTL_NATIVE_PLAN_ERR_VERIFY: return "plan differs from source sequence";
    case NVMTL_NATIVE_PLAN_ERR_QUEUE: return "queue layer error";
    case NVMTL_NATIVE_PLAN_ERR_SEQUENCE: return "submission sequence invalid";
    case NVMTL_NATIVE_PLAN_ERR_SUBMIT: return "queue submit rejected";
    default: return "unknown";
    }
}
