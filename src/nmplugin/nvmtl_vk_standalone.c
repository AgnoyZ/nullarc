/* Fail-closed Vulkan bridge for the standalone Native Metal umbrella. */
#include <stdlib.h>
#include <string.h>
#include "nvmtl_vk.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_surf_share.h"

void nvmtl_pipeline_native_free(nvk_pipeline *p);
static void nvmtl_native_get_compute_limits(uint32_t max_count[3], uint32_t max_size[3], uint32_t *max_inv)
{
    if (max_count) { max_count[0] = max_count[1] = max_count[2] = 65535u; }
    if (max_size) { max_size[0] = max_size[1] = max_size[2] = NVMTL_GFX11_MAX_TG_DIM; }
    if (max_inv) *max_inv = NVMTL_GFX11_MAX_TG_INVOCATIONS;
}
static int nvmtl_vk_native_compile_var(nvk_pipeline *p, const uint32_t tg[3])
{ (void)p; (void)tg; return -1; }
static nvmtl_native_var *nvmtl_vk_native_find_var(nvk_pipeline *p, const uint32_t tg[3])
{
    (void)p; (void)tg;
    return NULL;
}
int nvmtl_vk_init(void) { return -1; }
const char *nvmtl_vk_device_name(void) { return "(standalone)"; }
int nvmtl_vk_capability_snapshot(nvmtl_capability_snapshot *out) { if (out) memset(out, 0, sizeof *out); return -1; }
void nvmtl_vk_limits(uint32_t *layers, uint32_t *shared, uint32_t wg[3], uint32_t *inv, uint32_t *sm) { if (layers) *layers=0; if(shared)*shared=0; if(wg)memset(wg,0,3*sizeof *wg); if(inv)*inv=0; if(sm)*sm=0; }
void nvmtl_vk_pubcaps(uint32_t *color, uint32_t *depth, uint64_t *range, uint64_t *align) { if(color)*color=0; if(depth)*depth=0; if(range)*range=0; if(align)*align=0; }
void nvmtl_vk_counts(uint64_t *bm,uint64_t *bg,uint64_t *im,uint64_t *ig,size_t *bytes) { if(bm)*bm=0;if(bg)*bg=0;if(im)*im=0;if(ig)*ig=0;if(bytes)*bytes=0; }
void nvmtl_vk_cmd_counts(uint64_t *begun,uint64_t *submitted,uint64_t *abandoned) { if(begun)*begun=0;if(submitted)*submitted=0;if(abandoned)*abandoned=0; }
int nvmtl_vk_pipeline_stats(void *pipe,char *out,size_t n) { (void)pipe;if(out&&n)out[0]=0;return -1; }
void nvmtl_vk_submit_wait_stats(uint64_t *ns,uint64_t *waits) { if(ns)*ns=0;if(waits)*waits=0; }
void nvmtl_vk_buffer_retire(nvk_buffer *b) { if(!b)return; nvmtl_ss_grant grant=b->sharedGrant; if(grant.bo)(void)nvmtl_surf_share_retire_grant(&grant); memset(b,0,sizeof *b); }
void nvmtl_vk_pipeline_destroy(nvk_pipeline *p) { if(!p)return; nvmtl_pipeline_native_free(p); free(p->ag_src); memset(p,0,sizeof *p); }
int nvmtl_vk_image_read(nvk_queue *q,nvk_image *i,void *d,size_t r){(void)q;(void)i;(void)d;(void)r;return -1;}
int nvmtl_vk_image_write(nvk_queue *q,nvk_image *i,const void *s,size_t r){(void)q;(void)i;(void)s;(void)r;return -1;}
int nvmtl_vk_image_read_region_level_layer(nvk_queue *q,nvk_image *i,void *d,size_t r,uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t l,uint32_t a){(void)q;(void)i;(void)d;(void)r;(void)x;(void)y;(void)w;(void)h;(void)l;(void)a;return -1;}
int nvmtl_vk_image_write_region_level_layer(nvk_queue *q,nvk_image *i,const void *s,size_t r,uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t l,uint32_t a){(void)q;(void)i;(void)s;(void)r;(void)x;(void)y;(void)w;(void)h;(void)l;(void)a;return -1;}

