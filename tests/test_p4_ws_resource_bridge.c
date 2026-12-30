#define _DARWIN_C_SOURCE 1
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_native_resource_bridge.h"

static unsigned deallocations;
static void release_host(void *p, void *ctx) { assert(p == ctx); deallocations++; }
int main(void) {
  const uint32_t formats[] = { NVMTL_NATIVE_FORMAT_BGRA8_UNORM, NVMTL_NATIVE_FORMAT_BGRA8_SRGB, NVMTL_NATIVE_FORMAT_RGBA8_UNORM, NVMTL_NATIVE_FORMAT_RGBA8_SRGB, NVMTL_NATIVE_FORMAT_RGBA16_FLOAT, NVMTL_NATIVE_FORMAT_RGB10A2_UNORM, NVMTL_NATIVE_FORMAT_R8_UNORM, NVMTL_NATIVE_FORMAT_RG8_UNORM, NVMTL_NATIVE_FORMAT_DEPTH32_FLOAT };
  for (size_t i=0;i<sizeof formats/sizeof formats[0];i++) for (uint32_t storage=0;storage<=2;storage+=2) {
    nvmtl_native_compositor_texture_desc d={64,32,formats[i],NVMTL_NATIVE_USAGE_SHADER_READ|NVMTL_NATIVE_USAGE_SHADER_WRITE|NVMTL_NATIVE_USAGE_RENDER_TARGET,storage,0,0,0,0,0,0};
    assert(nvmtl_native_compositor_texture_validate(&d)==0);
  }
  nvmtl_native_compositor_texture_desc ios={16,8,NVMTL_NATIVE_FORMAT_BGRA8_UNORM,NVMTL_NATIVE_USAGE_RENDER_TARGET,NVMTL_NATIVE_STORAGE_SHARED,5,1,256,4,64,8192};
  assert(nvmtl_native_compositor_texture_validate(&ios)==0); ios.bytes_per_row=0; assert(nvmtl_native_compositor_texture_validate(&ios)<0); ios.bytes_per_row=256; ios.bo_size=100; assert(nvmtl_native_compositor_texture_validate(&ios)<0);
  nvmtl_native_sampler_desc sd={0}; sd.address_u=2;sd.address_v=0;sd.address_w=1;sd.min_filter=1;sd.mag_filter=1;sd.mip_filter=2;sd.max_anisotropy=8;sd.compare_enable=1;sd.compare_function=3;sd.normalized_coords=1;sd.min_lod=1;sd.max_lod=8;
  nvmtl_native_sampler *s=nvmtl_native_sampler_create(&sd); assert(s); uint32_t words[4]; assert(nvmtl_native_sampler_encode_gfx11_words(s,words)==0); assert(words[0]!=0 && words[1]!=0 && words[2]!=0); nvmtl_native_sampler_destroy(s);
  sd.max_anisotropy=17; assert(!nvmtl_native_sampler_create(&sd)); sd.max_anisotropy=1;sd.min_lod=NAN;assert(!nvmtl_native_sampler_create(&sd));
  void *mem=NULL; assert(posix_memalign(&mem,4096,4096)==0); memset(mem,0x5a,4096); nvmtl_native_buffer *b=nvmtl_native_buffer_create_nocopy(mem,4096,release_host,mem); assert(b && nvmtl_native_buffer_contents(b)==mem && ((unsigned char*)mem)[0]==0x5a); nvmtl_native_buffer_destroy(b); assert(deallocations==1); free(mem);
  nvmtl_native_device_caps caps={0}; assert(!nvmtl_native_caps_supports_texture_sample_count(NULL,1)); caps.gfx_ip_major=11;caps.gfx_ip_rev=3; assert(nvmtl_native_caps_supports_texture_sample_count(&caps,4)); assert(!nvmtl_native_caps_supports_texture_sample_count(&caps,3)); assert(nvmtl_native_caps_supports_vertex_amplification_count(&caps,1)); assert(!nvmtl_native_caps_supports_bc_texture_compression(&caps));
  puts("p4-ws resource bridge checks passed"); return 0;
}
