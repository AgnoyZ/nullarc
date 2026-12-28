/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_compute_capture.h - Item 323: strict native NVSC compute pipeline
 * validation and offline pre-submission command capture.
 *
 * Pure C11 over the NVSC v2 container emitted by the strict compile adapter
 * and the existing pure-C native dispatch preparation interfaces
 * (nvmtl_air_nir_prepare_dispatch / nvmtl_native_air_emit_ib). It validates
 * ABI, ISA, bindings, resource lifetime and bounds and records the emitted PM4
 * command bytes for offline verification only. It never submits GPU work, never
 * calls Vulkan/RADV/dlopen/LLVM, and the ISA GPU VA used for PM4 layout proof
 * is a fixed capture-only placeholder that is never submitted. Strict mode
 * commit refuses submission and reports an error instead of claiming success.
 */
#ifndef NVMTL_AIR_COMPUTE_CAPTURE_H
#define NVMTL_AIR_COMPUTE_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_nir_abi.h"
#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_COMPUTE_MAX_BINDINGS    32u
#define NVMTL_AIR_COMPUTE_MAX_RESOURCES   16u
#define NVMTL_AIR_COMPUTE_MAX_DISPATCHES  16u
#define NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS  512u
#define NVMTL_AIR_COMPUTE_MAX_ENTRY       NVMTL_AIR_NVSC_MAX_ENTRY

/* Capture-only, 256-byte-aligned placeholder placement address used to exercise
 * the real ABI/PM4 validation gate offline. It is never submitted. */
#define NVMTL_AIR_COMPUTE_CAPTURE_ISA_VA  0x10000000ull

typedef enum {
    NVMTL_AIR_COMPUTE_OK = 0,
    NVMTL_AIR_COMPUTE_ERR_ARG = -1,
    NVMTL_AIR_COMPUTE_ERR_NOMEM = -2,
    NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC = -10,
    NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION = -11,
    NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE = -12,
    NVMTL_AIR_COMPUTE_ERR_NVSC_KIND = -13,
    NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE = -14,
    NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD = -15,
    NVMTL_AIR_COMPUTE_ERR_NVSC_ISA = -16,
    NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT = -17,
    NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY = -18,
    NVMTL_AIR_COMPUTE_ERR_PIPELINE = -20,
    NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE = -21,
    NVMTL_AIR_COMPUTE_ERR_RESOURCE = -30,
    NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME = -31,
    NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT = -32,
    NVMTL_AIR_COMPUTE_ERR_BIND_INDEX = -40,
    NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND = -41,
    NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN = -42,
    NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS = -43,
    NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME = -44,
    NVMTL_AIR_COMPUTE_ERR_SCALAR_MISSING = -50,
    NVMTL_AIR_COMPUTE_ERR_SCALAR_BYTES = -52,
    NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID = -60,
    NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG = -61,
    NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS = -62,
    NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP = -63,
    NVMTL_AIR_COMPUTE_ERR_DISPATCH_LIMIT = -64,
    NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL = -70,
    NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY = -71,
    NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID = -72,
    NVMTL_AIR_COMPUTE_ERR_WRITE_PERMISSION = -73,
    NVMTL_AIR_COMPUTE_ERR_BIND_ALIAS = -74
} nvmtl_air_compute_status_t;

typedef struct {
    int status;
    uint32_t binding_index;
    uint32_t conflicting_binding_index;
    uint64_t resource_id;
    uint64_t required_bytes;
    uint64_t available_bytes;
    uint64_t alignment;
} nvmtl_air_compute_diagnostic_t;