/* Shared helper and telemetry surface used by the Objective-C umbrella. */
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <stdio.h>
#include <time.h>
#include "nvmtl_surf_share.h"
void (*nvmtl_pre_release_hook)(void *);
void (*nvmtl_pre_submit_hook)(void);
void (*nvmtl_purge_report_hook)(const char *);
void (*nvmtl_mem_idle_arm_hook)(void);
int nvmtl_vk_is_integrated_gpu(void) { return 0; }
uint64_t nvmtl_vk_bpark_trim(uint64_t max_keep_bytes, int host_only, uint32_t *out_count) { (void)max_keep_bytes; (void)host_only; if (out_count) *out_count = 0; return 0; }
uint64_t nvmtl_vk_pool_trim_empty(uint32_t keep_empty, size_t max_keep_block_size, uint32_t *out_count) { (void)keep_empty; (void)max_keep_block_size; if (out_count) *out_count = 0; return 0; }
int nvmtl_vk_has_trimmable_sysmem(uint64_t max_bpark_host_bytes, uint32_t keep_empty_blocks, size_t max_keep_block_size) { (void)max_bpark_host_bytes; (void)keep_empty_blocks; (void)max_keep_block_size; return 0; }
uint64_t (*nvmtl_reclaim_hook)(uint64_t);
uint64_t (*nvmtl_res2_evict_hook)(uint64_t);
void (*nvmtl_res2_pressure_hook)(uint64_t);
const char *nvmtl_image_ident(const void *addr,char *out,size_t n) { if(!out||!n)return ""; (void)addr; snprintf(out,n,"standalone"); return out; }
uint64_t nvmtl_perf_now(void) { return 0; }
void nvmtl_perf_note(int what,uint64_t t0,uint64_t bytes) { (void)what;(void)t0;(void)bytes; }
int nvmtl_phoenix_color_gtt(uint32_t format,uint32_t type) { (void)format;(void)type;return 0; }
int nvmtl_spirv_tess_info(const void *spv,size_t bytes,uint32_t *patch,uint32_t *cps) { (void)spv;(void)bytes;if(patch)*patch=0;if(cps)*cps=0;return -1; }
void nvmtl_ss_inflight_receipt(const nvmtl_inflight *f,nvmtl_ss_receipt *out) { (void)f;if(out)memset(out,0,sizeof *out); }

void nvmtl_vk_clock_refresh(void) {  }

int nvmtl_vk_interval_seconds(const nvmtl_gpu_interval *t, double *start, double *end) { (void)t; (void)start; (void)end; return -1; }

int nvmtl_vk_sample_positions_backend(void) {  return -1; }

int nvmtl_vk_sample_positions_default(uint32_t count, nvmtl_sample_pattern *out) { (void)count; (void)out; return -1; }

int nvmtl_vk_cmd_abandon(nvk_cmdbuf *c) { (void)c; return -1; }



int nvmtl_vk_tg_reject(const uint32_t l[3], const uint32_t *t, const char *kernel, uint32_t lin) { (void)l; (void)t; (void)kernel; (void)lin; return 0; }

int nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out) { (void)size; (void)host_visible; (void)out; return -1; }

int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out) { (void)ptr; (void)size; (void)out; return -1; }

size_t nvmtl_vk_host_import_align(void) {  return 0; }

int nvmtl_vk_rt_available(void) {  return 0; }

static int nvmtl_vk_rt_descriptor_ready(void __attribute__((unused))) {  return -1; }

static int nvmtl_vk_supports_raytracing(void __attribute__((unused))) {  return 0; }

int nvmtl_vk_accel_sizes(const nvmtl_geom *g, uint32_t ngeom, int instance, uint32_t instance_count, size_t *as_size, size_t *scratch_size) { (void)g; (void)ngeom; (void)instance; (void)instance_count; (void)as_size; (void)scratch_size; return -1; }

int nvmtl_vk_accel_create(nvk_buffer *backing, size_t size, int instance, nvk_accel *out) { (void)backing; (void)size; (void)instance; (void)out; return -1; }

void nvmtl_vk_accel_destroy(nvk_accel *a) { (void)a; }

int nvmtl_vk_cmd_build_accel(nvk_cmdbuf *c, nvk_accel *dst, const nvmtl_geom *g, uint32_t ngeom, uint64_t instances_addr, uint32_t instance_count, uint64_t scratch_addr) { (void)c; (void)dst; (void)g; (void)ngeom; (void)instances_addr; (void)instance_count; (void)scratch_addr; return -1; }

