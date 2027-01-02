#include "nvmtl_native_submit_bridge.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_native_blit.h"
#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g1_clear_isa.h"

struct nvmtl_submit_queue {
    nvmtl_native_cmdsched *scheduler;
    nvmtl_native_device *device;
};

typedef struct {
    uint64_t handle, va;
    size_t bytes;
    const void *mapped;
} bridge_bo;

struct nvmtl_submit_command_buffer {
    nvmtl_submit_queue *queue;
    nvmtl_submit_operation *operations;
    size_t count;
    size_t capacity;
    bridge_bo render_vs, render_ps, render_attr_ring, render_scratch;
    uint64_t sequence;
    nvmtl_native_queue_kind kind;
    int recording;
    int committed;
    int callback_fired;
    nvmtl_submit_completion_fn completion;
    void *completion_context;
};

struct nvmtl_submit_pipeline {
    uint8_t *isa;
    size_t isa_bytes;
    uint32_t stage;
    uint32_t wave_size;
    uint32_t rsrc1;
    uint32_t rsrc2;
    nvmtl_air_nir_layout layout;
    nvmtl_submit_queue *queue;
    nvmtl_native_device *device;
    uint64_t isa_bo;
    uint64_t isa_va;
    uint64_t fragment_isa_bo;
    uint64_t fragment_isa_va;
    uint32_t color_format;
    uint32_t depth_format;
};

typedef struct {
    nvmtl_submit_completion_fn callback;
    void *context;
} nvmtl_submit_completion_token;

static void bridge_complete(void *context, nvmtl_native_queue_kind kind, uint64_t sequence,
                            nvmtl_native_status status)
{
    (void)kind;
    nvmtl_submit_completion_token *token = context;
    if (token && token->callback) token->callback(token->context, status, sequence);
    free(token);
}

nvmtl_native_status nvmtl_submit_queue_create(nvmtl_strict_device_ctx_t *device,
                                              const nvmtl_native_cmdsched_config *config,
                                              nvmtl_submit_queue **out_queue)
{
    if (out_queue) *out_queue = NULL;
    if (!device || !config || !out_queue) return NVMTL_NATIVE_ERR_INVALID;
    const nvmtl_native_device *native = nvmtl_strict_device_ctx_native_device(device);
    if (!native) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_submit_queue_create_for_device((nvmtl_native_device *)native, config, out_queue);
}

nvmtl_native_status nvmtl_submit_queue_create_for_device(nvmtl_native_device *native,
                                                         const nvmtl_native_cmdsched_config *config,
                                                         nvmtl_submit_queue **out_queue)
{
    if (out_queue) *out_queue = NULL;
    if (!native || !config || !out_queue) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_submit_queue *queue = calloc(1u, sizeof *queue);
    if (!queue) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_cmdsched_config cfg = *config;
    cfg.device = native;
    nvmtl_native_status status = nvmtl_native_cmdsched_create(&cfg, &queue->scheduler);
    if (status != (nvmtl_native_status)0) { free(queue); return status; }
    queue->device = (nvmtl_native_device *)native;
    *out_queue = queue;
    return (nvmtl_native_status)0;
}

void nvmtl_submit_queue_destroy(nvmtl_submit_queue *queue)
{
    if (!queue) return;
    for (unsigned i = 0; i < NVMTL_NATIVE_QUEUE_COUNT; i++) {
        const nvmtl_native_queue_kind kind = (nvmtl_native_queue_kind)i;
        const uint64_t last = nvmtl_native_cmdsched_last_submitted_seq(queue->scheduler, kind);
        if (last > nvmtl_native_cmdsched_completed_seq(queue->scheduler, kind) &&
            nvmtl_native_cmdsched_wait_seq(queue->scheduler, kind, last, 0u) != 0 &&
            !nvmtl_native_device_is_quarantined(queue->device)) {
            /* Phx quarantine keeps kernel mappings until connection teardown. */
            (void)nvmtl_native_device_quarantine(queue->device, kind, NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT);
        }
    }
    nvmtl_native_cmdsched_destroy(queue->scheduler);
    free(queue);
}

nvmtl_native_status nvmtl_submit_command_buffer_create(nvmtl_submit_queue *queue,
                                                       nvmtl_submit_command_buffer **out_buffer)
{
    if (out_buffer) *out_buffer = NULL;
    if (!queue || !queue->scheduler || !out_buffer) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_submit_command_buffer *buffer = calloc(1u, sizeof *buffer);
    if (!buffer) return NVMTL_NATIVE_ERR_NOMEM;
    buffer->queue = queue;
    *out_buffer = buffer;
    return (nvmtl_native_status)0;
}

nvmtl_native_status nvmtl_submit_command_buffer_begin(nvmtl_submit_command_buffer *buffer)
{
    if (!buffer || buffer->committed || buffer->recording) return NVMTL_NATIVE_ERR_INVALID;
    buffer->count = 0u;
    buffer->recording = 1;
    return (nvmtl_native_status)0;
}

