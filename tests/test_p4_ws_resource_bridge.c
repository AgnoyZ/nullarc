#define _DARWIN_C_SOURCE 1
#include "../src/nmplugin/nvmtl_native_resource_bridge.h"
#include "../src/nmplugin/nvmtl_pm4_gfx11_tex.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep these ABI assertions aligned with Metal/MTLPixelFormat.h in the macOS SDK. */
_Static_assert(NVMTL_NATIVE_FORMAT_R8_UNORM == 10u, "R8Unorm ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_RG8_UNORM == 30u, "RG8Unorm ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_RGBA8_UNORM == 70u, "RGBA8Unorm ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_RGBA8_SRGB == 71u, "RGBA8Unorm_sRGB ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_BGRA8_UNORM == 80u, "BGRA8Unorm ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_BGRA8_SRGB == 81u, "BGRA8Unorm_sRGB ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_RGB10A2_UNORM == 90u, "RGB10A2Unorm ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_RGBA16_FLOAT == 115u, "RGBA16Float ABI");
_Static_assert(NVMTL_NATIVE_FORMAT_DEPTH32_FLOAT == 252u, "Depth32Float ABI");

#define MAX_BO 64
typedef struct {
  int live;
  uint32_t handle;
  uint32_t refs;
  uint64_t size;
  uint64_t va;
  uint32_t flags;
  uint32_t surface_id;
  void *cpu;
} mock_bo;
struct nvmtl_native_device {
  mock_bo bos[MAX_BO];
  uint32_t next_handle;
  uint32_t active_bos;
};
struct nvmtl_strict_device_ctx {
  struct nvmtl_native_device *device;
};

static mock_bo *mock_find_bo(nvmtl_native_device *device, uint64_t handle) {
  for (size_t i = 0; i < MAX_BO; i++) {
    if (device->bos[i].live && device->bos[i].handle == (uint32_t)handle) {
      return &device->bos[i];
    }
  }
  return NULL;
}

const nvmtl_native_device *nvmtl_strict_device_ctx_native_device(
    const nvmtl_strict_device_ctx_t *context) {
  return context ? context->device : NULL;
}

static int mock_allocate(nvmtl_native_device *device, uint64_t size,
                         uint32_t flags, uint32_t surface_id,
                         uint64_t *handle, nvmtl_native_bo_info *info) {
  if (!device || !size || !handle || !info) {
    return NVMTL_NATIVE_ERR_INVALID;
  }
  for (size_t i = 0; i < MAX_BO; i++) {
    mock_bo *bo = &device->bos[i];
    if (bo->live) {
      continue;
    }
    bo->cpu = calloc(1, (size_t)size);
    if (!bo->cpu) {
      return NVMTL_NATIVE_ERR_NOMEM;
    }
    bo->live = 1;
    bo->handle = ++device->next_handle;
    bo->refs = 1;
    bo->size = size;
    bo->va = 0x10000000ull + (uint64_t)bo->handle * 0x10000ull;
    bo->flags = flags;
    bo->surface_id = surface_id;
    device->active_bos++;
    *handle = bo->handle;
    memset(info, 0, sizeof(*info));
    info->handle = bo->handle;
    info->gpu_va = bo->va;
    info->size = size;
    info->flags = flags;
    info->cpu_ptr = bo->cpu;
    info->refcount = 1;
    info->surface_id = surface_id;
    return 0;
  }
  return NVMTL_NATIVE_ERR_NOMEM;
}

nvmtl_native_status nvmtl_native_device_bo_alloc(
    nvmtl_native_device *device, uint64_t size, uint64_t alignment,
    uint32_t flags, uint64_t *handle, nvmtl_native_bo_info *info) {
  (void)alignment;
  return mock_allocate(device, size, flags, 0, handle, info);
}

nvmtl_native_status nvmtl_native_device_bo_import_iosurface(
    nvmtl_native_device *device, uint32_t surface_id, uint64_t size,
    uint64_t alignment, uint32_t flags, uint64_t *handle,
    nvmtl_native_bo_info *info) {
  (void)alignment;
  if (!surface_id) {
    return NVMTL_NATIVE_ERR_INVALID;
  }
  return mock_allocate(device, size, flags | NVMTL_NATIVE_BO_IOSURFACE,
                       surface_id, handle, info);
}

nvmtl_native_status nvmtl_native_device_bo_ref(nvmtl_native_device *device,
                                                uint64_t handle) {
  mock_bo *bo = device ? mock_find_bo(device, handle) : NULL;
  if (!bo || bo->refs == UINT32_MAX) {
    return NVMTL_NATIVE_ERR_INVALID;
  }
  bo->refs++;
  return 0;
}

nvmtl_native_status nvmtl_native_device_bo_unref(nvmtl_native_device *device,
                                                  uint64_t handle) {
  mock_bo *bo = device ? mock_find_bo(device, handle) : NULL;
  if (!bo || !bo->refs) {
    return NVMTL_NATIVE_ERR_INVALID;
  }
  bo->refs--;
  if (bo->refs == 0) {
    free(bo->cpu);
    memset(bo, 0, sizeof(*bo));
    device->active_bos--;
  }
  return 0;
}

#include "../src/nmplugin/nvmtl_native_resource_bridge.c"

static const uint32_t compositor_formats[] = {
    NVMTL_NATIVE_FORMAT_BGRA8_UNORM,
    NVMTL_NATIVE_FORMAT_BGRA8_SRGB,
    NVMTL_NATIVE_FORMAT_RGBA8_UNORM,
    NVMTL_NATIVE_FORMAT_RGBA8_SRGB,
    NVMTL_NATIVE_FORMAT_RGBA16_FLOAT,
    NVMTL_NATIVE_FORMAT_RGB10A2_UNORM,
    NVMTL_NATIVE_FORMAT_R8_UNORM,
    NVMTL_NATIVE_FORMAT_RG8_UNORM,
    NVMTL_NATIVE_FORMAT_DEPTH32_FLOAT,
};

static nvmtl_native_compositor_texture_desc texture_desc(uint32_t format,
                                                          uint32_t storage) {
  nvmtl_native_compositor_texture_desc desc = {0};
  desc.width = 64;
  desc.height = 32;
  desc.pixel_format = format;
  desc.usage = NVMTL_NATIVE_USAGE_SHADER_READ |
               NVMTL_NATIVE_USAGE_SHADER_WRITE |
               NVMTL_NATIVE_USAGE_RENDER_TARGET;
  desc.storage_mode = storage;
  return desc;
}

static void test_compositor_textures(nvmtl_strict_device_ctx_t *context,
                                     nvmtl_native_device *device) {
  int status = 0;
  for (size_t i = 0; i < sizeof(compositor_formats) / sizeof(compositor_formats[0]); i++) {
    for (uint32_t storage = NVMTL_NATIVE_STORAGE_SHARED;
         storage <= NVMTL_NATIVE_STORAGE_PRIVATE; storage += 2) {
      nvmtl_native_compositor_texture_desc desc =
          texture_desc(compositor_formats[i], storage);
      assert(nvmtl_native_compositor_texture_validate(&desc) == 0);
      nvmtl_native_resource *resource =
          nvmtl_native_compositor_texture_create(context, &desc, &status);
      assert(resource && status == 0);
      nvmtl_native_resource_info info;
      assert(nvmtl_native_resource_get(resource, &info) == 0);
      if (storage == NVMTL_NATIVE_STORAGE_PRIVATE) {
        assert((info.flags & NVMTL_NATIVE_BO_VRAM) != 0);
        assert((info.flags & NVMTL_NATIVE_BO_CPU_MAPPED) == 0);
      } else {
        assert((info.flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0);
      }
      nvmtl_native_texture_meta meta;
      assert(nvmtl_native_resource_get_texture_meta(resource, &meta) == 0);
      assert(meta.storage_mode == storage);
      assert(meta.usage == desc.usage);
      assert(meta.pixel_format == desc.pixel_format);
      assert(meta.width == desc.width && meta.height == desc.height);
      nvmtl_native_resource_release(resource);
      assert(device->active_bos == 0);
    }
  }

  nvmtl_native_compositor_texture_desc iosurface =
      texture_desc(NVMTL_NATIVE_FORMAT_BGRA8_UNORM,
                   NVMTL_NATIVE_STORAGE_SHARED);
  iosurface.iosurface_id = 41;
  iosurface.plane = 2;
  iosurface.bytes_per_row = 256;
  iosurface.bytes_per_pixel = 4;
  iosurface.offset = 64;
  iosurface.bo_size = 16384;
  nvmtl_native_resource *resource =
      nvmtl_native_compositor_texture_create(context, &iosurface, &status);
  assert(resource && status == 0);
  nvmtl_native_resource_info info;
  assert(nvmtl_native_resource_get(resource, &info) == 0);
  mock_bo *bo = mock_find_bo(device, info.handle);
  assert(bo && bo->surface_id == iosurface.iosurface_id);
  nvmtl_native_texture_meta meta;
  assert(nvmtl_native_resource_get_texture_meta(resource, &meta) == 0);
  assert(meta.iosurface_id == iosurface.iosurface_id && meta.plane == iosurface.plane);
  assert(meta.bytes_per_row == iosurface.bytes_per_row);
  assert(meta.bytes_per_pixel == iosurface.bytes_per_pixel);
  assert(meta.offset == iosurface.offset);
  nvmtl_native_resource_release(resource);
  assert(device->active_bos == 0);

  iosurface.bytes_per_row = 0;
  assert(!nvmtl_native_compositor_texture_create(context, &iosurface, &status));
  iosurface.bytes_per_row = 256;
  iosurface.bo_size = 16;
  assert(!nvmtl_native_compositor_texture_create(context, &iosurface, &status));
  assert(device->active_bos == 0);
}

static nvmtl_native_resource *make_view_parent(nvmtl_strict_device_ctx_t *context,
                                                uint32_t format) {
  int status = 0;
  nvmtl_native_compositor_texture_desc desc =
      texture_desc(format, NVMTL_NATIVE_STORAGE_SHARED);
  nvmtl_native_resource *resource =
      nvmtl_native_compositor_texture_create(context, &desc, &status);
  assert(resource && status == 0);
  return resource;
}

static void test_texture_views(nvmtl_strict_device_ctx_t *context,
                               nvmtl_native_device *device) {
  nvmtl_native_resource *parent =
      make_view_parent(context, NVMTL_NATIVE_FORMAT_RGBA8_UNORM);
  nvmtl_native_resource_info parent_info;
  assert(nvmtl_native_resource_get(parent, &parent_info) == 0);
  mock_bo *bo = mock_find_bo(device, parent_info.handle);
  assert(bo && bo->refs == 1);

  nvmtl_native_texture_view_desc desc = {
      NVMTL_NATIVE_FORMAT_RGBA8_SRGB, 0, 1, 0, 1};
  nvmtl_native_texture_view *view =
      nvmtl_native_texture_view_create(parent, &desc);
  assert(view && bo->refs == 2);
  nvmtl_native_resource_info view_info;
  assert(nvmtl_native_texture_view_get(view, &view_info) == 0);
  assert(view_info.handle == parent_info.handle);
  nvmtl_native_texture_view_destroy(view);
  assert(bo->live && bo->refs == 1);

  desc.pixel_format = NVMTL_NATIVE_FORMAT_RGBA8_UNORM;
  view = nvmtl_native_texture_view_create(parent, &desc);
  assert(view && bo->refs == 2);
  nvmtl_native_texture_view_destroy(view);
  assert(bo->refs == 1);

  desc.pixel_format = NVMTL_NATIVE_FORMAT_R8_UNORM;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  desc.pixel_format = NVMTL_NATIVE_FORMAT_BGRA8_UNORM;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  desc.pixel_format = NVMTL_NATIVE_FORMAT_RGBA8_UNORM;
  desc.base_mip = 1;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  desc.base_mip = 0;
  desc.mip_count = 2;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  desc.mip_count = 1;
  desc.base_slice = 1;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  desc.base_slice = 0;
  desc.slice_count = 2;
  assert(!nvmtl_native_texture_view_create(parent, &desc));
  assert(!nvmtl_native_texture_view_create(NULL, &desc));
  assert(bo->refs == 1);

  nvmtl_native_resource_release(parent);
  assert(device->active_bos == 0);
}

static unsigned deallocator_calls;
static void count_deallocator(void *host_ptr, void *context) {
  assert(host_ptr == context);
  deallocator_calls++;
}

static void test_nocopy_buffers(void) {
  void *memory = NULL;
  assert(posix_memalign(&memory, NVMTL_NATIVE_PAGE_SIZE, 8192) == 0);
  memset(memory, 0x5a, 8192);
  unsigned char *unaligned = (unsigned char *)memory + 16;
  nvmtl_native_buffer *buffer = nvmtl_native_buffer_create_nocopy(
      memory, 4096, count_deallocator, memory);
  assert(buffer);
  assert(nvmtl_native_buffer_contents(buffer) == memory);
  assert(((unsigned char *)nvmtl_native_buffer_contents(buffer))[0] == 0x5a);
  nvmtl_native_buffer_destroy(buffer);
  assert(deallocator_calls == 1);
  assert(((unsigned char *)memory)[0] == 0x5a);
  free(memory);

  assert(!nvmtl_native_buffer_create_nocopy(NULL, 4096, NULL, NULL));
  assert(!nvmtl_native_buffer_create_nocopy(memory, 0, NULL, NULL));
  assert(!nvmtl_native_buffer_create_nocopy(unaligned, 4096, NULL, NULL));
  assert(!nvmtl_native_buffer_create_nocopy((void *)(UINTPTR_MAX - 7u),
                                            16, NULL, NULL));
}

static nvmtl_native_sampler_desc base_sampler_desc(void) {
  nvmtl_native_sampler_desc desc = {0};
  desc.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
  desc.address_v = NVMTL_GFX11_WRAP_REPEAT;
  desc.address_w = NVMTL_GFX11_WRAP_MIRRORED_REPEAT;
  desc.min_filter = NVMTL_GFX11_FILTER_LINEAR;
  desc.mag_filter = NVMTL_GFX11_FILTER_NEAREST;
  desc.mip_filter = NVMTL_GFX11_MIP_LINEAR;
  desc.max_anisotropy = 8;
  desc.normalized_coords = 1;
  desc.min_lod = 1.25f;
  desc.max_lod = 8.0f;
  return desc;
}

static void test_samplers(void) {
  nvmtl_native_sampler_desc desc = base_sampler_desc();
  desc.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_BORDER;
  desc.compare_enable = 1;
  desc.compare_function = 3;
  nvmtl_native_sampler *sampler = nvmtl_native_sampler_create(&desc);
  assert(sampler);
  uint32_t words[4] = {0};
  assert(nvmtl_native_sampler_encode_gfx11_words(sampler, words) == 0);
  assert(words[0] != 0 && words[1] != 0 && words[2] != 0);
  assert(((words[0] >> 9) & 7u) == 3u);
  nvmtl_native_sampler_destroy(sampler);

  desc.max_anisotropy = 0;
  assert(!nvmtl_native_sampler_create(&desc));
  desc.max_anisotropy = 17;
  assert(!nvmtl_native_sampler_create(&desc));
  desc = base_sampler_desc();
  desc.address_u = 4;
  assert(!nvmtl_native_sampler_create(&desc));
  desc = base_sampler_desc();
  desc.min_lod = NAN;
  assert(!nvmtl_native_sampler_create(&desc));
  desc = base_sampler_desc();
  desc.min_lod = 4;
  desc.max_lod = 3;
  assert(!nvmtl_native_sampler_create(&desc));
  desc = base_sampler_desc();
  desc.compare_function = 2;
  assert(!nvmtl_native_sampler_create(&desc));
}

static void test_capabilities(void) {
  const uint32_t versions[][3] = {{11, 0, 1}, {11, 0, 3}};
  for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
    nvmtl_native_device_caps caps = {0};
    caps.gfx_ip_major = versions[i][0];
    caps.gfx_ip_minor = versions[i][1];
    caps.gfx_ip_rev = versions[i][2];
    assert(nvmtl_native_caps_supports_32bit_float_filtering(&caps));
    assert(nvmtl_native_caps_supports_32bit_msaa(&caps));
    assert(nvmtl_native_caps_supports_texture_sample_count(&caps, 1));
    assert(nvmtl_native_caps_supports_texture_sample_count(&caps, 2));
    assert(nvmtl_native_caps_supports_texture_sample_count(&caps, 4));
    assert(nvmtl_native_caps_supports_texture_sample_count(&caps, 8));
    assert(nvmtl_native_caps_supports_vertex_amplification_count(&caps, 1));
    assert(nvmtl_native_caps_supports_pixel_format(
        &caps, NVMTL_NATIVE_FORMAT_RGBA16_FLOAT,
        NVMTL_NATIVE_USAGE_SHADER_READ));
  }
  nvmtl_native_device_caps unsupported = {0};
  assert(!nvmtl_native_caps_supports_texture_sample_count(NULL, 1));
  assert(!nvmtl_native_caps_supports_32bit_float_filtering(NULL));
  assert(!nvmtl_native_caps_supports_texture_sample_count(&unsupported, 1));
  unsupported.gfx_ip_major = 10;
  unsupported.gfx_ip_minor = 3;
  assert(!nvmtl_native_caps_supports_32bit_msaa(&unsupported));
  unsupported.gfx_ip_major = 0;
  unsupported.gfx_ip_minor = 0;
  assert(!nvmtl_native_caps_supports_vertex_amplification_count(&unsupported, 1));

  nvmtl_native_device_caps gfx11 = {0};
  gfx11.gfx_ip_major = 11;
  const uint32_t bad_counts[] = {0, 3, 5, 16};
  for (size_t i = 0; i < sizeof(bad_counts) / sizeof(bad_counts[0]); i++) {
    assert(!nvmtl_native_caps_supports_texture_sample_count(&gfx11,
                                                            bad_counts[i]));
  }
  assert(!nvmtl_native_caps_supports_vertex_amplification_count(&gfx11, 0));
  assert(!nvmtl_native_caps_supports_vertex_amplification_count(&gfx11, 2));
  assert(!nvmtl_native_caps_supports_bc_texture_compression(&gfx11));
}

int main(void) {
  nvmtl_native_device device = {0};
  struct nvmtl_strict_device_ctx context = {&device};
  test_compositor_textures(&context, &device);
  test_texture_views(&context, &device);
  test_nocopy_buffers();
  test_samplers();
  test_capabilities();
  assert(device.active_bos == 0);
  puts("test_p4_ws_resource_bridge: PASS textures views nocopy samplers caps leaks=0");
  return 0;
}