int nvmtl_vk_cmd_copy_accel(nvk_cmdbuf *c, nvk_accel *src, nvk_accel *dst) { (void)c; (void)src; (void)dst; return -1; }

int nvmtl_vk_convert_instances(const void *mtl_instances, uint32_t stride, uint32_t count, const uint64_t *as_addrs, uint32_t n_as, void *vk_instances_out, uint32_t mtl_type, uint32_t *uid_out, const uint32_t *as_ift) { (void)mtl_instances; (void)stride; (void)count; (void)as_addrs; (void)n_as; (void)vk_instances_out; (void)mtl_type; (void)uid_out; (void)as_ift; return -1; }

int nvmtl_vk_image_create(uint32_t w, uint32_t h, nvk_image *out) { (void)w; (void)h; (void)out; return -1; }

int nvmtl_vk_image_create_fmt(uint32_t w, uint32_t h, int bgra, nvk_image *out) { (void)w; (void)h; (void)bgra; (void)out; return -1; }

int nvmtl_vk_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)out; return -1; }

int nvmtl_vk_pipeline_create_fmt(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)bgra; (void)out; return -1; }

int nvmtl_vk_pipeline_create_depth(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, int hasDepth, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)bgra; (void)hasDepth; (void)out; return -1; }

int nvmtl_vk_depth_create(uint32_t w, uint32_t h, nvk_image *out) { (void)w; (void)h; (void)out; return -1; }

void nvmtl_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare) { (void)c; (void)test; (void)write; (void)compare; }

int nvmtl_vk_queue_create(nvk_queue *out) { (void)out; return -1; }

int nvmtl_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out) { (void)q; (void)out; return -1; }

int nvmtl_vk_cmd_begin_render(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4]) { (void)c; (void)img; (void)p; (void)clear; return -1; }

int nvmtl_vk_cmd_begin_render_ex(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load) { (void)c; (void)img; (void)p; (void)clear; (void)load; return -1; }

int nvmtl_vk_cmd_begin_render_ms(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load, nvk_image *resolve) { (void)c; (void)img; (void)p; (void)clear; (void)load; (void)resolve; return -1; }

uint64_t nvmtl_vk_working_set(void) {  return 0; }

uint64_t nvmtl_vk_vram_bytes(void) {  return 0; }

void nvmtl_vk_mem_split(uint64_t *vram, uint64_t *sys) { (void)vram; (void)sys; }

int nvmtl_vk_image_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)samples; (void)out; return -1; }

int nvmtl_vk_image_create_ms_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)samples; (void)mtl_type; (void)layers; (void)out; return -1; }

int nvmtl_vk_depth_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)aspect; (void)samples; (void)out; return -1; }

int nvmtl_vk_pipeline_create_vin_ms(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend, const void *vin, uint32_t samples, void *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)vkfmt; (void)depthfmt; (void)blend; (void)vin; (void)samples; (void)out; return -1; }

void nvmtl_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf) { (void)c; (void)x; (void)y; (void)w; (void)h; (void)zn; (void)zf; }

void nvmtl_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance) { (void)c; (void)first; (void)count; (void)instances; (void)baseInstance; }

int nvmtl_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4]) { (void)c; (void)img; (void)clear; return -1; }

void nvmtl_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h) { (void)c; (void)x; (void)y; (void)w; (void)h; }

void nvmtl_vk_cmd_set_cull(nvk_cmdbuf *c, int mode) { (void)c; (void)mode; }

int nvmtl_vk_cmd_set_topology(nvk_cmdbuf *c, unsigned mtlType) { (void)c; (void)mtlType; return -1; }

void nvmtl_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32, uint32_t instances, int32_t baseVertex, uint32_t baseInstance) { (void)c; (void)idx; (void)offset; (void)count; (void)is32; (void)instances; (void)baseVertex; (void)baseInstance; }

int nvmtl_vk_cmd_sum_occlusion(nvk_cmdbuf *c, nvk_buffer *src, size_t first, uint32_t count, nvk_buffer *dst, size_t offset) { (void)c; (void)src; (void)first; (void)count; (void)dst; (void)offset; return -1; }