nvmtl_native_status nvmtl_submit_command_buffer_record(nvmtl_submit_command_buffer *buffer,
                                                       const nvmtl_submit_operation *operation)
{
    if (!buffer || !buffer->recording || !operation || !operation->pm4 || !operation->pm4_dwords ||
        operation->kind >= NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (operation->bo_count > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS ||
        (operation->bo_count && !operation->bo_handles)) return NVMTL_NATIVE_ERR_INVALID;
    if (operation->kind == NVMTL_NATIVE_QUEUE_COMPUTE && operation->wave_size != 32u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (operation->operation_kind == NVMTL_SUBMIT_COMPUTE && operation->wave_size != 32u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (buffer->count == buffer->capacity) {
        size_t next = buffer->capacity ? buffer->capacity * 2u : 4u;
        if (next > SIZE_MAX / sizeof *buffer->operations) return NVMTL_NATIVE_ERR_OVERFLOW;
        void *items = realloc(buffer->operations, next * sizeof *buffer->operations);
        if (!items) return NVMTL_NATIVE_ERR_NOMEM;
        buffer->operations = items;
        buffer->capacity = next;
        for (size_t i = 0; i < buffer->count; i++) {
            if (buffer->operations[i].bo_count)
                buffer->operations[i].bo_handles = buffer->operations[i].retained_bo_handles;
        }
    }
    if (operation->hold_bo_refs) {
        for (uint32_t i = 0; i < operation->bo_count; i++) {
            nvmtl_native_status status = nvmtl_native_device_bo_ref(buffer->queue->device, operation->bo_handles[i]);
            if (status) {
                while (i) nvmtl_native_device_bo_unref(buffer->queue->device, operation->bo_handles[--i]);
                return status;
            }
        }
    }
    nvmtl_submit_operation *stored = &buffer->operations[buffer->count++];
    *stored = *operation;
    if (operation->bo_count) {
        memcpy(stored->retained_bo_handles, operation->bo_handles, operation->bo_count * sizeof(uint64_t));
        stored->bo_handles = stored->retained_bo_handles;
    }
    return (nvmtl_native_status)0;
}

static void bridge_release_operation(nvmtl_submit_command_buffer *buffer, nvmtl_submit_operation *op)
{
    if (op->hold_bo_refs) {
        for (uint32_t i = 0; i < op->bo_count; i++)
            nvmtl_native_device_bo_unref(buffer->queue->device, op->bo_handles[i]);
        op->hold_bo_refs = 0u;
    }
    if (op->owns_pm4) {
        free((void *)op->pm4);
        op->pm4 = NULL;
    }
}

nvmtl_native_status nvmtl_submit_encoder_record(nvmtl_submit_command_buffer *buffer,
                                                nvmtl_submit_operation_kind kind,
                                                const uint32_t *pm4, uint32_t pm4_dwords,
                                                const uint64_t *bo_handles, uint32_t bo_count,
                                                uint32_t wave_size)
{
    nvmtl_submit_operation operation;
    memset(&operation, 0, sizeof operation);
    operation.operation_kind = kind;
    operation.kind = kind == NVMTL_SUBMIT_COMPUTE ? NVMTL_NATIVE_QUEUE_COMPUTE : NVMTL_NATIVE_QUEUE_GFX;
    operation.pm4 = pm4; operation.pm4_dwords = pm4_dwords;
    operation.bo_handles = bo_handles; operation.bo_count = bo_count;
    operation.wave_size = wave_size;
    operation.owns_pm4 = kind == NVMTL_SUBMIT_BLIT;
    return nvmtl_submit_command_buffer_record(buffer, &operation);
}

nvmtl_native_status nvmtl_submit_blit_fill(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *destination,
                                           uint64_t offset, uint64_t length, uint8_t value)
{
    if (!buffer || !buffer->recording || !destination || !destination->handle || !destination->gpu_va ||
        offset > destination->size || length > destination->size - offset) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(1024u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_buffer dst = { .gpu_va = destination->gpu_va, .size_bytes = destination->size };
    nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, 1024u);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_fill_buffer(&ctx, &dst, offset, length, value);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handle = destination->handle;
    nvmtl_submit_operation operation = { .operation_kind = NVMTL_SUBMIT_BLIT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = (uint32_t)ctx.ib_dwords, .bo_handles = &handle, .bo_count = 1u, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &operation);
    if (status != (nvmtl_native_status)0) free(ib);
    return status;
}

nvmtl_native_status nvmtl_submit_blit_copy(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *source, uint64_t source_offset,
                                           const nvmtl_submit_resource *destination, uint64_t destination_offset,
                                           uint64_t length)
{
    if (!buffer || !buffer->recording || !source || !destination || !source->handle || !destination->handle ||
        source_offset > source->size || length > source->size - source_offset ||
        destination_offset > destination->size || length > destination->size - destination_offset)
        return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(1024u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_buffer src = { .gpu_va = source->gpu_va, .size_bytes = source->size };
    nvmtl_native_blit_buffer dst = { .gpu_va = destination->gpu_va, .size_bytes = destination->size };
    nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, 1024u);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_copy_buffer(&ctx, &src, source_offset, &dst, destination_offset, length);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handles[2] = { source->handle, destination->handle };
    nvmtl_submit_operation operation = { .operation_kind = NVMTL_SUBMIT_BLIT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = (uint32_t)ctx.ib_dwords, .bo_handles = handles, .bo_count = 2u, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &operation);
    if (status != (nvmtl_native_status)0) free(ib);
    return status;
}

nvmtl_native_status nvmtl_submit_blit_sync(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *resource)
{
    if (!buffer || !buffer->recording || !resource || !resource->handle || !resource->gpu_va || !resource->size)
        return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(64u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_buffer src = { .gpu_va = resource->gpu_va, .size_bytes = resource->size };
    nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, 64u);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_synchronize_resource(&ctx, &src);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handle = resource->handle;
    nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_BLIT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = (uint32_t)ctx.ib_dwords, .bo_handles = &handle, .bo_count = 1u, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status) free(ib);
    return status;
}

static nvmtl_native_status bridge_append_blit(nvmtl_submit_command_buffer *buffer, uint32_t *ib,
                                              nvmtl_native_blit_ctx *ctx, const uint64_t *handles, uint32_t count)
{
    if (!ctx->ib_dwords) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_BLIT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = (uint32_t)ctx->ib_dwords, .bo_handles = handles, .bo_count = count,
        .owns_pm4 = 1u, .hold_bo_refs = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status) free(ib);
    return status;
}

nvmtl_native_status nvmtl_submit_blit_copy_buffer_to_texture(nvmtl_submit_command_buffer *buffer,
    const nvmtl_submit_resource *src, uint64_t src_offset, uint64_t src_row, uint64_t src_image,
    const nvmtl_native_blit_texture *dst, uint64_t dst_bo_handle, uint32_t slice, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
    uint32_t width, uint32_t height, uint32_t depth)
{
    if (!buffer || !buffer->recording || !src || !src->handle || !src->gpu_va || !src->size || !dst || !dst_bo_handle || !width || !height || !depth ||
        src_offset > src->size || src_image > src->size - src_offset) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS, sizeof *ib); if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx; nvmtl_native_blit_buffer sb = { src->gpu_va, src->size };
    nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_copy_buffer_to_texture(&ctx, &sb, src_offset, src_row, src_image, dst, slice, level, x, y, z, width, height, depth);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handles[2] = { src->handle, dst_bo_handle };
    return bridge_append_blit(buffer, ib, &ctx, handles, 2u);
}

nvmtl_native_status nvmtl_submit_blit_copy_texture_to_buffer(nvmtl_submit_command_buffer *buffer,
    const nvmtl_native_blit_texture *src, uint64_t src_bo_handle, uint32_t slice, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
    uint32_t width, uint32_t height, uint32_t depth, const nvmtl_submit_resource *dst, uint64_t off, uint64_t row, uint64_t image)
{
    if (!buffer || !buffer->recording || !src || !src_bo_handle || !dst || !dst->handle || !dst->gpu_va || !dst->size || !width || !height || !depth) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS, sizeof *ib); if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx; nvmtl_native_blit_buffer db = { dst->gpu_va, dst->size };
    nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_copy_texture_to_buffer(&ctx, src, slice, level, x, y, z, width, height, depth, &db, off, row, image);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handles[2] = { src_bo_handle, dst->handle };
    return bridge_append_blit(buffer, ib, &ctx, handles, 2u);
}

