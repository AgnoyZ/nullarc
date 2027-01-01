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

/* Additive strict compositor resource interfaces. Pixel-format values use the
 * public Metal MTLPixelFormat numeric ABI. */
enum {
  NVMTL_NATIVE_STORAGE_SHARED = 0u, NVMTL_NATIVE_STORAGE_PRIVATE = 2u,
  NVMTL_NATIVE_USAGE_SHADER_READ = 1u, NVMTL_NATIVE_USAGE_SHADER_WRITE = 2u,
  NVMTL_NATIVE_USAGE_RENDER_TARGET = 4u,
  NVMTL_NATIVE_FORMAT_RGBA8_UNORM = 70u, NVMTL_NATIVE_FORMAT_RGBA8_SRGB = 71u,
  NVMTL_NATIVE_FORMAT_BGRA8_UNORM = 80u, NVMTL_NATIVE_FORMAT_BGRA8_SRGB = 81u,
  NVMTL_NATIVE_FORMAT_RGB10A2_UNORM = 90u, NVMTL_NATIVE_FORMAT_R8_UNORM = 10u,
  NVMTL_NATIVE_FORMAT_RG8_UNORM = 30u, NVMTL_NATIVE_FORMAT_RGBA16_FLOAT = 115u,
  NVMTL_NATIVE_FORMAT_DEPTH32_FLOAT = 252u
};
typedef struct {
  uint32_t width, height, pixel_format, usage, storage_mode;
  uint32_t iosurface_id, plane, bytes_per_row, bytes_per_pixel;
  uint64_t offset, bo_size;
} nvmtl_native_compositor_texture_desc;
typedef struct {
  uint32_t storage_mode, usage, iosurface_id, plane;
  uint32_t bytes_per_row, bytes_per_pixel;
  uint64_t offset;
  uint32_t pixel_format, width, height;
} nvmtl_native_texture_meta;
int nvmtl_native_compositor_texture_validate(const nvmtl_native_compositor_texture_desc *desc);
nvmtl_native_resource *nvmtl_native_compositor_texture_create(nvmtl_strict_device_ctx_t *ctx, const nvmtl_native_compositor_texture_desc *desc, int *status);
int nvmtl_native_resource_get_texture_meta(const nvmtl_native_resource *resource, nvmtl_native_texture_meta *out_meta);
typedef struct nvmtl_native_sampler nvmtl_native_sampler;
typedef struct {
  uint32_t address_u, address_v, address_w, min_filter, mag_filter, mip_filter;
  uint32_t max_anisotropy, compare_enable, compare_function, normalized_coords;
  float min_lod, max_lod;
} nvmtl_native_sampler_desc;
nvmtl_native_sampler *nvmtl_native_sampler_create(const nvmtl_native_sampler_desc *desc);
void nvmtl_native_sampler_destroy(nvmtl_native_sampler *sampler);
int nvmtl_native_sampler_encode_gfx11_words(const nvmtl_native_sampler *sampler, uint32_t words[4]);
typedef struct nvmtl_native_texture_view nvmtl_native_texture_view;
typedef struct { uint32_t pixel_format, base_mip, mip_count, base_slice, slice_count; } nvmtl_native_texture_view_desc;
nvmtl_native_texture_view *nvmtl_native_texture_view_create(nvmtl_native_resource *parent, const nvmtl_native_texture_view_desc *desc);
void nvmtl_native_texture_view_destroy(nvmtl_native_texture_view *view);
int nvmtl_native_texture_view_get(const nvmtl_native_texture_view *view, nvmtl_native_resource_info *out_info);
typedef void (*nvmtl_native_buffer_deallocator)(void *host_ptr, void *context);
typedef struct nvmtl_native_buffer nvmtl_native_buffer;
nvmtl_native_buffer *nvmtl_native_buffer_create_nocopy(void *host_ptr, uint64_t length, nvmtl_native_buffer_deallocator deallocator, void *context);
void nvmtl_native_buffer_destroy(nvmtl_native_buffer *buffer);
void *nvmtl_native_buffer_contents(const nvmtl_native_buffer *buffer);
int nvmtl_native_caps_supports_bc_texture_compression(const nvmtl_native_device_caps *caps);
int nvmtl_native_caps_supports_32bit_float_filtering(const nvmtl_native_device_caps *caps);
int nvmtl_native_caps_supports_32bit_msaa(const nvmtl_native_device_caps *caps);
int nvmtl_native_caps_supports_texture_sample_count(const nvmtl_native_device_caps *caps, uint32_t sample_count);
int nvmtl_native_caps_supports_vertex_amplification_count(const nvmtl_native_device_caps *caps, uint32_t count);
int nvmtl_native_caps_supports_pixel_format(const nvmtl_native_device_caps *caps, uint32_t pixel_format, uint32_t usage);
nvmtl_native_resource *nvmtl_native_resource_buffer_create(nvmtl_strict_device_ctx_t *, uint64_t, uint32_t, int *);
nvmtl_native_resource *nvmtl_native_resource_iosurface_share(nvmtl_strict_device_ctx_t *c,
    uint32_t id, uint64_t size, const nvmtl_native_iosurface_layout *layout, int *status);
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
nvmtl_native_resource *nvmtl_native_resource_alias(const nvmtl_native_resource *, uint64_t, uint64_t);
nvmtl_native_resource *nvmtl_native_heap_resource_alias(const nvmtl_native_heap_resource *, const nvmtl_native_heap_alloc_info *);
int nvmtl_native_heap_free(nvmtl_native_heap_resource *, uint32_t, uint64_t);
uint64_t nvmtl_native_heap_max_available(nvmtl_native_heap_resource *, uint32_t);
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