int nvmtl_vk_cmd_alloc_occlusion(nvk_cmdbuf *c, uint32_t *query) { (void)c; (void)query; return -1; }

void nvmtl_vk_cmd_retire_occlusion(nvk_cmdbuf *c) { (void)c; }

void nvmtl_vk_ts_pool_destroy(void *pool) { (void)pool; }

int nvmtl_vk_cmd_ts_write(nvk_cmdbuf *c, void *pool, uint32_t idx, int barrier) { (void)c; (void)pool; (void)idx; (void)barrier; return -1; }

int nvmtl_vk_cmd_ts_resolve(nvk_cmdbuf *c, void *pool, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off) { (void)c; (void)pool; (void)first; (void)count; (void)dst; (void)off; return -1; }

int nvmtl_vk_ts_read(void *pool, uint32_t first, uint32_t count, uint64_t *out) { (void)pool; (void)first; (void)count; (void)out; return -1; }

int nvmtl_vk_gpu_timestamp(uint64_t *cpu_ns, uint64_t *gpu) { (void)cpu_ns; (void)gpu; return -1; }

int nvmtl_vk_cmd_begin_occlusion(nvk_cmdbuf *c, uint32_t idx) { (void)c; (void)idx; return -1; }

void nvmtl_vk_cmd_end_occlusion(nvk_cmdbuf *c, uint32_t idx) { (void)c; (void)idx; }

int nvmtl_vk_cmd_copy_occlusion(nvk_cmdbuf *c, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off) { (void)c; (void)first; (void)count; (void)dst; (void)off; return -1; }

int nvmtl_vk_have_polygon_mode(void) {  return 0; }

int nvmtl_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip) { (void)c; (void)clip; return -1; }

int nvmtl_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line) { (void)c; (void)line; return -1; }

int nvmtl_vk_have_provoking_last(void) {  return 0; }

void nvmtl_vk_cmd_set_provoking_last(nvk_cmdbuf *c, int last) { (void)c; (void)last; }

void nvmtl_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4]) { (void)c; (void)rgba; }

void nvmtl_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back) { (void)c; (void)front; (void)back; }

void nvmtl_vk_cmd_set_depth_bias(nvk_cmdbuf *c, float constant, float slope, float clamp) { (void)c; (void)constant; (void)slope; (void)clamp; }

void nvmtl_vk_cmd_set_line_width(nvk_cmdbuf *c, float w) { (void)c; (void)w; }

int nvmtl_vk_fill_buffer(nvk_queue *q, nvk_buffer *b, size_t offset, size_t size, uint8_t value) { (void)q; (void)b; (void)offset; (void)size; (void)value; return -1; }

int nvmtl_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset) { (void)c; (void)set; (void)index; (void)b; (void)offset; return -1; }

static int nvmtl_vk_bind_as(nvk_cmdbuf *c, uint32_t set, uint32_t index, const nvk_accel *as __attribute__((unused))) { (void)c; (void)set; (void)index; return -1; }

int nvmtl_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap) { (void)c; (void)out; (void)cap; return -1; }

int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset) { (void)c; (void)set; (void)index; (void)offset; return -1; }

int nvmtl_vk_bind_texture(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_image *img) { (void)c; (void)set; (void)index; (void)img; return -1; }

int nvmtl_vk_sampler_create(int linear, int repeat, nvk_sampler *out) { (void)linear; (void)repeat; (void)out; return -1; }

int nvmtl_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out) { (void)desc; (void)out; return -1; }

void nvmtl_vk_sampler_destroy(nvk_sampler *s) { (void)s; }

int nvmtl_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s) { (void)c; (void)set; (void)index; (void)s; return -1; }

void nvmtl_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p) { (void)c; (void)p; }

int nvmtl_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out) { (void)cs; (void)n; (void)out; return -1; }



void nvmtl_vk_cmd_dispatch(nvk_cmdbuf *c, nvk_pipeline *p, uint32_t gx, uint32_t gy, uint32_t gz) { (void)c; (void)p; (void)gx; (void)gy; (void)gz; }

void nvmtl_vk_cmd_dispatch_threads(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t threads[3], const uint32_t tg[3]) { (void)c; (void)p; (void)threads; (void)tg; }

void nvmtl_vk_cmd_dispatch_indirect_tg(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off, const uint32_t tg[3]) { (void)c; (void)p; (void)b; (void)off; (void)tg; }

