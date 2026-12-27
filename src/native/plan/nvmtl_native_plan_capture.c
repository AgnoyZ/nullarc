/*
 * NullArc - 3F native unified command plan: 2I / 2L capture adapters.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Reuses the existing pure-C capture validation and record interfaces. Raw
 * capture base tokens are intentionally dropped; a plan only stores opaque
 * generated resource handles, bounds metadata, pipeline identity and encoding
 * summary/digest values.
 */
#include "nvmtl_native_plan_capture.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pin numeric compatibility with the existing 2I/2L capture contracts. */
_Static_assert(NVMTL_NATIVE_PLAN_STAGE_COMPUTE == NVMTL_AIR_NVSC_STAGE_COMPUTE,
               "compute stage value drift");
_Static_assert(NVMTL_NATIVE_PLAN_STAGE_VERTEX == NVMTL_AIR_NVSC_STAGE_VERTEX,
               "vertex stage value drift");
_Static_assert(NVMTL_NATIVE_PLAN_STAGE_FRAGMENT == NVMTL_AIR_NVSC_STAGE_FRAGMENT,
               "fragment stage value drift");
_Static_assert(NVMTL_NATIVE_PLAN_ACCESS_READ == NVMTL_AIR_NVSC_ACCESS_READ,
               "access read value drift");
_Static_assert(NVMTL_NATIVE_PLAN_ACCESS_WRITE == NVMTL_AIR_NVSC_ACCESS_WRITE,
               "access write value drift");
_Static_assert(NVMTL_NATIVE_PLAN_ACCESS_READ_WRITE == NVMTL_AIR_NVSC_ACCESS_READ_WRITE,
               "access read_write value drift");
_Static_assert(NVMTL_NATIVE_PLAN_BUFFER_FLAG_ACCESSED ==
               NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED, "buffer flag drift");
_Static_assert(NVMTL_NATIVE_PLAN_BUFFER_FLAG_THREAD_EXTENT ==
               NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT, "buffer flag drift");
_Static_assert(NVMTL_NATIVE_PLAN_FMT_BGRA8_UNORM == NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
               "format drift");
_Static_assert(NVMTL_NATIVE_PLAN_FMT_BGRA8_SRGB == NVMTL_AIR_RENDER_FMT_BGRA8_SRGB,
               "format drift");
_Static_assert(NVMTL_NATIVE_PLAN_FMT_RGBA8_UNORM == NVMTL_AIR_RENDER_FMT_RGBA8_UNORM,
               "format drift");
_Static_assert(NVMTL_NATIVE_PLAN_FMT_RGBA8_SRGB == NVMTL_AIR_RENDER_FMT_RGBA8_SRGB,
               "format drift");
_Static_assert(NVMTL_NATIVE_PLAN_LOAD_DONT_CARE == NVMTL_AIR_RENDER_LOAD_DONT_CARE,
               "load action drift");
_Static_assert(NVMTL_NATIVE_PLAN_LOAD_LOAD == NVMTL_AIR_RENDER_LOAD_LOAD,
               "load action drift");
_Static_assert(NVMTL_NATIVE_PLAN_LOAD_CLEAR == NVMTL_AIR_RENDER_LOAD_CLEAR,
               "load action drift");
_Static_assert(NVMTL_NATIVE_PLAN_STORE_DONT_CARE == NVMTL_AIR_RENDER_STORE_DONT_CARE,
               "store action drift");
_Static_assert(NVMTL_NATIVE_PLAN_STORE_STORE == NVMTL_AIR_RENDER_STORE_STORE,
               "store action drift");
_Static_assert(NVMTL_NATIVE_PLAN_PRIM_TRIANGLE == NVMTL_AIR_RENDER_PRIM_TRIANGLE,
               "primitive type drift");
_Static_assert(NVMTL_NATIVE_PLAN_MAX_ENTRY == NVMTL_AIR_NVSC_MAX_ENTRY,
               "entry name capacity drift");
_Static_assert(NVMTL_NATIVE_PLAN_MAX_BINDINGS >= NVMTL_AIR_NVSC_MAX_BUFFERS,
               "plan binding capacity is smaller than capture buffers");
_Static_assert(NVMTL_NATIVE_PLAN_MAX_SCALARS >= NVMTL_AIR_NVSC_MAX_SCALARS,
               "plan scalar capacity is smaller than capture scalars");

static void cap_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static int mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static int copy_entry(char dst[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u],
                      const char src[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u],
                      char *err, size_t err_len, const char *label)
{
    size_t n = 0u;
    while (n <= NVMTL_NATIVE_PLAN_MAX_ENTRY && src[n] != '\0') n++;
    if (n == 0u || n > NVMTL_NATIVE_PLAN_MAX_ENTRY) {
        cap_err(err, err_len, "%s entry name is missing or too long", label);
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    memset(dst, 0, NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u);
    memcpy(dst, src, n);
    return NVMTL_NATIVE_PLAN_OK;
}

uint64_t nvmtl_native_plan_encoding_digest(const uint32_t *dwords, uint32_t count)
{
    if (!dwords || count == 0u) return 0ull;
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t v = dwords[i];
        for (unsigned b = 0; b < 4u; b++) {
            h ^= (uint64_t)((v >> (8u * b)) & 0xFFu);
            h *= 1099511628211ull;
        }
    }
    return h;
}