nvmtl_native_status nvmtl_submit_blit_copy_texture(nvmtl_submit_command_buffer *buffer,
    const nvmtl_native_blit_texture *src, uint32_t ss, uint32_t sl, uint32_t sx, uint32_t sy, uint32_t sz,
    uint64_t src_bo_handle, const nvmtl_native_blit_texture *dst, uint32_t ds, uint32_t dl, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t dep, uint64_t dst_bo_handle)
{
    if (!buffer || !buffer->recording || !src || !src_bo_handle || !dst || !dst_bo_handle || !w || !h || !dep) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS, sizeof *ib); if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_blit_ctx ctx; nvmtl_native_blit_status bs = nvmtl_nblit_init(&ctx, ib, NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS);
    if (bs == NVMTL_NBLIT_OK) bs = nvmtl_nblit_copy_texture_to_texture(&ctx, src, ss, sl, sx, sy, sz, dst, ds, dl, dx, dy, dz, w, h, dep);
    if (bs != NVMTL_NBLIT_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    uint64_t handles[2] = { src_bo_handle, dst_bo_handle }; return bridge_append_blit(buffer, ib, &ctx, handles, 2u);
}

static nvmtl_gfx11_rt_format bridge_rt_format(uint32_t format)
{
    return (nvmtl_gfx11_rt_format)format;
}

static uint32_t bridge_rt_bytes_per_pixel(uint32_t format)
{
    switch ((nvmtl_gfx11_rt_format)format) {
    case NVMTL_GFX11_RT_R8_UNORM: return 1u;
    case NVMTL_GFX11_RT_RG8_UNORM: return 2u;
    case NVMTL_GFX11_RT_RGBA16_FLOAT: return 8u;
    case NVMTL_GFX11_RT_RGBA32_FLOAT: return 16u;
    case NVMTL_GFX11_RT_RGBA8_UNORM:
    case NVMTL_GFX11_RT_BGRA8_UNORM:
    case NVMTL_GFX11_RT_RGBA8_SRGB:
    case NVMTL_GFX11_RT_BGRA8_SRGB: return 4u;
    default: return 0u;
    }
}

nvmtl_native_status nvmtl_submit_render_draw(nvmtl_submit_command_buffer *buffer,
                                             const nvmtl_submit_pipeline *pipeline,
                                             const nvmtl_submit_render_draw_desc *desc)
{
    uint32_t bpp = desc ? bridge_rt_bytes_per_pixel(desc->color_format) : 0u;
    if (!buffer || !buffer->recording || !pipeline || !desc || !pipeline->isa_va ||
        !pipeline->fragment_isa_va || !desc->color.handle || !desc->color.gpu_va ||
        !desc->width || !desc->height || !desc->pitch || !bpp || (uint64_t)desc->pitch < (uint64_t)desc->width * bpp ||
        desc->pitch % NVMTL_GFX11_RT_PITCH_ALIGN || desc->width > NVMTL_GFX11_RT_MAX_DIM ||
        desc->height > NVMTL_GFX11_RT_MAX_DIM || desc->color_format == 0u ||
        (desc->depth_enabled && (!desc->depth.handle || !desc->depth.gpu_va)))
        return NVMTL_NATIVE_ERR_INVALID;
    if ((uint64_t)desc->pitch * desc->height > desc->color.size) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_gfx11_render_draw_desc draw;
    memset(&draw, 0, sizeof draw);
    draw.rt.gpu_va = desc->color.gpu_va; draw.rt.width = desc->width; draw.rt.height = desc->height;
    draw.rt.pitch_bytes = desc->pitch; draw.rt.format = bridge_rt_format(desc->color_format);
    draw.blend = NVMTL_GFX11_BLEND_OPAQUE; draw.spi_shader_col_format = desc->spi_shader_col_format ? desc->spi_shader_col_format : 4u;
    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);
    draw.ngg_vs.gpu_va = pipeline->isa_va;
    draw.ngg_vs.rsrc1 = vs_ref.rsrc1; draw.ngg_vs.rsrc2 = vs_ref.rsrc2;
    draw.ngg_vs.rsrc3 = vs_ref.rsrc3; draw.ngg_vs.rsrc4 = vs_ref.rsrc4;
    draw.ps.gpu_va = pipeline->fragment_isa_va;
    draw.ps.rsrc1 = ps_ref.rsrc1; draw.ps.rsrc2 = ps_ref.rsrc2;
    draw.ps.rsrc3 = ps_ref.rsrc3; draw.ps.rsrc4 = ps_ref.rsrc4;
    draw.spi_ps_input_ena = ps_ref.spi_ps_input_ena; draw.spi_ps_input_addr = ps_ref.spi_ps_input_addr;
    draw.vertex_count = desc->vertex_count ? desc->vertex_count : 3u;
    draw.instance_count = desc->instance_count ? desc->instance_count : 1u;
    draw.prim_type = desc->primitive_type ? desc->primitive_type : 4u;
    uint32_t *ib = calloc(512u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_gfx11_ib gfx = { .buf = ib, .cap_dw = 512u, .ndw = 0u };
    nvmtl_gfx11_render_status rs = nvmtl_gfx11_encode_render_ib(&gfx, &draw);
    if (rs != NVMTL_GFX11_RENDER_OK || !gfx.ndw) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    if (!pipeline->isa_bo || !pipeline->fragment_isa_bo) { free(ib); return NVMTL_NATIVE_ERR_INVALID; }
    uint64_t handles[4]; uint32_t count = 0u;
    handles[count++] = desc->color.handle;
    if (desc->depth_enabled) handles[count++] = desc->depth.handle;
    handles[count++] = pipeline->isa_bo;
    if (pipeline->fragment_isa_bo && count < 4u) handles[count++] = pipeline->fragment_isa_bo;
    nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_RENDER, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = (uint32_t)gfx.ndw, .bo_handles = handles, .bo_count = count, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status) free(ib);
    return status;
}

static nvmtl_native_status bridge_upload(nvmtl_native_device *device, const void *data, size_t length,
                                         uint64_t *handle, uint64_t *va)
{
    if (!data || !length) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_bo_info bo;
    nvmtl_native_status status = nvmtl_native_device_bo_alloc(device, length, NVMTL_NATIVE_PAGE_SIZE,
        NVMTL_NATIVE_BO_CPU_MAPPED, handle, &bo);
    if (status) return status;
    if (!bo.cpu_ptr) return NVMTL_NATIVE_ERR_INVALID;
    memcpy(bo.cpu_ptr, data, length);
    *va = bo.gpu_va;
    return 0;
}