void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c) { (void)c; }

int nvmtl_vk_submit_wait_at(nvk_cmdbuf *c, const char *who) { (void)c; (void)who; return -1; }

void nvmtl_vk_inflight_free(nvmtl_inflight *f) { (void)f; }

int nvmtl_vk_image_reback(nvk_image *i, int to_sysmem, int a8) { (void)i; (void)to_sysmem; (void)a8; return -1; }

void nvmtl_vk_res1_stats(uint64_t out[6]) { (void)out; }

int nvmtl_vk_image_migrate(nvk_image *i, int to_sysmem, int a8, nvk_image *old_out) { (void)i; (void)to_sysmem; (void)a8; (void)old_out; return -1; }

void nvmtl_vk_image_free_backing(nvk_image *old) { (void)old; }

int nvmtl_vk_vram_room(uint64_t want) { (void)want; return -1; }

uint64_t nvmtl_vk_vram_free_now(void) {  return 0; }

uint64_t nvmtl_vk_vram_headroom(void) {  return 0; }

/* Item 210: eviction pressure target clamped to the card/budget ceiling. */ uint64_t nvmtl_vk_pressure_target(uint64_t want, uint64_t margin) { (void)want; (void)margin; return 0; }

void nvmtl_vk_bindless_rewrite(uint32_t slot, void *view) { (void)slot; (void)view; }

void nvmtl_vk_res2_stats(uint64_t out[5]) { (void)out; }

int nvmtl_vk_buffer_migrate(nvk_buffer *b, int to_sysmem) { (void)b; (void)to_sysmem; return -1; }

void nvmtl_vk_res3_stats(uint64_t out[6]) { (void)out; }

int nvmtl_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f, uint32_t targetSurfaceID, uint32_t targetPlane, uint32_t targetGeneration, const char *who) { (void)c; (void)f; (void)targetSurfaceID; (void)targetPlane; (void)targetGeneration; (void)who; return -1; }

/* The first backend failure this process saw: the VkResult and the stage that reported it. A command buffer that reaches the disabled backend asks for this cause instead of inventing a new error. Returns 0 when none is recorded yet. */ int nvmtl_vk_first_fault(int *vk_result, const char **stage) { (void)vk_result; (void)stage; return -1; }

int nvmtl_vk_use_synthetic_error_cb(void) {  return -1; }



void nvmtl_vk_gsub_nvk_stats(uint64_t *out, unsigned n) { (void)out; (void)n; }

int nvmtl_vk_pre_open(void) {  return -1; }

int nvmtl_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size) { (void)src; (void)srcOff; (void)dst; (void)dstOff; (void)size; return -1; }

int nvmtl_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word) { (void)b; (void)offset; (void)size; (void)word; return -1; }

void nvmtl_vk_pre_hold(void *retained) { (void)retained; }

int nvmtl_vk_image_host_xfer(nvk_queue *q, nvk_image *img, nvk_buffer *hb, size_t offset, size_t row_bytes, int to_image) { (void)q; (void)img; (void)hb; (void)offset; (void)row_bytes; (void)to_image; return -1; }

int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size) { (void)q; (void)src; (void)srcOff; (void)dst; (void)dstOff; (void)size; return -1; }

int nvmtl_vk_image_create_mips(uint32_t w, uint32_t h, int bgra, uint32_t mips, nvk_image *out) { (void)w; (void)h; (void)bgra; (void)mips; (void)out; return -1; }

int nvmtl_vk_image_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)a8; (void)mips; (void)out; return -1; }

int nvmtl_vk_image_create_ex2(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)a8; (void)mips; (void)storage; (void)out; return -1; }

int nvmtl_vk_format_is_storage(uint32_t vkfmt) { (void)vkfmt; return -1; }

int nvmtl_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view) { (void)c; (void)set; (void)index; (void)view; return -1; }

uint32_t nvmtl_vk_bindless_put(void *view) { (void)view; return 0; }

uint32_t nvmtl_vk_bindless_sampler_slot(void *vksampler) { (void)vksampler; return 0; }

void nvmtl_vk_bindless_drop(uint32_t slot) { (void)slot; }

int nvmtl_vk_pipeline_create_ex(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, int hasDepth, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)vkfmt; (void)hasDepth; (void)out; return -1; }

