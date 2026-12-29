#include "nvmtl_native_submit_bridge.h"

#include <stdlib.h>
#include <string.h>

struct nvmtl_submit_queue {
    nvmtl_native_cmdsched *scheduler;
};

struct nvmtl_submit_command_buffer {
    nvmtl_submit_queue *queue;
    nvmtl_submit_operation *operations;
    size_t count;
    size_t capacity;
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
    nvmtl_air_nir_layout layout;
};

static void bridge_complete(void *context, nvmtl_native_queue_kind kind, uint64_t sequence,
                            nvmtl_native_status status)
{
    (void)kind;
    nvmtl_submit_command_buffer *buffer = context;
    if (!buffer || buffer->callback_fired)
        return;
    buffer->callback_fired = 1;
    if (buffer->completion)
        buffer->completion(buffer->completion_context, status, sequence);
}

nvmtl_native_status nvmtl_submit_queue_create(nvmtl_strict_device_ctx_t *device,
                                              const nvmtl_native_cmdsched_config *config,
                                              nvmtl_submit_queue **out_queue)
{
    if (out_queue) *out_queue = NULL;
    if (!device || !config || !out_queue) return NVMTL_NATIVE_ERR_INVALID;
    const nvmtl_native_device *native = nvmtl_strict_device_ctx_native_device(device);
    if (!native) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_submit_queue *queue = calloc(1u, sizeof *queue);
    if (!queue) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_native_cmdsched_config cfg = *config;
    cfg.device = (nvmtl_native_device *)native;
    nvmtl_native_status status = nvmtl_native_cmdsched_create(&cfg, &queue->scheduler);
    if (status != (nvmtl_native_status)0) { free(queue); return status; }
    *out_queue = queue;
    return (nvmtl_native_status)0;
}

void nvmtl_submit_queue_destroy(nvmtl_submit_queue *queue)
{
    if (!queue) return;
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
    if (operation->kind == NVMTL_NATIVE_QUEUE_COMPUTE && operation->wave_size != 32u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (buffer->count && buffer->kind != operation->kind) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (buffer->count == buffer->capacity) {
        size_t next = buffer->capacity ? buffer->capacity * 2u : 4u;
        if (next > SIZE_MAX / sizeof *buffer->operations) return NVMTL_NATIVE_ERR_OVERFLOW;
        void *items = realloc(buffer->operations, next * sizeof *buffer->operations);
        if (!items) return NVMTL_NATIVE_ERR_NOMEM;
        buffer->operations = items;
        buffer->capacity = next;
    }
    buffer->operations[buffer->count++] = *operation;
    buffer->kind = operation->kind;
    return (nvmtl_native_status)0;
}

nvmtl_native_status nvmtl_submit_command_buffer_commit(nvmtl_submit_command_buffer *buffer,
                                                        nvmtl_submit_completion_fn completion,
                                                        void *context, uint64_t *out_sequence)
{
    if (out_sequence) *out_sequence = 0u;
    if (!buffer || !buffer->recording || !buffer->count || !out_sequence) return NVMTL_NATIVE_ERR_INVALID;
    const nvmtl_submit_operation *op = &buffer->operations[0];
    nvmtl_native_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.queue_kind = op->kind;
    desc.ib = op->pm4;
    desc.ib_dwords = op->pm4_dwords;
    desc.bo_handles = op->bo_handles;
    desc.n_bo_handles = op->bo_count;
    nvmtl_native_guardrail_submission guardrails;
    memset(&guardrails, 0, sizeof guardrails);
    guardrails.is_compute = op->kind == NVMTL_NATIVE_QUEUE_COMPUTE;
    guardrails.wave_size = op->wave_size;
    guardrails.threads_per_group = op->threads_per_group;
    guardrails.grid_x = op->grid[0]; guardrails.grid_y = op->grid[1]; guardrails.grid_z = op->grid[2];
    desc.guardrails = &guardrails;
    desc.callback = bridge_complete;
    desc.user_ctx = buffer;
    buffer->completion = completion;
    buffer->completion_context = context;
    nvmtl_native_status status = nvmtl_native_cmdsched_submit(buffer->queue->scheduler, &desc, &buffer->sequence);
    if (status != (nvmtl_native_status)0) return status;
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
    free(buffer->operations);
    free(buffer);
}

nvmtl_native_status nvmtl_submit_pipeline_compile(const nvmtl_submit_pipeline_desc *desc,
                                                  nvmtl_submit_pipeline **out_pipeline,
                                                  char *error, size_t error_size)
{
    if (out_pipeline) *out_pipeline = NULL;
    if (error && error_size) error[0] = 0;
    if (!desc || !desc->air_ir || !out_pipeline || !desc->descriptor_supported || desc->wave_size != 32u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    nvmtl_submit_pipeline *pipeline = calloc(1u, sizeof *pipeline);
    if (!pipeline) return NVMTL_NATIVE_ERR_NOMEM;
    int rc;
    if (desc->stage == 1u) {
        nvmtl_air_nir_opts opts = { .stage = 1u, .wave_size = 32u, .tg = { desc->workgroup[0], desc->workgroup[1], desc->workgroup[2] } };
        nvmtl_air_nir_compiled compiled;
        rc = nvmtl_air_nir_compile(desc->air_ir, &opts, &compiled, error, error_size);
        if (rc == NVMTL_AIR_NIR_OK) {
            if (!compiled.layout_valid || nvmtl_air_nir_get_layout(&compiled, &pipeline->layout, error, error_size) != NVMTL_AIR_NIR_OK) {
                nvmtl_air_nir_compiled_free(&compiled); free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED;
            }
            pipeline->isa = compiled.isa; pipeline->isa_bytes = compiled.isa_bytes;
            compiled.isa = NULL; nvmtl_air_nir_compiled_free(&compiled);
        }
    } else if (desc->stage == NULLARC_AIR_NIR_STAGE_VERTEX || desc->stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        nvmtl_air_nir_graphics_opts opts = { .stage = desc->stage, .wave_size = 32u };
        nullarc_air_nir_graphics_result_t compiled;
        rc = nvmtl_air_nir_compile_graphics(desc->air_ir, &opts, &compiled, error, error_size);
        if (rc == NVMTL_AIR_NIR_OK) { pipeline->isa = compiled.isa; pipeline->isa_bytes = compiled.isa_bytes; compiled.isa = NULL; nvmtl_air_nir_graphics_result_free(&compiled); }
    } else { free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    if (rc != NVMTL_AIR_NIR_OK || !pipeline->isa || !pipeline->isa_bytes) { free(pipeline->isa); free(pipeline); return NVMTL_NATIVE_ERR_UNSUPPORTED; }
    pipeline->stage = desc->stage; pipeline->wave_size = 32u; *out_pipeline = pipeline;
    return (nvmtl_native_status)0;
}

void nvmtl_submit_pipeline_destroy(nvmtl_submit_pipeline *pipeline)
{
    if (!pipeline) return;
    free(pipeline->isa);
    free(pipeline);
}

const uint8_t *nvmtl_submit_pipeline_isa(const nvmtl_submit_pipeline *pipeline, size_t *out_bytes)
{
    if (out_bytes) *out_bytes = pipeline ? pipeline->isa_bytes : 0u;
    return pipeline ? pipeline->isa : NULL;
}