/* Each render operation retains the shared BO it recorded. A new shader or
 * larger scratch allocation can replace the command buffer's cached BO. */
static nvmtl_native_status bridge_render_bo(nvmtl_native_device *device, bridge_bo *cache,
    const void *data, size_t bytes, uint64_t align, uint32_t flags, uint64_t *handle, uint64_t *va)
{
    if (!cache->handle || cache->bytes < bytes ||
        (data && (cache->bytes != bytes || memcmp(cache->mapped, data, bytes)))) {
        nvmtl_native_bo_info bo;
        uint64_t replacement = 0u;
        nvmtl_native_status status = nvmtl_native_device_bo_alloc(device, bytes, align, flags, &replacement, &bo);
        if (status) return status;
        if (data) {
            if (!bo.cpu_ptr) {
                nvmtl_native_device_bo_unref(device, replacement);
                return NVMTL_NATIVE_ERR_INVALID;
            }
            memcpy(bo.cpu_ptr, data, bytes);
        }
        if (cache->handle) nvmtl_native_device_bo_unref(device, cache->handle);
        *cache = (bridge_bo){replacement, bo.gpu_va, bytes, bo.cpu_ptr};
    }
    nvmtl_native_status status = nvmtl_native_device_bo_ref(device, cache->handle);
    if (status) return status;
    *handle = cache->handle;
    *va = cache->va;
    return 0;
}

static int bridge_vertex_range(nvmtl_native_device *device, uint64_t handle,
                               const nvmtl_air_render_vertex_buffer_t *range,
                               uint64_t align, uint64_t *base)
{
    nvmtl_native_bo_info bo;
    if (nvmtl_native_device_bo_get(device, handle, &bo) || range->length > bo.size ||
        range->offset > range->length || range->required > range->length - range->offset ||
        ((bo.gpu_va | range->offset) & (align - 1u))) return 0;
    *base = bo.gpu_va;
    return 1;
}

static nvmtl_native_status bridge_clear(nvmtl_native_device *device, const nvmtl_air_render_draw_record_t *draw,
                                        nvmtl_air_render_placement_t *placement, uint64_t *handle)
{
    /* Phase 9 clear shader ISA and its full-target NDC/UV uniforms. */
    enum { PS_OFFSET = 768u, VS_UBO_OFFSET = 1024u, PS_UBO_OFFSET = 1056u };
    uint8_t data[PS_UBO_OFFSET + 16u * NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    const float vs_uniforms[8] = {-1, -1, 1, 1, 0, 0, 1, 1};
    memcpy(data, k_g1_phase9_quad_vs_isa, sizeof k_g1_phase9_quad_vs_isa);
    memcpy(data + PS_OFFSET, k_g1_phase9_solid_ps_isa, sizeof k_g1_phase9_solid_ps_isa);
    memcpy(data + VS_UBO_OFFSET, vs_uniforms, sizeof vs_uniforms);
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++)
        memcpy(data + PS_UBO_OFFSET + 16u * i, draw->targets[i].clear_color, 4u * sizeof(float));
    nvmtl_native_status status = bridge_upload(device, data, sizeof data, handle, &placement->clear_vs_isa_va);
    if (status) return status;
    placement->clear_ps_isa_va = placement->clear_vs_isa_va + PS_OFFSET;
    placement->clear_vs_ubo_va = placement->clear_vs_isa_va + VS_UBO_OFFSET;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++)
        placement->clear_ps_ubo_vas[i] = placement->clear_vs_isa_va + PS_UBO_OFFSET + 16u * i;
    return 0;
}

nvmtl_native_status nvmtl_submit_render_captured_draw(
    nvmtl_submit_command_buffer *buffer, const nvmtl_air_render_pipeline_t *pipeline,
    nvmtl_air_render_draw_record_t *draw, uint64_t target,
    const uint64_t vertices[NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS],
    const uint64_t fragments[NVMTL_AIR_NVSC_MAX_BUFFERS],
    const uint64_t sampled_textures[NVMTL_AIR_RENDER_MAX_TEXTURES],
    const uint64_t attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES],
    const void *index_snapshot, size_t index_bytes)
{
    if (!draw || draw->target_mask != 1u || draw->vertex_buffer_count > NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS)
        return NVMTL_NATIVE_ERR_INVALID;
    const uint64_t targets[NVMTL_AIR_RENDER_MAX_TARGETS] = {target};
    return nvmtl_submit_render_captured_draw_targets(buffer, pipeline, draw, targets, vertices, fragments,
                                                    sampled_textures, attributes, index_snapshot, index_bytes);
}