int nvmtl_vk_image_view_create_ex(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, void **out_view) { (void)img; (void)vkfmt; (void)a8; (void)baseLevel; (void)levelCount; (void)out_view; return -1; }

int nvmtl_vk_depth_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)aspect; (void)out; return -1; }

int nvmtl_vk_pipeline_create_blend(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)vkfmt; (void)depthfmt; (void)blend; (void)out; return -1; }

int nvmtl_vk_pipeline_create_tess(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend, const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)vkfmt; (void)depthfmt; (void)blend; (void)vin; (void)samples; (void)td; (void)out; return -1; }

int nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)rt; (void)vin; (void)samples; (void)td; (void)out; return -1; }

int nvmtl_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p) { (void)c; (void)ps; (void)p; return -1; }

int nvmtl_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps) { (void)c; (void)ps; return -1; }

int nvmtl_vk_pass_kind(const nvk_pass *ps) { (void)ps; return -1; }

int nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view) { (void)c; (void)view; return -1; }

int nvmtl_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out, uint32_t *w, uint32_t *h) { (void)c; (void)img; (void)depth; (void)level; (void)slice; (void)out; (void)w; (void)h; return -1; }

int nvmtl_vk_depth_create_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type, uint32_t layers, uint32_t mips, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)aspect; (void)samples; (void)mtl_type; (void)layers; (void)mips; (void)out; return -1; }

int nvmtl_vk_dual_src(void) {  return -1; }

int nvmtl_vk_texel_on(void) {  return -1; }

int nvmtl_vk_texel_view_create(nvk_buffer *b, size_t offset, size_t range, uint32_t vkfmt, int storage, void **alias, void **view, int *storage_ok) { (void)b; (void)offset; (void)range; (void)vkfmt; (void)storage; (void)alias; (void)view; (void)storage_ok; return -1; }

void nvmtl_vk_texel_view_destroy(void *alias, void *view) { (void)alias; (void)view; }

int nvmtl_vk_bind_texel_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int storage) { (void)c; (void)set; (void)index; (void)view; (void)storage; return -1; }

int nvmtl_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t nlayers, uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h) { (void)c; (void)img; (void)depth; (void)level; (void)slice; (void)nlayers; (void)vkfmt; (void)a8; (void)out; (void)w; (void)h; return -1; }

int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, const uint8_t mtl_swz[4], void **out_view) { (void)img; (void)vkfmt; (void)a8; (void)baseLevel; (void)levelCount; (void)baseLayer; (void)layerCount; (void)mtl_view_type; (void)mtl_swz; (void)out_view; return -1; }

void nvmtl_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out) { (void)p; (void)out; }

int nvmtl_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p) { (void)sig; (void)p; return -1; }

int nvmtl_vk_cmd_draw_patches(nvk_cmdbuf *c, const nvk_pipeline *p, uint64_t fac, uint32_t istride, float scale, uint64_t cpx, uint64_t pix, uint32_t start, uint32_t count, uint32_t instances, uint32_t baseInstance, nvk_buffer *ind, size_t indoff) { (void)c; (void)p; (void)fac; (void)istride; (void)scale; (void)cpx; (void)pix; (void)start; (void)count; (void)instances; (void)baseInstance; (void)ind; (void)indoff; return -1; }

int nvmtl_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset) { (void)c; (void)p; (void)vstride; (void)vset; return -1; }

int nvmtl_vk_pipeline_create_ex2(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, nvk_pipeline *out) { (void)vs; (void)vn; (void)fs; (void)fn; (void)vkfmt; (void)depthfmt; (void)out; return -1; }

void nvmtl_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p) { (void)c; (void)p; }

void nvmtl_vk_cmd_note_surface(nvk_cmdbuf *c, uint32_t surface_id) { (void)c; (void)surface_id; }

void nvmtl_vk_cmd_reapply_sample_locations(nvk_cmdbuf *c) { (void)c; }

int nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *img) { (void)q; (void)img; return -1; }

void nvmtl_vk_image_view_destroy(void *view) { (void)view; }

int nvmtl_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view) { (void)c; (void)set; (void)index; (void)view; return -1; }

int nvmtl_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy, nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) { (void)q; (void)src; (void)sx; (void)sy; (void)dst; (void)dx; (void)dy; (void)w; (void)h; return -1; }

