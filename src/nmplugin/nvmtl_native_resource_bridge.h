#ifndef NVMTL_NATIVE_RESOURCE_BRIDGE_H
#define NVMTL_NATIVE_RESOURCE_BRIDGE_H
#include <stddef.h>
#include <stdint.h>
#include "nvmtl_native_objc_bridge.h"
/* NVMTLDevice.m also includes nvmtl_compute_backend.h, whose independent
 * fallback enum owns NVMTL_NATIVE_OK.  Rename the device status enumerator
 * while importing its declarations so the two status domains can coexist in
 * the umbrella translation unit. */
#define NVMTL_NATIVE_OK NVMTL_DEVICE_STATUS_OK
#include "nvmtl_native_device.h"
#undef NVMTL_NATIVE_OK
#include "nvmtl_native_heap.h"
#include "nvmtl_native_sync.h"
#include "nvmtl_native_iosurface_vmidb.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct nvmtl_native_resource nvmtl_native_resource;
typedef struct nvmtl_native_heap_resource nvmtl_native_heap_resource;
typedef struct nvmtl_native_sync_resource nvmtl_native_sync_resource;
typedef struct { uint64_t handle, gpu_va, size; void *cpu_ptr; uint32_t flags; } nvmtl_native_resource_info;
typedef struct { uint32_t width, height, bytes_per_pixel, row_pitch; uint64_t size; uint32_t flags; } nvmtl_native_texture_desc;
typedef struct { uint64_t size; uint32_t type, storage_mode, hazard_mode; } nvmtl_native_heap_desc;
typedef struct { uint64_t offset, gpu_va, size; uint32_t allocation_id; } nvmtl_native_heap_alloc_info;
typedef struct { uint64_t gpu_va, value; } nvmtl_native_sync_info;
nvmtl_native_resource *nvmtl_native_resource_buffer_create(nvmtl_strict_device_ctx_t *, uint64_t, uint32_t, int *);
nvmtl_native_resource *nvmtl_native_resource_iosurface_create(nvmtl_strict_device_ctx_t *, uint32_t, uint64_t, uint64_t, uint32_t, int *);
nvmtl_native_resource *nvmtl_native_resource_texture_create(nvmtl_strict_device_ctx_t *, const nvmtl_native_texture_desc *, int *);
void nvmtl_native_resource_retain(nvmtl_native_resource *);
void nvmtl_native_resource_release(nvmtl_native_resource *);
int nvmtl_native_resource_get(const nvmtl_native_resource *, nvmtl_native_resource_info *);
void *nvmtl_native_resource_contents(const nvmtl_native_resource *);
int nvmtl_native_resource_did_modify(nvmtl_native_resource *, uint64_t, uint64_t);
nvmtl_native_heap_resource *nvmtl_native_heap_create(nvmtl_strict_device_ctx_t *, const nvmtl_native_heap_desc *, int *);
void nvmtl_native_heap_release(nvmtl_native_heap_resource *);
int nvmtl_native_heap_alloc(nvmtl_native_heap_resource *, uint64_t, uint32_t, uint32_t, nvmtl_native_heap_alloc_info *);
int nvmtl_native_heap_alloc_placement(nvmtl_native_heap_resource *, uint64_t, uint64_t, uint32_t, uint32_t, nvmtl_native_heap_alloc_info *);
int nvmtl_native_heap_free(nvmtl_native_heap_resource *, uint32_t, uint64_t);
nvmtl_native_sync_resource *nvmtl_native_event_create(nvmtl_strict_device_ctx_t *, int, int *);
void nvmtl_native_sync_release(nvmtl_native_sync_resource *);
int nvmtl_native_sync_get(const nvmtl_native_sync_resource *, nvmtl_native_sync_info *);
int nvmtl_native_sync_host_signal(nvmtl_native_sync_resource *, uint64_t);
int nvmtl_native_sync_wait(nvmtl_native_sync_resource *, uint64_t, uint64_t);
int nvmtl_native_sync_signal(nvmtl_native_sync_resource *, uint64_t);
#ifdef __cplusplus
}
#endif
#endif