nvmtl_native_status nvmtl_submit_render_captured_draw_targets(
    nvmtl_submit_command_buffer *buffer, const nvmtl_air_render_pipeline_t *pipeline,
    nvmtl_air_render_draw_record_t *draw, const uint64_t targets[NVMTL_AIR_RENDER_MAX_TARGETS],
    const uint64_t vertices[NVMTL_AIR_RENDER_MAX_VS_BUFFERS],
    const uint64_t fragments[NVMTL_AIR_NVSC_MAX_BUFFERS],
    const uint64_t sampled_textures[NVMTL_AIR_RENDER_MAX_TEXTURES],
    const uint64_t attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES],
    const void *index_snapshot, size_t index_bytes)
{
    if (!buffer || !buffer->recording || !pipeline || !draw || !targets || !vertices || !fragments || !sampled_textures || !attributes)
        return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_air_render_pipeline_info_t info;
    if (nvmtl_air_render_pipeline_info(pipeline, &info) != NVMTL_AIR_RENDER_OK ||
        memcmp(&info, &draw->pipeline, sizeof info) != 0) return NVMTL_NATIVE_ERR_INVALID;
    if (!nvmtl_air_render_draw_has_native_layout(draw)) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (draw->indexed && (!index_snapshot || index_bytes != draw->index_buffer.required ||
        index_bytes > NVMTL_AIR_RENDER_MAX_INDEX_BYTES)) return NVMTL_NATIVE_ERR_INVALID;
    const uint32_t texture_count = info.ps.n_textures;
    const uint32_t attribute_count = info.vs.num_inputs;
    if (draw->target_mask != info.target_mask ||
        draw->vertex_buffer_count != info.vs.n_buffers ||
        draw->vertex_buffer_count > NVMTL_AIR_RENDER_MAX_VS_BUFFERS ||
        draw->fragment_buffer_count != info.ps.n_buffers || draw->fragment_buffer_count > NVMTL_AIR_NVSC_MAX_BUFFERS ||
        texture_count > NVMTL_AIR_RENDER_MAX_TEXTURES)
        return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_device *device = buffer->queue->device;
    nvmtl_native_bo_info bo;
    nvmtl_air_render_placement_t placement = {0};
    uint64_t handles[NVMTL_NATIVE_SCHED_MAX_PINNED_BOS] = {0};
    uint32_t count = 0u;
    int clear = 0;
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(draw->target_mask & (1u << i))) continue;
        nvmtl_air_render_target_t *t = &draw->targets[i];
        const uint64_t span = (uint64_t)t->pitch * draw->target_height;
        if (nvmtl_native_device_bo_get(device, targets[i], &bo) || t->base < bo.gpu_va ||
            t->base - bo.gpu_va > bo.size || t->length > bo.size - (t->base - bo.gpu_va) ||
            span > t->length || (info.ps.nvsc_version == NVMTL_AIR_NVSC_VERSION_COMPOSITOR &&
                info.target_formats[i] && t->format != info.target_formats[i]))
            return NVMTL_NATIVE_ERR_INVALID;
        placement.target_vas[i] = t->base;
        if (!placement.target_va) placement.target_va = t->base;
        handles[count++] = targets[i];
        /* Later draws retain the color produced by earlier draws in the pass. */
        if (draw->draw_in_pass) t->load_action = NVMTL_AIR_RENDER_LOAD_LOAD;
        clear |= t->load_action == NVMTL_AIR_RENDER_LOAD_CLEAR;
    }
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++) {
        if (!(info.ps.texture_mask & (1u << i))) continue;
        const nvmtl_air_render_texture_t *tex = &draw->textures[i];
        const uint64_t handle = sampled_textures[i];
        if (nvmtl_native_device_bo_get(device, handle, &bo) ||
            !tex->length || tex->base < bo.gpu_va || tex->base - bo.gpu_va > bo.size ||
            tex->length > bo.size - (tex->base - bo.gpu_va))
            return NVMTL_NATIVE_ERR_INVALID;
        placement.sampled_texture_va[i] = tex->base;
        handles[count++] = handle;
    }
    for (uint32_t i = 0; i < draw->vertex_buffer_count; i++) {
        const nvmtl_air_render_vertex_buffer_t *range = &draw->vertex_buffers[i];
        const uint64_t align = draw->pipeline.vs.buffer_type_align[i];
        uint64_t va;
        if (!align || !bridge_vertex_range(device, vertices[i], range, align, &va))
            return NVMTL_NATIVE_ERR_INVALID;
        placement.vertex_va[i] = va + range->offset;
        handles[count++] = vertices[i];
    }
    for (uint32_t i = 0; i < draw->fragment_buffer_count; i++) {
        const nvmtl_air_render_vertex_buffer_t range = { .offset = draw->fragment_offset[i],
            .length = draw->fragment_length[i], .required = info.ps.buffer_type_size[i] };
        uint64_t va;
        const uint64_t align = info.ps.buffer_type_align[i];
        if (!align || draw->fragment_binding[i] != info.ps.buffer_binding[i] ||
            !bridge_vertex_range(device, fragments[i], &range, align, &va))
            return NVMTL_NATIVE_ERR_INVALID;
        placement.fragment_va[i] = va + range.offset;
        handles[count++] = fragments[i];
    }

    nullarc_air_nir_vertex_input_desc table[NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_ENTRIES] = {0};
    _Static_assert(sizeof table == 512u, "GFX11 vertex input table ABI");
    for (uint32_t i = 0; i < attribute_count; i++) {
        const nvmtl_air_render_vertex_buffer_t *range = &draw->vertex_attributes[i];
        uint64_t va;
        if (range->offset > UINT32_MAX || !bridge_vertex_range(device, attributes[i], range, 4u, &va))
            return NVMTL_NATIVE_ERR_INVALID;
        table[i] = (nullarc_air_nir_vertex_input_desc){va, draw->vertex_input_table[i].stride, (uint32_t)range->offset};
        uint32_t j = 0u;
        while (j < count && handles[j] != attributes[i]) j++;
        if (j == count) handles[count++] = attributes[i];
    }
    /* ISA, index snapshot, vertex table, ring, clear data, scratch and Set-0. */
    if (count > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS - 8u) return NVMTL_NATIVE_ERR_INVALID;
    const uint32_t first_upload = count;
    size_t vs_bytes, ps_bytes;
    const uint8_t *vs = nvmtl_air_render_pipeline_isa(pipeline, NVMTL_AIR_RENDER_STAGE_VERTEX, &vs_bytes);
    const uint8_t *ps = nvmtl_air_render_pipeline_isa(pipeline, NVMTL_AIR_RENDER_STAGE_FRAGMENT, &ps_bytes);
    nvmtl_native_status status = bridge_render_bo(device, &buffer->render_vs, vs, vs_bytes,
        NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_BO_CPU_MAPPED, &handles[count++], &placement.vs_isa_va);
    if (status) goto done;
    status = bridge_render_bo(device, &buffer->render_ps, ps, ps_bytes,
        NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_BO_CPU_MAPPED, &handles[count++], &placement.ps_isa_va);
    if (status) goto done;
    if (draw->indexed) {
        status = bridge_upload(device, index_snapshot, index_bytes, &handles[count++], &placement.index_va);
        if (status) goto done;
    }
    if (attribute_count) {
        status = bridge_upload(device, table, sizeof table, &handles[count++], &placement.table_va);
        if (status) goto done;
    }

    placement.attr_ring_bytes = NVMTL_G1_ATTR_RING_DEFAULT_BYTES;
    status = bridge_render_bo(device, &buffer->render_attr_ring, NULL, placement.attr_ring_bytes,
        NVMTL_G1_ATTR_RING_ALIGN, NVMTL_NATIVE_BO_HIGH_VA, &handles[count++], &placement.attr_ring_va);
    if (status) goto done;
    uint32_t scratch = draw->pipeline.vs.scratch_bytes_per_wave;
    if (draw->pipeline.ps.scratch_bytes_per_wave > scratch) scratch = draw->pipeline.ps.scratch_bytes_per_wave;
    if (clear) {
        status = bridge_clear(device, draw, &placement, &handles[count++]);
        if (status) goto done;
        if (scratch < 2304u) scratch = 2304u;
    }
    if (scratch) {
        /* Phoenix supports up to 384 simultaneous Wave32 waves. */
        if (scratch > UINT32_MAX / 384u) { status = NVMTL_NATIVE_ERR_OVERFLOW; goto done; }
        placement.scratch_bytes = scratch * 384u;
        status = bridge_render_bo(device, &buffer->render_scratch, NULL, placement.scratch_bytes,
            NVMTL_NATIVE_PAGE_SIZE, 0u, &handles[count++], &placement.scratch_va);
        if (status) goto done;
    }
    void *sample_table_cpu = NULL;
    if (info.ps.has_textures) {
        status = nvmtl_native_device_bo_alloc(device, sizeof draw->sample_table, NVMTL_NATIVE_PAGE_SIZE,
            NVMTL_NATIVE_BO_CPU_MAPPED, &handles[count++], &bo);
        if (status) goto done;
        placement.sample_table_va = bo.gpu_va;
        sample_table_cpu = bo.cpu_ptr;
        if (!sample_table_cpu) { status = NVMTL_NATIVE_ERR_INVALID; goto done; }
    }
    if (nvmtl_air_render_encode_draw(draw, &placement, NULL, 0u) != NVMTL_AIR_RENDER_OK) {
        status = NVMTL_NATIVE_ERR_UNSUPPORTED;
        goto done;
    }
    if (sample_table_cpu) memcpy(sample_table_cpu, draw->sample_table, sizeof draw->sample_table);
    const size_t bytes = draw->pm4_dwords * sizeof(uint32_t);
    uint32_t *pm4 = malloc(bytes);
    if (!pm4) { status = NVMTL_NATIVE_ERR_NOMEM; goto done; }
    memcpy(pm4, draw->pm4_ib, bytes);
    const nvmtl_submit_operation op = {
        .operation_kind = NVMTL_SUBMIT_RENDER, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = pm4, .pm4_dwords = draw->pm4_dwords, .bo_handles = handles, .bo_count = count,
        .owns_pm4 = 1u, .hold_bo_refs = 1u,
    };
    status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status) free(pm4);