int nvmtl_vk_copy_buffer_to_image(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)q; (void)b; (void)off; (void)row_bytes; (void)img; (void)x; (void)y; (void)w; (void)h; return -1; }

int nvmtl_vk_copy_image_to_buffer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes) { (void)q; (void)img; (void)x; (void)y; (void)w; (void)h; (void)b; (void)off; (void)row_bytes; return -1; }

void nvmtl_vk_cmd_draw_indirect(nvk_cmdbuf *c, nvk_buffer *b, size_t off) { (void)c; (void)b; (void)off; }

void nvmtl_vk_cmd_draw_indexed_indirect(nvk_cmdbuf *c, nvk_buffer *idx, size_t idxOff, int is32, nvk_buffer *b, size_t off) { (void)c; (void)idx; (void)idxOff; (void)is32; (void)b; (void)off; }

void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c) { (void)c; }

void nvmtl_vk_buffer_destroy(nvk_buffer *b) { (void)b; }

void nvmtl_vk_image_destroy(nvk_image *i) { (void)i; }

void nvmtl_vk_image_upload_barrier(nvk_image *img) { (void)img; }

void nvmtl_vk_queue_destroy(nvk_queue *q) { (void)q; }

size_t nvmtl_vk_allocated_bytes(void) {  return 0; }

uint64_t nvmtl_vk_buffer_address(nvk_buffer *b) { (void)b; return 0; }

int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)a8; (void)mips; (void)storage; (void)mtl_type; (void)layers; (void)out; return -1; }

int nvmtl_vk_heap_create(size_t size, int host_visible, nvk_heap *out) { (void)size; (void)host_visible; (void)out; return -1; }

int nvmtl_vk_format_block(uint32_t vkfmt, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes) { (void)vkfmt; (void)bw; (void)bh; (void)block_bytes; return -1; }

int nvmtl_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage) { (void)c; (void)img; (void)storage; return -1; }

int nvmtl_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view) { (void)img; (void)vkfmt; (void)a8; (void)aspect; (void)baseLevel; (void)levelCount; (void)baseLayer; (void)layerCount; (void)mtl_view_type; (void)out_view; return -1; }

int nvmtl_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) { (void)c; (void)src; (void)sl; (void)ss; (void)sx; (void)sy; (void)dst; (void)dl; (void)ds; (void)dx; (void)dy; (void)w; (void)h; return -1; }

int nvmtl_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz, nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t depth) { (void)c; (void)src; (void)sl; (void)ss; (void)sx; (void)sy; (void)sz; (void)dst; (void)dl; (void)ds; (void)dx; (void)dy; (void)dz; (void)w; (void)h; (void)depth; return -1; }

int nvmtl_vk_image_view_create_aspect(nvk_image *img, uint32_t vkfmt, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, void **out_view) { (void)img; (void)vkfmt; (void)aspect; (void)baseLevel; (void)levelCount; (void)out_view; return -1; }

void nvmtl_vk_heap_destroy(nvk_heap *h) { (void)h; }

int nvmtl_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out) { (void)size; (void)heap; (void)offset; (void)out; return -1; }

int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render, const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)a8; (void)storage; (void)render; (void)b; (void)offset; (void)row_pitch; (void)out; return -1; }

int nvmtl_vk_image_placed_fits(const nvk_image *img, size_t len) { (void)img; (void)len; return -1; }

int nvmtl_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)bpp; (void)a8; (void)mips; (void)storage; (void)mtl_type; (void)layers; (void)heap; (void)offset; (void)out; return -1; }

int nvmtl_vk_depth_create_ex_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out) { (void)w; (void)h; (void)vkfmt; (void)aspect; (void)heap; (void)offset; (void)out; return -1; }

int nvmtl_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align) { (void)size; (void)out_size; (void)out_align; return -1; }

int nvmtl_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align) { (void)w; (void)h; (void)vkfmt; (void)mips; (void)mtl_type; (void)layers; (void)depth_attachment; (void)storage; (void)out_size; (void)out_align; return -1; }

int nvmtl_vk_copy_buffer_to_image_layer(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer) { (void)q; (void)b; (void)off; (void)row_bytes; (void)img; (void)x; (void)y; (void)w; (void)h; (void)layer; return -1; }

