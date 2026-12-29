#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/nmplugin/nvmtl_native_resource_bridge.h"
struct nvmtl_native_device { int live; };
struct nvmtl_strict_device_ctx { struct nvmtl_native_device *dev; };
const nvmtl_native_device *nvmtl_strict_device_ctx_native_device(const nvmtl_strict_device_ctx_t *c) { return c ? c->dev : NULL; }
nvmtl_native_status nvmtl_native_device_bo_alloc(nvmtl_native_device *d,uint64_t z,uint64_t a,uint32_t f,uint64_t *h,nvmtl_native_bo_info *i) { (void)d;(void)z;(void)a;(void)f;(void)h;(void)i; return NVMTL_NATIVE_ERR_TRANSPORT; }
nvmtl_native_status nvmtl_native_device_bo_import_iosurface(nvmtl_native_device *d,uint32_t s,uint64_t z,uint64_t a,uint32_t f,uint64_t *h,nvmtl_native_bo_info *i) { (void)d;(void)s;(void)z;(void)a;(void)f;(void)h;(void)i; return NVMTL_NATIVE_ERR_TRANSPORT; }
nvmtl_native_status nvmtl_native_device_bo_ref(nvmtl_native_device *d,uint64_t h) {(void)d;(void)h;return NVMTL_NATIVE_ERR_INVALID;}
nvmtl_native_status nvmtl_native_device_bo_unref(nvmtl_native_device *d,uint64_t h) {(void)d;(void)h;return NVMTL_NATIVE_ERR_INVALID;}
#include "../src/nmplugin/nvmtl_native_resource_bridge.c"
int main(void) { int st=0; assert(nvmtl_native_resource_buffer_create(NULL,64,0,&st)==NULL); assert(nvmtl_native_resource_iosurface_create(NULL,1,4096,4096,0,&st)==NULL); nvmtl_native_texture_desc bad={0,1,4,0,0,0}; assert(nvmtl_native_resource_texture_create(NULL,&bad,&st)==NULL); assert(nvmtl_native_heap_create(NULL,NULL,&st)==NULL); assert(nvmtl_native_event_create(NULL,0,&st)==NULL); puts("test_wp_b_strict_resource_bridge: PASS (offline null/failure paths)"); return 0; }