done:
    for (uint32_t i = first_upload; i < count; i++)
        if (handles[i]) nvmtl_native_device_bo_unref(device, handles[i]);
    return status;
}

nvmtl_native_status nvmtl_submit_compute_dispatch(nvmtl_submit_command_buffer *buffer,
                                                  const nvmtl_submit_pipeline *pipeline,
                                                  const nvmtl_submit_compute_dispatch_desc *desc)
{
    if (!buffer || !buffer->recording || !pipeline || !desc || !pipeline->isa_va || pipeline->stage != 1u ||
        desc->wave_size != 32u || pipeline->wave_size != 32u) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    for (unsigned i = 0; i < 3u; i++)
        if (!desc->grid[i] || !desc->threadgroup[i] || desc->threadgroup[i] > NVMTL_GFX11_MAX_TG_DIM)
            return NVMTL_NATIVE_ERR_INVALID;
    if ((uint64_t)desc->threadgroup[0] * desc->threadgroup[1] * desc->threadgroup[2] > NVMTL_GFX11_MAX_TG_INVOCATIONS ||
        (uint64_t)desc->buffer_count * 2u + (desc->has_scalar ? 1u : 0u) > NVMTL_PM4_MAX_USER_DATA ||
        (desc->has_scalar != 0u && desc->has_scalar != 1u) ||
        ((uint64_t)desc->buffer_count * 2u + (desc->has_scalar ? 1u : 0u) == 0u) ||
        (desc->buffer_count && (!desc->buffer_vas || !desc->buffer_bo_handles)))
        return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(512u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, 512u) != NVMTL_PM4_OK) { free(ib); return NVMTL_NATIVE_ERR_INVALID; }
    nvmtl_pm4_stage1c_dispatch dispatch; memset(&dispatch, 0, sizeof dispatch);
    dispatch.isa = (const uint32_t *)pipeline->isa; dispatch.isa_dwords = (uint32_t)(pipeline->isa_bytes / 4u);
    dispatch.isa_gpu_va = pipeline->isa_va; dispatch.wave_size = 32u;
    dispatch.tg_size[0] = desc->threadgroup[0]; dispatch.tg_size[1] = desc->threadgroup[1]; dispatch.tg_size[2] = desc->threadgroup[2];
    dispatch.grid[0] = desc->grid[0]; dispatch.grid[1] = desc->grid[1]; dispatch.grid[2] = desc->grid[2];
    dispatch.rsrc1 = pipeline->rsrc1; dispatch.rsrc2 = pipeline->rsrc2;
    for (uint32_t i = 0; i < desc->buffer_count; i++) {
        dispatch.user_data[dispatch.n_user_data++] = (uint32_t)desc->buffer_vas[i];
        dispatch.user_data[dispatch.n_user_data++] = (uint32_t)(desc->buffer_vas[i] >> 32);
    }
    if (desc->has_scalar) dispatch.user_data[dispatch.n_user_data++] = desc->scalar;
    if (!dispatch.n_user_data || nvmtl_pm4_emit_compute_dispatch_bda(&cmd, &dispatch) != NVMTL_PM4_OK) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    if (cmd.count_dwords < 2u || ib[cmd.count_dwords - 2u] != 0xFFFF1000u ||
        ib[cmd.count_dwords - 1u] != 0xFFFF1000u) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    cmd.count_dwords -= 2u;
    uint64_t handles[NVMTL_NATIVE_SCHED_MAX_PINNED_BOS];
    uint32_t handle_count = 0u;
    if (!pipeline->isa_bo) { free(ib); return NVMTL_NATIVE_ERR_INVALID; }
    handles[handle_count++] = pipeline->isa_bo;
    for (uint32_t i = 0; i < desc->buffer_count; i++) {
        uint64_t handle = desc->buffer_bo_handles[i];
        if (!handle) continue;
        uint32_t j = 0u;
        while (j < handle_count && handles[j] != handle) j++;
        if (j == handle_count) {
            if (handle_count == NVMTL_NATIVE_SCHED_MAX_PINNED_BOS) { free(ib); return NVMTL_NATIVE_ERR_OVERFLOW; }
            handles[handle_count++] = handle;
        }
    }
    nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_COMPUTE, .kind = NVMTL_NATIVE_QUEUE_COMPUTE,
        .pm4 = ib, .pm4_dwords = cmd.count_dwords, .bo_handles = handles, .bo_count = handle_count, .wave_size = 32u,
        .threads_per_group = desc->threadgroup[0] * desc->threadgroup[1] * desc->threadgroup[2],
        .grid = { desc->grid[0], desc->grid[1], desc->grid[2] }, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status) free(ib);
    return status;
}

nvmtl_native_status nvmtl_submit_present_record(nvmtl_submit_command_buffer *buffer,
                                                const uint32_t *present_pm4, uint32_t pm4_dwords,
                                                uint64_t drawable_bo_handle)
{
    if (!drawable_bo_handle) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_submit_encoder_record(buffer, NVMTL_SUBMIT_PRESENT, present_pm4, pm4_dwords, &drawable_bo_handle, 1u, 0u);
}