int nvmtl_vk_copy_image_to_buffer_layer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer) { (void)q; (void)img; (void)x; (void)y; (void)w; (void)h; (void)b; (void)off; (void)row_bytes; (void)layer; return -1; }

int nvmtl_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value) { (void)c; (void)b; (void)offset; (void)size; (void)value; return -1; }

int nvmtl_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word) { (void)c; (void)b; (void)offset; (void)word; return -1; }

int nvmtl_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size) { (void)c; (void)src; (void)srcOff; (void)dst; (void)dstOff; (void)size; return -1; }

void nvmtl_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp) { (void)aspect; (void)bpp; }

int nvmtl_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer) { (void)c; (void)b; (void)off; (void)row_bytes; (void)img; (void)x; (void)y; (void)w; (void)h; (void)level; (void)layer; return -1; }

int nvmtl_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t level, uint32_t layer) { (void)c; (void)img; (void)x; (void)y; (void)w; (void)h; (void)b; (void)off; (void)row_bytes; (void)level; (void)layer; return -1; }

int nvmtl_vk_cmd_copy_buffer_to_image_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer) { (void)c; (void)b; (void)off; (void)row_bytes; (void)img; (void)x; (void)y; (void)w; (void)h; (void)layer; return -1; }

int nvmtl_vk_cmd_copy_image_to_buffer_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer) { (void)c; (void)img; (void)x; (void)y; (void)w; (void)h; (void)b; (void)off; (void)row_bytes; (void)layer; return -1; }

int nvmtl_vk_cmd_image_gen_mipmaps(nvk_cmdbuf *c, nvk_image *img) { (void)c; (void)img; return -1; }

int nvmtl_vk_surface_share_on(void) {  return -1; }

int nvmtl_vk_surface_vram(uint32_t surfaceID, uint32_t plane, size_t need, nvk_buffer *out) { (void)surfaceID; (void)plane; (void)need; (void)out; return -1; }

int nvmtl_vk_surface_dirty(uint32_t surfaceID, uint32_t plane) { (void)surfaceID; (void)plane; return -1; }

int nvmtl_vk_surface_dirty_try(uint32_t surfaceID, uint32_t plane) { (void)surfaceID; (void)plane; return 0; }

uint32_t nvmtl_vk_surface_gpu_mark(uint32_t surfaceID, int pending) { (void)surfaceID; (void)pending; return 0; }

int nvmtl_vk_accel_surface_wait(void) {  return -1; }
int nvmtl_vk_emb_same(nvk_cmdbuf *c,uint32_t set,const void *fn,const uint64_t *key,uint32_t n){(void)c;(void)set;(void)fn;(void)key;(void)n;return 0;}
void nvmtl_vk_emb_note(nvk_cmdbuf *c,uint32_t set,const void *fn,const uint64_t *key,uint32_t n){(void)c;(void)set;(void)fn;(void)key;(void)n;}
void nvmtl_vk_trace_samplers(nvk_cmdbuf *c,char *out,size_t cap){(void)c;if(out&&cap)out[0]=0;}
void nvmtl_vk_pt_note(nvk_cmdbuf *c,uint32_t fs){(void)c;(void)fs;}
int nvmtl_vk_mig_batch_begin(void){return -1;}
int nvmtl_vk_mig_batch_end(void){return -1;}
void nvmtl_vk_cmd_barrier_c2c(nvk_cmdbuf *c){(void)c;}
void *nvmtl_vk_ts_pool_create(uint32_t count){(void)count;return NULL;}
int nvmtl_vk_submit_finish(nvmtl_inflight *f){(void)f;return -1;}
void nvmtl_vk_cmd_set_stencil(nvk_cmdbuf *c,int enable,const uint32_t *front6,const uint32_t *back6){(void)c;(void)enable;(void)front6;(void)back6;}
int nvmtl_vk_image_view_create_range(nvk_image *img,uint32_t vkfmt,int a8,uint32_t bl,uint32_t lc,uint32_t ba,uint32_t lac,uint32_t mt,void **out){(void)img;(void)vkfmt;(void)a8;(void)bl;(void)lc;(void)ba;(void)lac;(void)mt;if(out)*out=NULL;return -1;}
nvmtl_inflight *nvmtl_vk_inflight_new(void){return NULL;}
