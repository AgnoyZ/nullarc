#include "nvmtl_native_resource_bridge.h"
#define NVMTL_NATIVE_OK NVMTL_DEVICE_STATUS_OK
#include <stdlib.h>
#include <string.h>
struct nvmtl_native_resource {
  nvmtl_native_device *dev;
  uint64_t handle, size, gpu_va;
  uint32_t refs, flags;
  void *cpu;
};
struct nvmtl_native_heap_resource {
  nvmtl_native_device *dev;
  uint64_t bo;
  nvmtl_heap heap;
};
struct nvmtl_native_sync_resource {
  nvmtl_native_device *dev;
  uint64_t bo, gpu_va, value;
  uint32_t event_id, queue_id;
  nvmtl_sync_engine engine;
};
static nvmtl_native_device *dev_of(nvmtl_strict_device_ctx_t *c) {
  return (
      nvmtl_native_device *)(uintptr_t)nvmtl_strict_device_ctx_native_device(c);
}
static void st(int *p, int v) {
  if (p)
    *p = v;
}
nvmtl_native_resource *
nvmtl_native_resource_buffer_create(nvmtl_strict_device_ctx_t *c, uint64_t z,
                                    uint32_t f, int *s) {
  st(s, NVMTL_NATIVE_ERR_INVALID);
  nvmtl_native_device *d = dev_of(c);
  if (!d || !z)
    return NULL;
  nvmtl_native_resource *r = calloc(1, sizeof *r);
  if (!r) {
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_native_bo_info i;
  uint64_t h = 0;
  nvmtl_native_status x =
      nvmtl_native_device_bo_alloc(d, z, NVMTL_NATIVE_PAGE_SIZE, f, &h, &i);
  if (x) {
    free(r);
    st(s, x);
    return NULL;
  }
  r->dev = d;
  r->handle = h;
  r->refs = 1;
  r->flags = f;
  r->size = i.size;
  r->gpu_va = i.gpu_va;
  r->cpu = i.cpu_ptr;
  st(s, 0);
  return r;
}
nvmtl_native_resource *
nvmtl_native_resource_iosurface_create(nvmtl_strict_device_ctx_t *c,
                                       uint32_t id, uint64_t z, uint64_t a,
                                       uint32_t f, int *s) {
  st(s, NVMTL_NATIVE_ERR_INVALID);
  nvmtl_native_device *d = dev_of(c);
  if (!d || !id || !z)
    return NULL;
  nvmtl_native_resource *r = calloc(1, sizeof *r);
  if (!r) {
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_native_bo_info i;
  uint64_t h = 0;
  nvmtl_native_status x = nvmtl_native_device_bo_import_iosurface(
      d, id, z, a ? a : NVMTL_NATIVE_PAGE_SIZE, f | NVMTL_NATIVE_BO_IOSURFACE,
      &h, &i);
  if (x) {
    free(r);
    st(s, x);
    return NULL;
  }
  r->dev = d;
  r->handle = h;
  r->refs = 1;
  r->flags = i.flags;
  r->size = i.size;
  r->gpu_va = i.gpu_va;
  r->cpu = i.cpu_ptr;
  st(s, 0);
  return r;
}
nvmtl_native_resource *nvmtl_native_resource_texture_create(
    nvmtl_strict_device_ctx_t *c, const nvmtl_native_texture_desc *d, int *s) {
  if (!d || !d->width || !d->height || !d->bytes_per_pixel ||
      d->width > 16384u || d->height > 16384u) {
    st(s, NVMTL_NATIVE_ERR_INVALID);
    return NULL;
  }
  uint64_t p =
      d->row_pitch
          ? d->row_pitch
          : (((uint64_t)d->width * d->bytes_per_pixel + 255u) & ~255ull);
  if (p < (uint64_t)d->width * d->bytes_per_pixel) {
    st(s, NVMTL_NATIVE_ERR_INVALID);
    return NULL;
  }
  uint64_t z = p * d->height;
  if (p && z / p != d->height) {
    st(s, NVMTL_NATIVE_ERR_OVERFLOW);
    return NULL;
  }
  return nvmtl_native_resource_buffer_create(
      c, d->size ? d->size : z, d->flags | NVMTL_NATIVE_BO_CPU_MAPPED, s);
}
void nvmtl_native_resource_retain(nvmtl_native_resource *r) {
  if (r && r->refs &&
      nvmtl_native_device_bo_ref(r->dev, r->handle) == NVMTL_NATIVE_OK)
    r->refs++;
}
void nvmtl_native_resource_release(nvmtl_native_resource *r) {
  if (!r)
    return;
  if (r->refs &&
      nvmtl_native_device_bo_unref(r->dev, r->handle) == NVMTL_NATIVE_OK)
    r->refs--;
  if (!r->refs)
    free(r);
}
int nvmtl_native_resource_get(const nvmtl_native_resource *r,
                              nvmtl_native_resource_info *o) {
  if (!r || !o || !r->refs)
    return NVMTL_NATIVE_ERR_INVALID;
  memset(o, 0, sizeof *o);
  o->handle = r->handle;
  o->gpu_va = r->gpu_va;
  o->size = r->size;
  o->cpu_ptr = r->cpu;
  o->flags = r->flags;
  return 0;
}
void *nvmtl_native_resource_contents(const nvmtl_native_resource *r) {
  return r && r->refs ? r->cpu : NULL;
}
int nvmtl_native_resource_did_modify(nvmtl_native_resource *r, uint64_t o,
                                     uint64_t z) {
  return (!r || !r->refs || o > r->size || z > r->size - o)
             ? NVMTL_NATIVE_ERR_INVALID
             : 0;
}
static int hout(const nvmtl_heap_alloc_info *a,
                nvmtl_native_heap_alloc_info *o) {
  if (!a || !o)
    return NVMTL_NATIVE_ERR_INVALID;
  o->offset = a->offset;
  o->gpu_va = a->va;
  o->size = a->size;
  o->allocation_id = a->id;
  return 0;
}
nvmtl_native_heap_resource *
nvmtl_native_heap_create(nvmtl_strict_device_ctx_t *c,
                         const nvmtl_native_heap_desc *x, int *s) {
  st(s, NVMTL_NATIVE_ERR_INVALID);
  nvmtl_native_device *d = dev_of(c);
  if (!d || !x || !x->size)
    return NULL;
  nvmtl_native_heap_resource *h = calloc(1, sizeof *h);
  if (!h) {
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_native_bo_info i;
  uint64_t bo = 0;
  nvmtl_native_status q = nvmtl_native_device_bo_alloc(
      d, x->size, NVMTL_NATIVE_PAGE_SIZE,
      x->storage_mode == 2 ? NVMTL_NATIVE_BO_VRAM : NVMTL_NATIVE_BO_CPU_MAPPED,
      &bo, &i);
  if (q ||
      nvmtl_heap_init(&h->heap, i.gpu_va, i.size,
                      x->type ? NVMTL_HEAP_TYPE_PLACEMENT
                              : NVMTL_HEAP_TYPE_AUTOMATIC) != NVMTL_HEAP_OK) {
    if (!q)
      nvmtl_native_device_bo_unref(d, bo);
    free(h);
    st(s, q ? q : NVMTL_NATIVE_ERR_INVALID);
    return NULL;
  }
  h->dev = d;
  h->bo = bo;
  st(s, 0);
  return h;
}
void nvmtl_native_heap_release(nvmtl_native_heap_resource *h) {
  if (h) {
    nvmtl_native_device_bo_unref(h->dev, h->bo);
    free(h);
  }
}
int nvmtl_native_heap_alloc(nvmtl_native_heap_resource *h, uint64_t z,
                            uint32_t a, uint32_t hz,
                            nvmtl_native_heap_alloc_info *o) {
  if (!h || !o)
    return NVMTL_NATIVE_ERR_INVALID;
  nvmtl_heap_alloc_info x;
  return nvmtl_heap_alloc(&h->heap, z, a, (nvmtl_heap_hazard_mode)hz, 0, &x) ==
                 NVMTL_HEAP_OK
             ? hout(&x, o)
             : NVMTL_NATIVE_ERR_NOMEM;
}
int nvmtl_native_heap_alloc_placement(nvmtl_native_heap_resource *h,
                                      uint64_t off, uint64_t z, uint32_t a,
                                      uint32_t hz,
                                      nvmtl_native_heap_alloc_info *o) {
  if (!h || !o)
    return NVMTL_NATIVE_ERR_INVALID;
  nvmtl_heap_alloc_info x;
  return nvmtl_heap_alloc_placement(&h->heap, off, z, a,
                                    (nvmtl_heap_hazard_mode)hz, 0,
                                    &x) == NVMTL_HEAP_OK
             ? hout(&x, o)
             : NVMTL_NATIVE_ERR_INVALID;
}
int nvmtl_native_heap_free(nvmtl_native_heap_resource *h, uint32_t id,
                           uint64_t f) {
  if (!h || !id)
    return NVMTL_NATIVE_ERR_INVALID;
  (void)nvmtl_heap_use(&h->heap, id, f);
  return nvmtl_heap_free(&h->heap, id) == NVMTL_HEAP_OK
             ? 0
             : NVMTL_NATIVE_ERR_INVALID;
}
nvmtl_native_sync_resource *
nvmtl_native_event_create(nvmtl_strict_device_ctx_t *c, int shared, int *s) {
  (void)shared;
  st(s, NVMTL_NATIVE_ERR_INVALID);
  nvmtl_native_device *d = dev_of(c);
  if (!d)
    return NULL;
  nvmtl_native_sync_resource *x = calloc(1, sizeof *x);
  if (!x) {
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_native_bo_info i;
  uint64_t bo = 0;
  if (nvmtl_native_device_bo_alloc(d, NVMTL_NATIVE_PAGE_SIZE,
                                   NVMTL_NATIVE_PAGE_SIZE,
                                   NVMTL_NATIVE_BO_CPU_MAPPED, &bo, &i)) {
    free(x);
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_sync_engine_init(&x->engine);
  if (nvmtl_sync_add_event(&x->engine, i.gpu_va, &x->event_id) !=
      NVMTL_SYNC_OK) {
    nvmtl_native_device_bo_unref(d, bo);
    free(x);
    return NULL;
  }
  x->dev = d;
  x->bo = bo;
  x->gpu_va = i.gpu_va;
  st(s, 0);
  return x;
}
void nvmtl_native_sync_release(nvmtl_native_sync_resource *x) {
  if (x) {
    nvmtl_native_device_bo_unref(x->dev, x->bo);
    free(x);
  }
}
int nvmtl_native_sync_get(const nvmtl_native_sync_resource *x,
                          nvmtl_native_sync_info *o) {
  if (!x || !o)
    return NVMTL_NATIVE_ERR_INVALID;
  o->gpu_va = x->gpu_va;
  o->value = x->value;
  return 0;
}
int nvmtl_native_sync_host_signal(nvmtl_native_sync_resource *x, uint64_t v) {
  if (!x || !v)
    return NVMTL_NATIVE_ERR_INVALID;
  nvmtl_sync_status q = nvmtl_sync_host_signal(&x->engine, x->event_id, v);
  if (q == NVMTL_SYNC_OK)
    x->value = v;
  return q == NVMTL_SYNC_OK ? 0 : NVMTL_NATIVE_ERR_INVALID;
}
static int aq(nvmtl_native_sync_resource *x) {
  if (x->queue_id < x->engine.queue_count)
    return 0;
  return nvmtl_sync_add_queue(&x->engine, NVMTL_SYNC_DOMAIN_GFX,
                              &x->queue_id) == NVMTL_SYNC_OK
             ? 0
             : NVMTL_NATIVE_ERR_INVALID;
}
int nvmtl_native_sync_signal(nvmtl_native_sync_resource *x, uint64_t v) {
  if (!x || !v || aq(x))
    return NVMTL_NATIVE_ERR_INVALID;
  nvmtl_sync_status q =
      nvmtl_sync_signal(&x->engine, x->queue_id, x->event_id, v);
  if (q == NVMTL_SYNC_OK)
    x->value = v;
  return q == NVMTL_SYNC_OK ? 0 : NVMTL_NATIVE_ERR_INVALID;
}
int nvmtl_native_sync_wait(nvmtl_native_sync_resource *x, uint64_t v,
                           uint64_t t) {
  (void)t;
  if (!x || !v)
    return NVMTL_NATIVE_ERR_INVALID;
  if (t != 0u && x->value < v)
    return NVMTL_NATIVE_ERR_TIMEOUT;
  if (aq(x))
    return NVMTL_NATIVE_ERR_INVALID;
  return nvmtl_sync_wait(&x->engine, x->queue_id, x->event_id, v) ==
                 NVMTL_SYNC_OK
             ? 0
             : NVMTL_NATIVE_ERR_TIMEOUT;
}