/* ---- Mapping validation -------------------------------------------------- */
static int validate_map(const nvmtl_native_plan_resource_map_t *map, size_t count,
                        char *err, size_t err_len)
{
    if (count == 0u || !map) {
        cap_err(err, err_len, "resource map is missing");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    for (size_t i = 0; i < count; i++) {
        if (map[i].capture_resource_id == 0u) {
            cap_err(err, err_len, "resource map entry %zu has zero capture id", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        if (!nvmtl_native_resource_handle_valid(map[i].handle)) {
            cap_err(err, err_len, "resource map entry %zu has invalid generated handle", i);
            return NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION;
        }
        for (size_t j = i + 1u; j < count; j++) {
            if (map[j].capture_resource_id == map[i].capture_resource_id) {
                cap_err(err, err_len, "resource map duplicates capture id");
                return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
            }
            if (map[j].handle == map[i].handle) {
                cap_err(err, err_len, "resource map duplicates unified handle");
                return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
            }
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int map_lookup(const nvmtl_native_plan_resource_map_t *map, size_t count,
                      uint64_t capture_id, nvmtl_native_resource_handle_t *out,
                      char *err, size_t err_len)
{
    if (capture_id == 0u) {
        cap_err(err, err_len, "capture record has zero resource id");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    for (size_t i = 0; i < count; i++) {
        if (map[i].capture_resource_id == capture_id) {
            *out = map[i].handle;
            return NVMTL_NATIVE_PLAN_OK;
        }
    }
    cap_err(err, err_len, "capture resource id is missing from the resource map");
    return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
}

/* ---- Record conversion --------------------------------------------------- */
static void fill_stage_id(nvmtl_native_plan_stage_id_t *dst,
                          uint32_t stage, uint32_t native_kind,
                          const char *entry, uint32_t isa_bytes,
                          uint32_t instructions, uint32_t vgprs, uint32_t sgprs,
                          uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc3,
                          uint32_t rsrc4, uint32_t wave_size, uint32_t exec_size,
                          uint32_t user_sgprs, uint32_t arg_abi,
                          uint64_t isa_fnv1a64)
{
    memset(dst, 0, sizeof *dst);
    dst->stage = stage;
    dst->native_kind = native_kind;
    memcpy(dst->entry_name, entry, NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u);
    dst->isa_bytes = isa_bytes;
    dst->instructions = instructions;
    dst->vgprs = vgprs;
    dst->sgprs = sgprs;
    dst->rsrc1 = rsrc1;
    dst->rsrc2 = rsrc2;
    dst->rsrc3 = rsrc3;
    dst->rsrc4 = rsrc4;
    dst->wave_size = wave_size;
    dst->exec_size = exec_size;
    dst->user_sgprs = user_sgprs;
    dst->arg_abi = arg_abi;
    dst->isa_fnv1a64 = isa_fnv1a64;
}

static int convert_compute_record(const nvmtl_air_compute_dispatch_record_t *rec,
                                  uint32_t source_index,
                                  const nvmtl_native_plan_resource_map_t *map,
                                  size_t map_count,
                                  nvmtl_native_plan_compute_dispatch_t *out,
                                  char *err, size_t err_len)
{
    memset(out, 0, sizeof *out);
    out->source_index = source_index;
    const nvmtl_air_compute_pipeline_info_t *p = &rec->pipeline;
    if (p->stage != NVMTL_AIR_NVSC_STAGE_COMPUTE ||
        p->native_kind != NVMTL_AIR_NVSC_NATIVE_COMPUTE ||
        p->wave_size != 32u || p->isa_bytes < 4u ||
        (p->mode != NVMTL_AIR_NVSC_COMPUTE_MODE_CLASSIC &&
         p->mode != NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS)) {
        cap_err(err, err_len, "compute record pipeline identity is invalid");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    if (p->n_buffers != rec->buffer_count || p->n_scalars != rec->scalar_count ||
        rec->buffer_count == 0u || rec->buffer_count > NVMTL_AIR_NVSC_MAX_BUFFERS ||
        rec->scalar_count > NVMTL_AIR_NVSC_MAX_SCALARS ||
        rec->n_user_data > NULLARC_AIR_NIR_MAX_USER_DATA) {
        cap_err(err, err_len, "compute record counts are inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    int rc = copy_entry(out->pipeline.entry_name, p->entry_name, err, err_len,
                        "compute pipeline");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    out->pipeline.stage = p->stage;
    out->pipeline.native_kind = p->native_kind;
    out->pipeline.isa_bytes = p->isa_bytes;
    out->pipeline.instructions = p->instructions;
    out->pipeline.vgprs = p->vgprs;
    out->pipeline.sgprs = p->sgprs;
    out->pipeline.rsrc1 = p->rsrc1;
    out->pipeline.rsrc2 = p->rsrc2;
    out->pipeline.rsrc3 = p->rsrc3;
    out->pipeline.rsrc4 = 0u;
    out->pipeline.wave_size = p->wave_size;
    out->pipeline.exec_size = p->exec_size;
    out->pipeline.user_sgprs = p->user_sgpr_count;
    out->pipeline.arg_abi = p->arg_abi;
    out->pipeline.isa_fnv1a64 = p->isa_fnv1a64;

    for (uint32_t i = 0; i < 3u; i++) {
        if (rec->grid[i] == 0u || rec->tg[i] == 0u) {
            cap_err(err, err_len, "compute record grid/threadgroup has zero dimension");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        out->grid[i] = rec->grid[i];
        out->tg[i] = rec->tg[i];
    }
    uint64_t x_threads = 0u, total = 0u;
    if (!mul_u64(rec->grid[0], rec->tg[0], &x_threads) || x_threads > UINT32_MAX ||
        !mul_u64(x_threads, rec->grid[1], &total) ||
        !mul_u64(total, rec->grid[2], &total) ||
        x_threads != rec->x_threads || total != rec->total_threads) {
        cap_err(err, err_len, "compute record thread counts are inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    uint64_t tg_total = 0u;
    if (!mul_u64(rec->tg[0], rec->tg[1], &tg_total) ||
        !mul_u64(tg_total, rec->tg[2], &tg_total) || tg_total > 1024u) {
        cap_err(err, err_len, "compute record threadgroup exceeds 1024 invocations");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    out->x_threads = rec->x_threads;
    out->total_threads = rec->total_threads;
    out->n_user_data = rec->n_user_data;

    if (rec->pm4_status != NVMTL_PM4_OK || rec->pm4_dwords == 0u ||
        rec->pm4_dwords > NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS) {
        cap_err(err, err_len, "compute record has no complete PM4 encoding");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    out->encoding.dwords = rec->pm4_dwords;
    out->encoding.first = rec->pm4_ib[0];
    out->encoding.last = rec->pm4_ib[rec->pm4_dwords - 1u];
    out->encoding.fnv1a64 =
        nvmtl_native_plan_encoding_digest(rec->pm4_ib, rec->pm4_dwords);

    out->buffer_count = rec->buffer_count;
    for (uint32_t i = 0; i < rec->buffer_count; i++) {
        const uint32_t binding = rec->buffer_binding[i];
        if (binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX ||
            rec->buffer_access[i] < NVMTL_AIR_NVSC_ACCESS_READ ||
            rec->buffer_access[i] > NVMTL_AIR_NVSC_ACCESS_READ_WRITE ||
            (rec->buffer_flags[i] &
             ~(uint32_t)(NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED |
                         NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT)) != 0u ||
            (rec->buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED) == 0u) {
            cap_err(err, err_len, "compute record buffer %u binding/access/flags invalid", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        for (uint32_t j = i + 1u; j < rec->buffer_count; j++) {
            if (rec->buffer_binding[j] == binding) {
                cap_err(err, err_len, "compute record buffer bindings are duplicated");
                return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
            }
        }
        uint64_t want_required = 4u;
        if (rec->buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT) {
            if (!mul_u64(x_threads, 4u, &want_required)) {
                cap_err(err, err_len, "compute record buffer extent overflows");
                return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
            }
        }
        if (rec->buffer_required[i] != want_required ||
            rec->buffer_offset[i] > rec->buffer_length[i] ||
            rec->buffer_length[i] == 0u ||
            rec->buffer_required[i] > rec->buffer_length[i] - rec->buffer_offset[i]) {
            cap_err(err, err_len, "compute record buffer %u bounds invalid", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        nvmtl_native_resource_handle_t h = 0u;
        rc = map_lookup(map, map_count, rec->buffer_resource_id[i], &h, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        nvmtl_native_plan_resource_ref_t *r = &out->buffers[i];
        r->handle = h;
        r->role = NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER;
        r->stage = 0u;
        r->binding = binding;
        r->access = rec->buffer_access[i];
        r->flags = rec->buffer_flags[i];
        r->reserved = 0u;
        r->offset = rec->buffer_offset[i];
        r->length = rec->buffer_length[i];
        r->required = rec->buffer_required[i];
    }
    out->scalar_count = rec->scalar_count;
    for (uint32_t i = 0; i < rec->scalar_count; i++) {
        if (rec->scalar_binding[i] >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX) {
            cap_err(err, err_len, "compute record scalar binding out of range");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        for (uint32_t j = i + 1u; j < rec->scalar_count; j++) {
            if (rec->scalar_binding[j] == rec->scalar_binding[i]) {
                cap_err(err, err_len, "compute record scalar bindings are duplicated");
                return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
            }
        }
        out->scalars[i].binding = rec->scalar_binding[i];
        out->scalars[i].value = rec->scalar_value[i];
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int convert_render_record(const nvmtl_air_render_draw_record_t *rec,
                                 uint32_t source_index,
                                 const nvmtl_native_plan_resource_map_t *map,
                                 size_t map_count,
                                 nvmtl_native_plan_pass_info_t *pass_out,
                                 nvmtl_native_plan_render_draw_t *out,
                                 char *err, size_t err_len)
{
    memset(out, 0, sizeof *out);
    out->source_index = source_index;
    const nvmtl_air_render_pipeline_info_t *p = &rec->pipeline;
    if (p->vs.stage != NVMTL_AIR_NVSC_STAGE_VERTEX ||
        p->ps.stage != NVMTL_AIR_NVSC_STAGE_FRAGMENT ||
        p->vs.native_kind != NVMTL_AIR_NVSC_NATIVE_GRAPHICS ||
        p->ps.native_kind != NVMTL_AIR_NVSC_NATIVE_GRAPHICS ||
        p->vs.wave_size != 32u || p->ps.wave_size != 32u ||
        p->vs.isa_bytes < 4u || p->ps.isa_bytes < 4u) {
        cap_err(err, err_len, "render record pipeline stage/wave/ISA is invalid");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    char vs_name[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u];
    char ps_name[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u];
    int rc = copy_entry(vs_name, p->vs.entry_name, err, err_len, "render VS");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    rc = copy_entry(ps_name, p->ps.entry_name, err, err_len, "render PS");
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    fill_stage_id(&out->vs, p->vs.stage, p->vs.native_kind, vs_name,
                  p->vs.isa_bytes, p->vs.instructions, p->vs.vgprs, p->vs.sgprs,
                  p->vs.rsrc1, p->vs.rsrc2, p->vs.rsrc3, p->vs.rsrc4,
                  p->vs.wave_size, p->vs.exec_size, p->vs.user_sgprs,
                  p->vs.arg_abi, p->vs.isa_fnv1a64);
    fill_stage_id(&out->ps, p->ps.stage, p->ps.native_kind, ps_name,
                  p->ps.isa_bytes, p->ps.instructions, p->ps.vgprs, p->ps.sgprs,
                  p->ps.rsrc1, p->ps.rsrc2, p->ps.rsrc3, p->ps.rsrc4,
                  p->ps.wave_size, p->ps.exec_size, p->ps.user_sgprs,
                  p->ps.arg_abi, p->ps.isa_fnv1a64);
    memset(&out->pipeline, 0, sizeof out->pipeline);
    out->pipeline.has_vertex_buffer = p->has_vertex_buffer;
    out->pipeline.vertex_buffer_binding = p->vertex_buffer_binding;
    out->pipeline.has_fragment_buffer = p->has_fragment_buffer;
    out->pipeline.fragment_buffer_binding = p->fragment_buffer_binding;
    out->pipeline.color_write_mask = p->color_write_mask;
    out->pipeline.reserved = 0u;

    if (rec->target_width == 0u || rec->target_height == 0u ||
        rec->target_pitch == 0u || rec->target_pitch < rec->target_width ||
        (rec->target_format != NVMTL_AIR_RENDER_FMT_BGRA8_UNORM &&
         rec->target_format != NVMTL_AIR_RENDER_FMT_BGRA8_SRGB &&
         rec->target_format != NVMTL_AIR_RENDER_FMT_RGBA8_UNORM &&
         rec->target_format != NVMTL_AIR_RENDER_FMT_RGBA8_SRGB) ||
        rec->load_action > NVMTL_AIR_RENDER_LOAD_CLEAR ||
        rec->store_action > NVMTL_AIR_RENDER_STORE_STORE) {
        cap_err(err, err_len, "render record target metadata is invalid");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    uint64_t want_target = 0u;
    if (!mul_u64((uint64_t)rec->target_pitch, (uint64_t)rec->target_height,
                 &want_target) || want_target != rec->target_required ||
        rec->target_length == 0u || rec->target_required > rec->target_length) {
        cap_err(err, err_len, "render record target extent is inconsistent");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    nvmtl_native_resource_handle_t th = 0u;
    rc = map_lookup(map, map_count, rec->target_resource_id, &th, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    out->target.handle = th;
    out->target.role = NVMTL_NATIVE_PLAN_ROLE_TARGET;
    out->target.stage = 0u;
    out->target.binding = 0u;
    out->target.access = NVMTL_NATIVE_PLAN_ACCESS_WRITE;
    out->target.flags = 0u;
    out->target.reserved = 0u;
    out->target.offset = 0u;
    out->target.length = rec->target_length;
    out->target.required = rec->target_required;

    memset(pass_out, 0, sizeof *pass_out);
    pass_out->kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    pass_out->width = rec->target_width;
    pass_out->height = rec->target_height;
    pass_out->pitch = rec->target_pitch;
    pass_out->format = rec->target_format;
    pass_out->load_action = rec->load_action;
    pass_out->store_action = rec->store_action;
    for (uint32_t i = 0; i < 4u; i++) pass_out->clear_color[i] = rec->clear_color[i];
    pass_out->target = out->target;

    out->primitive_type = rec->primitive_type;
    out->vertex_start = rec->vertex_start;
    out->vertex_count = rec->vertex_count;
    out->instance_count = rec->instance_count;
    out->base_instance = rec->base_instance;
    out->has_viewport = rec->has_viewport;
    for (uint32_t i = 0; i < 6u; i++) out->viewport[i] = rec->viewport[i];
    out->has_scissor = rec->has_scissor;
    for (uint32_t i = 0; i < 4u; i++) out->scissor[i] = rec->scissor[i];

    if (rec->vertex_buffer_count > 1u ||
        rec->vertex_buffer_count != p->has_vertex_buffer) {
        cap_err(err, err_len, "render record vertex buffer count disagrees with pipeline");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    out->vertex_buffer_count = rec->vertex_buffer_count;
    if (rec->vertex_buffer_count == 1u) {
        if (rec->vertex_binding >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX ||
            rec->vertex_binding != p->vertex_buffer_binding ||
            rec->vertex_length == 0u ||
            rec->vertex_offset > rec->vertex_length ||
            rec->vertex_required == 0u ||
            rec->vertex_required > rec->vertex_length - rec->vertex_offset) {
            cap_err(err, err_len, "render record vertex buffer binding/bounds invalid");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        uint64_t want_vb = 0u;
        if (!mul_u64((uint64_t)p->vertex_buffer_type_size,
                     (uint64_t)rec->vertex_count, &want_vb) ||
            want_vb != rec->vertex_required) {
            cap_err(err, err_len, "render record vertex required bytes are inconsistent");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        nvmtl_native_resource_handle_t vh = 0u;
        rc = map_lookup(map, map_count, rec->vertex_resource_id, &vh, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        out->vertex_buffer.handle = vh;
        out->vertex_buffer.role = NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER;
        out->vertex_buffer.stage = NVMTL_NATIVE_PLAN_STAGE_VERTEX;
        out->vertex_buffer.binding = rec->vertex_binding;
        out->vertex_buffer.access = NVMTL_NATIVE_PLAN_ACCESS_READ;
        out->vertex_buffer.flags = 0u;
        out->vertex_buffer.reserved = 0u;
        out->vertex_buffer.offset = rec->vertex_offset;
        out->vertex_buffer.length = rec->vertex_length;
        out->vertex_buffer.required = rec->vertex_required;
    }

    if (rec->fragment_buffer_count > 1u ||
        rec->fragment_buffer_count != p->has_fragment_buffer) {
        cap_err(err, err_len, "render record fragment buffer count disagrees with pipeline");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    out->fragment_buffer_count = rec->fragment_buffer_count;
    if (rec->fragment_buffer_count == 1u) {
        if (rec->fragment_binding[0] >= NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX ||
            rec->fragment_binding[0] != p->fragment_buffer_binding ||
            rec->fragment_length[0] == 0u ||
            rec->fragment_offset[0] > rec->fragment_length[0] ||
            rec->fragment_required[0] == 0u ||
            rec->fragment_required[0] >
                rec->fragment_length[0] - rec->fragment_offset[0] ||
            rec->fragment_required[0] != p->fragment_buffer_type_size) {
            cap_err(err, err_len, "render record fragment buffer binding/bounds invalid");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
        nvmtl_native_resource_handle_t fh = 0u;
        rc = map_lookup(map, map_count, rec->fragment_resource_id[0], &fh, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        nvmtl_native_plan_resource_ref_t *r = &out->fragment_buffers[0];
        r->handle = fh;
        r->role = NVMTL_NATIVE_PLAN_ROLE_FRAGMENT_BUFFER;
        r->stage = NVMTL_NATIVE_PLAN_STAGE_FRAGMENT;
        r->binding = rec->fragment_binding[0];
        r->access = NVMTL_NATIVE_PLAN_ACCESS_READ;
        r->flags = 0u;
        r->reserved = 0u;
        r->offset = rec->fragment_offset[0];
        r->length = rec->fragment_length[0];
        r->required = rec->fragment_required[0];
    }

    if (rec->pm4_dwords == 0u || rec->pm4_dwords > NVMTL_AIR_RENDER_MAX_PM4_DWORDS ||
        rec->pm4_first != rec->pm4_ib[0] ||
        rec->pm4_last != rec->pm4_ib[rec->pm4_dwords - 1u] ||
        rec->g1_fallback_mask != 0u || rec->g1_draws_emitted == 0u) {
        cap_err(err, err_len, "render record PM4/G1 summary is incomplete");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
    }
    out->encoding.dwords = rec->pm4_dwords;
    out->encoding.first = rec->pm4_first;
    out->encoding.last = rec->pm4_last;
    out->encoding.fnv1a64 =
        nvmtl_native_plan_encoding_digest(rec->pm4_ib, rec->pm4_dwords);
    out->g1_draws_emitted = rec->g1_draws_emitted;
    out->g1_emitted_attr_ring = rec->g1_emitted_attr_ring;
    out->g1_emitted_clear_quad = rec->g1_emitted_clear_quad;
    out->g1_barrier_count = rec->g1_barrier_count;
    out->g1_fallback_mask = rec->g1_fallback_mask;
    return NVMTL_NATIVE_PLAN_OK;
}

static int pass_metadata_equal(const nvmtl_native_plan_pass_info_t *a,
                               const nvmtl_native_plan_pass_info_t *b)
{
    if (a->kind != b->kind || a->width != b->width || a->height != b->height ||
        a->pitch != b->pitch || a->format != b->format ||
        a->load_action != b->load_action || a->store_action != b->store_action)
        return 0;
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t ba = 0u, bb = 0u;
        memcpy(&ba, &a->clear_color[i], sizeof ba);
        memcpy(&bb, &b->clear_color[i], sizeof bb);
        if (ba != bb) return 0;
    }
    if (a->target.handle != b->target.handle ||
        a->target.role != b->target.role || a->target.stage != b->target.stage ||
        a->target.binding != b->target.binding ||
        a->target.access != b->target.access || a->target.flags != b->target.flags ||
        a->target.reserved != b->target.reserved ||
        a->target.offset != b->target.offset ||
        a->target.length != b->target.length ||
        a->target.required != b->target.required)
        return 0;
    return 1;
}

/* ---- Adapter entry points ------------------------------------------------ */
static int register_compute_resources(nvmtl_native_plan_builder_t *builder,
                                      const nvmtl_native_plan_compute_dispatch_t *op,
                                      char *err, size_t err_len)
{
    for (uint32_t i = 0; i < op->buffer_count; i++) {
        int rc = nvmtl_native_plan_builder_add_resource(
            builder, op->buffers[i].handle, NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
            op->buffers[i].length, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

static int register_render_resources(nvmtl_native_plan_builder_t *builder,
                                     const nvmtl_native_plan_render_draw_t *op,
                                     char *err, size_t err_len)
{
    int rc = nvmtl_native_plan_builder_add_resource(
        builder, op->target.handle, NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET,
        op->target.length, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (op->vertex_buffer_count == 1u) {
        rc = nvmtl_native_plan_builder_add_resource(
            builder, op->vertex_buffer.handle, NVMTL_NATIVE_RESOURCE_KIND_BUFFER,
            op->vertex_buffer.length, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    for (uint32_t i = 0; i < op->fragment_buffer_count; i++) {
        rc = nvmtl_native_plan_builder_add_resource(
            builder, op->fragment_buffers[i].handle,
            NVMTL_NATIVE_RESOURCE_KIND_BUFFER, op->fragment_buffers[i].length,
            err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_adapter_add_compute_capture(
    nvmtl_native_plan_builder_t *builder,
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!builder || !capture) {
        cap_err(err, err_len, "null builder or compute capture");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    char cerr[256];
    cerr[0] = 0;
    int vrc = nvmtl_air_compute_capture_validate(capture, cerr, sizeof cerr);
    if (vrc != NVMTL_AIR_COMPUTE_OK) {
        cap_err(err, err_len, "2I compute capture validation refused: %s",
                cerr[0] ? cerr : nvmtl_air_compute_status_str(vrc));
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    int rc = validate_map(resource_map, resource_map_count, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    const uint32_t count = nvmtl_air_compute_capture_dispatch_count(capture);
    if (count == 0u || count > NVMTL_AIR_COMPUTE_MAX_DISPATCHES) {
        cap_err(err, err_len, "2I compute capture has no valid dispatch records");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    nvmtl_native_plan_compute_dispatch_t *ops =
        (nvmtl_native_plan_compute_dispatch_t *)calloc(count, sizeof *ops);
    if (!ops) {
        cap_err(err, err_len, "out of memory converting compute capture");
        return NVMTL_NATIVE_PLAN_ERR_NOMEM;
    }
    for (uint32_t i = 0; i < count; i++) {
        nvmtl_air_compute_dispatch_record_t rec;
        memset(&rec, 0, sizeof rec);
        int rrc = nvmtl_air_compute_capture_dispatch_record(capture, i, &rec);
        if (rrc != NVMTL_AIR_COMPUTE_OK) {
            free(ops);
            cap_err(err, err_len, "2I compute dispatch record %u is unavailable", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE;
        }
        rc = convert_compute_record(&rec, i, resource_map, resource_map_count,
                                    &ops[i], err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) {
            free(ops);
            return rc;
        }
    }
    nvmtl_native_plan_builder_mark_t mark;
    rc = nvmtl_native_plan_builder_mark(builder, &mark);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        free(ops);
        cap_err(err, err_len, "plan builder transaction mark failed");
        return rc;
    }
    rc = nvmtl_native_plan_builder_begin_pass(builder, NVMTL_NATIVE_PLAN_PASS_COMPUTE,
                                              NULL, err, err_len);
    if (rc == NVMTL_NATIVE_PLAN_OK) {
        for (uint32_t i = 0; i < count && rc == NVMTL_NATIVE_PLAN_OK; i++) {
            rc = register_compute_resources(builder, &ops[i], err, err_len);
            if (rc == NVMTL_NATIVE_PLAN_OK)
                rc = nvmtl_native_plan_builder_add_compute(builder, &ops[i], err, err_len);
        }
    }
    if (rc == NVMTL_NATIVE_PLAN_OK)
        rc = nvmtl_native_plan_builder_end_pass(builder, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        (void)nvmtl_native_plan_builder_rollback(builder, &mark);
        free(ops);
        return rc;
    }
    free(ops);
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_adapter_add_render_capture(
    nvmtl_native_plan_builder_t *builder,
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!builder || !capture) {
        cap_err(err, err_len, "null builder or render capture");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    char cerr[256];
    cerr[0] = 0;
    int vrc = nvmtl_air_render_capture_validate(capture, cerr, sizeof cerr);
    if (vrc != NVMTL_AIR_RENDER_OK) {
        cap_err(err, err_len, "2L render capture validation refused: %s",
                cerr[0] ? cerr : nvmtl_air_render_status_str(vrc));
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    int rc = validate_map(resource_map, resource_map_count, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    const uint32_t count = nvmtl_air_render_capture_draw_count(capture);
    if (count == 0u || count > NVMTL_AIR_RENDER_MAX_DRAWS) {
        cap_err(err, err_len, "2L render capture has no valid draw records");
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    nvmtl_native_plan_render_draw_t *ops =
        (nvmtl_native_plan_render_draw_t *)calloc(count, sizeof *ops);
    if (!ops) {
        cap_err(err, err_len, "out of memory converting render capture");
        return NVMTL_NATIVE_PLAN_ERR_NOMEM;
    }
    nvmtl_native_plan_pass_info_t pass_info;
    memset(&pass_info, 0, sizeof pass_info);
    for (uint32_t i = 0; i < count; i++) {
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        int rrc = nvmtl_air_render_capture_draw_record(capture, i, &rec);
        if (rrc != NVMTL_AIR_RENDER_OK) {
            free(ops);
            cap_err(err, err_len, "2L render draw record %u is unavailable", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE;
        }
        nvmtl_native_plan_pass_info_t rec_pass;
        memset(&rec_pass, 0, sizeof rec_pass);
        rc = convert_render_record(&rec, i, resource_map, resource_map_count,
                                   &rec_pass, &ops[i], err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) {
            free(ops);
            return rc;
        }
        if (i == 0u) pass_info = rec_pass;
        else if (!pass_metadata_equal(&pass_info, &rec_pass)) {
            free(ops);
            cap_err(err, err_len, "2L render capture records disagree on pass metadata");
            return NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH;
        }
    }
    nvmtl_native_plan_builder_mark_t mark;
    rc = nvmtl_native_plan_builder_mark(builder, &mark);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        free(ops);
        cap_err(err, err_len, "plan builder transaction mark failed");
        return rc;
    }
    rc = NVMTL_NATIVE_PLAN_OK;
    for (uint32_t i = 0; i < count && rc == NVMTL_NATIVE_PLAN_OK; i++)
        rc = register_render_resources(builder, &ops[i], err, err_len);
    if (rc == NVMTL_NATIVE_PLAN_OK)
        rc = nvmtl_native_plan_builder_begin_pass(builder, NVMTL_NATIVE_PLAN_PASS_RENDER,
                                                  &pass_info, err, err_len);
    for (uint32_t i = 0; i < count && rc == NVMTL_NATIVE_PLAN_OK; i++)
        rc = nvmtl_native_plan_builder_add_render(builder, &ops[i], err, err_len);
    if (rc == NVMTL_NATIVE_PLAN_OK)
        rc = nvmtl_native_plan_builder_end_pass(builder, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) {
        (void)nvmtl_native_plan_builder_rollback(builder, &mark);
        free(ops);
        return rc;
    }
    free(ops);
    return NVMTL_NATIVE_PLAN_OK;
}

/* ---- Build helpers ------------------------------------------------------- */
int nvmtl_native_plan_build_from_sources(
    const nvmtl_native_plan_source_t *sources, size_t source_count,
    const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len)
{
    if (out_plan) *out_plan = NULL;
    if (err && err_len) err[0] = 0;
    if (!sources || source_count == 0u || !out_plan) {
        cap_err(err, err_len, "sources or output plan is null/empty");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    nvmtl_native_plan_builder_t *builder = NULL;
    int rc = nvmtl_native_plan_builder_create(limits, resource_ops, &builder,
                                              err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    for (size_t i = 0; i < source_count && rc == NVMTL_NATIVE_PLAN_OK; i++) {
        const nvmtl_native_plan_source_t *s = &sources[i];
        if (s->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
            rc = nvmtl_native_plan_adapter_add_compute_capture(
                builder, s->compute_capture, s->resource_map,
                s->resource_map_count, err, err_len);
        } else if (s->kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
            rc = nvmtl_native_plan_adapter_add_render_capture(
                builder, s->render_capture, s->resource_map,
                s->resource_map_count, err, err_len);
        } else {
            cap_err(err, err_len, "source %zu has unknown pass kind %u", i, s->kind);
            rc = NVMTL_NATIVE_PLAN_ERR_PASS_KIND;
        }
    }
    if (rc == NVMTL_NATIVE_PLAN_OK)
        rc = nvmtl_native_plan_builder_finalize(builder, out_plan, err, err_len);
    nvmtl_native_plan_builder_destroy(builder);
    return rc;
}

int nvmtl_native_plan_build_from_compute_capture(
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len)
{
    nvmtl_native_plan_source_t src;
    memset(&src, 0, sizeof src);
    src.kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
    src.compute_capture = capture;
    src.resource_map = resource_map;
    src.resource_map_count = resource_map_count;
    return nvmtl_native_plan_build_from_sources(&src, 1u, limits, resource_ops,
                                                out_plan, err, err_len);
}

int nvmtl_native_plan_build_from_render_capture(
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len)
{
    nvmtl_native_plan_source_t src;
    memset(&src, 0, sizeof src);
    src.kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
    src.render_capture = capture;
    src.resource_map = resource_map;
    src.resource_map_count = resource_map_count;
    return nvmtl_native_plan_build_from_sources(&src, 1u, limits, resource_ops,
                                                out_plan, err, err_len);
}

/* ---- Source-sequence verification --------------------------------------- */
int nvmtl_native_plan_verify_compute_pass(
    const nvmtl_native_plan_t *plan, uint32_t pass_index,
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!plan || !capture) {
        cap_err(err, err_len, "null plan or compute capture");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    int rc = nvmtl_native_plan_validate(plan, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    char cerr[256];
    cerr[0] = 0;
    int vrc = nvmtl_air_compute_capture_validate(capture, cerr, sizeof cerr);
    if (vrc != NVMTL_AIR_COMPUTE_OK) {
        cap_err(err, err_len, "2I compute capture validation refused: %s",
                cerr[0] ? cerr : nvmtl_air_compute_status_str(vrc));
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    rc = validate_map(resource_map, resource_map_count, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (pass_index >= nvmtl_native_plan_pass_count(plan)) {
        cap_err(err, err_len, "pass index %u is out of range", pass_index);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    nvmtl_native_plan_pass_info_t pass;
    nvmtl_native_plan_get_pass(plan, pass_index, &pass);
    if (pass.kind != NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
        cap_err(err, err_len, "pass %u is not a compute pass", pass_index);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    const uint32_t count = nvmtl_air_compute_capture_dispatch_count(capture);
    if (count == 0u || pass.op_count != count) {
        cap_err(err, err_len, "compute pass op count %u differs from capture %u",
                pass.op_count, count);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    for (uint32_t i = 0; i < count; i++) {
        nvmtl_air_compute_dispatch_record_t rec;
        memset(&rec, 0, sizeof rec);
        if (nvmtl_air_compute_capture_dispatch_record(capture, i, &rec) !=
            NVMTL_AIR_COMPUTE_OK) {
            cap_err(err, err_len, "compute dispatch record %u unavailable", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE;
        }
        nvmtl_native_plan_op_t expected;
        memset(&expected, 0, sizeof expected);
        expected.kind = NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH;
        expected.pass_index = pass_index;
        expected.op_index = i;
        rc = convert_compute_record(&rec, i, resource_map, resource_map_count,
                                    &expected.u.compute, err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        nvmtl_native_plan_op_t actual;
        memset(&actual, 0, sizeof actual);
        if (nvmtl_native_plan_get_op(plan, pass_index, i, &actual) !=
            NVMTL_NATIVE_PLAN_OK) {
            cap_err(err, err_len, "compute op %u cannot be read", i);
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
        if (actual.kind != expected.kind || actual.pass_index != pass_index ||
            actual.op_index != i || actual.reserved != 0u ||
            memcmp(&actual.u.compute, &expected.u.compute,
                   sizeof expected.u.compute) != 0) {
            cap_err(err, err_len, "compute op %u in pass %u differs from capture record",
                    i, pass_index);
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_verify_render_pass(
    const nvmtl_native_plan_t *plan, uint32_t pass_index,
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!plan || !capture) {
        cap_err(err, err_len, "null plan or render capture");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    int rc = nvmtl_native_plan_validate(plan, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    char cerr[256];
    cerr[0] = 0;
    int vrc = nvmtl_air_render_capture_validate(capture, cerr, sizeof cerr);
    if (vrc != NVMTL_AIR_RENDER_OK) {
        cap_err(err, err_len, "2L render capture validation refused: %s",
                cerr[0] ? cerr : nvmtl_air_render_status_str(vrc));
        return NVMTL_NATIVE_PLAN_ERR_SOURCE;
    }
    rc = validate_map(resource_map, resource_map_count, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if (pass_index >= nvmtl_native_plan_pass_count(plan)) {
        cap_err(err, err_len, "pass index %u is out of range", pass_index);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    nvmtl_native_plan_pass_info_t pass;
    nvmtl_native_plan_get_pass(plan, pass_index, &pass);
    if (pass.kind != NVMTL_NATIVE_PLAN_PASS_RENDER) {
        cap_err(err, err_len, "pass %u is not a render pass", pass_index);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    const uint32_t count = nvmtl_air_render_capture_draw_count(capture);
    if (count == 0u || pass.op_count != count) {
        cap_err(err, err_len, "render pass op count %u differs from capture %u",
                pass.op_count, count);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    for (uint32_t i = 0; i < count; i++) {
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        if (nvmtl_air_render_capture_draw_record(capture, i, &rec) !=
            NVMTL_AIR_RENDER_OK) {
            cap_err(err, err_len, "render draw record %u unavailable", i);
            return NVMTL_NATIVE_PLAN_ERR_SOURCE;
        }
        nvmtl_native_plan_pass_info_t expected_pass;
        memset(&expected_pass, 0, sizeof expected_pass);
        nvmtl_native_plan_op_t expected;
        memset(&expected, 0, sizeof expected);
        expected.kind = NVMTL_NATIVE_PLAN_OP_RENDER_DRAW;
        expected.pass_index = pass_index;
        expected.op_index = i;
        rc = convert_render_record(&rec, i, resource_map, resource_map_count,
                                   &expected_pass, &expected.u.render,
                                   err, err_len);
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
        if (i == 0u && !pass_metadata_equal(&pass, &expected_pass)) {
            cap_err(err, err_len, "render pass metadata differs from capture record 0");
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
        nvmtl_native_plan_op_t actual;
        memset(&actual, 0, sizeof actual);
        if (nvmtl_native_plan_get_op(plan, pass_index, i, &actual) !=
            NVMTL_NATIVE_PLAN_OK) {
            cap_err(err, err_len, "render op %u cannot be read", i);
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
        if (actual.kind != expected.kind || actual.pass_index != pass_index ||
            actual.op_index != i || actual.reserved != 0u ||
            memcmp(&actual.u.render, &expected.u.render,
                   sizeof expected.u.render) != 0) {
            cap_err(err, err_len, "render op %u in pass %u differs from capture record",
                    i, pass_index);
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
    }
    return NVMTL_NATIVE_PLAN_OK;
}

int nvmtl_native_plan_verify_sources(
    const nvmtl_native_plan_t *plan,
    const nvmtl_native_plan_source_t *sources, size_t source_count,
    char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!plan || !sources || source_count == 0u) {
        cap_err(err, err_len, "null plan/sources or empty source sequence");
        return NVMTL_NATIVE_PLAN_ERR_ARG;
    }
    int rc = nvmtl_native_plan_validate(plan, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    if ((size_t)nvmtl_native_plan_pass_count(plan) != source_count) {
        cap_err(err, err_len, "plan pass count %u differs from source sequence %zu",
                nvmtl_native_plan_pass_count(plan), source_count);
        return NVMTL_NATIVE_PLAN_ERR_VERIFY;
    }
    for (size_t i = 0; i < source_count; i++) {
        const nvmtl_native_plan_source_t *s = &sources[i];
        if (s->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
            rc = nvmtl_native_plan_verify_compute_pass(
                plan, (uint32_t)i, s->compute_capture, s->resource_map,
                s->resource_map_count, err, err_len);
        } else if (s->kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
            rc = nvmtl_native_plan_verify_render_pass(
                plan, (uint32_t)i, s->render_capture, s->resource_map,
                s->resource_map_count, err, err_len);
        } else {
            cap_err(err, err_len, "source %zu has unknown pass kind %u", i, s->kind);
            return NVMTL_NATIVE_PLAN_ERR_VERIFY;
        }
        if (rc != NVMTL_NATIVE_PLAN_OK) return rc;
    }
    return NVMTL_NATIVE_PLAN_OK;
}
