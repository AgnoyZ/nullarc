#include "nvmtl_native_resource_bridge.h"
#define NVMTL_NATIVE_OK NVMTL_DEVICE_STATUS_OK
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include "nvmtl_pm4_gfx11_tex.h"
struct nvmtl_native_resource {
  nvmtl_native_device *dev;
  uint64_t handle, size, gpu_va;
  uint32_t refs, flags;
  void *cpu;
  uint32_t width, height, pixel_format, mip_levels, array_length;
  nvmtl_native_texture_meta texture_meta;
};
struct nvmtl_native_sampler { nvmtl_native_sampler_desc desc; };
struct nvmtl_native_texture_view { nvmtl_native_resource *parent; nvmtl_native_texture_view_desc desc; };
struct nvmtl_native_buffer { void *host_ptr; uint64_t length; nvmtl_native_buffer_deallocator deallocator; void *context; };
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
static nvmtl_native_resource *
resource_iosurface_create(nvmtl_strict_device_ctx_t *c,
                                       uint32_t id, uint64_t z, uint64_t a,
                                       uint32_t f, const nvmtl_native_iosurface_layout *layout, int *s) {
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
  nvmtl_native_status x = layout ? nvmtl_native_device_bo_export_iosurface(d, id, z, layout, &h, &i)
                                 : nvmtl_native_device_bo_import_iosurface(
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
nvmtl_native_resource *nvmtl_native_resource_iosurface_create(nvmtl_strict_device_ctx_t *c,
    uint32_t id, uint64_t size, uint64_t align, uint32_t flags, int *status) {
  return resource_iosurface_create(c, id, size, align, flags, NULL, status);
}

nvmtl_native_resource *nvmtl_native_resource_iosurface_share(nvmtl_strict_device_ctx_t *c,
    uint32_t id, uint64_t size, const nvmtl_native_iosurface_layout *layout, int *status) {
  return resource_iosurface_create(c, id, size, NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_BO_IOSURFACE, layout, status);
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
  if (d->size && d->size < z) { st(s, NVMTL_NATIVE_ERR_INVALID); return NULL; }
  nvmtl_native_resource *r = nvmtl_native_resource_buffer_create(
      c, d->size ? d->size : z, d->flags, s);
  if (r) { r->width=d->width; r->height=d->height; r->mip_levels=1u; r->array_length=1u; }
  return r;
}

static uint32_t format_bpp(uint32_t f) {
  switch (f) {
  case NVMTL_NATIVE_FORMAT_R8_UNORM: return 1u;
  case NVMTL_NATIVE_FORMAT_RG8_UNORM: return 2u;
  case NVMTL_NATIVE_FORMAT_RGBA8_UNORM: case NVMTL_NATIVE_FORMAT_RGBA8_SRGB:
  case NVMTL_NATIVE_FORMAT_BGRA8_UNORM: case NVMTL_NATIVE_FORMAT_BGRA8_SRGB:
  case NVMTL_NATIVE_FORMAT_RGB10A2_UNORM: case NVMTL_NATIVE_FORMAT_DEPTH32_FLOAT: return 4u;
  case NVMTL_NATIVE_FORMAT_RGBA16_FLOAT: return 8u;
  default: return 0u;
  }
}
int nvmtl_native_compositor_texture_validate(const nvmtl_native_compositor_texture_desc *d) {
  if (!d || !d->width || !d->height || d->width>16384u || d->height>16384u || !format_bpp(d->pixel_format) ||
      (d->storage_mode!=NVMTL_NATIVE_STORAGE_SHARED && d->storage_mode!=NVMTL_NATIVE_STORAGE_PRIVATE) ||
      !d->usage || (d->usage & ~(NVMTL_NATIVE_USAGE_SHADER_READ|NVMTL_NATIVE_USAGE_SHADER_WRITE|NVMTL_NATIVE_USAGE_RENDER_TARGET))) return NVMTL_NATIVE_ERR_INVALID;
  uint32_t bpp=format_bpp(d->pixel_format);
  if (d->iosurface_id) {
    if (!d->bytes_per_row || d->bytes_per_pixel!=bpp || d->bytes_per_row < (uint64_t)d->width*bpp || d->bytes_per_row % bpp || d->offset % bpp || !d->bo_size) return NVMTL_NATIVE_ERR_INVALID;
    uint64_t rows=d->height, span;
    if (rows && d->bytes_per_row > (UINT64_MAX-d->offset)/rows) return NVMTL_NATIVE_ERR_OVERFLOW;
    span=(uint64_t)d->bytes_per_row*rows;
    if (d->offset > d->bo_size || span > d->bo_size-d->offset) return NVMTL_NATIVE_ERR_INVALID;
  } else if (d->plane || d->bytes_per_row || d->bytes_per_pixel || d->offset) return NVMTL_NATIVE_ERR_INVALID;
  return 0;
}
nvmtl_native_resource *nvmtl_native_compositor_texture_create(nvmtl_strict_device_ctx_t *c,const nvmtl_native_compositor_texture_desc *d,int *status) {
  int rc=nvmtl_native_compositor_texture_validate(d); if (rc) { st(status,rc); return NULL; }
  uint64_t pitch=d->bytes_per_row ? d->bytes_per_row : (((uint64_t)d->width*format_bpp(d->pixel_format)+255u)&~255ull);
  uint64_t size=d->bo_size ? d->bo_size : pitch*d->height;
  uint32_t bo_flags=d->storage_mode==NVMTL_NATIVE_STORAGE_PRIVATE ? NVMTL_NATIVE_BO_VRAM : NVMTL_NATIVE_BO_CPU_MAPPED;
  nvmtl_native_resource *r=d->iosurface_id ? nvmtl_native_resource_iosurface_create(c,d->iosurface_id,size,NVMTL_NATIVE_PAGE_SIZE,bo_flags,status) : nvmtl_native_resource_buffer_create(c,size,bo_flags,status);
  if (r) {
    r->width=d->width;r->height=d->height;r->pixel_format=d->pixel_format;
    r->mip_levels=1u;r->array_length=1u;
    r->texture_meta.storage_mode=d->storage_mode;
    r->texture_meta.usage=d->usage;
    r->texture_meta.iosurface_id=d->iosurface_id;
    r->texture_meta.plane=d->plane;
    r->texture_meta.bytes_per_row=d->bytes_per_row ? d->bytes_per_row : (uint32_t)pitch;
    r->texture_meta.bytes_per_pixel=format_bpp(d->pixel_format);
    r->texture_meta.offset=d->offset;
    r->texture_meta.pixel_format=d->pixel_format;
    r->texture_meta.width=d->width;
    r->texture_meta.height=d->height;
  }
  return r;
}
int nvmtl_native_resource_get_texture_meta(const nvmtl_native_resource *r,nvmtl_native_texture_meta *out) {
  if (!r || !r->refs || !r->pixel_format || !out) return NVMTL_NATIVE_ERR_INVALID;
  *out=r->texture_meta;
  return 0;
}
static int sampler_address_valid(uint32_t mode) { return mode==0u || mode==1u || mode==2u || mode==3u || mode==6u; }
nvmtl_native_sampler *nvmtl_native_sampler_create(const nvmtl_native_sampler_desc *d) {
  if (!d || !sampler_address_valid(d->address_u) || !sampler_address_valid(d->address_v) || !sampler_address_valid(d->address_w) || d->min_filter>1u || d->mag_filter>1u || d->mip_filter>2u ||
      d->max_anisotropy<1u || d->max_anisotropy>16u || d->compare_enable>1u || (d->compare_enable ? (d->compare_function<1u||d->compare_function>7u) : d->compare_function!=0u) ||
      d->normalized_coords>1u || !isfinite(d->min_lod) || !isfinite(d->max_lod) || d->min_lod<0.0f || d->max_lod<d->min_lod || d->max_lod>15.0f) return NULL;
  nvmtl_native_sampler *s=malloc(sizeof *s); if (s) s->desc=*d; return s;
}
void nvmtl_native_sampler_destroy(nvmtl_native_sampler *s) { free(s); }
int nvmtl_native_sampler_encode_gfx11_words(const nvmtl_native_sampler *s, uint32_t words[4]) {
  if (!s || !words) return NVMTL_NATIVE_ERR_INVALID;
  const nvmtl_native_sampler_desc *d=&s->desc; nvmtl_gfx11_sampler_desc g; memset(&g,0,sizeof g);
  g.address_u=d->address_u; g.address_v=d->address_v; g.address_w=d->address_w; g.min_filter=d->min_filter; g.mag_filter=d->mag_filter; g.mip_filter=d->mip_filter;
  g.max_anisotropy=d->max_anisotropy>1u; g.compare_enable=(int)d->compare_enable; g.depth_compare_func=d->compare_function; g.unnormalized_coords=!d->normalized_coords; g.min_lod=d->min_lod; g.max_lod=d->max_lod;
  if (nvmtl_pm4_write_gfx11_sampler(&g,words)!=NVMTL_PM4_OK) return NVMTL_NATIVE_ERR_INVALID;
  uint32_t ratio=0u; for (uint32_t n=d->max_anisotropy; n>1u; n>>=1u) ratio++;
  words[0]=(words[0]&~(7u<<9))|((ratio&7u)<<9);
  return 0;
}
nvmtl_native_texture_view *nvmtl_native_texture_view_create(nvmtl_native_resource *p,const nvmtl_native_texture_view_desc *d) {
  if (!p || !p->refs || !d || !p->width || !p->height || !p->pixel_format || !d->mip_count || !d->slice_count ||
      d->base_mip>p->mip_levels || d->mip_count>p->mip_levels-d->base_mip || d->base_slice>p->array_length || d->slice_count>p->array_length-d->base_slice) return NULL;
  uint32_t a=format_bpp(p->pixel_format), b=format_bpp(d->pixel_format); if (!a || a!=b) return NULL;
  int srgb=(p->pixel_format==NVMTL_NATIVE_FORMAT_RGBA8_SRGB && d->pixel_format==NVMTL_NATIVE_FORMAT_RGBA8_UNORM) || (p->pixel_format==NVMTL_NATIVE_FORMAT_RGBA8_UNORM && d->pixel_format==NVMTL_NATIVE_FORMAT_RGBA8_SRGB) || (p->pixel_format==NVMTL_NATIVE_FORMAT_BGRA8_SRGB && d->pixel_format==NVMTL_NATIVE_FORMAT_BGRA8_UNORM) || (p->pixel_format==NVMTL_NATIVE_FORMAT_BGRA8_UNORM && d->pixel_format==NVMTL_NATIVE_FORMAT_BGRA8_SRGB);
  if (!srgb && p->pixel_format!=d->pixel_format) return NULL;
  nvmtl_native_resource_retain(p);
  nvmtl_native_texture_view *v=malloc(sizeof *v); if (!v) { nvmtl_native_resource_release(p); return NULL; } v->parent=p; v->desc=*d; return v;
}
void nvmtl_native_texture_view_destroy(nvmtl_native_texture_view *v) { if (v) { nvmtl_native_resource_release(v->parent); free(v); } }
int nvmtl_native_texture_view_get(const nvmtl_native_texture_view *v,nvmtl_native_resource_info *o) { return v ? nvmtl_native_resource_get(v->parent,o) : NVMTL_NATIVE_ERR_INVALID; }
nvmtl_native_buffer *nvmtl_native_buffer_create_nocopy(void *p,uint64_t n,nvmtl_native_buffer_deallocator f,void *c) { if (!p || !n || ((uintptr_t)p%NVMTL_NATIVE_PAGE_SIZE) || n>SIZE_MAX || (uintptr_t)p>UINTPTR_MAX-(uintptr_t)n) return NULL; nvmtl_native_buffer *b=malloc(sizeof *b); if (b) { b->host_ptr=p;b->length=n;b->deallocator=f;b->context=c; } return b; }
void nvmtl_native_buffer_destroy(nvmtl_native_buffer *b) { if (b) { if (b->deallocator) b->deallocator(b->host_ptr,b->context); free(b); } }
void *nvmtl_native_buffer_contents(const nvmtl_native_buffer *b) { return b ? b->host_ptr : NULL; }
static int caps_gfx11(const nvmtl_native_device_caps *c) { return c && c->gfx_ip_major==11u; }
/* Strict compositor formats currently exclude BC containers pending audited upload and view semantics. */
int nvmtl_native_caps_supports_bc_texture_compression(const nvmtl_native_device_caps *c) { (void)c; return 0; }
int nvmtl_native_caps_supports_32bit_float_filtering(const nvmtl_native_device_caps *c) { return caps_gfx11(c); }
int nvmtl_native_caps_supports_32bit_msaa(const nvmtl_native_device_caps *c) { return caps_gfx11(c); }
int nvmtl_native_caps_supports_texture_sample_count(const nvmtl_native_device_caps *c,uint32_t n) { return caps_gfx11(c) && (n==1u||n==2u||n==4u||n==8u); }
int nvmtl_native_caps_supports_vertex_amplification_count(const nvmtl_native_device_caps *c,uint32_t n) { return caps_gfx11(c) && n==1u; }
int nvmtl_native_caps_supports_pixel_format(const nvmtl_native_device_caps *c,uint32_t f,uint32_t u) { return caps_gfx11(c) && format_bpp(f) && u && !(u & ~(NVMTL_NATIVE_USAGE_SHADER_READ|NVMTL_NATIVE_USAGE_SHADER_WRITE|NVMTL_NATIVE_USAGE_RENDER_TARGET)); }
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
static nvmtl_native_resource *resource_alias(nvmtl_native_device *dev,
    const nvmtl_native_resource_info *parent, uint64_t offset, uint64_t size) {
  if (!size || offset > parent->size || size > parent->size - offset) return NULL;
  nvmtl_native_resource *r = calloc(1, sizeof *r);
  if (!r) return NULL;
  if (nvmtl_native_device_bo_ref(dev, parent->handle) != NVMTL_NATIVE_OK) {
    free(r);
    return NULL;
  }
  r->dev = dev;
  r->handle = parent->handle;
  r->gpu_va = parent->gpu_va + offset;
  r->size = size;
  r->cpu = parent->cpu_ptr ? (unsigned char *)parent->cpu_ptr + offset : NULL;
  r->flags = parent->flags;
  r->refs = 1;
  return r;
}
nvmtl_native_resource *nvmtl_native_resource_alias(const nvmtl_native_resource *parent,
    uint64_t offset, uint64_t size) {
  nvmtl_native_resource_info info;
  if (nvmtl_native_resource_get(parent, &info)) return NULL;
  return resource_alias(parent->dev, &info, offset, size);
}
nvmtl_native_resource *nvmtl_native_heap_resource_alias(const nvmtl_native_heap_resource *heap,
    const nvmtl_native_heap_alloc_info *allocation) {
  nvmtl_native_bo_info info;
  if (!heap || !allocation || nvmtl_native_device_bo_get(heap->dev, heap->bo, &info)) return NULL;
  const nvmtl_native_resource_info parent = {heap->bo, info.gpu_va, info.size, info.cpu_ptr, info.flags};
  return resource_alias(heap->dev, &parent, allocation->offset, allocation->size);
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

/* All ranges share one BO. Retire deferred ranges only after all queues
 * have dropped their pins on it. Device quarantine prevents reuse even if
 * scheduler teardown later unpins an unconfirmed submission. */
static int heap_prepare(nvmtl_native_heap_resource *h) {
  nvmtl_native_bo_info info;
  if (!h || nvmtl_native_device_bo_get(h->dev, h->bo, &info))
    return NVMTL_NATIVE_ERR_INVALID;
  if (nvmtl_native_device_is_quarantined(h->dev)) return NVMTL_NATIVE_ERR_DEVICE_LOST;
  if (!info.pin_count && h->heap.deferred_count &&
      nvmtl_heap_complete_fence(&h->heap, h->heap.completed_fence + 1u) != NVMTL_HEAP_OK)
    return NVMTL_NATIVE_ERR_INVALID;
  return 0;
}
nvmtl_native_heap_resource *
nvmtl_native_heap_create(nvmtl_strict_device_ctx_t *c,
                         const nvmtl_native_heap_desc *x, int *s) {
  st(s, NVMTL_NATIVE_ERR_INVALID);
  nvmtl_native_device *d = dev_of(c);
  if (!d || !x || x->size < NVMTL_HEAP_GRANULE_BYTES || x->type > 1u || x->storage_mode > 2u)
    return NULL;
  const uint64_t capacity = x->size - x->size % NVMTL_HEAP_GRANULE_BYTES;
  nvmtl_native_heap_resource *h = calloc(1, sizeof *h);
  if (!h) {
    st(s, NVMTL_NATIVE_ERR_NOMEM);
    return NULL;
  }
  nvmtl_native_bo_info i;
  uint64_t bo = 0;
  nvmtl_native_status q = nvmtl_native_device_bo_alloc(
      d, capacity, NVMTL_NATIVE_PAGE_SIZE,
      x->storage_mode == 2 ? NVMTL_NATIVE_BO_VRAM : NVMTL_NATIVE_BO_CPU_MAPPED,
      &bo, &i);
  if (q ||
      nvmtl_heap_init(&h->heap, i.gpu_va, capacity,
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
  if (!o)
    return NVMTL_NATIVE_ERR_INVALID;
  int status = heap_prepare(h);
  if (status) return status;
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
  if (!o)
    return NVMTL_NATIVE_ERR_INVALID;
  int status = heap_prepare(h);
  if (status) return status;
  nvmtl_heap_alloc_info x;
  return nvmtl_heap_alloc_placement(&h->heap, off, z, a,
                                    (nvmtl_heap_hazard_mode)hz, 0,
                                    &x) == NVMTL_HEAP_OK
             ? hout(&x, o)
             : NVMTL_NATIVE_ERR_INVALID;
}
int nvmtl_native_heap_free(nvmtl_native_heap_resource *h, uint32_t id,
                           uint64_t f) {
  nvmtl_native_bo_info info;
  if (!h || !id || nvmtl_native_device_bo_get(h->dev, h->bo, &info))
    return NVMTL_NATIVE_ERR_INVALID;
  if (info.pin_count && f <= h->heap.completed_fence)
    f = h->heap.completed_fence + 1u;
  if (f && nvmtl_heap_use(&h->heap, id, f) != NVMTL_HEAP_OK)
    return NVMTL_NATIVE_ERR_INVALID;
  return nvmtl_heap_free(&h->heap, id) == NVMTL_HEAP_OK
             ? 0
             : NVMTL_NATIVE_ERR_INVALID;
}
uint64_t nvmtl_native_heap_max_available(nvmtl_native_heap_resource *h, uint32_t alignment) {
  uint64_t available = 0;
  if (!heap_prepare(h))
    (void)nvmtl_heap_max_available(&h->heap, alignment, &available);
  return available;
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
