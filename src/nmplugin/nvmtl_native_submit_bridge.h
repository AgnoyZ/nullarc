#ifndef NVMTL_NATIVE_SUBMIT_BRIDGE_H
#define NVMTL_NATIVE_SUBMIT_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include "nvmtl_air_nir_loader.h"
#define NVMTL_NATIVE_OK NVMTL_NATIVE_DEVICE_OK
#include "nvmtl_native_cmdsched.h"
#undef NVMTL_NATIVE_OK
#include "nvmtl_native_objc_bridge.h"
#include "nvmtl_native_present_iosurface.h"
#include "nvmtl_native_blit.h"
#include "nvmtl_air_render_capture.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nvmtl_submit_queue nvmtl_submit_queue;
typedef struct nvmtl_submit_command_buffer nvmtl_submit_command_buffer;
typedef struct nvmtl_submit_pipeline nvmtl_submit_pipeline;
typedef enum { NVMTL_SUBMIT_COMPUTE = 1, NVMTL_SUBMIT_RENDER = 2, NVMTL_SUBMIT_BLIT = 3,
               NVMTL_SUBMIT_SYNC = 4, NVMTL_SUBMIT_PRESENT = 5 } nvmtl_submit_operation_kind;

typedef void (*nvmtl_submit_completion_fn)(void *context, nvmtl_native_status status, uint64_t sequence);

typedef struct {
    nvmtl_submit_operation_kind operation_kind;
    nvmtl_native_queue_kind kind;
    const uint32_t *pm4;
    uint32_t pm4_dwords;
    const uint64_t *bo_handles;
    uint32_t bo_count;
    uint64_t retained_bo_handles[NVMTL_NATIVE_SCHED_MAX_PINNED_BOS];
    uint32_t wave_size;
    uint32_t threads_per_group;
    uint32_t grid[3];
    uint32_t owns_pm4;
    uint32_t hold_bo_refs;
} nvmtl_submit_operation;

typedef struct { uint64_t handle, gpu_va, size; void *cpu_ptr; } nvmtl_submit_resource;

typedef struct {
    const char *air_ir;
    uint32_t stage;
    uint32_t workgroup[3];
    uint32_t wave_size;
    uint32_t descriptor_supported;
} nvmtl_submit_pipeline_desc;

typedef struct {
    const char *vertex_air_ir;
    const char *fragment_air_ir;
    uint32_t color_format;
    uint32_t depth_format;
    uint32_t descriptor_supported;
} nvmtl_submit_render_pipeline_desc;

typedef struct {
    nvmtl_submit_resource color;
    nvmtl_submit_resource depth;
    uint32_t color_format;
    uint32_t width, height, pitch;
    uint32_t depth_enabled;
    uint32_t primitive_type, vertex_count, instance_count;
    uint32_t spi_shader_col_format;
} nvmtl_submit_render_draw_desc;

typedef struct {
    uint32_t grid[3];
    uint32_t threadgroup[3];
    uint32_t wave_size;
    const uint64_t *buffer_vas;
    const uint64_t *buffer_bo_handles;
    uint32_t buffer_count;
    uint32_t scalar;
    uint32_t has_scalar;
} nvmtl_submit_compute_dispatch_desc;

nvmtl_native_status nvmtl_submit_queue_create(nvmtl_strict_device_ctx_t *device,
                                              const nvmtl_native_cmdsched_config *config,
                                              nvmtl_submit_queue **out_queue);
nvmtl_native_status nvmtl_submit_queue_create_for_device(nvmtl_native_device *device,
                                                         const nvmtl_native_cmdsched_config *config,
                                                         nvmtl_submit_queue **out_queue);
void nvmtl_submit_queue_destroy(nvmtl_submit_queue *queue);
nvmtl_native_status nvmtl_submit_command_buffer_create(nvmtl_submit_queue *queue,
                                                       nvmtl_submit_command_buffer **out_buffer);
nvmtl_native_status nvmtl_submit_command_buffer_begin(nvmtl_submit_command_buffer *buffer);
nvmtl_native_status nvmtl_submit_command_buffer_record(nvmtl_submit_command_buffer *buffer,
                                                       const nvmtl_submit_operation *operation);
nvmtl_native_status nvmtl_submit_encoder_record(nvmtl_submit_command_buffer *buffer,
                                                nvmtl_submit_operation_kind kind,
                                                const uint32_t *pm4, uint32_t pm4_dwords,
                                                const uint64_t *bo_handles, uint32_t bo_count,
                                                uint32_t wave_size);
nvmtl_native_status nvmtl_submit_blit_fill(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *destination,
                                           uint64_t offset, uint64_t length, uint8_t value);
nvmtl_native_status nvmtl_submit_blit_copy(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *source, uint64_t source_offset,
                                           const nvmtl_submit_resource *destination, uint64_t destination_offset,
                                           uint64_t length);