nvmtl_native_status nvmtl_submit_present_iosurface(nvmtl_submit_command_buffer *buffer,
                                                   const nvmtl_present_desc *desc,
                                                   uint64_t drawable_bo_handle,
                                                   uint64_t fence_va, uint64_t fence_seq,
                                                   int depth_active)
{
    if (!buffer || !buffer->recording || !desc || !drawable_bo_handle ||
        nvmtl_present_validate_desc(desc, NULL) != NVMTL_PRESENT_REJECT_NONE ||
        !nvmtl_present_validate_fence_va(fence_va) || (depth_active != 0 && depth_active != 1))
        return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_bo_info bo;
    if (nvmtl_native_device_bo_get(buffer->queue->device, drawable_bo_handle, &bo) !=
        (nvmtl_native_status)0 || !(bo.flags & NVMTL_NATIVE_BO_IOSURFACE) || !bo.gpu_va ||
        bo.gpu_va != desc->gpu_va || bo.size < desc->length)
        return NVMTL_NATIVE_ERR_INVALID;
    uint32_t *ib = calloc(64u, sizeof *ib);
    if (!ib) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_gfx11_ib gfx = { .buf = ib, .cap_dw = 64u, .ndw = 0u };
    uint32_t emitted = 0u;
    nvmtl_present_status ps = nvmtl_present_emit_flush_epilogue(&gfx, fence_va, fence_seq,
                                                               depth_active, &emitted, NULL);
    if (ps != NVMTL_PRESENT_OK || !emitted) { free(ib); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_PRESENT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = emitted, .bo_handles = &drawable_bo_handle, .bo_count = 1u, .owns_pm4 = 1u };
    nvmtl_native_status status = nvmtl_submit_command_buffer_record(buffer, &op);
    if (status != (nvmtl_native_status)0) free(ib);
    return status;
}

nvmtl_native_status nvmtl_submit_command_buffer_commit(nvmtl_submit_command_buffer *buffer,
                                                        nvmtl_submit_completion_fn completion,
                                                        void *context, uint64_t *out_sequence)
{
    if (out_sequence) *out_sequence = 0u;
    if (!buffer || !buffer->recording || !buffer->count || !out_sequence) return NVMTL_NATIVE_ERR_INVALID;
    buffer->completion = completion;
    buffer->completion_context = context;
    nvmtl_submit_completion_token *token = NULL;
    if (completion) {
        token = calloc(1u, sizeof *token);
        if (!token) return NVMTL_NATIVE_ERR_NOMEM;
        token->callback = completion; token->context = context;
    }
    nvmtl_native_queue_kind previous_kind = NVMTL_NATIVE_QUEUE_GFX;
    uint64_t previous_sequence = 0u;
    for (size_t i = 0; i < buffer->count; i++) {
        nvmtl_submit_operation *op = &buffer->operations[i];
        nvmtl_native_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.queue_kind = op->kind; desc.ib = op->pm4; desc.ib_dwords = op->pm4_dwords;
        desc.bo_handles = op->bo_handles; desc.n_bo_handles = op->bo_count;
        nvmtl_native_guardrail_submission guardrails;
        memset(&guardrails, 0, sizeof guardrails);
        guardrails.is_compute = op->operation_kind == NVMTL_SUBMIT_COMPUTE;
        guardrails.wave_size = op->wave_size; guardrails.threads_per_group = op->threads_per_group;
        guardrails.grid_x = op->grid[0]; guardrails.grid_y = op->grid[1]; guardrails.grid_z = op->grid[2];
        if (guardrails.is_compute) desc.guardrails = &guardrails;
        if (previous_sequence && previous_kind != op->kind) {
            desc.has_dependency = 1; desc.dep_queue = previous_kind; desc.dep_seq = previous_sequence;
        }
        if (token && i + 1u == buffer->count) { desc.callback = bridge_complete; desc.user_ctx = token; }
        nvmtl_native_cmdsched *scheduler = buffer->queue->scheduler;
        nvmtl_native_queue_info queue_info;
        nvmtl_native_status status = nvmtl_native_cmdsched_get_queue_info(scheduler, op->kind, &queue_info);
        if (!status && queue_info.active_slot_count == queue_info.ring_slot_count) {
            /* Make room using a completed fence. A transport failure is never retried. */
            status = nvmtl_native_cmdsched_wait_seq(scheduler, op->kind, queue_info.completed_seq + 1u, 0u);
        }
        if (!status) status = nvmtl_native_cmdsched_submit(scheduler, &desc, &buffer->sequence);
        if (status != (nvmtl_native_status)0) {
            for (size_t pending = i; pending < buffer->count; pending++)
                bridge_release_operation(buffer, &buffer->operations[pending]);
            buffer->recording = 0;
            buffer->committed = 1;
            buffer->sequence = previous_sequence;
            *out_sequence = previous_sequence;
            free(token);
            return status;
        }
        buffer->kind = op->kind;
        previous_kind = op->kind; previous_sequence = buffer->sequence;
        bridge_release_operation(buffer, op);
    }
    buffer->recording = 0;
    buffer->committed = 1;
    *out_sequence = buffer->sequence;
    return (nvmtl_native_status)0;
}

nvmtl_native_status nvmtl_submit_command_buffer_wait_completed(nvmtl_submit_command_buffer *buffer,
                                                               uint64_t timeout_ns)
{
    if (!buffer || !buffer->committed || !buffer->sequence) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_cmdsched_wait_seq(buffer->queue->scheduler, buffer->kind, buffer->sequence, timeout_ns);
}

void nvmtl_submit_command_buffer_destroy(nvmtl_submit_command_buffer *buffer)
{
    if (!buffer) return;
    for (size_t i = 0; i < buffer->count; i++)
        bridge_release_operation(buffer, &buffer->operations[i]);
    const uint64_t shared[] = {buffer->render_vs.handle, buffer->render_ps.handle,
        buffer->render_attr_ring.handle, buffer->render_scratch.handle};
    for (size_t i = 0; i < sizeof shared / sizeof shared[0]; i++)
        if (shared[i]) nvmtl_native_device_bo_unref(buffer->queue->device, shared[i]);
    free(buffer->operations);
    free(buffer);
}

