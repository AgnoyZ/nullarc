#include "../src/nmplugin/nvmtl_native_resource_bridge.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAX_BO 64
struct mock_bo {
  int live;
  uint32_t h, refs;
  uint64_t size, va;
  void *cpu;
};
struct nvmtl_native_device {
  struct mock_bo b[MAX_BO];
  uint32_t next, active;
  int fail_alloc, fail_import;
};
struct nvmtl_strict_device_ctx {
  struct nvmtl_native_device *d;
};
const nvmtl_native_device *
nvmtl_strict_device_ctx_native_device(const nvmtl_strict_device_ctx_t *c) {
  return c ? c->d : NULL;
}
static struct mock_bo *fb(nvmtl_native_device *d, uint64_t h) {
  for (int i = 0; i < MAX_BO; i++)
    if (d->b[i].live && d->b[i].h == (uint32_t)h)
      return &d->b[i];
  return NULL;
}
static int mk(nvmtl_native_device *d, uint64_t z, uint32_t *h, uint64_t *va,
              void **cpu) {
  for (int i = 0; i < MAX_BO; i++)
    if (!d->b[i].live) {
      struct mock_bo *b = &d->b[i];
      b->cpu = calloc(1, z);
      if (!b->cpu)
        return -12;
      b->live = 1;
      b->refs = 1;
      b->h = ++d->next;
      b->size = z;
      b->va = 0x10000000ull + (uint64_t)b->h * 0x10000ull;
      *h = b->h;
      *va = b->va;
      if (cpu)
        *cpu = b->cpu;
      d->active++;
      return 0;
    }
  return -12;
}
nvmtl_native_status nvmtl_native_device_bo_alloc(nvmtl_native_device *d,
                                                 uint64_t z, uint64_t a,
                                                 uint32_t f, uint64_t *h,
                                                 nvmtl_native_bo_info *i) {
  (void)a;
  (void)f;
  if (!d || !z || d->fail_alloc)
    return -12;
  uint32_t th;
  uint64_t va;
  void *cpu;
  int r = mk(d, z, &th, &va, &cpu);
  if (r)
    return r;
  *h = th;
  memset(i, 0, sizeof *i);
  i->handle = th;
  i->gpu_va = va;
  i->size = z;
  i->cpu_ptr = cpu;
  i->refcount = 1;
  return 0;
}
nvmtl_native_status
nvmtl_native_device_bo_import_iosurface(nvmtl_native_device *d, uint32_t sid,
                                        uint64_t z, uint64_t a, uint32_t f,
                                        uint64_t *h, nvmtl_native_bo_info *i) {
  (void)a;
  if (!d || !sid || !z || d->fail_import)
    return -5;
  uint32_t th;
  uint64_t va;
  int r = mk(d, z, &th, &va, NULL);
  if (r)
    return r;
  *h = th;
  memset(i, 0, sizeof *i);
  i->handle = th;
  i->gpu_va = va;
  i->size = z;
  i->cpu_ptr = fb(d, th)->cpu;
  i->flags = f | NVMTL_NATIVE_BO_IOSURFACE;
  i->refcount = 1;
  return 0;
}
nvmtl_native_status nvmtl_native_device_bo_ref(nvmtl_native_device *d,
                                               uint64_t h) {
  struct mock_bo *b = fb(d, h);
  if (!b)
    return -22;
  b->refs++;
  return 0;
}
nvmtl_native_status nvmtl_native_device_bo_unref(nvmtl_native_device *d,
                                                 uint64_t h) {
  struct mock_bo *b = fb(d, h);
  if (!b || !b->refs)
    return -22;
  if (!--b->refs) {
    free(b->cpu);
    b->live = 0;
    d->active--;
  }
  return 0;
}
#include "../src/nmplugin/nvmtl_native_resource_bridge.c"
int main(void) {
  struct nvmtl_native_device md = {0};
  struct nvmtl_strict_device_ctx c = {&md};
  int st = 0;
  nvmtl_native_resource_info i;
  nvmtl_native_sync_info si;
  assert(!nvmtl_native_resource_buffer_create(NULL, 64, 0, &st));
  assert(!nvmtl_native_resource_buffer_create(&c, 0, 0, &st));
  nvmtl_native_resource *r =
      nvmtl_native_resource_buffer_create(&c, 1024, 1, &st);
  assert(r && nvmtl_native_resource_contents(r));
  assert(nvmtl_native_resource_get(r, &i) == 0 && i.gpu_va);
  assert(!nvmtl_native_resource_did_modify(r, 0, 1024));
  assert(nvmtl_native_resource_did_modify(r, 1020, 8));
  nvmtl_native_resource_retain(r);
  nvmtl_native_resource_release(r);
  nvmtl_native_resource_release(r);
  assert(md.active == 0);
  nvmtl_native_resource_release(NULL);
  nvmtl_native_texture_desc t = {16, 8, 4, 0, 0, 0};
  r = nvmtl_native_resource_texture_create(&c, &t, &st);
  assert(r);
  nvmtl_native_resource_release(r);
  assert(md.active == 0);
  t.row_pitch = 256;
  t.size = 2048;
  r = nvmtl_native_resource_texture_create(&c, &t, &st);
  assert(r);
  nvmtl_native_resource_release(r);
  assert(md.active == 0);
  t.width = 0;
  assert(!nvmtl_native_resource_texture_create(&c, &t, &st));
  assert(md.active == 0);
  r = nvmtl_native_resource_iosurface_create(&c, 7, 4096, 4096, 0, &st);
  assert(r && nvmtl_native_resource_get(r, &i) == 0 && i.cpu_ptr);
  assert(i.gpu_va && i.size == 4096 && (i.flags & NVMTL_NATIVE_BO_IOSURFACE));
  nvmtl_native_resource_release(r);
  assert(md.active == 0);
  md.fail_import = 1;
  assert(!nvmtl_native_resource_iosurface_create(&c, 8, 4096, 4096, 0, &st));
  md.fail_import = 0;
  assert(md.active == 0);
  nvmtl_native_heap_desc hd = {16384, 0, 1, 0};
  nvmtl_native_heap_resource *h = nvmtl_native_heap_create(&c, &hd, &st);
  assert(h);
  nvmtl_native_heap_alloc_info a;
  assert(!nvmtl_native_heap_alloc(h, 1024, 256, 0, &a));
  assert(!nvmtl_native_heap_free(h, a.allocation_id, 0));
  nvmtl_native_heap_release(h);
  assert(md.active == 0);
  hd.type = 1;
  h = nvmtl_native_heap_create(&c, &hd, &st);
  assert(h);
  assert(!nvmtl_native_heap_alloc_placement(h, 0, 1024, 256, 0, &a));
  assert(nvmtl_native_heap_alloc_placement(h, 0, 1024, 256, 0, &a) != 0);
  assert(!nvmtl_native_heap_free(h, a.allocation_id, 0));
  nvmtl_native_heap_release(h);
  assert(md.active == 0);
  nvmtl_native_sync_resource *s = nvmtl_native_event_create(&c, 0, &st);
  assert(s);
  assert(nvmtl_native_sync_wait(s, 1, 0) == 0);
  assert(!nvmtl_native_sync_host_signal(s, 1));
  nvmtl_native_sync_release(s);
  assert(md.active == 0);
  s = nvmtl_native_event_create(&c, 1, &st);
  assert(s);
  assert(!nvmtl_native_sync_signal(s, 2));
  assert(nvmtl_native_sync_get(s, &si) == 0 && si.gpu_va && si.value == 2);
  nvmtl_native_sync_release(s);
  nvmtl_native_sync_release(NULL);
  assert(md.active == 0);
  md.fail_alloc = 1;
  assert(!nvmtl_native_resource_buffer_create(&c, 64, 0, &st));
  md.fail_alloc = 0;
  assert(md.active == 0);
  puts("test_wp_b_strict_resource_bridge: PASS positive=buffer texture "
       "IOSurface heap event negative=OOM bounds timeout leaks=0");
  return 0;
}