nvmtl_native_status nvmtl_submit_blit_sync(nvmtl_submit_command_buffer *buffer,
                                           const nvmtl_submit_resource *resource);
#define NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS 2048u
nvmtl_native_status nvmtl_submit_blit_copy_buffer_to_texture(nvmtl_submit_command_buffer *,
    const nvmtl_submit_resource *, uint64_t, uint64_t, uint64_t, const nvmtl_native_blit_texture *, uint64_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
nvmtl_native_status nvmtl_submit_blit_copy_texture_to_buffer(nvmtl_submit_command_buffer *,
    const nvmtl_native_blit_texture *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
    const nvmtl_submit_resource *, uint64_t, uint64_t, uint64_t);
nvmtl_native_status nvmtl_submit_blit_copy_texture(nvmtl_submit_command_buffer *,
    const nvmtl_native_blit_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
    uint64_t, const nvmtl_native_blit_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t);
nvmtl_native_status nvmtl_submit_render_draw(nvmtl_submit_command_buffer *,
                                             const nvmtl_submit_pipeline *,
                                             const nvmtl_submit_render_draw_desc *);
/* Resolve all submitted addresses from native handles. The capture tokens
 * and the capture-only PM4 are never used for GPU placement. */
nvmtl_native_status nvmtl_submit_render_captured_draw(
    nvmtl_submit_command_buffer *, const nvmtl_air_render_pipeline_t *,
    nvmtl_air_render_draw_record_t *, uint64_t target,
    const uint64_t vertices[NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS],
    const uint64_t fragments[NVMTL_AIR_NVSC_MAX_BUFFERS],
    const uint64_t sampled_textures[NVMTL_AIR_RENDER_MAX_TEXTURES],
    const uint64_t attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES],
    const void *index_snapshot, size_t index_bytes);
nvmtl_native_status nvmtl_submit_render_captured_draw_targets(
    nvmtl_submit_command_buffer *, const nvmtl_air_render_pipeline_t *,
    nvmtl_air_render_draw_record_t *, const uint64_t targets[NVMTL_AIR_RENDER_MAX_TARGETS],
    const uint64_t vertices[NVMTL_AIR_RENDER_MAX_VS_BUFFERS],
    const uint64_t fragments[NVMTL_AIR_NVSC_MAX_BUFFERS],
    const uint64_t sampled_textures[NVMTL_AIR_RENDER_MAX_TEXTURES],
    const uint64_t attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES],
    const void *index_snapshot, size_t index_bytes);
nvmtl_native_status nvmtl_submit_compute_dispatch(nvmtl_submit_command_buffer *,
                                                  const nvmtl_submit_pipeline *,
                                                  const nvmtl_submit_compute_dispatch_desc *);
nvmtl_native_status nvmtl_submit_present_record(nvmtl_submit_command_buffer *buffer,
                                                const uint32_t *present_pm4, uint32_t pm4_dwords,
                                                uint64_t drawable_bo_handle);
/* Record the validated GFX11 IOSurface flush/fence epilogue. The supplied
 * drawable handle must resolve to a live imported IOSurface BO. */
nvmtl_native_status nvmtl_submit_present_iosurface(nvmtl_submit_command_buffer *buffer,
                                                   const nvmtl_present_desc *desc,
                                                   uint64_t drawable_bo_handle,
                                                   uint64_t fence_va, uint64_t fence_seq,
                                                   int depth_active);
nvmtl_native_status nvmtl_submit_command_buffer_commit(nvmtl_submit_command_buffer *buffer,
                                                        nvmtl_submit_completion_fn completion,
                                                        void *context, uint64_t *out_sequence);
nvmtl_native_status nvmtl_submit_command_buffer_wait_completed(nvmtl_submit_command_buffer *buffer,
                                                               uint64_t timeout_ns);
void nvmtl_submit_command_buffer_destroy(nvmtl_submit_command_buffer *buffer);
nvmtl_native_status nvmtl_submit_pipeline_compile(nvmtl_submit_queue *queue,
                                                  const nvmtl_submit_pipeline_desc *desc,
                                                  nvmtl_submit_pipeline **out_pipeline,
                                                  char *error, size_t error_size);
nvmtl_native_status nvmtl_submit_render_pipeline_compile(nvmtl_submit_queue *queue,
                                                         const nvmtl_submit_render_pipeline_desc *desc,
                                                         nvmtl_submit_pipeline **out_pipeline,
                                                         char *error, size_t error_size);
void nvmtl_submit_pipeline_destroy(nvmtl_submit_pipeline *pipeline);
const uint8_t *nvmtl_submit_pipeline_isa(const nvmtl_submit_pipeline *pipeline, size_t *out_bytes);
uint64_t nvmtl_submit_pipeline_isa_gpuva(const nvmtl_submit_pipeline *pipeline);
uint64_t nvmtl_submit_pipeline_fragment_gpuva(const nvmtl_submit_pipeline *pipeline);

#ifdef __cplusplus
}
#endif
#endif