nvmtl_native_status nvmtl_submit_pipeline_compile(nvmtl_submit_queue *queue,
                                                  const nvmtl_submit_pipeline_desc *desc,
                                                  nvmtl_submit_pipeline **out_pipeline,
                                                  char *error, size_t error_size)
{
    if (out_pipeline) *out_pipeline = NULL;
    if (error && error_size) error[0] = 0;
    if (!queue || !desc || !desc->air_ir || !out_pipeline || !desc->descriptor_supported || desc->wave_size != 32u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    nvmtl_submit_pipeline *pipeline = calloc(1u, sizeof *pipeline);
    if (!pipeline) return NVMTL_NATIVE_ERR_NOMEM;
    int rc;
    if (desc->stage == 1u) {
        nvmtl_air_nir_opts opts = { .stage = 1u, .wave_size = 32u, .tg = { desc->workgroup[0], desc->workgroup[1], desc->workgroup[2] } };
        nvmtl_air_nir_compiled compiled;
        nvmtl_air_nir_strict_selection_push();
        rc = nvmtl_air_nir_compile(desc->air_ir, &opts, &compiled, error, error_size);
        nvmtl_air_nir_strict_selection_pop();
        if (rc == NVMTL_AIR_NIR_OK) {
            if (!compiled.layout_valid || nvmtl_air_nir_get_layout(&compiled, &pipeline->layout, error, error_size) != NVMTL_AIR_NIR_OK) {
                nvmtl_air_nir_compiled_free(&compiled); free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED;
            }
            pipeline->isa = compiled.isa; pipeline->isa_bytes = compiled.isa_bytes;
            pipeline->rsrc1 = compiled.rsrc1; pipeline->rsrc2 = compiled.rsrc2;
            compiled.isa = NULL; nvmtl_air_nir_compiled_free(&compiled);
        }
    } else if (desc->stage == NULLARC_AIR_NIR_STAGE_VERTEX || desc->stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        nvmtl_air_nir_graphics_opts opts = { .stage = desc->stage, .wave_size = 32u };
        nullarc_air_nir_graphics_result_t compiled;
        nvmtl_air_nir_strict_selection_push();
        rc = nvmtl_air_nir_compile_graphics(desc->air_ir, &opts, &compiled, error, error_size);
        nvmtl_air_nir_strict_selection_pop();
        if (rc == NVMTL_AIR_NIR_OK) { pipeline->isa = compiled.isa; pipeline->isa_bytes = compiled.isa_bytes; compiled.isa = NULL; nvmtl_air_nir_graphics_result_free(&compiled); }
    } else { free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    if (rc != NVMTL_AIR_NIR_OK || !pipeline->isa || !pipeline->isa_bytes) { free(pipeline->isa); free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    pipeline->stage = desc->stage; pipeline->wave_size = 32u; pipeline->queue = queue; pipeline->device = queue->device;
    nvmtl_native_bo_info bo;
    nvmtl_native_status alloc = nvmtl_native_device_bo_alloc(queue->device, pipeline->isa_bytes,
        NVMTL_NATIVE_PAGE_SIZE,
        NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM, &pipeline->isa_bo, &bo);
    if (alloc != (nvmtl_native_status)0 || !bo.cpu_ptr) {
        if (error && error_size) snprintf(error, error_size, "ISA BO allocation failed (%d, cpu=%p, bytes=%zu)",
                                          alloc, bo.cpu_ptr, pipeline->isa_bytes);
        if (alloc == (nvmtl_native_status)0) nvmtl_native_device_bo_unref(queue->device, pipeline->isa_bo);
        free(pipeline->isa); free(pipeline); return alloc != (nvmtl_native_status)0 ? alloc : NVMTL_NATIVE_ERR_UNSUPPORTED;
    }
    memcpy(bo.cpu_ptr, pipeline->isa, pipeline->isa_bytes); pipeline->isa_va = bo.gpu_va;
    *out_pipeline = pipeline;
    return (nvmtl_native_status)0;
}

nvmtl_native_status nvmtl_submit_render_pipeline_compile(nvmtl_submit_queue *queue,
                                                         const nvmtl_submit_render_pipeline_desc *desc,
                                                         nvmtl_submit_pipeline **out_pipeline,
                                                         char *error, size_t error_size)
{
    if (out_pipeline) *out_pipeline = NULL;
    if (!queue || !desc || !out_pipeline || !desc->vertex_air_ir || !desc->fragment_air_ir ||
        !desc->descriptor_supported || desc->color_format == 0u) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    nvmtl_submit_pipeline_desc vertex = { .air_ir = desc->vertex_air_ir, .stage = NULLARC_AIR_NIR_STAGE_VERTEX, .wave_size = 32u, .descriptor_supported = 1u };
    nvmtl_submit_pipeline_desc fragment = { .air_ir = desc->fragment_air_ir, .stage = NULLARC_AIR_NIR_STAGE_FRAGMENT, .wave_size = 32u, .descriptor_supported = 1u };
    nvmtl_submit_pipeline *vs = NULL, *ps = NULL;
    nvmtl_native_status status = nvmtl_submit_pipeline_compile(queue, &vertex, &vs, error, error_size);
    if (status != (nvmtl_native_status)0) return status;
    status = nvmtl_submit_pipeline_compile(queue, &fragment, &ps, error, error_size);
    if (status != (nvmtl_native_status)0) { nvmtl_submit_pipeline_destroy(vs); return status; }
    vs->fragment_isa_bo = ps->isa_bo; vs->fragment_isa_va = ps->isa_va;
    vs->color_format = desc->color_format; vs->depth_format = desc->depth_format;
    ps->isa_bo = 0u; ps->isa_va = 0u;
    nvmtl_submit_pipeline_destroy(ps);
    *out_pipeline = vs;
    return (nvmtl_native_status)0;
}

void nvmtl_submit_pipeline_destroy(nvmtl_submit_pipeline *pipeline)
{
    if (!pipeline) return;
    if (pipeline->device && pipeline->isa_bo) nvmtl_native_device_bo_unref(pipeline->device, pipeline->isa_bo);
    if (pipeline->device && pipeline->fragment_isa_bo) nvmtl_native_device_bo_unref(pipeline->device, pipeline->fragment_isa_bo);
    free(pipeline->isa);
    free(pipeline);
}

uint64_t nvmtl_submit_pipeline_isa_gpuva(const nvmtl_submit_pipeline *pipeline)
{ return pipeline ? pipeline->isa_va : 0u; }

uint64_t nvmtl_submit_pipeline_fragment_gpuva(const nvmtl_submit_pipeline *pipeline)
{ return pipeline ? pipeline->fragment_isa_va : 0u; }

const uint8_t *nvmtl_submit_pipeline_isa(const nvmtl_submit_pipeline *pipeline, size_t *out_bytes)
{
    if (out_bytes) *out_bytes = pipeline ? pipeline->isa_bytes : 0u;
    return pipeline ? pipeline->isa : NULL;
}