typedef struct {
    uint32_t stage;
    uint32_t native_kind;
    char     entry_name[NVMTL_AIR_COMPUTE_MAX_ENTRY + 1u];
    uint32_t isa_bytes;
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t lds_bytes;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t wave_size;
    uint32_t exec_size;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgpr_count;
    uint32_t arg_abi;
    uint32_t arg_buffer_bytes;
    uint32_t layout_valid;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    uint32_t tg[3];
    uint32_t param_count;
    uint32_t has_thread_position;
    uint32_t thread_position_param_index;
    uint32_t mode;
    uint32_t buffer_param_index[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_binding[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_access[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_type_size[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_type_align[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_flags[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t scalar_param_index[NVMTL_AIR_NVSC_MAX_SCALARS];
    uint32_t scalar_binding[NVMTL_AIR_NVSC_MAX_SCALARS];
    uint32_t scalar_bytes[NVMTL_AIR_NVSC_MAX_SCALARS];
    uint32_t arg_slot_kind[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_index[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_offset[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint32_t arg_slot_size[NVMTL_AIR_NVSC_MAX_SLOTS];
    uint64_t isa_fnv1a64;
} nvmtl_air_compute_pipeline_info_t;

typedef struct nvmtl_air_compute_pipeline nvmtl_air_compute_pipeline_t;
typedef struct nvmtl_air_compute_capture nvmtl_air_compute_capture_t;

typedef struct {
    uint32_t grid[3];
    uint32_t tg[3];
    uint64_t x_threads;
    uint64_t total_threads;
    nvmtl_air_compute_pipeline_info_t pipeline;
    uint32_t buffer_count;
    uint64_t buffer_resource_id[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t buffer_base[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t buffer_offset[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t buffer_length[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t buffer_bound_length[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint64_t buffer_required[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_binding[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_access[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t buffer_flags[NVMTL_AIR_NVSC_MAX_BUFFERS];
    uint32_t scalar_count;
    uint32_t scalar_binding[NVMTL_AIR_NVSC_MAX_SCALARS];
    uint32_t scalar_value[NVMTL_AIR_NVSC_MAX_SCALARS];
    uint32_t n_user_data;
    uint32_t user_data[NULLARC_AIR_NIR_MAX_USER_DATA];
    nvmtl_pm4_status pm4_status;
    uint32_t pm4_dwords;
    uint32_t pm4_ib[NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS];
} nvmtl_air_compute_dispatch_record_t;

int nvmtl_air_compute_pipeline_create(const uint8_t *nvsc, size_t nvsc_len,
                                      nvmtl_air_compute_pipeline_t **out,
                                      char *err, size_t err_len);
void nvmtl_air_compute_pipeline_destroy(nvmtl_air_compute_pipeline_t *p);
int nvmtl_air_compute_pipeline_info(const nvmtl_air_compute_pipeline_t *p,
                                    nvmtl_air_compute_pipeline_info_t *out);

int nvmtl_air_compute_capture_create(nvmtl_air_compute_capture_t **out,
                                     char *err, size_t err_len);
void nvmtl_air_compute_capture_destroy(nvmtl_air_compute_capture_t *c);

/* Resource lifetime registry: base is a caller-supplied nonzero capture token
 * (host pointer or synthetic test value), never a submitted GPU VA. */
int nvmtl_air_compute_capture_resource_add(nvmtl_air_compute_capture_t *c,
                                           uint64_t id, uint64_t base, uint64_t length);
int nvmtl_air_compute_capture_resource_add_access(nvmtl_air_compute_capture_t *c,
                                                  uint64_t id, uint64_t base,
                                                  uint64_t length, int writable);
int nvmtl_air_compute_capture_resource_release(nvmtl_air_compute_capture_t *c,
                                               uint64_t id);
int nvmtl_air_compute_capture_resource_refs(const nvmtl_air_compute_capture_t *c,
                                            uint64_t id, uint32_t *out_refs);
int nvmtl_air_compute_capture_set_pipeline(nvmtl_air_compute_capture_t *c,
                                           nvmtl_air_compute_pipeline_t *p);
int nvmtl_air_compute_capture_bind_buffer(nvmtl_air_compute_capture_t *c,
                                          uint32_t index, uint64_t resource_id,
                                          uint64_t offset, uint64_t length);
int nvmtl_air_compute_capture_bind_buffer_range(nvmtl_air_compute_capture_t *c,
                                                uint32_t index, uint64_t resource_id,
                                                uint64_t offset, uint64_t bound_length);
int nvmtl_air_compute_capture_unbind_buffer(nvmtl_air_compute_capture_t *c,
                                            uint32_t index);
int nvmtl_air_compute_capture_set_bytes(nvmtl_air_compute_capture_t *c,
                                        uint32_t index, const void *bytes,
                                        uint32_t length);
int nvmtl_air_compute_capture_unset_bytes(nvmtl_air_compute_capture_t *c,
                                          uint32_t index);
int nvmtl_air_compute_capture_dispatch(nvmtl_air_compute_capture_t *c,
                                       const uint32_t grid[3], const uint32_t tg[3],
                                       char *err, size_t err_len);
int nvmtl_air_compute_capture_dispatch_threads(nvmtl_air_compute_capture_t *c,
                                               const uint32_t threads[3],
                                               const uint32_t tg[3],
                                               char *err, size_t err_len);
int nvmtl_air_compute_capture_validate(const nvmtl_air_compute_capture_t *c,
                                       char *err, size_t err_len);
uint32_t nvmtl_air_compute_capture_dispatch_count(const nvmtl_air_compute_capture_t *c);
int nvmtl_air_compute_capture_dispatch_record(const nvmtl_air_compute_capture_t *c,
                                              uint32_t index,
                                              nvmtl_air_compute_dispatch_record_t *out);
const char *nvmtl_air_compute_status_str(int status);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_COMPUTE_CAPTURE_H */
