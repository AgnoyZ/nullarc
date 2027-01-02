/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <QuartzCore/QuartzCore.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

void nvlog(const char *fmt, ...);
static int nvmtl_phoenix_color_gtt(uint32_t format, uint32_t type);

#import "NVMTLObjects.h"
#include "nvmtl_res2_guard.h"   /* Item 210: pure budget/eviction/timeout guard policy */
#import "nvmtl_sampler_key.h"
#import "nvmtl_surface_key.h"
#include "nvmtl_native_render_g1_shadow.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_shadow_diff.h"
#include "nvmtl_tess_draw.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_multipass.h"
#include "nvmtl_native_present_iosurface.h"
#include "nvmtl_present_drawable_pool.h"
#include "nvmtl_native_telemetry.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_surf_share.h"
static BOOL nvmtl_native_bus_objc_reject_command(NVMTLCommandBuffer *cb,
                                                 nvmtl_native_bus_objc_entry entry,
                                                 const nvmtl_native_bus_objc_decision *dec);
static NSError *nvmtl_native_bus_objc_make_error(nvmtl_native_bus_objc_entry entry,
                                                 const nvmtl_native_bus_objc_decision *dec);

@interface NVMTLCommandBuffer () {
    @public nvmtl_mp_cb_capture *_nativeRenderMP;
    @public NVMTLTexture *_nativeRenderDiffColor0;
} @end
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#if defined(NVMTL_NATIVE_FRONTEND) && NVMTL_NATIVE_FRONTEND
extern int nvmtl_native_frontend_objc_handle_commit(void *cb);
#endif
static int nvmtl_trace_on(void);
static void nvtrace_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Guard the call site: converting NSString arguments on every draw is expensive
// even when the trace writer immediately returns without emitting anything.
#define nvtrace(...) do { if (nvmtl_trace_on()) nvtrace_emit(__VA_ARGS__); } while (0)
static unsigned long long nvmtl_global_trace_id(id o) {
    static char key; static unsigned long long next = 1;
    @synchronized (o) {
        NSNumber *n = objc_getAssociatedObject(o, &key);
        if (!n) { n = @(__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED)); objc_setAssociatedObject(o, &key, n, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        return n.unsignedLongLongValue;
    }
}
@protocol NVMTLFunctionConstantInit
- (instancetype)initWithName:(NSString *)name type:(NSUInteger)type index:(NSUInteger)index required:(BOOL)required;
@end
static MTLDataType nvmtl_air_fc_type(NSString *t) {
    static NSDictionary *base; static dispatch_once_t once;
    dispatch_once(&once, ^{ base = @{ @"float": @(MTLDataTypeFloat), @"half": @(MTLDataTypeHalf), @"bfloat": @(MTLDataTypeBFloat),
        @"int": @(MTLDataTypeInt), @"uint": @(MTLDataTypeUInt), @"short": @(MTLDataTypeShort), @"ushort": @(MTLDataTypeUShort),
        @"char": @(MTLDataTypeChar), @"uchar": @(MTLDataTypeUChar), @"bool": @(MTLDataTypeBool),
        @"long": @(MTLDataTypeLong), @"ulong": @(MTLDataTypeULong) }; });
    NSNumber *b = base[t];
    if (b) return (MTLDataType)b.unsignedIntegerValue;
    unichar last = t.length > 1 ? [t characterAtIndex:t.length - 1] : 0;
    if (last >= '2' && last <= '4' && (b = base[[t substringToIndex:t.length - 1]]))
        return (MTLDataType)(b.unsignedIntegerValue + (NSUInteger)(last - '1'));
    return MTLDataTypeNone;
}
#include <CommonCrypto/CommonDigest.h>

#define NVMTL_SET_VERTEX   0u
#define NVMTL_SET_FRAGMENT 1u

@class NVMTLBuffer;
static void nvmtl_buffer_sync_in(NVMTLBuffer *b);
@class NVMTLCommandBuffer;
static void nvmtl_buffer_sync_out(NVMTLBuffer *b);
static void nvbt(const char *tag, int *count, int max) {
    if (*count >= max) return; (*count)++;
    extern const char *nvmtl_log_path(void);
    FILE *f = fopen(nvmtl_log_path(), "a"); if (!f) return;
    NSArray *syms = [NSThread callStackSymbols];
    fprintf(f, "pid %d NVMTL: BT %s #%d (%lu frames)\n", getpid(), tag, *count, (unsigned long)syms.count);
    for (NSUInteger i = 1; i < syms.count && i < 14; i++) fprintf(f, "pid %d NVMTL:    %s\n", getpid(), [syms[i] UTF8String]);
    fclose(f);
}
static int g_bt_status, g_bt_enqueue, g_bt_handler, g_bt_release, g_bt_commit;

#pragma mark - buffer
static NSArray *nvmtl_vertex_attributes_for(NVMTLFunction *fn);
#include <os/lock.h>
static os_unfair_lock gManagedLock = OS_UNFAIR_LOCK_INIT;
static NSHashTable *gManagedDirty;
static _Atomic int gManagedAny;
static __thread int gManagedInFlush;
static os_unfair_lock gPurgeLock = OS_UNFAIR_LOCK_INIT;
static NSHashTable *gPurgeVol;
static _Atomic uint64_t gPurgeAsks;
extern void (*nvmtl_purge_report_hook)(const char *why);
static void nvmtl_purge_report(const char *why);

static _Atomic uint64_t gRes2Tick;
static void nvmtl_res2_note_use(NVMTLTexture *t);
static uint64_t nvmtl_res2_evict(uint64_t want);
extern uint64_t (*nvmtl_res2_evict_hook)(uint64_t want);

/* ---- Wave 14 W14-NM2 (Item 250): bounded multi-frame drawable present lifecycle + structured telemetry ---- */
static nvmtl_present_drawable_pool gPresentPool;
static pthread_once_t gPresentPoolOnce = PTHREAD_ONCE_INIT;
static void nvmtl_present_pool_init_once(void)
{
    nvmtl_present_pool_init(&gPresentPool, NVMTL_PRESENT_POOL_MAX_SLOTS);
}
static nvmtl_present_drawable_pool *nvmtl_present_pool_get(void)
{
    pthread_once(&gPresentPoolOnce, nvmtl_present_pool_init_once);
    return &gPresentPool;
}
void nvmtl_present_pool_device_teardown(void)
{
    (void)nvmtl_present_pool_retire_all(nvmtl_present_pool_get());
}

static void nvmtl_native_telemetry_collect(nvmtl_native_telemetry_counters *c)
{
    if (!c) return;
    memset(c, 0, sizeof *c);
    /* Wave 16 W16-NM3: sanitized exact executable basename only (no path, no PII). */
    nvmtl_native_telemetry_sanitize_app(getprogname(), c->app, sizeof c->app);
    nvmtl_g2_runtime_stats g2;
    memset(&g2, 0, sizeof g2);
    nvmtl_g2_runtime_stats_get(&g2);
    c->g2_native_draws = g2.g2_draws;
    c->g2_radv_fallbacks = g2.g2_fallbacks;
    /* Wave 16 W16-NM3: full G2 runtime telemetry + 13-bucket refusal histogram. */
    c->g2_attempts = g2.g2_attempts;
    c->g2_submits = g2.g2_submits;
    c->g2_compile_rejects = g2.g2_compile_rejects;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT && i < (uint32_t)NVMTL_G2_FB_REASON_COUNT; i++)
        c->g2_fallback_hist[i] = g2.fallback_reason_hist[i];
    nvmtl_native_telemetry_cb_stats cb;
    nvmtl_native_telemetry_cb_stats_get(&cb);
    c->g2_cb_total = cb.g2_cb_total;
    c->g2_cb_native = cb.g2_cb_native;
    c->g2_pass_attempts = cb.g2_pass_attempts;
    c->g2_passes_native = cb.g2_passes_native;
    c->g2_cb_mixed_encoder_fallbacks = cb.g2_cb_mixed_encoder_fallbacks;
    c->g2_cb_uncommitted_enqueue_fallbacks = cb.g2_cb_uncommitted_enqueue_fallbacks;
    c->g2_cb_event_overflow_fallbacks = cb.g2_cb_event_overflow_fallbacks;
    {
        uint64_t coh_b = 0ull, coh_r = 0ull;
        nvmtl_vk_native_coh_stats(&coh_b, &coh_r);
        c->g2_coh_radv_boundaries = coh_b;
        c->g2_coh_desync_rejects = coh_r;
        uint64_t tf = 0ull;
        int forced = 0;
        nvmtl_vk_native_resilience_stats(&tf, &forced);
        c->native_transport_failures = tf;
        c->native_fallback_forced = forced ? 1ull : 0ull;
    }
    nvmtl_mp_stats mp;
    memset(&mp, 0, sizeof mp);
    nvmtl_mp_stats_get(&mp);
    c->multipass_attempts = mp.multipass_attempts;
    c->multipass_submits = mp.multipass_submits;
    c->multipass_fallbacks = mp.multipass_fallbacks;
    c->multipass_passes_emitted = mp.multipass_passes_emitted;
    c->multipass_transitions_emitted = mp.multipass_transitions_emitted;
    c->multipass_rt_to_tex_edges = mp.multipass_rt_to_tex_edges;
    NVMTLNativeBlitStats blit;
    memset(&blit, 0, sizeof blit);
    nvmtl_vk_native_blit_stats(&blit);
    c->blit_native_ok = blit.blits_native_ok;
    c->blit_native_fallbacks = blit.blits_native_fallback;
    c->blit_native_cb_submitted = blit.blits_native_cb_submitted;
    c->blit_native_bytes = blit.blits_native_bytes;
    c->blit_copy_buf = blit.blits_native_copy_buf;
    c->blit_fill_buf = blit.blits_native_fill_buf;
    c->blit_buf_to_tex = blit.blits_native_buf_to_tex;
    c->blit_tex_to_buf = blit.blits_native_tex_to_buf;
    c->blit_tex_to_tex = blit.blits_native_tex_to_tex;
    nvmtl_air_nir_telemetry an;
    memset(&an, 0, sizeof an);
    nvmtl_air_nir_telemetry_get(&an);
    c->air_nir_compute_hits = an.hits;
    c->air_nir_graphics_hits = an.graphics_hits;
    c->air_nir_graphics_unsupported_fallbacks = an.graphics_unsupported_fallbacks;
    c->air_nir_graphics_compile_failures = an.graphics_compile_failures;
    nvmtl_native_bus_objc_telemetry bt;
    memset(&bt, 0, sizeof bt);
    nvmtl_native_bus_objc_get_telemetry(&bt);
    c->bus_takeover_commits = bt.bus_takeover_commits;
    c->bus_takeover_fallbacks = bt.bus_takeover_fallbacks;
    nvmtl_present_native_stats ps;
    memset(&ps, 0, sizeof ps);
    nvmtl_present_native_stats_get(&ps);
    c->present_native_attempts = ps.attempts;
    c->present_native_ok = ps.native_presents;
    c->present_headless_rejects = ps.headless_rejects;
    c->present_radv_fallbacks = ps.radv_fallbacks;
    nvmtl_surf_share_stats ss;
    memset(&ss, 0, sizeof ss);
    nvmtl_surf_share_stats_get(&ss);
    c->surfshare_exports = ss.exports;
    c->surfshare_releases = ss.releases;
    c->surfshare_live_end = ss.live;
    c->surfshare_peak_live = ss.peak_live;
}

static void nvmtl_surface_keep_reclaim_dead_shared(id dev);

void nvmtl_native_telemetry_emit_now(const char *tag)
{
    const nvmtl_native_telemetry_mode mode =
        nvmtl_native_telemetry_mode_parse(getenv(NVMTL_TELEMETRY_ENV_SUMMARY));
    if (mode == NVMTL_TELEMETRY_MODE_OFF) return;
    /* Wave 14 W14-NM2: if the process is exiting with a closed layer, reclaim
     * any dead shared-grant backings so surfshare_live_end reflects true
     * teardown state instead of keep-grace leftovers. */
    if (gNVMTLMainDevice) {
        nvmtl_surface_keep_reclaim_dead_shared(gNVMTLMainDevice);
        nvmtl_present_pool_device_teardown();
    }
    nvmtl_native_telemetry_counters c;
    nvmtl_native_telemetry_collect(&c);
    char line[4096];
    if (nvmtl_native_telemetry_format(mode, &c, tag, line, sizeof line) == 0u) return;
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
}

static void nvmtl_native_telemetry_atexit(void)
{
    /* Wave 14E (Item 259): process-exit SurfaceShare closure. During normal runtime the dead-reclaim rule stays
     * CFGetRetainCount <= 1 so an active window/GPU submission is never disturbed. At process exit the
     * CAMetalLayer drawable pool can still hold external references to the final drawables' IOSurfaces, which
     * pins their keep entries and leaves their SurfaceShare grants live through exit telemetry. Nothing in a
     * dying process can consume those exports anymore, so release every remaining grant owned by this process's
     * live registration before collecting telemetry (surfshare_live_end == 0, releases == exports). Gated on the
     * opt-in telemetry summary so ordinary process exit behavior is unchanged when telemetry is off. */
    if (nvmtl_native_telemetry_mode_parse(getenv(NVMTL_TELEMETRY_ENV_SUMMARY)) != NVMTL_TELEMETRY_MODE_OFF) {
        if (gNVMTLMainDevice) {
            nvmtl_surface_keep_reclaim_dead_shared(gNVMTLMainDevice);
            nvmtl_present_pool_device_teardown();
        }
        (void)nvmtl_surf_share_release_all_for_exit();
    }
    nvmtl_native_telemetry_emit_now("exit");
}

__attribute__((constructor)) static void nvmtl_conf_knobs(void)
{
    /* Wave 14 W14-NM2: opt-in structured exit telemetry (NVMTL_TELEMETRY_SUMMARY=1|json). */
    { static int telemetry_atexit_registered;
      if (!telemetry_atexit_registered) { telemetry_atexit_registered = 1; (void)atexit(nvmtl_native_telemetry_atexit); } }
#if NVMTL_RELEASE
    { extern char **environ; char *names[256]; unsigned n = 0;
      for (char **e = environ; e && *e && n < 256; e++)
          if (!strncmp(*e, "NVMTL_", 6) || !strncmp(*e, "NVK_", 4) || !strncmp(*e, "NAK_", 4) || !strncmp(*e, "NVRM_", 5)) {
              const char *eq = strchr(*e, '='); if (!eq) continue;
              names[n] = strndup(*e, (size_t)(eq - *e)); if (names[n]) n++; }
      for (unsigned i = 0; i < n; i++) { unsetenv(names[i]); free(names[i]); } }
#endif
    unsigned forgot = 0;
    { const char *rec = getenv("NVMTL_CONF_SET");
      if (rec && *rec) { char *dup = strdup(rec), *save = NULL;
          for (char *kv = dup ? strtok_r(dup, ";", &save) : NULL; kv; kv = strtok_r(NULL, ";", &save)) {
              char *eq = strchr(kv, '='); if (!eq) continue; *eq = 0;
              const char *now = getenv(kv);
              if (now && !strcmp(now, eq + 1)) { unsetenv(kv); forgot++; }
          }
          free(dup); }
      unsetenv("NVMTL_CONF_SET"); }
    char recbuf[2048]; size_t recn = 0; recbuf[0] = 0;
    char confPath[1200] = "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/nvrm610.conf";
    Dl_info di;
    if (dladdr((const void *)nvmtl_conf_knobs, &di) && di.dli_fname) {
        char tmp[1024];
        strlcpy(tmp, di.dli_fname, sizeof tmp);
        for (int k = 0; k < 4; k++) { char *sl = strrchr(tmp, '/'); if (sl) *sl = '\0'; }
        if (tmp[0]) snprintf(confPath, sizeof confPath, "%s/nvmtl/nvrm610.conf", tmp);
    }
    const char *openedPath = confPath;
    FILE *f = fopen(confPath, "r");
    if (!f) { openedPath = "/Library/GPUBundles/nvmtl/nvrm610.conf"; f = fopen(openedPath, "r"); }
    if (!f) { if (forgot) nvlog("conf: forgot %u inherited knob(s); no conf file", forgot); return; }
    char line[512];
    unsigned took = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = p, *val = eq + 1;
        char *end = key + strlen(key);
        while (end > key && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        end = val + strlen(val);
        while (end > val && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (strncmp(key, "NVMTL_", 6) && strncmp(key, "NVK_", 4) && strncmp(key, "NVRM_", 5)) continue;
        if (getenv(key)) continue;
        if (setenv(key, val, 0) == 0) { took++;
            if (!strcmp(key, "NVMTL_PHX_SURFSHARE")) nvmtl_surf_share_note_conf_default(1);
            int k = snprintf(recbuf + recn, sizeof recbuf - recn, "%s%s=%s", recn ? ";" : "", key, val);
            if (k > 0 && (size_t)k < sizeof recbuf - recn) recn += (size_t)k; else recbuf[recn] = 0; }
    }
    fclose(f);
    if (recn) setenv("NVMTL_CONF_SET", recbuf, 1);
    if (took || forgot) nvlog("conf: %u knob(s) read from %s, %u inherited conf knob(s) forgotten first (the environment still wins)", took, openedPath, forgot);
}
static int nvmtl_dontcare_clears(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_DONTCARE_CLEARS"); on = (e && *e && *e != '0') ? 1 : 0; }
    return on;
}
static inline int nvmtl_load_keeps(MTLLoadAction a) {
    return a == MTLLoadActionLoad || (a == MTLLoadActionDontCare && !nvmtl_dontcare_clears());
}
static void nvmtl_res3_note_use(NVMTLBuffer *b);
static uint64_t nvmtl_ep_now(void);
static inline void nvmtl_res3_wait_move(int *rs) { while (__atomic_load_n(rs, __ATOMIC_ACQUIRE) == 2) sched_yield(); }
static void nvmtl_res2_kick(int scan);
static _Atomic int gRes2Scan;
static Class gNVMTLTexClass;
static inline void nvmtl_resref(id o, int d) {
    if (!gNVMTLTexClass) gNVMTLTexClass = [NVMTLTexture class];
    if (![o isKindOfClass:gNVMTLTexClass]) {
        static Class BC; if (!BC) BC = [NVMTLBuffer class];
        if (object_getClass(o) != BC) return;
        NVMTLBuffer *b = o;
        const int v = __atomic_add_fetch(&b->_resRefs, d, __ATOMIC_ACQ_REL);
        if (d > 0) { __atomic_store_n(&b->_useEp, nvmtl_ep_now(), __ATOMIC_RELEASE); nvmtl_res3_wait_move(&b->_rstate); nvmtl_res3_note_use(b); }
        else if (v == 0 && __atomic_load_n(&b->_wantOn, __ATOMIC_ACQUIRE)) nvmtl_res2_kick(1);
        return;
    }
    NVMTLTexture *t = o; if (t->_parent) t = t->_parent;
    const int v = __atomic_add_fetch(&t->_resRefs, d, __ATOMIC_ACQ_REL);
    if (d > 0) { __atomic_store_n(&t->_useEp, nvmtl_ep_now(), __ATOMIC_RELEASE); nvmtl_res3_wait_move(&t->_rstate);
                 nvmtl_res2_note_use(t); }
    else if (v == 0 && __atomic_load_n(&t->_wantOn, __ATOMIC_ACQUIRE)) nvmtl_res2_kick(1);
}
@implementation NVMTLResSet
- (instancetype)init { if ((self = [super init])) _s = [NSMutableSet new]; return self; }
- (instancetype)initWithCapacity:(NSUInteger)n { if ((self = [super init])) _s = [[NSMutableSet alloc] initWithCapacity:n]; return self; }
// 10-07 (a user's crash report, RTX 5060 Ti): Hackintool died in -[__NSSetM member:] under -addObject:, called
// from setFragmentTexture on CoreAnimation's async-render workqueue thread. NSMutableSet is not thread-safe and nothing
// here serialised it, so every operation now holds _lk. Enumeration hands out a snapshot, never the live set.
- (NSUInteger)count { os_unfair_lock_lock(&_lk); NSUInteger n = _s.count; os_unfair_lock_unlock(&_lk); return n; }
- (id)member:(id)o { os_unfair_lock_lock(&_lk); id m = [_s member:o]; os_unfair_lock_unlock(&_lk); return m; }
- (NSArray *)nvmtlSnapshot { os_unfair_lock_lock(&_lk); NSArray *a = _s.allObjects; os_unfair_lock_unlock(&_lk); return a; }
- (NSEnumerator *)objectEnumerator { return [[self nvmtlSnapshot] objectEnumerator]; }
// for-in runs only over a command buffer part's own copy (one thread), never over a set still being encoded into
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)st objects:(id __unsafe_unretained [])b count:(NSUInteger)n {
    return [_s countByEnumeratingWithState:st objects:b count:n]; }
// _mru: objects added lately, each in the set until it is removed (the set retains it, so its address cannot be reused
// while it is listed). Encoders add the same few buffers, pipelines and samplers draw after draw (Apple's GL rebinds its
// vertex, index and uniform buffers for every draw), and a hit skips the set's hash lookup.
- (void)addObject:(id)o { if (!o) return; const void *p = (__bridge const void *)o; os_unfair_lock_lock(&_lk);
    for (unsigned k = 0; k < 8; k++) if (_mru[k] == p) { os_unfair_lock_unlock(&_lk); return; }
    id member = [_s member:o]; BOOL had = member != nil;
    if (!had) { [_s addObject:o]; member = o; }
    // An equal object need not be the object retained by NSMutableSet. Cache only the retained member's address.
    _mru[_mruNext++ & 7] = (__bridge const void *)member;
    os_unfair_lock_unlock(&_lk); if (!had) nvmtl_resref(o, 1); }
- (void)removeObject:(id)o { if (!o) return; os_unfair_lock_lock(&_lk); id member = [_s member:o];
    if (member) [_s removeObject:member];
    for (unsigned k = 0; k < 8; k++) if (_mru[k] == (__bridge const void *)member) _mru[k] = NULL;
    os_unfair_lock_unlock(&_lk); if (member) nvmtl_resref(member, -1); }
// Clearing, copying and sealing never go through -allObjects. That array is autoreleased into the CALLER's pool, and
// these run on the app's own commit thread: Geekbench 7 never drains that pool, so every resource a command buffer had
// ever touched stayed alive, and Super Resolution filled VRAM with 9 MB MPS buffers until allocations were refused.
// The sets below are owned (+1) and released at the end of scope.
- (void)removeAllObjects { NSMutableSet *fresh = [NSMutableSet new], *old;
    os_unfair_lock_lock(&_lk); old = _s; _s = fresh; memset(_mru, 0, sizeof _mru); os_unfair_lock_unlock(&_lk);
    for (id o in old) nvmtl_resref(o, -1); }
- (id)copyWithZone:(NSZone *)z { atomic_fetch_add(&gRes2Tick, 1);
    NVMTLResSet *c = [NVMTLResSet new];
    os_unfair_lock_lock(&_lk); NSMutableSet *m = [_s mutableCopy]; os_unfair_lock_unlock(&_lk);
    c->_s = m;
    for (id o in m) nvmtl_resref(o, 1);
    return c; }
- (id)mutableCopyWithZone:(NSZone *)z { return [self copyWithZone:z]; }
// Moves every member into a new set and empties this one in a single locked step. Sealing a submission part used to
// copy and then clear in two steps, so a resource another thread bound in between was released by the clear without
// being in the part: the command buffer stopped holding it while the GPU work still used it. Membership moves to one
// new owner, so each resource's residency count is unchanged; the new set's -dealloc gives it back.
- (NVMTLResSet *)nvmtlTakeAll { atomic_fetch_add(&gRes2Tick, 1);
    NVMTLResSet *taken = [NVMTLResSet new]; NSMutableSet *empty = taken->_s;
    os_unfair_lock_lock(&_lk); taken->_s = _s; _s = empty; memset(_mru, 0, sizeof _mru); os_unfair_lock_unlock(&_lk);
    return taken; }
- (void)dealloc { for (id o in _s) nvmtl_resref(o, -1); }
@end

static BOOL nvmtl_purge_eligible(NVMTLTexture *t) {
    return !t->_parent && !t->_viewParent && !t->_backBuf && !t->_g2NativeBuf && !t->_g2StencilNativeBuf
        && !t->_heap && !t->_subHeap && !t->_surf && !t->_vramOn && !t->_ownView
        && !t->_shareable && !t->_resid && !__atomic_load_n(&t->_nviews, __ATOMIC_ACQUIRE) && t->_i.img && !t->_i.placed
        && t->_i.usage && !t->_i.vpair && t->_i.samples <= 1 && !(t->_i.usage & 0x20u )
        // a swizzled sampling view (MTLTextureDescriptor.swizzle) is made against this VkImage; re-homing the memory
        // recreates the image and would leave that view pointing at the destroyed one
        && !t->_swzView;
}
static uint64_t nvmtl_purge_reclaim(uint64_t need) {
    NSArray *all = nil;
    os_unfair_lock_lock(&gPurgeLock); all = gPurgeVol.count ? gPurgeVol.allObjects : nil; os_unfair_lock_unlock(&gPurgeLock);
    if (!all.count) return 0;
    uint64_t freed = 0; unsigned n = 0, busy = 0, inel = 0, fail = 0;
    for (int pass = 0; pass < 2 && freed < need; pass++)
        for (id o in all) {
            if (freed >= need) break;
            if (![o isKindOfClass:[NVMTLTexture class]]) continue;
            NVMTLTexture *t = o;
            uint32_t st = pass ? MTLPurgeableStateVolatile : MTLPurgeableStateEmpty;
            if (__atomic_load_n(&t->_purge, __ATOMIC_ACQUIRE) != st || t->_i.sysmem) continue;
            if (!nvmtl_purge_eligible(t)) { inel++; continue; }
            int z = 0; if (!__atomic_compare_exchange_n(&t->_rstate, &z, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
            uint32_t want = st;
            if (!__atomic_compare_exchange_n(&t->_purge, &want, (uint32_t)MTLPurgeableStateEmpty, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&t->_rstate, 0, __ATOMIC_RELEASE); continue; }
            if (__atomic_load_n(&t->_resRefs, __ATOMIC_ACQUIRE)) {
                busy++; uint32_t e = MTLPurgeableStateEmpty;
                __atomic_compare_exchange_n(&t->_purge, &e, st, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                __atomic_store_n(&t->_rstate, 0, __ATOMIC_RELEASE); continue; }
            uint64_t was = t->_i.alloc;
            if (nvmtl_vk_image_reback(&t->_i, 1, t->_fmt == MTLPixelFormatA8Unorm) == 0) {
                freed += was; n++; __atomic_store_n(&t->_rstate, 1, __ATOMIC_RELEASE);
            } else {
                fail++; uint32_t e = MTLPurgeableStateEmpty;
                __atomic_compare_exchange_n(&t->_purge, &e, st, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                __atomic_store_n(&t->_rstate, 0, __ATOMIC_RELEASE); }
        }
    uint64_t s[6]; nvmtl_vk_res1_stats(s);
    nvlog("residency (res1): the wall is %llu MB short -> purged %u textures, %llu MB of VRAM given back (Empty/Volatile -> system memory, "
          "contents discarded as Metal allows); %u in use by a command buffer, %u not movable, %u rebuild failed; ever: %llu purged "
          "(%llu MB), %llu paged back on (%llu MB), %llu page-ons refused, %llu wall calls",
          (unsigned long long)(need >> 20), n, (unsigned long long)(freed >> 20), busy, inel, fail,
          (unsigned long long)s[0], (unsigned long long)s[3], (unsigned long long)s[1], (unsigned long long)s[4],
          (unsigned long long)s[2], (unsigned long long)s[5]);
    return freed;
}
extern uint64_t (*nvmtl_reclaim_hook)(uint64_t need);
static int nvmtl_res1_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_PURGE_RECLAIM"); on = !(e && e[0] == '1');
        nvlog("residency (res1): purge under VRAM pressure %s (NVMTL_NO_PURGE_RECLAIM=%s)", on ? "ON" : "OFF", e ? e : "unset"); }
    return on;
}

#define NVMTL_EPN 256
static _Atomic uint64_t gRes2Epoch = 1, gRes2Drained;
static _Atomic int gRes2EpLive[NVMTL_EPN];
static uint64_t nvmtl_ep_enter(void) { const uint64_t e = atomic_load(&gRes2Epoch); atomic_fetch_add(&gRes2EpLive[e % NVMTL_EPN], 1); return e; }
static _Atomic unsigned gGraveN;
static void nvmtl_res2_cb_done(NVMTLCommandBuffer *cb) {
    const uint64_t e = __atomic_exchange_n(&cb->_rep, 0, __ATOMIC_ACQ_REL);
    if (!e) return;
    atomic_fetch_sub(&gRes2EpLive[e % NVMTL_EPN], 1);
    if (atomic_load(&gGraveN) || atomic_load(&gRes2Scan)) nvmtl_res2_kick(0);
}
static void nvmtl_ep_drain(void) {
    const uint64_t cur = atomic_load(&gRes2Epoch); uint64_t d = atomic_load(&gRes2Drained);
    while (d + 1 < cur && atomic_load(&gRes2EpLive[(d + 1) % NVMTL_EPN]) == 0) d++;
    atomic_store(&gRes2Drained, d);
}
static uint64_t nvmtl_ep_now(void) { return atomic_load(&gRes2Epoch); }
static BOOL nvmtl_ep_room(void) { return atomic_load(&gRes2Epoch) + 2 - atomic_load(&gRes2Drained) < NVMTL_EPN; }
typedef struct { nvk_image img; uint64_t ep; } nvmtl_grave;
static os_unfair_lock gGraveLock = OS_UNFAIR_LOCK_INIT;
static nvmtl_grave *gGrave; static unsigned gGraveCap; static uint64_t gGraveBytes;
static _Atomic uint64_t gGraveVram;          /* evicted bytes still in the graveyard */
static _Atomic uint64_t gGraveDrainedVram;   /* evicted VRAM bytes actually freed by reap */
static uint64_t gGraveFreed;
static void nvmtl_res2_reap(void) {
    nvmtl_ep_drain();
    const uint64_t d = atomic_load(&gRes2Drained);
    os_unfair_lock_lock(&gGraveLock);
    unsigned n = atomic_load(&gGraveN), k = 0;
    for (unsigned j = 0; j < n; j++) {
        if (gGrave[j].ep <= d) {
            gGraveBytes -= gGrave[j].img.alloc; if (!gGrave[j].img.sysmem) { gGraveVram -= gGrave[j].img.alloc; gGraveDrainedVram += gGrave[j].img.alloc; }
            nvmtl_vk_image_free_backing(&gGrave[j].img); gGraveFreed++;
        } else gGrave[k++] = gGrave[j];
    }
    atomic_store(&gGraveN, k);
    os_unfair_lock_unlock(&gGraveLock);
}
static void nvmtl_grave_put(const nvk_image *old) {
    os_unfair_lock_lock(&gGraveLock);
    unsigned n = atomic_load(&gGraveN);
    if (n == gGraveCap) { unsigned c = gGraveCap ? gGraveCap * 2 : 64; nvmtl_grave *g = realloc(gGrave, c * sizeof *g); if (g) { gGrave = g; gGraveCap = c; } }
    if (n < gGraveCap) {
        gGrave[n].img = *old; gGrave[n].ep = atomic_load(&gRes2Epoch);
        gGraveBytes += old->alloc; if (!old->sysmem) gGraveVram += old->alloc;
        atomic_store(&gGraveN, n + 1);
    } else { nvk_image leak = *old; (void)leak;
        nvlog("residency (res2): graveyard realloc FAILED - an old %llu MB backing is LEAKED, not freed in use", (unsigned long long)(old->alloc >> 20)); }
    os_unfair_lock_unlock(&gGraveLock);
}
static int gRes2On = -1; static uint64_t gRes2Cold, gRes2Hot, gRes2Margin;
void nvmtl_res2_reap_now(void) { nvmtl_res2_reap(); }
static int nvmtl_res2_on(void) {
    if (gRes2On < 0) {
        const char *e = getenv("NVMTL_NO_RES2"), *c = getenv("NVMTL_RES2_COLD"), *h = getenv("NVMTL_RES2_HOT"), *m = getenv("NVMTL_RES2_MARGIN_MB");
        const int apu = nvmtl_vk_is_integrated_gpu();
        gRes2Cold = c && *c ? strtoull(c, NULL, 10) : 600;
        gRes2Hot = h && *h ? strtoull(h, NULL, 10) : 120;
        gRes2Margin = (m && *m ? strtoull(m, NULL, 10) : 256) << 20;
        gRes2On = (e && e[0]) ? (e[0] == '0') : !apu;
        nvlog("residency (res2): LRU page-off/page-on %s (NVMTL_NO_RES2=%s, integrated_uma=%d) - cold %llu ticks, hot %llu ticks, margin %llu MB",
              gRes2On ? "ON" : "OFF", e ? e : (apu ? "apu-default-1" : "unset"), apu,
              (unsigned long long)gRes2Cold, (unsigned long long)gRes2Hot, (unsigned long long)(gRes2Margin >> 20));
    }
    return gRes2On;
}
static BOOL nvmtl_res2_movable(NVMTLTexture *t) {
    return !t->_parent && !t->_viewParent && !t->_backBuf && !t->_heap && !t->_subHeap && !t->_surf && !t->_vramOn && !t->_ownView
        && !t->_shareable && !__atomic_load_n(&t->_nviews, __ATOMIC_ACQUIRE) && t->_i.img && !t->_i.placed && t->_i.usage
        && !t->_i.vpair && t->_i.samples <= 1 && !(t->_i.usage & 0x20u );
}
static os_unfair_lock gRes2RegLock = OS_UNFAIR_LOCK_INIT;
static NSHashTable *gRes2Reg;
extern void (*nvmtl_res2_pressure_hook)(uint64_t want);
static _Atomic uint64_t gRes2Want;
static void nvmtl_res2_pressure(uint64_t want) {
    uint64_t w = atomic_load(&gRes2Want); while (want > w && !atomic_compare_exchange_weak(&gRes2Want, &w, want)) {}
    nvmtl_res2_kick(1);
}
static void nvmtl_res2_note_use(NVMTLTexture *t) {
    __atomic_store_n(&t->_lastUse, atomic_load(&gRes2Tick), __ATOMIC_RELAXED);
    if (!__atomic_load_n(&t->_lruReg, __ATOMIC_ACQUIRE)) {
        int z = 0;
        if (__atomic_compare_exchange_n(&t->_lruReg, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && nvmtl_res2_on() && nvmtl_res2_movable(t)) {
            os_unfair_lock_lock(&gRes2RegLock);
            if (!gRes2Reg) gRes2Reg = [NSHashTable weakObjectsHashTable];
            [gRes2Reg addObject:t];
            os_unfair_lock_unlock(&gRes2RegLock);
            if (!nvmtl_res2_pressure_hook) nvmtl_res2_pressure_hook = nvmtl_res2_pressure;
            if (!nvmtl_res2_evict_hook) nvmtl_res2_evict_hook = nvmtl_res2_evict;
        }
    }
    if (t->_i.sysmem && !__atomic_load_n(&t->_rstate, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t->_wantOn, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&t->_lruReg, __ATOMIC_ACQUIRE) && nvmtl_res2_on() && nvmtl_res2_movable(t))
        __atomic_store_n(&t->_wantOn, 1, __ATOMIC_RELEASE);
}
static dispatch_queue_t gRes2Q; static _Atomic int gRes2Pending, gRes2Scan; static _Atomic uint64_t gRes2LastNs;
static void nvmtl_res2_pass(void);
static os_unfair_lock gRes2PassLock = OS_UNFAIR_LOCK_INIT;
static __thread int gRes2InPass;
static uint64_t gRes2EvictCalls, gRes2EvictBytes;
static _Atomic int gRes2Force;
static void nvmtl_res2_pass_guarded(int from_worker) {
    if (gRes2InPass) return;
    if (!os_unfair_lock_trylock(&gRes2PassLock)) {
        if (from_worker) { nvmtl_res2_kick(1); return; }
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); int got = 0;
        while (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0 < 30000000ull) { usleep(200); if (os_unfair_lock_trylock(&gRes2PassLock)) { got = 1; break; } }
        if (!got) { static unsigned said; if (said++ < 4) nvlog("residency (res2): allocating thread waited 30 ms for the pager and gave up - this allocation spills"); return; }
    }
    gRes2InPass = 1;
    nvmtl_res2_pass();
    gRes2InPass = 0;
    os_unfair_lock_unlock(&gRes2PassLock);
}
static nvmtl_res2_drain_policy gRes2DrainPolicy;
static int gRes2DrainPolicyInit;
static void nvmtl_res2_drain_policy_ready(void) {
    if (gRes2DrainPolicyInit) return;
    nvmtl_res2_drain_policy_defaults(&gRes2DrainPolicy);
    nvmtl_res2_drain_policy_from_env(&gRes2DrainPolicy, getenv("NVMTL_RES2_DRAIN_TIMEOUT_US"));
    gRes2DrainPolicyInit = 1;
}
static uint64_t nvmtl_res2_evict(uint64_t want) {
    const int force = (int)(want >> 63); want &= ~(1ull << 63);
    if (gRes2On != 1 || !want || gRes2InPass) return 0;
    if (force) atomic_store(&gRes2Force, 1);
    const uint64_t before = nvmtl_vk_vram_free_now();
    const uint64_t drained_before = atomic_load(&gGraveDrainedVram);
    uint64_t w = atomic_load(&gRes2Want);
    do { if (want <= w) break; } while (!atomic_compare_exchange_weak(&gRes2Want, &w, want));
    atomic_store(&gRes2Scan, 1);
    @autoreleasepool { nvmtl_res2_pass_guarded(0); }
    uint64_t after = nvmtl_vk_vram_free_now();
    static _Atomic uint64_t blindUntil;
    nvmtl_res2_drain_policy_ready();
    nvmtl_res2_drain_wait dwait;
    const uint64_t t_start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    nvmtl_res2_drain_wait_init(&dwait, &gRes2DrainPolicy, t_start);
    /* The driver's census can lag the actual frees by one budget refresh.  If
     * the budget shows no gain but the graveyard holds evicted VRAM, drain it
     * with a bounded exponential backoff and report the bytes we really freed
     * instead of the old unconditional "0 MB". */
    if (after <= before && atomic_load(&gGraveVram) && clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) >= atomic_load(&blindUntil)) {
        uint64_t sleep_us = 0;
        while (nvmtl_res2_drain_wait_next(&dwait, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), &sleep_us)) {
            if (sleep_us) usleep((useconds_t)sleep_us);
            nvmtl_res2_reap();
            after = nvmtl_vk_vram_free_now();
            if (after > before) break;
        }
        if (after <= before) { atomic_store(&blindUntil, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) + 250000000ull);
            static unsigned said; if (said++ < 4 || said % 256 == 0)
                nvlog("residency (res2): waited %llu us for %llu MB of evicted VRAM to drain and it did not - %llu MB actually drained, %llu MB still in flight, this allocation spills (%u)",
                      (unsigned long long)dwait.elapsed_us, (unsigned long long)(atomic_load(&gGraveVram) >> 20),
                      (unsigned long long)((atomic_load(&gGraveDrainedVram) - drained_before) >> 20),
                      (unsigned long long)(atomic_load(&gGraveVram) >> 20), said); }
    }
    const uint64_t budget_freed = after > before ? after - before : 0;
    const uint64_t drained = atomic_load(&gGraveDrainedVram) - drained_before;
    const uint64_t freed = nvmtl_res2_guard_drained_bytes(budget_freed, drained);
    gRes2EvictCalls++; gRes2EvictBytes += freed;
    return freed;
}
static void nvmtl_res2_kick(int scan) {
    if (gRes2On != 1) return;
    if (scan) atomic_store(&gRes2Scan, 1);
    int z = 0; if (!atomic_compare_exchange_strong(&gRes2Pending, &z, 1)) return;
    static dispatch_once_t once; dispatch_once(&once, ^{ gRes2Q = dispatch_queue_create("nvmtl.residency", DISPATCH_QUEUE_SERIAL); });
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), last = atomic_load(&gRes2LastNs);
    const int64_t wait = last && now - last < 16000000ull ? (int64_t)(16000000ull - (now - last)) : 0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait), gRes2Q, ^{
        atomic_store(&gRes2Pending, 0);
        @autoreleasepool { nvmtl_res2_pass_guarded(1); }
        atomic_store(&gRes2LastNs, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
    });
}
extern int nvmtl_vk_mig_batch_begin(void); extern int nvmtl_vk_mig_batch_end(void);
static int gRes2Batching;
static nvmtl_res2_batch_policy gRes2BatchPolicy;
static int gRes2BatchPolicyInit;
static uint64_t gPendBytes;
static void nvmtl_res2_batch_policy_ready(void) {
    if (gRes2BatchPolicyInit) return;
    nvmtl_res2_batch_policy_defaults(&gRes2BatchPolicy);
    nvmtl_res2_batch_policy_from_env(&gRes2BatchPolicy, getenv("NVMTL_RES2_BATCH_MAX_TEX"), getenv("NVMTL_RES2_BATCH_MAX_MB"));
    gRes2BatchPolicyInit = 1;
}
typedef struct { __unsafe_unretained NVMTLTexture *t; nvk_image old; } nvmtl_pend_t;
static nvmtl_pend_t *gPend; static unsigned gPendN, gPendCap; static uint64_t gBatchN, gBatchMoves;
static void nvmtl_grave_put(const nvk_image *old);
static void nvmtl_res2_batch_end(void);
static void nvmtl_res2_pend(NVMTLTexture *t, const nvk_image *old) {
    nvmtl_res2_batch_policy_ready();
    /* Issue #63: cap BOTH the texture count and the bytes copied in one
     * submission.  A pressure spike used to shove 71+ textures into one
     * transfer batch; the guard flushes first once either cap would be
     * exceeded (an oversized single texture still gets its own batch). */
    if (nvmtl_res2_batch_should_flush(&gRes2BatchPolicy, gPendN, gPendBytes, old->alloc)) {
        nvmtl_res2_batch_end();
        nvmtl_vk_mig_batch_begin();
    }
    if (gPendN == gPendCap) { unsigned c = gPendCap ? gPendCap * 2 : NVMTL_RES2_BATCH_MAX_TEX_DEFAULT; nvmtl_pend_t *n = realloc(gPend, c * sizeof *n); if (n) { gPend = n; gPendCap = c; } }
    if (gPendN < gPendCap) { gPend[gPendN].t = t; gPend[gPendN].old = *old; gPendN++; gPendBytes += old->alloc; }
    else { nvmtl_res2_batch_end(); nvmtl_grave_put(old); __atomic_store_n(&t->_rstate, 0, __ATOMIC_RELEASE); }
}
static void nvmtl_res2_batch_end(void) {
    (void)nvmtl_vk_mig_batch_end();
    const uint64_t batch_bytes = gPendBytes;
    for (unsigned k = 0; k < gPendN; k++) { nvmtl_grave_put(&gPend[k].old); __atomic_store_n(&gPend[k].t->_rstate, 0, __ATOMIC_RELEASE); }
    if (gPendN) { gBatchN++; gBatchMoves += gPendN;
        static unsigned said; if (said++ < 4 || said % 256 == 0) nvlog("residency (res2): evict-batch %llu: %u textures / %llu MB copied in ONE submission (caps %u tex / %llu MB; %llu moves in %llu batches)",
            (unsigned long long)gBatchN, gPendN, (unsigned long long)(batch_bytes >> 20),
            gRes2BatchPolicy.max_textures, (unsigned long long)(gRes2BatchPolicy.max_bytes >> 20),
            (unsigned long long)gBatchMoves, (unsigned long long)gBatchN); }
    gPendN = 0; gPendBytes = 0;
}
static int nvmtl_res2_move(NVMTLTexture *t, int to_sys) {
    int z = 0; if (!__atomic_compare_exchange_n(&t->_rstate, &z, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    int r = 1, held = 0;
    /* Flush a full batch BEFORE taking the texture lock: nvmtl_res2_batch_end
     * waits on a submit fence, and that wait must never happen while holding
     * @synchronized(t) (a waiter on the texture would inherit an unbounded
     * fence wait).  The conservative estimate is the texture's current VRAM
     * allocation, which is exactly the size that will enter the graveyard. */
    if (gRes2Batching) {
        nvmtl_res2_batch_policy_ready();
        if (nvmtl_res2_batch_should_flush(&gRes2BatchPolicy, gPendN, gPendBytes, t->_i.alloc)) {
            nvmtl_res2_batch_end();
            nvmtl_vk_mig_batch_begin();
        }
    }
    @synchronized (t) {
        if (!__atomic_load_n(&t->_resRefs, __ATOMIC_ACQUIRE) && __atomic_load_n(&t->_useEp, __ATOMIC_ACQUIRE) <= atomic_load(&gRes2Drained)) {
            nvk_image old; memset(&old, 0, sizeof old);
            r = nvmtl_vk_image_migrate(&t->_i, to_sys, t->_fmt == MTLPixelFormatA8Unorm, &old);
            if (r == 0) {
                if (t->_resid & (1ull << 62)) nvmtl_vk_bindless_rewrite((uint32_t)(t->_resid & 0xffffffffu), t->_i.view);
                if (gRes2Batching) { nvmtl_res2_pend(t, &old); held = 1; }
                else nvmtl_grave_put(&old);
            }
        }
    }
    if (!held) __atomic_store_n(&t->_rstate, 0, __ATOMIC_RELEASE);
    return r;
}
static Class gNVMTLBufClass;
static BOOL nvmtl_res3_movable(NVMTLBuffer *b) {
    if (!gNVMTLBufClass) gNVMTLBufClass = [NVMTLBuffer class];
    return object_getClass(b) == gNVMTLBufClass && b->_storage == MTLStorageModePrivate && b->_b.sparse && b->_b.buf && b->_b.mem
        && !b->_b.map && !b->_heap && !b->_subHeap && !b->_hostPtr && !b->_shadow.buf && !b->_texSeen && !b->_nbpk && !b->_subPlaced
        && !b->_b.pool && !b->_b.placed && !b->_b.imported && !b->_b.bar1 && !b->_b.moff;
}
static void nvmtl_res3_note_use(NVMTLBuffer *b) {
    __atomic_store_n(&b->_lastUse, atomic_load(&gRes2Tick), __ATOMIC_RELAXED);
    if (!b->_b.sparse) return;
    if (!__atomic_load_n(&b->_lruReg, __ATOMIC_ACQUIRE)) {
        int z = 0;
        if (__atomic_compare_exchange_n(&b->_lruReg, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && nvmtl_res2_on() && nvmtl_res3_movable(b)) {
            os_unfair_lock_lock(&gRes2RegLock);
            if (!gRes2Reg) gRes2Reg = [NSHashTable weakObjectsHashTable];
            [gRes2Reg addObject:b];
            os_unfair_lock_unlock(&gRes2RegLock);
            if (!nvmtl_res2_pressure_hook) nvmtl_res2_pressure_hook = nvmtl_res2_pressure;
            if (!nvmtl_res2_evict_hook) nvmtl_res2_evict_hook = nvmtl_res2_evict;
        }
    }
    if (b->_b.sysmem && !__atomic_load_n(&b->_rstate, __ATOMIC_ACQUIRE) && !__atomic_load_n(&b->_wantOn, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&b->_lruReg, __ATOMIC_ACQUIRE) && nvmtl_res2_on() && nvmtl_res3_movable(b))
        __atomic_store_n(&b->_wantOn, 1, __ATOMIC_RELEASE);
}
static int nvmtl_res3_move(NVMTLBuffer *b, int to_sys) {
    int z = 0; if (!__atomic_compare_exchange_n(&b->_rstate, &z, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    int r = 1;
    if (!__atomic_load_n(&b->_resRefs, __ATOMIC_ACQUIRE) && __atomic_load_n(&b->_useEp, __ATOMIC_ACQUIRE) <= atomic_load(&gRes2Drained))
        r = nvmtl_vk_buffer_migrate(&b->_b, to_sys);
    __atomic_store_n(&b->_rstate, 0, __ATOMIC_RELEASE);
    return r;
}
static inline BOOL r2_tex(id o) { return [o isKindOfClass:gNVMTLTexClass]; }
static inline int *r2_rst(id o)  { if (r2_tex(o)) { NVMTLTexture *t = o; return &t->_rstate; }  NVMTLBuffer *b = o; return &b->_rstate; }
static inline int *r2_refs(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return &t->_resRefs; } NVMTLBuffer *b = o; return &b->_resRefs; }
static inline int *r2_want(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return &t->_wantOn; }  NVMTLBuffer *b = o; return &b->_wantOn; }
static inline uint64_t *r2_useEp(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return &t->_useEp; } NVMTLBuffer *b = o; return &b->_useEp; }
static inline uint64_t *r2_last(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return &t->_lastUse; } NVMTLBuffer *b = o; return &b->_lastUse; }
static inline uint32_t r2_purge(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return __atomic_load_n(&t->_purge, __ATOMIC_ACQUIRE); }
                                        NVMTLBuffer *b = o; return __atomic_load_n(&b->_purge, __ATOMIC_ACQUIRE); }
static inline int r2_sys(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return t->_i.sysmem != 0; } NVMTLBuffer *b = o; return b->_b.sysmem != 0; }
static inline uint64_t r2_alloc(id o) { if (r2_tex(o)) { NVMTLTexture *t = o; return t->_i.alloc; } NVMTLBuffer *b = o; return b->_b.alloc; }
static inline BOOL r2_movable(id o) { return r2_tex(o) ? (((NVMTLTexture *)o)->_i.img && nvmtl_res2_movable(o)) : nvmtl_res3_movable(o); }
static inline int r2_move(id o, int to_sys) { return r2_tex(o) ? nvmtl_res2_move(o, to_sys) : nvmtl_res3_move(o, to_sys); }
static void nvmtl_res2_pass(void) {
    nvmtl_res2_reap();
    if (!atomic_exchange(&gRes2Scan, 0)) return;
    NSArray *all = nil;
    os_unfair_lock_lock(&gRes2RegLock); all = gRes2Reg.count ? gRes2Reg.allObjects : nil; os_unfair_lock_unlock(&gRes2RegLock);
    const uint64_t want = atomic_exchange(&gRes2Want, 0);
    if (!all.count) return;
    if (!gNVMTLTexClass) gNVMTLTexClass = [NVMTLTexture class];
    if (!nvmtl_ep_room()) { nvlog("residency (res2): PAUSED - a command buffer from %llu epochs ago has not completed; nothing moves until it does",
                                  (unsigned long long)(atomic_load(&gRes2Epoch) - atomic_load(&gRes2Drained))); return; }
    const uint64_t tick = atomic_load(&gRes2Tick);
    NSMutableArray *cold = [NSMutableArray new], *hot = [NSMutableArray new];
    const uint64_t drained = atomic_load(&gRes2Drained); unsigned undrained = 0;
    for (id o in all) {
        if (__atomic_load_n(r2_rst(o), __ATOMIC_ACQUIRE) || !r2_movable(o)) continue;
        if (__atomic_load_n(r2_useEp(o), __ATOMIC_ACQUIRE) > drained) { undrained++; continue; }
        const uint32_t ps = r2_purge(o);
        const uint64_t lu = __atomic_load_n(r2_last(o), __ATOMIC_RELAXED);
        if (!r2_sys(o)) {
            if (lu + (want ? 0 : gRes2Cold) <= tick && (ps == 0 || ps == MTLPurgeableStateNonVolatile) && !__atomic_load_n(r2_refs(o), __ATOMIC_ACQUIRE)) [cold addObject:o];
        } else if (__atomic_load_n(r2_want(o), __ATOMIC_ACQUIRE) || lu + gRes2Hot >= tick) [hot addObject:o];
    }
    [cold sortUsingComparator:^NSComparisonResult(id a, id b) { uint64_t x = *r2_last(a), y = *r2_last(b); return x < y ? NSOrderedAscending : x > y ? NSOrderedDescending : NSOrderedSame; }];
    [hot sortUsingComparator:^NSComparisonResult(id a, id b) { uint64_t x = *r2_last(a), y = *r2_last(b); return x > y ? NSOrderedAscending : x < y ? NSOrderedDescending : NSOrderedSame; }];
    unsigned on = 0, off = 0, onB = 0, offB = 0, busy = 0, noroom = 0; uint64_t onM = 0, offM = 0;
    const uint64_t coldest = cold.count ? tick - *r2_last(cold[0]) : 0;
    NSUInteger ci = 0;
    for (id t in (want ? @[] : hot)) {
        if (__atomic_load_n(r2_refs(t), __ATOMIC_ACQUIRE)) { busy++; continue; }
        const uint64_t need = r2_alloc(t);
        if (!nvmtl_vk_vram_room(need)) {
            uint64_t pending = 0;
            while (ci < cold.count && pending < need + gRes2Margin) {
                id v = cold[ci++];
                if (*r2_last(v) + gRes2Cold > *r2_last(t)) continue;
                const uint64_t a = r2_alloc(v); const BOOL vb = !r2_tex(v);
                if (r2_move(v, 1) == 0) { off++; offB += vb; offM += a; pending += a; }
            }
            noroom++;
            continue;
        }
        const uint64_t a = r2_alloc(t); const BOOL tb = !r2_tex(t);
        if (r2_move(t, 0) == 0) { on++; onB += tb; onM += a; __atomic_store_n(r2_want(t), 0, __ATOMIC_RELEASE); }
    }
    if (want) {
        const uint64_t target = nvmtl_vk_pressure_target(want, gRes2Margin);
        if (nvmtl_vk_mig_batch_begin() == 0) gRes2Batching = 1;
        { static unsigned said; if (said++ < 16 || said % 1024 == 0)
            nvlog("residency (res2): pressure pass wants %llu MB - registry %lu, victims left %lu of %lu, "
                  "stranded %lu, undrained %u, in use %u, free %llu MB + graveyard %llu MB vs target %llu MB",
                  (unsigned long long)(want >> 20), (unsigned long)all.count,
                  (unsigned long)(cold.count > ci ? cold.count - ci : 0), (unsigned long)cold.count,
                  (unsigned long)hot.count, undrained, busy,
                  (unsigned long long)(nvmtl_vk_vram_free_now() >> 20),
                  (unsigned long long)(gGraveVram >> 20), (unsigned long long)(target >> 20)); }
        const int force = atomic_exchange(&gRes2Force, 0);
        const uint64_t f0 = nvmtl_vk_vram_free_now() + gGraveVram, cap = force ? want + gRes2Margin : (target > f0 ? target - f0 : 0); uint64_t movedM = 0;
        while (ci < cold.count && movedM < cap && (force || nvmtl_vk_vram_free_now() + gGraveVram < target)) {
            id v = cold[ci++]; const uint64_t a = r2_alloc(v); const BOOL vb = !r2_tex(v);
            if (r2_move(v, 1) == 0) { off++; offB += vb; offM += a; movedM += a; }
        }
        if (gRes2Batching) { nvmtl_res2_batch_end(); gRes2Batching = 0; }
    }
    if (on || off) {
        if (nvmtl_ep_room()) atomic_fetch_add(&gRes2Epoch, 1);
        uint64_t s[5], s3[6]; nvmtl_vk_res2_stats(s); nvmtl_vk_res3_stats(s3);
        nvlog("residency (res2): paged ON %u (%llu MB, %u buffers), paged OFF %u (%llu MB, %u buffers, coldest idle %llu ticks); %u in use, %u waiting for room; "
              "graveyard %u (%llu MB, %llu MB VRAM) freed %llu; free VRAM %llu MB; ever: textures off %llu (%llu MB) on %llu (%llu MB), %llu copy failures; "
              "buffers off %llu (%llu MB) on %llu (%llu MB), %llu stable-address buffers made (%llu in system memory at birth)",
              on, (unsigned long long)(onM >> 20), onB, off, (unsigned long long)(offM >> 20), offB, (unsigned long long)coldest, busy, noroom,
              atomic_load(&gGraveN), (unsigned long long)(gGraveBytes >> 20), (unsigned long long)(gGraveVram >> 20), (unsigned long long)gGraveFreed,
              (unsigned long long)(nvmtl_vk_vram_free_now() >> 20),
              (unsigned long long)s[0], (unsigned long long)s[2], (unsigned long long)s[1], (unsigned long long)s[3], (unsigned long long)s[4],
              (unsigned long long)s3[2], (unsigned long long)s3[4], (unsigned long long)s3[3], (unsigned long long)s3[5],
              (unsigned long long)s3[0], (unsigned long long)s3[1]);
    }
    if (noroom) { atomic_store(&gRes2Scan, 1); if (off) nvmtl_res2_kick(1); }
    if (undrained) { if (!(on || off) && nvmtl_ep_room()) atomic_fetch_add(&gRes2Epoch, 1); atomic_store(&gRes2Scan, 1); }
}

static void nvmtl_purge_track(id r, MTLPurgeableState s) {
    if (s != MTLPurgeableStateVolatile && s != MTLPurgeableStateEmpty && s != MTLPurgeableStateNonVolatile) return;
    os_unfair_lock_lock(&gPurgeLock);
    if (s == MTLPurgeableStateNonVolatile) { [gPurgeVol removeObject:r]; }
    else {
        if (!gPurgeVol) gPurgeVol = [NSHashTable weakObjectsHashTable];
        [gPurgeVol addObject:r];
        atomic_fetch_add(&gPurgeAsks, 1);
        nvmtl_purge_report_hook = nvmtl_purge_report;
        if (!nvmtl_reclaim_hook && nvmtl_res1_on()) nvmtl_reclaim_hook = nvmtl_purge_reclaim;
    }
    os_unfair_lock_unlock(&gPurgeLock);
}

static void nvmtl_purge_report(const char *why) {
    uint64_t nvol = 0, nemp = 0, bvol = 0, bemp = 0;
    NSArray *all = nil;
    os_unfair_lock_lock(&gPurgeLock);
    all = gPurgeVol.allObjects;
    os_unfair_lock_unlock(&gPurgeLock);
    for (id r in all) {
        uint32_t st = 0; uint64_t bytes = 0;
        if ([r isKindOfClass:[NVMTLTexture class]]) { NVMTLTexture *t = r; st = t->_purge; bytes = t->_i.alloc; }
        else if ([r isKindOfClass:[NVMTLBuffer class]]) { NVMTLBuffer *b = r; st = b->_purge; bytes = b->_b.alloc; }
        else continue;
        if (st == MTLPurgeableStateEmpty) { nemp++; bemp += bytes; }
        else if (st == MTLPurgeableStateVolatile) { nvol++; bvol += bytes; }
    }
    nvlog("purgeable at the %s spill: %llu Volatile holding %llu MB, %llu Empty holding %llu MB, of %llu asks ever"
          " - still marked after the res1 consumer ran (buffers, views, bindless or in-use textures): %llu MB Empty",
          why, (unsigned long long)nvol, (unsigned long long)(bvol >> 20),
          (unsigned long long)nemp, (unsigned long long)(bemp >> 20),
          (unsigned long long)atomic_load(&gPurgeAsks), (unsigned long long)(bemp >> 20));
}
static void nvmtl_pre_release(void *held) { @autoreleasepool { (void)CFBridgingRelease(held); } }
static void nvmtl_managed_flush(void) {
    if (!atomic_load(&gManagedAny) || gManagedInFlush) return;
    gManagedInFlush = 1;
    NSMutableArray *todo = [NSMutableArray new];
    os_unfair_lock_lock(&gManagedLock);
    for (NVMTLBuffer *b in gManagedDirty.allObjects) {
        if (b->_dirtyHi > b->_dirtyLo) [todo addObject:@[b, @(b->_dirtyLo), @(b->_dirtyHi)]];
        b->_dirtyLo = b->_dirtyHi = 0;
    }
    [gManagedDirty removeAllObjects]; atomic_store(&gManagedAny, 0);
    os_unfair_lock_unlock(&gManagedLock);
    if (todo.count && nvmtl_vk_pre_open()) {
        for (NSArray *t in todo) {
            NVMTLBuffer *b = t[0]; NSUInteger lo = [t[1] unsignedIntegerValue], n = [t[2] unsignedIntegerValue] - lo;
            if (nvmtl_vk_pre_copy(&b->_shadow, lo, &b->_b, lo, n))
                nvlog("managed: upload of %lu bytes at %lu FAILED - the GPU keeps the old bytes", (unsigned long)n, (unsigned long)lo);
        }
        nvmtl_pre_release_hook = nvmtl_pre_release;
        nvmtl_vk_pre_hold((__bridge_retained void *)todo);
    } else
    for (NSArray *t in todo) {
        NVMTLBuffer *b = t[0]; NSUInteger lo = [t[1] unsignedIntegerValue], n = [t[2] unsignedIntegerValue] - lo;
        if (nvmtl_vk_copy_buffer(nvmtl_device_queue(), &b->_shadow, lo, &b->_b, lo, n))
            nvlog("managed: upload of %lu bytes at %lu FAILED - the GPU keeps the old bytes", (unsigned long)n, (unsigned long)lo);
    }
    gManagedInFlush = 0;
}
static void nvmtl_presubmit(void);
static void nvmtl_managed_mark(NVMTLBuffer *b, NSUInteger lo, NSUInteger hi) {
    os_unfair_lock_lock(&gManagedLock);
    if (!gManagedDirty) gManagedDirty = [NSHashTable weakObjectsHashTable];
    if (b->_dirtyHi <= b->_dirtyLo) { b->_dirtyLo = lo; b->_dirtyHi = hi; }
    else { b->_dirtyLo = MIN(b->_dirtyLo, lo); b->_dirtyHi = MAX(b->_dirtyHi, hi); }
    @autoreleasepool { [gManagedDirty addObject:b]; } atomic_store(&gManagedAny, 1);
    nvmtl_pre_submit_hook = nvmtl_presubmit;
    os_unfair_lock_unlock(&gManagedLock);
}
static os_unfair_lock gZeroLock = OS_UNFAIR_LOCK_INIT;
static NSHashTable *gZeroOwed;
static _Atomic int gZeroAny;
static __thread int gZeroInFlush;
static _Atomic unsigned long long gZeroHostN, gZeroHostB, gZeroGpuN, gZeroGpuB, gZeroTail;
static int nvmtl_zero_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("NVMTL_ZERO_FILL");
        m = !e ? 2 : (e[0] == '0' ? 0 : (strcmp(e, "host") == 0 ? 1 : 2));
        nvlog("zero-fill: new buffers %s (NVMTL_ZERO_FILL=%s)", m == 2 ? "are cleared - CPU-mapped by memset, Private by a GPU fill before the next submission"
              : m == 1 ? "are cleared only where the CPU maps them - Private keeps what VRAM held" : "are NOT cleared - they hold what the memory held", e ? e : "unset"); }
    return m;
}
static void nvmtl_zero_census(void) {
    nvlog("zero-fill census: %llu CPU-mapped buffers (%llu bytes) cleared by memset, %llu Private (%llu bytes) by the GPU, %llu tail bytes left (length not a multiple of 4)",
          (unsigned long long)gZeroHostN, (unsigned long long)gZeroHostB, (unsigned long long)gZeroGpuN, (unsigned long long)gZeroGpuB, (unsigned long long)gZeroTail);
}
static void nvmtl_zero_flush(void) {
    if (!atomic_load(&gZeroAny) || gZeroInFlush) return;
    gZeroInFlush = 1;
    os_unfair_lock_lock(&gZeroLock);
    NSArray *todo = gZeroOwed.allObjects; [gZeroOwed removeAllObjects]; atomic_store(&gZeroAny, 0);
    os_unfair_lock_unlock(&gZeroLock);
    nvk_cmdbuf c; unsigned n = 0; size_t bytes = 0;
    if (todo.count && nvmtl_vk_pre_open()) {
        for (NVMTLBuffer *b in todo) { const size_t w = b->_b.size & ~(size_t)3;
            if (b->_b.buf && w && nvmtl_vk_pre_fill(&b->_b, 0, w, 0) == 0) { n++; bytes += w; gZeroTail += b->_b.size - w; } }
        nvmtl_pre_release_hook = nvmtl_pre_release;
        nvmtl_vk_pre_hold((__bridge_retained void *)todo);
        const unsigned long long k = atomic_fetch_add(&gZeroGpuN, n); gZeroGpuB += bytes;
        if (!k || (k >> 12) != ((k + n) >> 12)) nvmtl_zero_census();
    } else if (todo.count && nvmtl_vk_cmd_begin(nvmtl_device_queue(), &c) == 0) {
        for (NVMTLBuffer *b in todo) { const size_t w = b->_b.size & ~(size_t)3;
            if (b->_b.buf && w && nvmtl_vk_cmd_fill_buffer(&c, &b->_b, 0, w, 0) == 0) { n++; bytes += w; gZeroTail += b->_b.size - w; } }
        if (nvmtl_vk_submit_wait(&c)) nvlog("zero-fill: GPU clear of %u Private buffers (%zu bytes) FAILED - they hold what VRAM held", n, bytes);
        else { const unsigned long long k = atomic_fetch_add(&gZeroGpuN, n); gZeroGpuB += bytes;
               if (!k || (k >> 12) != ((k + n) >> 12)) nvmtl_zero_census(); }
    } else if (todo.count) nvlog("zero-fill: no command buffer for %lu Private clears - they hold what VRAM held", (unsigned long)todo.count);
    gZeroInFlush = 0;
}
static void nvmtl_presubmit(void) { @autoreleasepool { nvmtl_zero_flush(); } @autoreleasepool { nvmtl_managed_flush(); } }
static int nvmtl_mzero_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_MANAGED_EAGER_ZERO"); on = !(e && e[0] == '1');
        nvlog("zero-fill: managed buffers %s (NVMTL_MANAGED_EAGER_ZERO=%s)", on ? "clear their VRAM copy on the GPU before the next submit and their CPU copy on first CPU touch"
              : "memset their CPU copy at creation and upload it (old)", e ? e : "unset"); }
    return on;
}
static void nvmtl_zero_new_buffer(NVMTLBuffer *b, NSUInteger len) {
    const int m = nvmtl_zero_mode();
    if (!m || !b || !len) return;
    const int mz = b->_shadow.map && m >= 2 && b->_b.buf && !b->_b.map && nvmtl_mzero_on();
    if (mz) __atomic_store_n(&b->_zshadow, 1, __ATOMIC_RELEASE);
    if (b->_shadow.map && !mz) {
        memset(b->_shadow.map, 0, len); nvmtl_managed_mark(b, 0, MIN((NSUInteger)b->_b.size, len));
    } else if (b->_b.map && !mz) {
        memset(b->_b.map, 0, len);
    } else {
        if (m < 2 || !b->_b.buf) return;
        os_unfair_lock_lock(&gZeroLock);
        if (!gZeroOwed) gZeroOwed = [NSHashTable weakObjectsHashTable];
        @autoreleasepool { [gZeroOwed addObject:b]; }
        atomic_store(&gZeroAny, 1);
        nvmtl_pre_submit_hook = nvmtl_presubmit;
        os_unfair_lock_unlock(&gZeroLock);
        return;
    }
    const unsigned long long k = atomic_fetch_add(&gZeroHostN, 1); gZeroHostB += len;
    if (!k || ((k + 1) & 0xFFF) == 0) nvmtl_zero_census();
}
#define NVMTL_BUFPARK 4
static _Atomic uint64_t gBTNew, gBTRecycled, gBTParked, gBTEvicted;
static void nvmtl_buftex_census(const char *what) {
    const uint64_t n = atomic_load(&gBTNew) + atomic_load(&gBTRecycled);
    if (n & (n - 1)) return;
    nvlog("buffer texture (%s): %llu new, %llu recycled, %llu parked, %llu evicted", what,
          (unsigned long long)atomic_load(&gBTNew), (unsigned long long)atomic_load(&gBTRecycled),
          (unsigned long long)atomic_load(&gBTParked), (unsigned long long)atomic_load(&gBTEvicted));
}
static int nvmtl_bpark_take(NVMTLBuffer *b, const uint32_t *key, nvk_image *out) {
    int got = -1;
    os_unfair_lock_lock(&b->_bpl);
    for (uint32_t k = b->_nbpk; k-- > 0; ) {
        nvmtl_park_t *p = &b->_bpk[k];
        if (memcmp(p->key, key, sizeof p->key)) continue;
        *out = p->img; memmove(p, p + 1, (size_t)(b->_nbpk - k - 1) * sizeof *p); b->_nbpk--; got = 0; break;
    }
    os_unfair_lock_unlock(&b->_bpl);
    return got;
}
static void nvmtl_bpark_put(NVMTLBuffer *b, nvk_image *img, const uint32_t *key) {
    nvk_image ev; int evict = 0, parked = 0;
    os_unfair_lock_lock(&b->_bpl);
    if (!b->_bpk) b->_bpk = calloc(NVMTL_BUFPARK, sizeof *b->_bpk);
    if (b->_bpk) {
        if (b->_nbpk == NVMTL_BUFPARK) { ev = b->_bpk[0].img; evict = 1;
            memmove(&b->_bpk[0], &b->_bpk[1], (NVMTL_BUFPARK - 1) * sizeof *b->_bpk); b->_nbpk--; }
        nvmtl_park_t *p = &b->_bpk[b->_nbpk++]; p->img = *img; memcpy(p->key, key, sizeof p->key); p->off = p->len = 0;
        parked = 1;
    }
    os_unfair_lock_unlock(&b->_bpl);
    if (parked) { memset(img, 0, sizeof *img); atomic_fetch_add(&gBTParked, 1); }
    if (evict) { nvmtl_vk_image_destroy(&ev); atomic_fetch_add(&gBTEvicted, 1); }
}
static NVMTLTexture *nvmtl_texbuf_make(NVMTLBuffer *b, MTLTextureDescriptor *d, NSUInteger offset)
{
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    extern nvk_queue *nvmtl_device_queue(void);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (!b || !d || !d.width || nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8) || a8 || !bpp) {
        nvlog("texture buffer: format %lu width %lu is not carried -> nil", (unsigned long)d.pixelFormat, (unsigned long)d.width); return nil; }
    const size_t range = (size_t)d.width * bpp;
    NVMTLTexture *t = [NVMTLTexture new]; int st = 0;
    if (nvmtl_vk_texel_view_create(&b->_b, offset, range, vkf, (d.usage & MTLTextureUsageShaderWrite) != 0, &t->_tbAlias, &t->_tbView, &st)) {
        nvlog("texture buffer: %lu x fmt %lu at offset %lu of a %zu-byte buffer -> nil (reason above)", (unsigned long)d.width,
              (unsigned long)d.pixelFormat, (unsigned long)offset, b->_b.size); return nil; }
    t->_tbStorage = st != 0;
    t->_i.w = (uint32_t)d.width; t->_i.h = 1; t->_i.fmt = vkf; t->_i.bpp = bpp; t->_i.mtl_type = 9; t->_i.mips = 1; t->_i.layers = 1; t->_i.samples = 1;
    t->_q = nvmtl_device_queue(); t->_fmt = d.pixelFormat; t->_mips = 1; t->_usage = d.usage; t->_stex = NO;
    t->_backBuf = b; t->_backOff = offset; t->_backBPR = range;
    b->_texSeen = YES;
    nvlog("texture buffer: %lu texels fmt %lu (VkFormat %u, %s) at offset %lu -> %p", (unsigned long)d.width, (unsigned long)d.pixelFormat, vkf,
          st ? "read/write" : "read", (unsigned long)offset, (__bridge void *)t);
    return t;
}
static void *nvmtl_strict_texture_host_address(NVMTLTexture *t) {
    if (!t->_surf) return t->_strictMem;
    return IOSurfaceGetPlaneCount(t->_surf) ? IOSurfaceGetBaseAddressOfPlane(t->_surf, t->_plane)
                                           : IOSurfaceGetBaseAddress(t->_surf);
}

static BOOL nvmtl_strict_linear_2d(MTLTextureDescriptor *d, MTLStorageMode storage,
    NSUInteger pitch, uint32_t *bpp, uint64_t *span) {
    const MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    if (!d || d.textureType != MTLTextureType2D || d.depth != 1u || d.arrayLength != 1u ||
        d.mipmapLevelCount != 1u || d.sampleCount != 1u || d.storageMode != storage ||
        (storage != MTLStorageModeShared && storage != MTLStorageModeManaged && storage != MTLStorageModePrivate) ||
        !d.width || !d.height || d.width > 16384u || d.height > 16384u || !d.usage || (d.usage & ~usage) ||
        (d.pixelFormat != MTLPixelFormatRGBA8Unorm && d.pixelFormat != MTLPixelFormatBGRA8Unorm &&
         d.pixelFormat != MTLPixelFormatRGBA8Unorm_sRGB && d.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB)) return NO;
    *bpp = 4u;
    if (pitch < d.width * *bpp || pitch % 256u || pitch / *bpp > 16384u) return NO;
    *span = (uint64_t)pitch * d.height;
    return YES;
}

static NVMTLTexture *nvmtl_strict_linear_texture(MTLTextureDescriptor *d, uint32_t pitch,
    uint32_t bpp, uint64_t span, nvmtl_native_resource *resource) {
    NVMTLTexture *t = [NVMTLTexture new];
    t->_strictResource = resource;
    t->_strictMem = nvmtl_native_resource_contents(resource);
    t->_strictMemLen = (size_t)span;
    t->_strictPitch = pitch;
    t->_strictSlicePitch = (uint32_t)span;
    t->_i = (nvk_image){ .w = (uint32_t)d.width, .h = (uint32_t)d.height, .bpp = bpp,
        .mtl_type = MTLTextureType2D, .mips = 1u, .layers = 1u, .samples = 1u };
    t->_fmt = d.pixelFormat;
    t->_usage = d.usage;
    t->_ropt = d.resourceOptions;
    return t;
}

@implementation NVMTLBuffer
- (IOSurfaceRef)iosurface { return NULL; }
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    id<MTLTexture> t = [self newTextureWithDescriptor:d offset:offset bytesPerRow:bpr];
    if (t || !d || nvmtl_air_native_only()) return t;
    void *base = [self contents];
    // the last row ends after its own pixels, not a whole bytesPerRow on: CoreAnimation hands over 16x16 images at the
    // end of 8 KB buffers whose padded last row would run 16 bytes past it (offset 2576, bytesPerRow 352, 2026-10-21)
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    const size_t lastRow = (!nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8) && bpp && !a8) ? (size_t)d.width * bpp : bpr;
    if (!base || d.textureType != MTLTextureType2D || !d.height || offset + bpr * (d.height - 1) + lastRow > _b.size) {
        nvlog("newTiledTextureWithDescriptor: %lux%lu bpr %lu off %lu: no linear view and no CPU copy (buffer %lu B) -> nil",
              (unsigned long)d.width, (unsigned long)d.height, (unsigned long)bpr, (unsigned long)offset, (unsigned long)_b.size);
        return nil; }
    MTLTextureDescriptor *cd = [d copy]; cd.storageMode = MTLStorageModeShared;
    id<MTLTexture> c = [[self device] newTextureWithDescriptor:cd];
    if (c) [c replaceRegion:MTLRegionMake2D(0, 0, d.width, d.height) mipmapLevel:0 withBytes:(char *)base + offset bytesPerRow:bpr];
    // CoreAnimation asks for mipmapped images this way (54x54 with 6 levels, 256x256 with 9, for layers drawn smaller than
    // their contents) and lays the smaller levels out for the GPU it knows; only level 0 is linear, so the rest are made
    // from it here rather than left unwritten (2026-10-21)
    if (c && d.mipmapLevelCount > 1) {
        static id<MTLCommandQueue> q; static dispatch_once_t once;
        dispatch_once(&once, ^{ q = [[self device] newCommandQueue]; });
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:c]; [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
    }
    { static int said; if (!said++) nvlog("newTiledTextureWithDescriptor: linear view refused -> copied texture (%lux%lu bpr %lu mips %lu; said once)",
                                          (unsigned long)d.width, (unsigned long)d.height, (unsigned long)bpr, (unsigned long)d.mipmapLevelCount); }
    return c;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    if (nvmtl_air_native_only()) {
        uint32_t bpp;
        uint64_t span;
        if (offset % 256u || !nvmtl_strict_linear_2d(d, _storage, bpr, &bpp, &span) ||
            offset > _b.size || span > _b.size - offset) return nil;
        nvmtl_native_resource *resource = nvmtl_native_resource_alias(_strictResource, offset, span);
        if (!resource && (_strictResource || !_strictMem || span > _strictMemLen || offset > _strictMemLen - span)) return nil;
        NVMTLTexture *t = nvmtl_strict_linear_texture(d, (uint32_t)bpr, bpp, span, resource);
        if (!resource) t->_strictMem = (unsigned char *)_strictMem + offset;
        t->_backBuf = self;
        t->_backOff = offset;
        t->_backBPR = bpr;
        return t;
    }
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    if (!d) return nil;
    if (d.textureType == MTLTextureTypeTextureBuffer) return nvmtl_texbuf_make(self, d, offset);
    size_t w = d.width, h = d.height;
    if (d.textureType != MTLTextureType2D || d.mipmapLevelCount > 1 || d.sampleCount > 1 || d.arrayLength > 1 || d.depth > 1
        || !w || !h || w > UINT32_MAX || h > UINT32_MAX) {
        nvlog("buffer newTextureWithDescriptor:offset:%lu bytesPerRow:%lu: type %lu %zux%zu (mips %lu, samples %lu, array %lu, depth %lu) "
              "is not built - only a 2D single-level linear view -> nil", (unsigned long)offset, (unsigned long)bpr, (unsigned long)d.textureType,
              w, h, (unsigned long)d.mipmapLevelCount, (unsigned long)d.sampleCount, (unsigned long)d.arrayLength, (unsigned long)d.depth);
        return nil; }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8)) {
        nvlog("buffer newTextureWithDescriptor: pixelFormat %lu has no VkFormat -> nil", (unsigned long)d.pixelFormat); return nil; }
    NVMTLTexture *t = [NVMTLTexture new];
    static int noRecycle = -1; if (noRecycle < 0) { noRecycle = getenv("NVMTL_NO_BUFTEX_RECYCLE") != NULL;
        nvlog("buffer texture: dres R3 recycle %s", noRecycle ? "OFF (NVMTL_NO_BUFTEX_RECYCLE)" : "ON"); }
    const uint32_t bkey[12] = { 2, (uint32_t)w, (uint32_t)h, vkf, bpp, (uint32_t)a8, (d.usage & MTLTextureUsageShaderWrite) != 0,
        (d.usage & MTLTextureUsageRenderTarget) != 0, (uint32_t)offset, (uint32_t)((uint64_t)offset >> 32), (uint32_t)bpr, (uint32_t)((uint64_t)bpr >> 32) };
    const BOOL brec = !noRecycle && _nbpk && nvmtl_bpark_take(self, bkey, &t->_i) == 0;
    BOOL copied = NO;
    if (!brec && nvmtl_vk_image_create_buffer_alias((uint32_t)w, (uint32_t)h, vkf, bpp, a8, (d.usage & MTLTextureUsageShaderWrite) != 0,
                                           (d.usage & MTLTextureUsageRenderTarget) != 0, &_b, offset, bpr, &t->_i)) {
        // RADV aliases only rows that are a multiple of 256 bytes. CoreAnimation hands WindowServer small layer contents
        // (a line of typed text 234x18, rows of 960 bytes; A8 glyph masks 29x29 to 66x27, rows of 64 or 128) as buffers, and each nil
        // here left that layer undrawn: typed characters vanished in Spotlight and Messages until a longer line happened
        // to get a usable pitch (10-23). Such a texture gets a private image instead, which the GPU refills from the buffer
        // when the buffer's bytes have changed (nvmtlSurfaceIn) and copies back after drawing into it (nvmtlSurfaceOut).
        const BOOL writes = (d.usage & MTLTextureUsageShaderWrite) != 0;
        if ((!writes || nvmtl_vk_format_is_storage(vkf)) && bpp && bpr % bpp == 0 && bpr >= w * bpp && offset % 4 == 0 && offset % bpp == 0
            && offset + bpr * (h - 1) + w * bpp <= _b.size
            && !nvmtl_vk_image_create_typed((uint32_t)w, (uint32_t)h, vkf, bpp, a8, 1, writes, 2u, 1u, &t->_i)) {
            copied = YES; t->_bufCopy = YES;
            static unsigned nc; if (nc++ < 8 || nc % 1000 == 0)
                nvlog("buffer newTextureWithDescriptor:offset:%lu bytesPerRow:%lu (%zux%zu fmt %lu) -> a private image refilled from the buffer at each use (#%u)",
                      (unsigned long)offset, (unsigned long)bpr, w, h, (unsigned long)d.pixelFormat, nc);
        } else {
        nvlog("buffer newTextureWithDescriptor:offset:%lu bytesPerRow:%lu (%zux%zu fmt %lu usage 0x%lx, buffer %lu B, storage %lu) -> nil (reason above)",
              (unsigned long)offset, (unsigned long)bpr, w, h, (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned long)_b.size, (unsigned long)_storage);
        return nil; }
    }
    t->_q = nvmtl_device_queue();
    t->_fmt = d.pixelFormat; t->_mips = 1;
    t->_stex = t->_i.storage != 0;
    t->_ropt |= (MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift;
    t->_usage = d.usage;
    _texSeen = YES;
    t->_backBuf = self; t->_backOff = offset; t->_backBPR = bpr;
    t->_bparkable = !noRecycle && !copied; memcpy(t->_pkey, bkey, sizeof bkey);
    atomic_fetch_add(brec ? &gBTRecycled : &gBTNew, 1); nvmtl_buftex_census(brec ? "recycled" : "new");
    nvmtl_texture_desc_swizzle(t, d);
    nvlog("buffer %p newTextureWithDescriptor:offset:%lu bytesPerRow:%lu -> %p (%zux%zu fmt %lu usage 0x%lx, storage %lu)", (__bridge void *)self,
          (unsigned long)offset, (unsigned long)bpr, (__bridge void *)t, w, h, (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned long)_storage);
    return t; }
- (void)setResponsibleProcess:(int)pid { static int said; if (!said++) nvlog("setResponsibleProcess: pid %d on a buffer - per-process attribution is not kept; nothing to set (said once)", pid); }
- (instancetype)initStandinWithDevice:(id)device bytesNoCopy:(void *)bytes length:(NSUInteger)length deallocator:(void (^)(void *, NSUInteger))deallocator {
    id d = device ? device : (id)gNVMTLMainDevice;
    id buf = [d newBufferWithBytesNoCopy:bytes length:length options:MTLResourceStorageModeShared deallocator:deallocator];
    { static int said; if (!said++) nvlog("initStandin: %lu-byte client-storage stand-in -> %s (said once)", (unsigned long)length,
                                          buf ? "a no-copy buffer over the caller's pages" : "nil (newBufferWithBytesNoCopy refused, reason above)"); }
    return buf;
}
- (NSUInteger)allocatedSize { return (NSUInteger)_b.size; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (MTLCPUCacheMode)cpuCacheMode { NVMTLBuffer *r = self; return nvmtl_res_cache(r->_heap ? r->_heap : r->_subHeap, r->_ropt); }
- (MTLHazardTrackingMode)hazardTrackingMode { NVMTLBuffer *r = self; return nvmtl_res_hazard(r->_heap ? r->_heap : r->_subHeap, r->_ropt); }
- (MTLResourceOptions)resourceOptions { return ((MTLResourceOptions)[self storageMode] << MTLResourceStorageModeShift) | (MTLResourceOptions)[self cpuCacheMode]
                                            | ((MTLResourceOptions)[self hazardTrackingMode] << MTLResourceHazardTrackingModeShift); }
- (BOOL)isAliasable { @synchronized (self) { return _aliased; } }
- (void)makeAliasable {
    NVMTLHeap *h = nil; NSUInteger c = 0, o = 0; BOOL p = NO;
    @synchronized (self) {
        if (_strictHeapAllocId) {
            nvlog("makeAliasable: strict heap aliasing is unsupported");
            return;
        }
        if (!_subHeap || _aliased) return;
        h = _subHeap; c = _subCharge; _subCharge = 0; _aliased = YES;
        p = _subPlaced; o = _heapOffset; _subPlaced = NO;
    }
    if (c) { if (p) [h nvmtlGiveRange:o length:c]; [h nvmtlReleaseSubAllocation:c]; }
}
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)d { return nil; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)t { return nvmtl_owner_check(t); }
- (uint64_t)gpuAddress { return nvmtl_vk_buffer_address(&_b); }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s {
    if (_heap || _subHeap || _hostPtr) return MTLPurgeableStateNonVolatile;
    MTLPurgeableState prev = nvmtl_purge(&_purge, s);
    nvmtl_purge_track(self, s);
    return prev;
}
- (void)addDebugMarker:(NSString *)m range:(NSRange)r {}
- (void)removeAllDebugMarkers {}
void nvmtl_vk_buffer_retire(nvk_buffer *b);
- (void)dealloc {
    void *const hostBytes = _hostBytes;
    const size_t hostBytesLen = _hostBytesLen;
    if (_b.buf && nvmtl_trace_on()) nvtrace("BUFFREE 0x%llx len %zu", (unsigned long long)nvmtl_vk_buffer_address(&_b), _b.size);
    for (uint32_t k = 0; k < _nbpk; k++) nvmtl_vk_image_destroy(&_bpk[k].img);
    free(_bpk); _bpk = NULL; _nbpk = 0;
    if (_strictHeapAllocId) {
        [_subHeap nvmtlReleaseStrictAllocation:_strictHeapAllocId length:_subCharge];
        _subHeap = nil;
    }
    if (_strictResource) { nvmtl_native_resource_release(_strictResource); _strictResource = NULL; }
    if (_strictMemOwned && _strictMem) free(_strictMem);
    if (_strictMem) { _strictMem = NULL; _strictMemLen = 0u; _strictMemOwned = NO; }
    if (_nativeBuf) { nvmtl_vk_native_buf_owner_released(_nativeBuf); _nativeBuf = NULL; }
    if (_b.buf) nvmtl_vk_buffer_retire(&_b);
    if (_shadow.buf) nvmtl_vk_buffer_retire(&_shadow);
    if (_subHeap) { NVMTLHeap *h = _subHeap; NSUInteger c = _subCharge; _subHeap = nil; _subCharge = 0;
                    if (_subPlaced && c) { _subPlaced = NO; [h nvmtlGiveRange:_heapOffset length:c]; }
                    [h nvmtlReleaseSubAllocation:c]; }
    if (_hostRemapBase && _hostRemapSize) {
        (void)mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)_hostRemapBase, (mach_vm_size_t)_hostRemapSize);
    }
    _hostSyncPtr = NULL; _hostRemapBase = 0; _hostRemapSize = 0; _hostRemapProt = 0;
    if (_hostDealloc) { void (^d)(void *, NSUInteger) = _hostDealloc; _hostDealloc = nil;
                        d(hostBytes, (NSUInteger)hostBytesLen); } }
- (MTLStorageMode)storageMode { return _storage; }
- (void *)contents {
    nvmtl_buf_settle(self);
    /* Item 323: strict host backing has no Vulkan mapping. */
    if (_strictMem) return _strictMem;
    /* Item 275: Private G2 mirror buffers stay GPU-only; never expose the internal B mapping. */
    if (_nativeBuf && nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return NULL;
    if (_shadow.map) return _shadow.map;
    if (_hostPtr) return _hostPtr;
    if (_nativeBuf) {
        void *h = nvmtl_vk_native_buf_host(_nativeBuf);
        if (h) { nvmtl_vk_native_buf_touch(_nativeBuf); return h; }
    }
    return _b.map;
}
- (id<MTLHeap>)heap { return _heap ?: _subHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (NSUInteger)length { return _b.size; }
- (void)didModifyRange:(NSRange)r {
    nvmtl_buf_settle(self);
    if (_strictMem) return;   /* strict host memory is already coherent; no Vulkan path */
    /* Item 275: A is authoritative for a G2 private mirror; CPU range writes are not a legal
     * update path for MTLStorageModePrivate and must not touch the mirror. */
    if (_nativeBuf && nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return;
    if (_shadow.map) {
        if (r.location >= _b.size) return;
        NSUInteger n = MIN(r.length, _b.size - r.location);
        if (n) {
            nvmtl_managed_mark(self, r.location, r.location + n);
            /* Item 287: the Managed shadow changed; the VMID-B snapshot mirror is stale and
             * must be refreshed only by the ordered commit-time exclusive snapshot. No bind-time
             * or didModifyRange-time copy into B is ever performed here. */
            if (_nativeBuf && nvmtl_vk_native_buf_is_g2_managed(_nativeBuf))
                nvmtl_vk_native_buf_g2_managed_shadow_modified(_nativeBuf);
        }
        return;
    }
    if (_nativeBuf) nvmtl_vk_native_buf_touch(_nativeBuf);
    nvmtl_buffer_sync_in(self); }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
@end

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
static void nvmtl_ss_mark_generation(NVMTLTexture *t);
static void nvmtl_surf_dirty(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!cb || !t) return;
    NVMTLTexture *r = t->_parent ? t->_parent : t;
    if (!r->_surf && !r->_bufCopy) return;
    if (r->_surf) r->_ssWantShare = YES;
    // A pre-grant host-backed wrapper gets its selector-23 binding here, before the generation snapshot below:
    // WindowServer's long-lived swapchain wrappers never see newTextureWithDescriptor again, so the lazy in-place
    // upgrade is their only route to a publishable target.
    nvmtl_surface_ensure_shared(t);
    // Snapshot the generation this write will make current before the part is sealed and before a CPU lock can
    // move the IOSurface seed. A surface without a shared binding keeps 0 and records no selector-23 frame.
    nvmtl_ss_mark_generation(t);
    if (!cb->_surfDirty) cb->_surfDirty = [NSMutableSet new];
    [cb->_surfDirty addObject:r];
}
// A texture a kernel writes through a storage binding although NVK cannot make it a storage image - an IOSurface in a
// pitch-linear layout (ImageIO's RGBA16Unorm HDR / gain-map output), or a format NVK refuses linear storage for. The
// binding fell back to the dummy image and every write vanished: HDR photos decoded black. The kernel now writes a
// storage twin of the same VkFormat in optimal tiling, filled from the texture when this encoder first binds it and
// copied back after every dispatch (nvmtl_storage_twins_out), the IOSurface marked dirty as for a direct write.
static void nvmtl_retain_resource(NVMTLCommandBuffer *cb, id resource);
// `writes`: the shader declares a storage binding there. A texture made with MTLTextureUsageUnknown (0) may be used
// any way Metal allows - ImageIO makes its HDR output IOSurface textures that way and writes them.
static void *nvmtl_storage_view_for(NVMTLCommandBuffer *cb, NVMTLTexture *t, BOOL writes) {
    if (!t) return NULL;
    if (t->_stex) return [t nvstorageview];
    const MTLTextureUsage usage = (MTLTextureUsage)t->_usage;   // not -usage, which answers ShaderRead for Unknown
    if (!writes || !cb || cb->_c.in_rp || t->_parent || (usage && !(usage & MTLTextureUsageShaderWrite))) return NULL;
    nvk_image *im = [t nvi];
    if (!im || !im->img || !im->w || !im->h || (im->mips ? im->mips : 1) > 1 || (im->layers ? im->layers : 1) > 1
        || im->mtl_type != 2 || (im->samples ? im->samples : 1) > 1 || im->bw > 1) return NULL;
    // Created once per texture; two command buffers may encode the same texture on different threads at once.
    @synchronized (t) {
        if (!t->_stTwin.img) {
            if (t->_stTwinTried) return NULL;
            t->_stTwinTried = YES;
            if (nvmtl_vk_image_create_typed(im->w, im->h, im->fmt, im->bpp, 0, 1, 1, 2, 1, &t->_stTwin) || !t->_stTwin.storage) {
                if (t->_stTwin.img) nvmtl_vk_image_destroy(&t->_stTwin);
                memset(&t->_stTwin, 0, sizeof t->_stTwin);
                nvlog("storage twin: VkFormat %u %ux%u cannot be a storage image in optimal tiling either - shader writes to it are LOST", im->fmt, im->w, im->h);
                return NULL;
            }
            static int said; if (said++ < 4) nvlog("storage twin: %ux%u VkFormat %u%s is written through an optimal-tiled storage copy", im->w, im->h, im->fmt, t->_surf ? " (IOSurface)" : "");
        }
    }
    if (!cb->_stTwins) cb->_stTwins = [NSMutableSet new];
    if (![cb->_stTwins containsObject:t]) {
        if (nvmtl_vk_cmd_copy_image_sub(&cb->_c, im, 0, 0, 0, 0, &t->_stTwin, 0, 0, 0, 0, im->w, im->h)) return NULL;
        [cb->_stTwins addObject:t];
        nvmtl_retain_resource(cb, t);
    }
    nvmtl_vk_cmd_prepare_sampled_image(&cb->_c, &t->_stTwin, 1);
    return nvmtl_srgb_select_view(1, t->_stTwin.view, t->_stTwin.storage_view);
}
NSDictionary *nvmtl_function_reflection(NVMTLFunction *function);
static BOOL nvmtl_function_writes_texture(NVMTLFunction *fn, NSUInteger index) {
    NSArray *bindings = fn ? nvmtl_function_reflection(fn)[@"bindings"] : nil;
    if (![bindings isKindOfClass:[NSArray class]]) return NO;
    for (NSDictionary *b in bindings) {
        if (![b isKindOfClass:[NSDictionary class]]) continue;
        NSString *kind = b[@"kind"], *access = b[@"access"];
        if (![kind isKindOfClass:[NSString class]] || [kind hasPrefix:@"Embedded"] || [kind isEqualToString:@"Buffer"] || [kind isEqualToString:@"Sampler"]
            || [kind isEqualToString:@"StaticSampler"]) continue;
        // A TextureArray is an MPSImageBatch-style descriptor array: it covers
        // [metal_index, metal_index + descriptor.count), not just its base
        // index. StorageImageArray is its writable sibling. Scalar bindings
        // keep the exact-index match.
        const BOOL array = [kind isEqualToString:@"TextureArray"] || [kind isEqualToString:@"StorageImageArray"];
        const NSUInteger base = [b[@"metal_index"] unsignedLongValue];
        if (array) {
            id desc = b[@"descriptor"];
            const NSUInteger count = [desc isKindOfClass:[NSDictionary class]] && [desc[@"count"] isKindOfClass:[NSNumber class]]
                                   ? [desc[@"count"] unsignedLongValue] : 0;
            if (count) { if (index < base || index - base >= count) continue; }
            else if (index < base || index >= 128) continue;   /* one texture band, no count in the reflection */
        } else if (base != index) continue;
        if ([kind isEqualToString:@"StorageImage"] || [kind isEqualToString:@"StorageImageArray"]
            || ([access isKindOfClass:[NSString class]] && ([access isEqualToString:@"Storage"] || [access isEqualToString:@"ReadWrite"] || [access isEqualToString:@"WriteOnly"]))) return YES;
    }
    return NO;
}
static void nvmtl_storage_twins_out(NVMTLCommandBuffer *cb) {
    for (NVMTLTexture *t in cb->_stTwins) {
        nvk_image *im = [t nvi];
        if (nvmtl_vk_cmd_copy_image_sub(&cb->_c, &t->_stTwin, 0, 0, 0, 0, im, 0, 0, 0, 0, im->w, im->h)) {
            nvlog("storage twin: copy back to the %ux%u texture FAILED", im->w, im->h); continue; }
        nvmtl_vk_cmd_prepare_sampled_image(&cb->_c, &t->_stTwin, 1);
        nvmtl_surf_dirty(cb, t);
    }
}
static int g_trace_lines;
static int g_trace_bigonly, g_trace_mute;
static int nvmtl_trace_on(void) {
#if NVMTL_RELEASE
    return 0;   // the request files are refused in release builds (nvmtl_rel_access), so tracing never turns on
#endif
    static uint64_t next; static int on;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    static int cap = 2500;
    if (now >= next) { next = now + 250000000ull; int was = on; on = access("/tmp/nvmtl-trace-request", F_OK) == 0;
        g_trace_bigonly = on && access("/tmp/nvmtl-trace-big", F_OK) == 0; if (!g_trace_bigonly) g_trace_mute = 0;
        if (on && !was) { g_trace_lines = 0; cap = access("/tmp/nvmtl-trace-huge", F_OK) == 0 ? 600000 : access("/tmp/nvmtl-trace-long", F_OK) == 0 ? 20000 : 2500; } }
    return on && !g_trace_mute && g_trace_lines < cap;
}
static int nvtrace_scope(uint32_t w, uint32_t h) { int was = g_trace_mute; g_trace_mute = 0; (void)nvmtl_trace_on();
    g_trace_mute = g_trace_bigonly && (w < 1000 || h < 100); return was; }
static void nvtrace_emit(const char *fmt, ...) {
    if (!nvmtl_trace_on()) return;
    char p[96]; snprintf(p, sizeof p, "/tmp/nvmtl-trace-%d.txt", (int)getpid());
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) { static int said; if (!said++) nvlog("G15 trace: cannot open %s (errno %d)", p, errno); return; }
    char b[700]; va_list a; va_start(a, fmt); int n = vsnprintf(b, sizeof b - 1, fmt, a); va_end(a);
    if (n < 0) n = 0; if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n'; if (write(fd, b, (size_t)n) != n) { static int said2; if (!said2++) nvlog("G15 trace: short write (errno %d)", errno); }
    close(fd); g_trace_lines++;
}
static void nvtrace_floats(const char *what, unsigned long idx, unsigned long off, const void *map, int nf) {
    if (!nvmtl_trace_on()) return;
    if (!map) { nvtrace("%s[%lu] off %lu (not CPU-visible)", what, idx, off); return; }
    const float *f = (const float *)((const char *)map + off); char s[420]; int k = 0;
    for (int i = 0; i < nf && k < (int)sizeof s - 16; i++) k += snprintf(s + k, sizeof s - (size_t)k, " %.3g", f[i]);
    nvtrace("%s[%lu] off %lu:%s", what, idx, off, s);
}
static void nvmtl_nonzero(const void *base, size_t row, size_t rowValid, uint32_t h, unsigned *nz, unsigned *n) {
    *nz = *n = 0; if (!base || !rowValid || !h) return;
    size_t take = rowValid < 256 ? rowValid : 256; uint32_t step = h > 16 ? h / 16 : 1;
    for (uint32_t y = 0; y < h; y += step) { const unsigned char *p = (const unsigned char *)base + (size_t)y * row;
        for (size_t x = 0; x < take; x++) { *nz += p[x] != 0; (*n)++; } }
}
// A full overwrite of a single 8-bit RGBA/BGRA subresource cannot consume the previous CPU contents.
// Keep all partial updates, views, arrays, volumes, compressed and multisample images
// on SurfaceIn: their untouched bytes still have to be preserved.
static BOOL nvmtl_surface_full_overwrite(NVMTLTexture *t, MTLRegion r, NSUInteger level, NSUInteger slice) {
    if (!t || !t->_surf || t->_parent || t->_viewParent || t->_tbView || t->_baseLevel || t->_baseSlice || level || slice)
        return NO;
    const nvk_image *i = &t->_i;
    if (i->bpp != 4 || (t->_fmt != MTLPixelFormatBGRA8Unorm && t->_fmt != MTLPixelFormatBGRA8Unorm_sRGB
        && t->_fmt != MTLPixelFormatRGBA8Unorm && t->_fmt != MTLPixelFormatRGBA8Unorm_sRGB)) return NO;
    return i->mtl_type == MTLTextureType2D && i->mips == 1 && i->layers == 1 && i->samples <= 1
        && i->bw <= 1 && i->bh <= 1 && !r.origin.x && !r.origin.y && !r.origin.z
        && r.size.width == i->w && r.size.height == i->h && r.size.depth == 1;
}
// A recorded overwrite only defines contents for subsequent commands in this
// command buffer. Do not promote global Seed/generation state before it executes:
// an abandoned command buffer must leave SurfaceIn able to restore CPU contents.
static void nvmtl_surface_overwrite_recorded(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!cb || !t) return;
    NVMTLTexture *r = t->_parent ? t->_parent : t;
    if (!r->_surf) return;
    if (!cb->_surfOverwrites) cb->_surfOverwrites = [NSMutableSet new];
    [cb->_surfOverwrites addObject:r];
}
static BOOL nvmtl_surface_pending_write(NVMTLCommandBuffer *cb, NVMTLTexture *t);
static void nvmtl_surface_in_for_cb(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!t) return;
    NVMTLTexture *r = t->_parent ? t->_parent : t;
    if (cb && r->_surf && [cb->_surfOverwrites containsObject:r]) return;
    // A prior committed buffer defines this GPU backing's contents.
    // Importing the old CPU surface here would run ahead of this buffer and
    // overwrite that earlier GPU write. Queue order or the application's event supplies the dependency.
    if (nvmtl_surface_pending_write(cb, r)) return;
    nvmtl_surface_ensure_shared(t);
    [t nvmtlSurfaceIn];
}
static unsigned nvmtl_surf_id(NVMTLTexture *t) { NVMTLTexture *r = (t && t->_parent) ? t->_parent : t; return (r && r->_surf) ? (unsigned)IOSurfaceGetID(r->_surf) : 0u; }
static int nvmtl_noseed(void) { static uint64_t next; static int on; uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (now >= next) { next = now + 250000000ull; int was = on; on = access("/tmp/nvmtl-noseed", F_OK) == 0;
        if (on && !was) nvlog("G17 EXPERIMENT ON: surface-out writes under a read-only lock, the IOSurface seed does not move");
        if (!on && was) nvlog("G17 experiment off: surface-out bumps the seed again"); }
    return on; }
static void nvmtl_census(const char *what, uint32_t w, uint32_t h, int surf) {
    static struct { const char *what; uint32_t w, h; int surf; } seen[48]; static int n;
    @synchronized([NSObject class]) {
        for (int i = 0; i < n; i++) if (seen[i].what == what && seen[i].w == w && seen[i].h == h && seen[i].surf == surf) return;
        if (n == 48) return;
        seen[n].what = what; seen[n].w = w; seen[n].h = h; seen[n].surf = surf; n++;
    }
    nvlog("G14 census: %s %ux%u iosurface=%d (first time in this process)", what, w, h, surf);
}
static void nvmtl_frame_dump(const char *tag, const void *base, size_t row, uint32_t w, uint32_t h);
static void nvmtl_surface_cpu_dump(NVMTLTexture *rt) {
    static uint64_t next; static int on;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (now >= next) { next = now + 250000000ull; on = access("/tmp/nvmtl-dump-request", F_OK) == 0; }
    if (!on || !rt || !rt->_surf || IOSurfaceGetBytesPerElement(rt->_surf) != 4 || IOSurfaceGetPlaneCount(rt->_surf) > 1) return;
    if (IOSurfaceLock(rt->_surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) { static int said; if (!said++) nvlog("G16 cpu dump: IOSurfaceLock failed"); return; }
    char tag[24]; snprintf(tag, sizeof tag, "cpu%u-", (unsigned)IOSurfaceGetID(rt->_surf));
    nvmtl_frame_dump(tag, IOSurfaceGetBaseAddress(rt->_surf), IOSurfaceGetBytesPerRow(rt->_surf), (uint32_t)IOSurfaceGetWidth(rt->_surf), (uint32_t)IOSurfaceGetHeight(rt->_surf));
    IOSurfaceUnlock(rt->_surf, kIOSurfaceLockReadOnly, NULL);
}
static void nvmtl_frame_dump(const char *tag, const void *base, size_t row, uint32_t w, uint32_t h) {
    if ((uint64_t)w * h < 1024 || access("/tmp/nvmtl-dump-request", F_OK)) return;
    static struct { char tag[24]; uint32_t w, h; uint64_t last; } slot[32]; static int nslot;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); int k, go = 0;
    @synchronized([NSObject class]) {
        for (k = 0; k < nslot; k++) if (slot[k].w == w && slot[k].h == h && !strncmp(slot[k].tag, tag, sizeof slot[k].tag - 1)) break;
        if (k == nslot && nslot < 32) { snprintf(slot[k].tag, sizeof slot[k].tag, "%s", tag); slot[k].w = w; slot[k].h = h; slot[k].last = 0; nslot++; }
        if (k < nslot && (!slot[k].last || now - slot[k].last >= 2000000000ull)) { slot[k].last = now; go = 1; }
    }
    if (!go) return;
    char dst[400], tmp[416]; const char *dir = "/tmp"; int fd = -1;
    for (int pass = 0; pass < 2 && fd < 0; pass++) {
        if (pass) { const char *t = getenv("TMPDIR"); if (!t || !*t || (errno != EPERM && errno != EACCES)) break; dir = t; }
        size_t dl = strlen(dir); const char *sep = (dl && dir[dl - 1] == '/') ? "" : "/";
        snprintf(dst, sizeof dst, "%s%snvmtl-frame-%d-%.23s%ux%u.bgra", dir, sep, (int)getpid(), tag, w, h); snprintf(tmp, sizeof tmp, "%s.tmp", dst);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    }
    if (fd < 0) { static int said; if (!said++) nvlog("G13 frame dump: cannot open %s (errno %d)", tmp, errno); return; }
    uint32_t hdr[4] = { 0x3146564e , w, h, (uint32_t)row };
    int ok = write(fd, hdr, sizeof hdr) == (ssize_t)sizeof hdr && write(fd, base, row * h) == (ssize_t)(row * h);
    close(fd);
    if (ok && rename(tmp, dst) == 0) { static int told; if (!told++) nvlog("G13 frame dump: %ux%u written to %s", w, h, dst); }
    else { unlink(tmp); static int said2; if (!said2++) nvlog("G13 frame dump: write FAILED (errno %d)", errno); }
}
static void nvmtl_blit_dump(NVMTLTexture *d) {
    nvk_image *i = [d nvi]; if (!i || i->w < 1000 || i->h < 100 || i->bpp != 4) return;
    static uint64_t last; uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if ((last && now - last < 2000000000ull) || access("/tmp/nvmtl-dump-request", F_OK)) return;
    last = now; size_t row = (size_t)i->w * 4; void *px = malloc(row * i->h);
    if (!px) { nvlog("G17 blit dump: malloc FAILED"); return; }
    if (nvmtl_vk_image_read(d->_q, i, px, row)) nvlog("G17 blit dump: readback FAILED");
    else { char tag[24]; snprintf(tag, sizeof tag, "blit%u-", nvmtl_surf_id(d)); nvmtl_frame_dump(tag, px, row, i->w, i->h); }
    free(px);
}
#pragma mark - texture
static _Atomic unsigned long long nvmtl_tex_objs_made, nvmtl_tex_objs_gone;
unsigned long long nvmtl_tex_objs_live(void) {
    unsigned long long made = nvmtl_tex_objs_made, gone = nvmtl_tex_objs_gone;
    return made > gone ? made - gone : 0;
}
unsigned long long nvmtl_tex_objs_released(void) { return nvmtl_tex_objs_gone; }
// One retired backing/view generation. It keeps the replaced VkImage / host buffer / VkImageView handles alive
// until the owning texture dies: a command buffer that already recorded the old handles (it retained the
// NVMTLTexture wrapper, and this object rides on the wrapper's dealloc) must never find them destroyed.
@implementation NVMTLRetiredBacking
- (void)dealloc {
    if (_view) nvmtl_vk_image_view_destroy(_view);
    if (_storageView) nvmtl_vk_image_view_destroy(_storageView);
    if (_swzView) nvmtl_vk_image_view_destroy(_swzView);
    if (_img.img) nvmtl_vk_image_destroy(&_img);
    if (_buf.buf) nvmtl_vk_buffer_destroy(&_buf);
}
@end
@implementation NVMTLTexture
+ (instancetype)alloc { nvmtl_tex_objs_made++; return [super alloc]; }
- (void)setResponsibleProcess:(int)pid { static int said; if (!said++) nvlog("setResponsibleProcess: pid %d on a texture - per-process attribution is not kept; nothing to set (said once)", pid); }
- (unsigned long long)protectionOptions { return 0; }
- (NSUInteger)allocatedSize { nvk_image *i = [self nvi]; if (i->alloc) return (NSUInteger)i->alloc;
    NSUInteger l = i->layers ? i->layers : 1, m = i->mips ? i->mips : 1, bpp = i->bpp ? i->bpp : 4, bw = i->bw ? i->bw : 1, bh = i->bh ? i->bh : 1, tot = 0;
    for (NSUInteger k = 0; k < m; k++) { NSUInteger w = i->w >> k ? i->w >> k : 1, h = i->h >> k ? i->h >> k : 1; tot += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bpp; }
    return tot * l; }
- (MTLResourceID)gpuResourceID {
    @synchronized (self) { if (!_resid) _resid = nvmtl_resid_for_texture(self); }
    MTLResourceID rid; rid._impl = _resid; return rid;
}
extern int nvmtl_depthfmt_public(MTLPixelFormat, uint32_t *, uint32_t *);
- (nvk_image *)nvi { return _parent && !_strictPitch ? [_parent nvi] : &_i; }
- (void *)nvview {
    nvmtl_surface_ensure_shared(self);   // lazy epoch upgrade: run before any handle is read or built
    nvk_image *image = [self nvi];
    if (image->fmt == VK_FORMAT_D16_UNORM_S8_UINT || image->fmt == VK_FORMAT_D24_UNORM_S8_UINT || image->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        uint32_t format = 0, aspect = 0;
        nvmtl_depthfmt_public(self.pixelFormat, &format, &aspect);
        if (aspect != VK_IMAGE_ASPECT_STENCIL_BIT) {
            @synchronized(self) {
                if (!_sampledDepthView && nvmtl_vk_image_view_create_range_aspect(image, image->fmt, 0, VK_IMAGE_ASPECT_DEPTH_BIT, _baseLevel, (uint32_t)self.mipmapLevelCount, _baseSlice, _parent ? _viewSlices : image->layers, (uint32_t)self.textureType, &_sampledDepthView)) return NULL;
                return _sampledDepthView;
            }
        }
    }
    return _ownView ? _ownView : image->view;
}
- (void *)nvsampleview { nvmtl_surface_ensure_shared(self); return _swzView ? _swzView : [self nvview]; }
- (void *)nvstorageview {
    nvmtl_surface_ensure_shared(self);
    if (_ownStorageView) return _ownStorageView;
    if (_ownView) return _ownView;
    nvk_image *image = [self nvi];
    return nvmtl_srgb_select_view(1, image->view, image->storage_view);
}
/* MTLTextureDescriptor.swizzle applies when the texture is sampled or read, not to attachments or shader writes, so it
 * gets a view of its own for the sampled binds and the identity view stays for everything else. IconServices hands
 * gray + alpha image layers over as RG8 with swizzle (r, r, r, g); with the swizzle dropped, alpha landed in green. */
void nvmtl_texture_desc_swizzle(NVMTLTexture *t, MTLTextureDescriptor *d) {
    if (!t || !d || ![d respondsToSelector:@selector(swizzle)]) return;
    const MTLTextureSwizzleChannels sw = d.swizzle;
    if (sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen && sw.blue == MTLTextureSwizzleBlue && sw.alpha == MTLTextureSwizzleAlpha) return;
    t->_swz = sw; t->_hasSwz = YES;
    if (d.textureType == MTLTextureTypeTextureBuffer || d.sampleCount > 1 || t->_tbView) {
        nvlog("texture swizzle %u,%u,%u,%u on texture type %lu (samples %lu) is not applied", sw.red, sw.green, sw.blue, sw.alpha,
              (unsigned long)d.textureType, (unsigned long)d.sampleCount); return; }
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    const uint8_t s4[4] = { (uint8_t)sw.red, (uint8_t)sw.green, (uint8_t)sw.blue, (uint8_t)sw.alpha };
    if (nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8) ||
        nvmtl_vk_image_view_create_range_swz([t nvi], vkf, a8, 0, 0, 0, 0, (uint32_t)d.textureType, s4, &t->_swzView)) {
        t->_swzView = NULL;
        nvlog("texture swizzle FAILED: no swizzled view for format %lu - samples keep the identity mapping", (unsigned long)d.pixelFormat); return; }
    { static int said; if (said++ < 8) nvlog("texture swizzle: format %lu samples r,g,b,a <- %u,%u,%u,%u", (unsigned long)d.pixelFormat, s4[0], s4[1], s4[2], s4[3]); }
}
- (id<MTLHeap>)heap { return _heap ?: _subHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (void)dealloc {
    if (_strictHeapAllocId) {
        [_subHeap nvmtlReleaseStrictAllocation:_strictHeapAllocId length:_subCharge];
        _subHeap = nil;
    }
    if (_strictResource) { nvmtl_native_resource_release(_strictResource); _strictResource = NULL; }
    if (_sampledDepthView) nvmtl_vk_image_view_destroy(_sampledDepthView);
    nvmtl_tex_objs_gone++;
    if (_tbView || _tbAlias) { nvmtl_vk_texel_view_destroy(_tbAlias, _tbView); _tbView = _tbAlias = NULL; }
    if (_resid) nvmtl_resid_texture_gone(_resid);
    if (_ownView) nvmtl_vk_image_view_destroy(_ownView);
    if (_ownStorageView) nvmtl_vk_image_view_destroy(_ownStorageView);
    if (_swzView) nvmtl_vk_image_view_destroy(_swzView);
    if (!_parent && _parkable && _subHeap && _i.img) nvmtl_heap_park(_subHeap, &_i, _pkey, _heapOffset, _pkLen);
    if (!_parent && _bparkable && _backBuf && _i.img) nvmtl_bpark_put(_backBuf, &_i, _pkey);
    if (!_parent) nvmtl_vk_image_destroy(&_i);
    if (_stTwin.img) nvmtl_vk_image_destroy(&_stTwin);
    if (!_parent && _vramOn) { nvmtl_vk_buffer_destroy(&_vramBuf); _vramOn = NO; }
    if (!_parent && (_hostOn || _hostCopy)) { nvmtl_vk_buffer_destroy(&_hostBuf); _hostOn = _hostCopy = NO; }
    if (_g2NativeBuf) { nvmtl_vk_native_buf_owner_released(_g2NativeBuf); _g2NativeBuf = NULL; _g2NativeSize = 0; _g2NativePitch = 0; _g2NativeSliceStride = 0; }
    if (_g2StencilNativeBuf) { nvmtl_vk_native_buf_owner_released(_g2StencilNativeBuf); _g2StencilNativeBuf = NULL; _g2StencilNativeSize = 0; }
    if (_strictMemOwned && _strictMem) free(_strictMem);
    _strictMem = NULL;
    if (_retiredBackings) {   // in-place upgrades: the replaced images/buffers/views die with their owning texture
        for (NVMTLRetiredBacking *old in _retiredBackings) {
            if (old->_img.img) nvmtl_vk_image_destroy(&old->_img);
            if (old->_buf.buf) nvmtl_vk_buffer_destroy(&old->_buf);
            if (old->_view) nvmtl_vk_image_view_destroy(old->_view);
            if (old->_storageView) nvmtl_vk_image_view_destroy(old->_storageView);
            if (old->_swzView) nvmtl_vk_image_view_destroy(old->_swzView);
            old->_img = (nvk_image){0}; old->_buf = (nvk_buffer){0}; old->_view = old->_storageView = old->_swzView = NULL;
        }
        _retiredBackings = nil;
    }
    if (!_parent && _surf && !_strictPitch) {
        const uint32_t sid = (uint32_t)IOSurfaceGetID(_surf);
        if (_drawable) nvmtl_present_pool_retire_surface(nvmtl_present_pool_get(), sid, (uint32_t)_plane);
        if (_ssGeneration) (void)nvmtl_surf_share_release_if_unowned(sid);
        nvmtl_vk_native_iosurface_invalidate(sid, (uint32_t)_plane);
    }
    if (_surfOwned && _surf) CFRelease(_surf);
    if (_subHeap) { NVMTLHeap *h = _subHeap; NSUInteger c = _subCharge; _subHeap = nil; _subCharge = 0;
                    if (_subPlaced && c) { _subPlaced = NO; [h nvmtlGiveRange:_heapOffset length:c]; }
                    [h nvmtlReleaseSubAllocation:c]; }
}
- (BOOL)nvmtlSurfaceCopyable {
    size_t rowBytes = (size_t)_i.w * _i.bpp;
    size_t surfaceBytes = IOSurfaceGetWidthOfPlane(_surf, (uint32_t)_plane)
                        * IOSurfaceGetBytesPerElementOfPlane(_surf, (uint32_t)_plane);
    // The copy must also end inside the surface's allocation. Two Tahoe machines crashed in the row copy at a page
    // boundary while width, height and bytes per row all passed; the plane's rows can describe more memory than the
    // surface owns.
    const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(_surf, (uint32_t)_plane);
    const uintptr_t b0 = (uintptr_t)IOSurfaceGetBaseAddress(_surf), bp = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(_surf, (uint32_t)_plane);
    const size_t alloc = IOSurfaceGetAllocSize(_surf);
    const BOOL inAlloc = b0 && bp >= b0 && _i.h && bp - b0 <= alloc
        && (size_t)(_i.h - 1) <= (alloc - (bp - b0) - MIN(rowBytes, alloc - (bp - b0))) / (bpr ? bpr : 1)
        && rowBytes <= alloc - (bp - b0);
    if (_i.bpp && rowBytes <= surfaceBytes
        && IOSurfaceGetHeightOfPlane(_surf, (uint32_t)_plane) >= _i.h
        && bpr >= rowBytes && inAlloc) return YES;
    if (_i.bpp && !inAlloc) {
        static int saidAlloc; if (saidAlloc++ < 4) nvlog("G13 surface %p plane %lu NOT synced: %u rows of %zu B from plane offset %zu pass the surface's %zu-byte allocation",
            (void *)_surf, (unsigned long)_plane, _i.h, bpr, (size_t)(bp - b0), alloc);
        return NO;
    }
    static int said; if (said++ < 4) nvlog("G13 surface %p plane %lu NOT synced: image %ux%u bpp %u, surface bytesPerElement %zu — its pixels stay on one side",
        (void *)_surf, (unsigned long)_plane, _i.w, _i.h, _i.bpp, IOSurfaceGetBytesPerElementOfPlane(_surf, (uint32_t)_plane));
    return NO;
}
// IOSurface locking wires memory and updates its seed; it does not serialize
// this process's GPU readback and CPU import. Every wrapper of one plane must
// use the same monitor, including wrappers of shared family VRAM.
static id nvmtl_surface_sync(NVMTLTexture *t) {
    static char key;
    static NSMapTable *monitors;
    @synchronized ([NVMTLTexture class]) {
        id monitor = objc_getAssociatedObject(t, &key);
        if (!monitor) {
            if (!monitors) monitors = [NSMapTable strongToWeakObjectsMapTable];
            id surface = nvmtl_surface_key(IOSurfaceGetID(t->_surf), t->_plane);
            monitor = [monitors objectForKey:surface];
            if (!monitor) { monitor = [NSObject new]; [monitors setObject:monitor forKey:surface]; }
            objc_setAssociatedObject(t, &key, monitor, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return monitor;
    }
}
static void nvmtl_buffer_sync_in(NVMTLBuffer *b);
static void nvmtl_buffer_sync_out(NVMTLBuffer *b);
// The CPU's view of a buffer texture's bytes (NULL for a buffer the CPU cannot see) and a hash of its rows.
static const uint8_t *nvmtl_buftex_bytes(NVMTLTexture *r) {
    NVMTLBuffer *bb = r ? r->_backBuf : nil;
    if (!bb) return NULL;
    const uint8_t *p = (const uint8_t *)(bb->_hostSyncPtr ? bb->_hostSyncPtr : [bb contents]);
    return p ? p + r->_backOff : NULL;
}
static uint64_t nvmtl_buftex_hash(NVMTLTexture *r, const uint8_t *p) {
    uint64_t h = 1469598103934665603ull;
    const size_t row = (size_t)r->_i.w * (r->_i.bpp ? r->_i.bpp : 4);
    for (uint32_t y = 0; y < r->_i.h; y++) {
        const uint8_t *q = p + (size_t)y * r->_backBPR; size_t i = 0;
        for (; i + 8 <= row; i += 8) { uint64_t v; memcpy(&v, q + i, 8); h = (h ^ v) * 1099511628211ull; }
        for (; i < row; i++) h = (h ^ q[i]) * 1099511628211ull;
    }
    return h;
}
- (void)nvmtlSurfaceIn {
    NVMTLTexture *r = _parent ? _parent : self;
    if (r->_bufCopy) {   // refilled when the buffer's bytes differ from what the image last matched (no seed to compare)
        @synchronized (r) {
        const uint8_t *p = nvmtl_buftex_bytes(r);
        const uint64_t h = p ? nvmtl_buftex_hash(r, p) : 0;
        if (r->_bufHashed && (!p || h == r->_bufHash)) return;   // unchanged, or only the GPU can change it
        nvmtl_buffer_sync_in(r->_backBuf);   // a no-copy buffer whose pages were not imported is a copy: bring it up first
        if (nvmtl_vk_image_host_xfer(r->_q, &r->_i, &r->_backBuf->_b, r->_backOff, r->_backBPR, 1))
            { static int said; if (said++ < 4) nvlog("buffer texture copy: refill FAILED (%ux%u at offset %lu, bytesPerRow %lu)", r->_i.w, r->_i.h, (unsigned long)r->_backOff, (unsigned long)r->_backBPR); return; }
        r->_bufHash = h; r->_bufHashed = YES;
        }
        return;
    }
    if (!r->_surf || r->_hostOn) return;   // host-backed: the GPU reads the surface's own pages
    @synchronized (nvmtl_surface_sync(r)) {
    const uint32_t vgen = r->_vramOn ? 0 : nvmtl_vram_gen(r->_surf, r->_plane);
    if (r->_surfSynced && IOSurfaceGetSeed(r->_surf) == r->_surfSeed && (r->_vramOn || vgen == r->_surfGen)) return;
    if (![r nvmtlSurfaceCopyable]) return;
    { uint32_t now = IOSurfaceGetSeed(r->_surf);
      if (r->_vramOn && nvmtl_vram_tag_current(r->_surf, r->_plane, now)) {
          r->_surfSeed = now; r->_surfSynced = YES; g_surfin_skip++;
          static unsigned ns; if (ns++ < 6 || ns % 2000 == 0) nvlog("item 7: surface-in SKIPPED (shared VRAM current at seed %u): %llu skipped, %llu copied", now, g_surfin_skip, g_surfin_copy);
          return; } }
    uint32_t seed = 0;
    if (IOSurfaceLock(r->_surf, kIOSurfaceLockReadOnly, &seed) != kIOReturnSuccess) { nvlog("G13 surface-in: IOSurfaceLock FAILED"); return; }
    void *base = IOSurfaceGetBaseAddressOfPlane(r->_surf, (uint32_t)r->_plane);
    size_t row = IOSurfaceGetBytesPerRowOfPlane(r->_surf, (uint32_t)r->_plane);
    int rc = -1;
    if (r->_hostCopy && row == r->_hostRow) rc = nvmtl_vk_image_host_xfer(r->_q, &r->_i, &r->_hostBuf, 0, row, 1);
    if (rc && base && row) rc = nvmtl_vk_image_write(r->_q, &r->_i, base, row);
    if (!rc && r->_i.bpp == 4) { char tag[24]; snprintf(tag, sizeof tag, "in%u-", (unsigned)IOSurfaceGetID(r->_surf)); nvmtl_frame_dump(tag, base, row, r->_i.w, r->_i.h); }
    IOSurfaceUnlock(r->_surf, kIOSurfaceLockReadOnly, NULL);
    if (rc) { nvlog("G13 surface-in: upload FAILED (%ux%u) — retried at the next use", r->_i.w, r->_i.h); return; }
    r->_surfSeed = seed; r->_surfSynced = YES; r->_surfGen = vgen;
    g_surfin_copy++; if (r->_vramOn) nvmtl_vram_tag_set(r->_surf, r->_plane, seed);
    static unsigned n; if (n++ < 6 || n % 2000 == 0) nvlog("G13 surface-in #%u: %ux%u surface %p seed %u uploaded", n, r->_i.w, r->_i.h, (void *)r->_surf, seed);
    }
}
- (BOOL)nvmtlSurfaceOut { return [self nvmtlSurfaceOutDirtied:NO]; }
// A re-mark after the commit's (nvmtlSurfaceOutDirtied:) that found the accelerator lock taken is retried here, off the
// completion thread: a CPU lock that paged the surface off between the commit's two marks would otherwise leave its
// unfinished copy current until the surface is drawn again. Each retry is again a try that never waits for the lock,
// right after checking that the seed has not moved (a CPU write, or a newer commit marked it again): a mark that waited
// for the lock could land after a CPU write that came in meanwhile and make the older VRAM current over it. 50 tries,
// 2 ms apart; the texture then follows the seed the mark left.
static void nvmtl_surface_remark_later(NVMTLTexture *r, uint32_t seed) {
    static dispatch_queue_t queue; static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("nvmtl.surface-remark", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(queue, ^{
        int marked = 1;
        for (int i = 0; i < 50 && marked > 0; i++) {
            if (i) usleep(2000);
            if (IOSurfaceGetSeed(r->_surf) != seed) return;
            marked = nvmtl_vk_surface_dirty_try((uint32_t)IOSurfaceGetID(r->_surf), (uint32_t)r->_plane);
        }
        if (marked) return;
        @synchronized (nvmtl_surface_sync(r)) {
            if (r->_surfSeed != seed) return;
            const uint32_t now = IOSurfaceGetSeed(r->_surf);
            r->_surfSeed = now; r->_surfGen = nvmtl_vram_tag_bump(r->_surf, r->_plane, now);
        }
    });
}
// dirtied: the commit already marked this surface's shared VRAM newest in the kernel (WindowServer, with an accelerator
// whose page-off waits for the GPU). It is marked again in case a CPU lock paged it off since, but only if the accelerator
// lock is free: a page-off waiting for another surface's pending GPU write holds that lock until the write is released,
// by the same completion thread that would be blocked here. Taken, the commit's mark stands and the re-mark is retried
// off this thread (nvmtl_surface_remark_later).
- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied {
    NVMTLTexture *r = _parent ? _parent : self;
    if (r->_bufCopy) {   // the GPU drew into the stand-in: its buffer gets the pixels, and the hash what the CPU now sees
        @synchronized (r) {
        if (nvmtl_vk_image_host_xfer(r->_q, &r->_i, &r->_backBuf->_b, r->_backOff, r->_backBPR, 0)) {
            static int said; if (said++ < 4) nvlog("buffer texture copy: write-back FAILED (%ux%u at offset %lu)", r->_i.w, r->_i.h, (unsigned long)r->_backOff);
            return NO; }
        nvmtl_buffer_sync_out(r->_backBuf);
        const uint8_t *p = nvmtl_buftex_bytes(r);
        if (p) { r->_bufHash = nvmtl_buftex_hash(r, p); r->_bufHashed = YES; }
        }
        return YES;
    }
    if (!r->_surf || r->_hostOn) return YES;   // host-backed: the GPU wrote the surface's own pages
    @synchronized (nvmtl_surface_sync(r)) {
    if (![r nvmtlSurfaceCopyable]) { nvtrace("SURFOUT surf %u %ux%u NOT copyable", (unsigned)IOSurfaceGetID(r->_surf), r->_i.w, r->_i.h); return NO; }
    nvtrace("SURFOUT surf %u %ux%u vramOn %d t=%llu", (unsigned)IOSurfaceGetID(r->_surf), r->_i.w, r->_i.h, (int)r->_vramOn,
            (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000));
    const int marked = !r->_vramOn ? -1 : dirtied ? nvmtl_vk_surface_dirty_try((uint32_t)IOSurfaceGetID(r->_surf), (uint32_t)r->_plane)
                                                   : nvmtl_vk_surface_dirty((uint32_t)IOSurfaceGetID(r->_surf), (uint32_t)r->_plane);
    if (r->_vramOn && (dirtied || !marked)) {
        uint32_t seed = IOSurfaceGetSeed(r->_surf);
        r->_surfSeed = seed; r->_surfSynced = YES;
        r->_surfGen = nvmtl_vram_tag_bump(r->_surf, r->_plane, seed);
        r->_ssGeneration = r->_surfGen;   // the generation this committed write made current
        if (dirtied && marked > 0) nvmtl_surface_remark_later(r, seed);
        static unsigned nd; if (nd++ < 6 || nd % 5000 == 0) nvlog("surface-out -> dirty, no copy (%ux%u surface %u seed %u, #%u)", r->_i.w, r->_i.h, (unsigned)IOSurfaceGetID(r->_surf), seed, nd);
        return YES;
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    uint32_t lockopt = nvmtl_noseed() ? kIOSurfaceLockReadOnly : 0;
    if (IOSurfaceLock(r->_surf, lockopt, NULL) != kIOReturnSuccess) { nvlog("G13 surface-out: IOSurfaceLock FAILED"); return NO; }
    void *base = IOSurfaceGetBaseAddressOfPlane(r->_surf, (uint32_t)r->_plane);
    size_t row = IOSurfaceGetBytesPerRowOfPlane(r->_surf, (uint32_t)r->_plane);
    int rc = -1;
    if (r->_hostCopy && row == r->_hostRow) rc = nvmtl_vk_image_host_xfer(r->_q, &r->_i, &r->_hostBuf, 0, row, 0);
    if (rc && base && row) rc = nvmtl_vk_image_read(r->_q, &r->_i, base, row);
    if (!rc && r->_i.bpp == 4) { char tag[24]; snprintf(tag, sizeof tag, "out%u-", (unsigned)IOSurfaceGetID(r->_surf)); nvmtl_frame_dump(tag, base, row, r->_i.w, r->_i.h); }
    uint32_t seed = 0; IOReturn unlocked = IOSurfaceUnlock(r->_surf, lockopt, &seed); if (lockopt) seed = IOSurfaceGetSeed(r->_surf);
    if (rc || unlocked != kIOReturnSuccess) { nvlog("G13 surface-out: readback FAILED (%ux%u)", r->_i.w, r->_i.h); return NO; }
    r->_surfSeed = seed; r->_surfSynced = YES;
    r->_surfGen = r->_vramOn ? r->_surfGen : nvmtl_vram_gen(r->_surf, r->_plane);
    if (r->_vramOn && !lockopt) nvmtl_vram_tag_set(r->_surf, r->_plane, seed);
    static unsigned n; if (n++ < 6 || n % 2000 == 0) nvlog("G13 surface-out #%u: %ux%u surface %p seed %u, %.2f ms", n, r->_i.w, r->_i.h,
        (void *)r->_surf, seed, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6);
    return YES;
    }
}
- (NSUInteger)width  { return MAX(1u, [self nvi]->w >> _baseLevel); }
- (NSUInteger)height { return MAX(1u, [self nvi]->h >> _baseLevel); }
- (NSUInteger)depth  { nvk_image *i = [self nvi]; return i->mtl_type == 7 ? MAX(1u, i->layers >> _baseLevel) : 1; }
- (NSUInteger)mipmapLevelCount { if (_parent) return _mips ? _mips : 1; uint32_t m = [self nvi]->mips; return m ? m : 1; }
- (id<MTLTexture>)parentTexture { return _viewParent; }
- (id<MTLResource>)rootResource { return _viewParent ? (id<MTLResource>)_viewParent : (id<MTLResource>)_backBuf; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)t { return nvmtl_owner_check(t); }
- (NSUInteger)parentRelativeLevel { return _relativeLevel; }
- (NSUInteger)parentRelativeSlice { return _relativeSlice; }
- (NSUInteger)arrayLength { uint32_t l = _parent ? _viewSlices : ([self nvi]->layers ?: 1), t = (uint32_t)[self textureType]; return t == 6 ? l / 6 : (t == 1 || t == 3 || t == 8) ? l : 1; }
- (NSUInteger)sampleCount { return [self nvi]->samples > 1 ? [self nvi]->samples : 1; }
- (MTLTextureType)textureType { return (MTLTextureType)(_parent ? _viewType : [self nvi]->mtl_type); }
- (MTLPixelFormat)pixelFormat { return _fmt ? _fmt : MTLPixelFormatRGBA8Unorm; }
- (IOSurfaceRef)iosurface { return _shareable ? NULL : _surf; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (MTLStorageMode)storageMode { NVMTLTexture *r = (_parent && !_ownDesc) ? _parent : self; if (r->_shareable) return MTLStorageModePrivate;
    NVMTLHeap *hp = r->_heap ? r->_heap : r->_subHeap; return hp ? hp->_storage : (MTLStorageMode)((r->_ropt >> MTLResourceStorageModeShift) & 0xF); }
- (BOOL)isFramebufferOnly { NVMTLTexture *r = (_parent && !_ownDesc) ? _parent : self; return r->_fbo; }
- (BOOL)isDrawable { return _drawable || (!_ownDesc && _parent && _parent->_drawable); }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (MTLCPUCacheMode)cpuCacheMode { NVMTLTexture *r = (_parent && !_ownDesc) ? _parent : self; return nvmtl_res_cache(r->_heap ? r->_heap : r->_subHeap, r->_ropt); }
- (MTLHazardTrackingMode)hazardTrackingMode { NVMTLTexture *r = (_parent && !_ownDesc) ? _parent : self; return nvmtl_res_hazard(r->_heap ? r->_heap : r->_subHeap, r->_ropt); }
- (MTLResourceOptions)resourceOptions { return ((MTLResourceOptions)[self storageMode] << MTLResourceStorageModeShift) | (MTLResourceOptions)[self cpuCacheMode]
                                            | ((MTLResourceOptions)[self hazardTrackingMode] << MTLResourceHazardTrackingModeShift); }
- (BOOL)isAliasable { @synchronized (self) { return _aliased; } }
- (void)makeAliasable {
    NVMTLHeap *h = nil; NSUInteger c = 0, o = 0; BOOL p = NO;
    @synchronized (self) {
        if (_strictHeapAllocId) {
            nvlog("makeAliasable: strict heap aliasing is unsupported");
            return;
        }
        if (!_subHeap || _aliased) return;
        h = _subHeap; c = _subCharge; _subCharge = 0; _aliased = YES;
        p = _subPlaced; o = _heapOffset; _subPlaced = NO;
    }
    if (c) { if (p) [h nvmtlGiveRange:o length:c]; [h nvmtlReleaseSubAllocation:c]; }
}
- (MTLTextureUsage)usage { if (_ownDesc) return _usage ? (MTLTextureUsage)_usage : MTLTextureUsageShaderRead;
    if (_usage) return (MTLTextureUsage)_usage; if (_parent) return [_parent usage]; return MTLTextureUsageShaderRead; }
- (id<MTLBuffer>)buffer { return _backBuf ? _backBuf : _parent ? [_parent buffer] : nil; }
- (NSUInteger)bufferOffset { return _backBuf ? _backOff : _parent ? [_parent bufferOffset] : 0; }
- (NSUInteger)bufferBytesPerRow { return _backBuf ? _backBPR : _parent ? [_parent bufferBytesPerRow] : 0; }
- (BOOL)isShareable { return _parent ? NO : _shareable; }
- (MTLTextureSwizzleChannels)swizzle { return _hasSwz ? _swz : MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha); }
- (BOOL)isSparse { NVMTLTexture *r = _parent ? _parent : self; return (r->_heap && r->_heap->_type == MTLHeapTypeSparse) || (r->_subHeap && r->_subHeap->_type == MTLHeapTypeSparse); }
- (uint32_t)swizzleKey { MTLTextureSwizzleChannels c = [self swizzle]; return (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s {
    if (_parent || _viewParent || _backBuf || _heap || _subHeap) return MTLPurgeableStateNonVolatile;
    MTLPurgeableState prev = nvmtl_purge(&_purge, s);
    nvmtl_purge_track(self, s);
    if (s == MTLPurgeableStateNonVolatile) {
        int one = 1;
        if (__atomic_compare_exchange_n(&_rstate, &one, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            int r = __atomic_load_n(&_resRefs, __ATOMIC_ACQUIRE) ? 1 : nvmtl_vk_image_reback(&_i, 0, _fmt == MTLPixelFormatA8Unorm);
            nvlog("residency (res1): a purged %ux%u texture was made NonVolatile -> %s", _i.w, _i.h,
                  r == 0 ? "paged back onto the card" : r == 1 ? "stays in system memory (the wall or a command buffer said no)" : "rebuild FAILED - stays in system memory");
            __atomic_store_n(&_rstate, 0, __ATOMIC_RELEASE);
        }
    }
    return prev;
}
- (void)addDebugMarker:(NSString *)m range:(NSRange)r {}
- (void)removeAllDebugMarkers {}
- (id)newSharedTextureHandle {
    if (_parent || !_shareable || !_surf) return nil;
    if (![MTLSharedTextureHandle instancesRespondToSelector:@selector(initWithIOSurface:label:)]) {
        static int said; if (!said++) nvlog("newSharedTextureHandle: MTLSharedTextureHandle has no -initWithIOSurface:label: on this OS - nil (apps1)");
        return nil; }
    MTLSharedTextureHandle *h = [[MTLSharedTextureHandle alloc] initWithIOSurface:_surf label:_label];
    if (!h) { static int said; if (said++ < 4) nvlog("newSharedTextureHandle: Metal refused surface %u (its kMetalRegistryID names no live device) - nil (apps1)",
                                                   IOSurfaceGetID(_surf)); }
    return h;
}
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)d {
    return nil; }
// An app's region, level and slice are 64-bit; the copy path below takes 32-bit. A value that does not fit
// describes no texture, and narrowing it produces a DIFFERENT region that then passes every bounds check that
// follows: an origin of 2^32 reads as 0, so the copy lands at the start of the texture instead of being
// refused. The texture-buffer paths also add origin and width together, which wraps for an origin near 2^64
// and would memcpy far outside the buffer. Apple raises an exception on a region like this; refuse it here,
// before anything is narrowed.
static BOOL nvmtl_region_fits(MTLRegion r, NSUInteger level, NSUInteger slice) {
    return r.origin.x <= UINT32_MAX && r.origin.y <= UINT32_MAX && r.origin.z <= UINT32_MAX
        && r.size.width <= UINT32_MAX && r.size.height <= UINT32_MAX && r.size.depth <= UINT32_MAX
        && level <= UINT32_MAX && slice <= UINT32_MAX;
}
- (void)strictCopyRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice
                 source:(const void *)source destination:(void *)destination
                    row:(NSUInteger)row image:(NSUInteger)image {
    const BOOL volume = _i.mtl_type == MTLTextureType3D;
    const BOOL array = _i.mtl_type == MTLTextureType1DArray || _i.mtl_type == MTLTextureType2DArray ||
                       _i.mtl_type == MTLTextureTypeCube;
    const BOOL oneD = _i.mtl_type == MTLTextureType1D || _i.mtl_type == MTLTextureType1DArray;
    const NSUInteger planes = array || volume ? _i.layers : 1u;
    const NSUInteger plane = volume ? region.origin.z : slice;
    const NSUInteger count = region.size.depth;
    if ((!source && !destination) || level != 0u || !nvmtl_region_fits(region, level, slice) ||
        !region.size.width || !region.size.height || !count ||
        region.origin.x > _i.w || region.size.width > _i.w - region.origin.x ||
        region.origin.y > _i.h || region.size.height > _i.h - region.origin.y ||
        (volume ? slice != 0u : (region.origin.z != 0u || count != 1u)) ||
        plane >= planes || count > planes - plane) {
        nvlog("strict texture copy: invalid region, mip level or slice");
        return;
    }

    const NSUInteger bpp = _i.bpp;
    const NSUInteger rowBytes = region.size.width * bpp;
    if (oneD && row == 0u) row = rowBytes;
    NSUInteger imageBytes, lastImage, lastEnd;
    if (row < rowBytes || __builtin_mul_overflow(row, region.size.height, &imageBytes)) {
        nvlog("strict texture copy: invalid bytesPerRow");
        return;
    }
    if (image == 0u) image = imageBytes;
    if (image < imageBytes || __builtin_mul_overflow(count - 1u, image, &lastImage) ||
        __builtin_add_overflow(lastImage, imageBytes, &lastEnd)) {
        nvlog("strict texture copy: invalid bytesPerImage");
        return;
    }

    void *base = _strictMem;
    const IOSurfaceLockOptions lock = source ? 0 : kIOSurfaceLockReadOnly;
    if (_surf) {
        if (IOSurfaceLock(_surf, lock, NULL) != kIOReturnSuccess) {
            nvlog("strict texture copy: IOSurface lock failed");
            return;
        }
        base = nvmtl_strict_texture_host_address(self);
    }
    if (!base) {
        if (_surf) IOSurfaceUnlock(_surf, lock, NULL);
        nvlog("strict texture copy: no CPU address");
        return;
    }

    const NSUInteger x = region.origin.x * bpp;
    for (NSUInteger zz = 0; zz < count; zz++) {
        const NSUInteger planeOffset = (plane + zz) * _strictSlicePitch;
        for (NSUInteger yy = 0; yy < region.size.height; yy++) {
            const NSUInteger hostOffset = zz * image + yy * row;
            if (source)
                memcpy((uint8_t *)base + (region.origin.y + yy) * _strictPitch + planeOffset + x,
                       (const uint8_t *)source + hostOffset, rowBytes);
            else
                memcpy((uint8_t *)destination + hostOffset,
                       (const uint8_t *)base + (region.origin.y + yy) * _strictPitch + planeOffset + x, rowBytes);
        }
    }
    if (_surf) IOSurfaceUnlock(_surf, lock, NULL);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    if ((_strictPitch || _strictResource) && self.storageMode == MTLStorageModePrivate) {
        nvlog("getBytes: CPU access to a strict private texture is refused");
        return;
    }
    if (_strictPitch) {
        [self getBytes:bytes bytesPerRow:row bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
        return;
    }
    if (!nvmtl_region_fits(region, level, 0)) { nvlog("getBytes: the region does not fit the copy path — REFUSED"); return; }
    if (level >= [self mipmapLevelCount]) { nvlog("getBytes: mip level %lu — this texture has %lu", (unsigned long)level, (unsigned long)[self mipmapLevelCount]); return; }
    NVMTLTexture *nbRoot = _parent ? _parent : self;
    void *nb = (nbRoot->_backBuf && nbRoot->_backBuf->_nativeBuf) ? nbRoot->_backBuf->_nativeBuf : NULL;
    if (nb) nvmtl_vk_native_buf_before_radv(nb);
    [self nvmtlSurfaceIn];
    nvmtl_census("getBytes", (uint32_t)region.size.width, (uint32_t)region.size.height, _surf != NULL);
    if (nvmtl_vk_image_read_region_level_layer(_q, [self nvi], (uint8_t *)bytes, row, (uint32_t)region.origin.x, (uint32_t)region.origin.y,
                                               (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)level + _baseLevel, _baseSlice))
        nvlog("texture getBytes: readback FAILED");
    if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)img
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if ((_strictPitch || _strictResource) && self.storageMode == MTLStorageModePrivate) {
        nvlog("getBytes:slice: CPU access to a strict private texture is refused");
        return;
    }
    if (_strictPitch) {
        [self strictCopyRegion:region level:level slice:slice source:NULL destination:bytes row:row image:img];
        return;
    }
    if (!nvmtl_region_fits(region, level, slice)) { nvlog("getBytes:slice: the region does not fit the copy path — REFUSED"); return; }
    if (_tbView) {
        uint8_t *src = (uint8_t *)[(id<MTLBuffer>)_backBuf contents];
        if (!src || region.origin.x > _i.w || region.size.width > _i.w - region.origin.x) { nvlog("getBytes: texture buffer is not CPU-visible or the region is outside it"); return; }
        memcpy(bytes, src + _backOff + region.origin.x * _i.bpp, region.size.width * _i.bpp); return; }
    if (level >= [self mipmapLevelCount]) { nvlog("getBytes: mip level %lu — this texture has %lu", (unsigned long)level, (unsigned long)[self mipmapLevelCount]); return; }
    NVMTLTexture *nbRoot = _parent ? _parent : self;
    void *nb = (nbRoot->_backBuf && nbRoot->_backBuf->_nativeBuf) ? nbRoot->_backBuf->_nativeBuf : NULL;
    if (nb) nvmtl_vk_native_buf_before_radv(nb);
    [self nvmtlSurfaceIn];
    nvk_image *im = [self nvi]; BOOL vol = im->mtl_type == 7; NSUInteger nz = vol ? (region.size.depth ? region.size.depth : 1) : 1;
    NSUInteger per = img ? img : row * region.size.height; int rc = 0;
    for (NSUInteger zi = 0; zi < nz && !rc; zi++)
        rc = nvmtl_vk_image_read_region_level_layer(_q, im, (uint8_t *)bytes + zi * per, row, (uint32_t)region.origin.x, (uint32_t)region.origin.y,
                                                    (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)level + _baseLevel, (uint32_t)(vol ? region.origin.z + zi : slice + _baseSlice));
    if (rc) nvlog("texture getBytes:slice: readback FAILED");
    if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
}
// CoreAnimation uploads only level 0 of the mipmapped texture it draws a Dock badge digit into and samples it trilinear,
// so the levels nobody wrote need filling; a write to a higher level or generateMipmaps sets _mipsWritten and ends that.
static void nvmtl_mip_autofill(NVMTLTexture *t, const void *bytes, size_t row, MTLRegion region, NSUInteger level) {
    NVMTLTexture *r = t->_parent ?: t;
    if (level + t->_baseLevel > 0) { r->_mipsWritten = YES; return; }
    NSUInteger mips = t.mipmapLevelCount; if (mips <= 1 || r->_mipsWritten || t->_parent || !bytes || !row) return;
    nvk_image *im = [t nvi]; if (!im) return; uint32_t w = im->w, h = im->h;
    if (im->mtl_type != 2 || im->bw > 1 || (im->layers ? im->layers : 1) > 1 || w > 2048 || h > 2048) return;
    if (region.origin.x || region.origin.y || region.size.width != w || region.size.height != h) return;
    unsigned bpp; switch (t.pixelFormat) {
        case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB: bpp = 1; break;
        case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: bpp = 2; break;
        case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: bpp = 4; break;
        default: return; }
    if (bpp != im->bpp) return;
    size_t cap = (size_t)((w + 1) / 2) * ((h + 1) / 2) * bpp; uint8_t *cur = malloc(cap), *nxt = malloc(cap);
    if (!cur || !nxt) { free(cur); free(nxt); return; }
    const uint8_t *src = bytes; size_t srow = row; uint32_t sw = w, sh = h;
    for (NSUInteger l = 1; l < mips; l++) {
        uint32_t dw = sw > 1 ? sw / 2 : 1, dh = sh > 1 ? sh / 2 : 1;
        for (uint32_t y = 0; y < dh; y++) for (uint32_t x = 0; x < dw; x++) {
            uint32_t x0 = 2 * x, x1 = 2 * x + 1 < sw ? 2 * x + 1 : x0, y0 = 2 * y, y1 = 2 * y + 1 < sh ? 2 * y + 1 : y0;
            const uint8_t *p00 = src + (size_t)y0 * srow + (size_t)x0 * bpp, *p01 = src + (size_t)y0 * srow + (size_t)x1 * bpp;
            const uint8_t *p10 = src + (size_t)y1 * srow + (size_t)x0 * bpp, *p11 = src + (size_t)y1 * srow + (size_t)x1 * bpp;
            uint8_t *d = nxt + ((size_t)y * dw + x) * bpp;
            for (unsigned c = 0; c < bpp; c++) d[c] = (uint8_t)((p00[c] + p01[c] + p10[c] + p11[c] + 2) / 4); }
        if (nvmtl_vk_image_write_region_level_layer(t->_q, im, nxt, (size_t)dw * bpp, 0, 0, dw, dh, (uint32_t)l, t->_baseSlice)) break;
        uint8_t *tmp = cur; cur = nxt; nxt = tmp; src = cur; srow = (size_t)dw * bpp; sw = dw; sh = dh;
    }
    free(cur); free(nxt);
}
/* Wave 17 integration (Item 269): CPU upload of a region into a linear VMID-B _g2NativeBuf plane (2D color or
 * linear 2D-array, slice_stride = pitch * height). The existing RADV VkImage upload still runs for the RADV
 * fallback path; this copies the same bytes into the VMID-B host map so the native G2 sampler reads valid pixel
 * data, then marks A/B coherent (BOTH_CLEAN) without latching a spurious RADV-boundary desync. Only level 0 /
 * in-bounds linear geometry is handled; anything else returns 0 and leaves the VkImage upload authoritative. */
static int nvmtl_g2_native_buf_upload_region(NVMTLTexture *root, uint32_t level, uint32_t slice,
                                             MTLRegion region, const void *bytes,
                                             size_t bytes_per_row, int full_plane)
{
    if (!root || !bytes) return 0;
    if (!root->_g2NativeBuf || root->_g2NativeSize == 0ull || root->_g2NativePitch == 0u) return 0;
    if (level != 0u) return 0;
    nvk_image *im = [root nvi];
    if (!im) return 0;
    const uint32_t iw = im->w, ih = im->h;
    const uint32_t bpp = im->bpp ? im->bpp : 4u;
    const uint32_t pitch = root->_g2NativePitch;
    const uint32_t layers = im->layers ? im->layers : 1u;
    const uint32_t x = (uint32_t)region.origin.x, y = (uint32_t)region.origin.y;
    const uint32_t w = (uint32_t)region.size.width, h = (uint32_t)region.size.height;
    if (w == 0u || h == 0u) return 0;
    if (x > iw || w > iw - x || y > ih || h > ih - y) return 0;
    if (bytes_per_row < (size_t)w * (size_t)bpp) return 0;
    if ((uint64_t)pitch < (uint64_t)iw * (uint64_t)bpp) return 0;
    if (slice >= layers) return 0;
    const uint64_t slice_stride = (layers > 1u)
        ? (root->_g2NativeSliceStride ? (uint64_t)root->_g2NativeSliceStride
                                      : (uint64_t)pitch * (uint64_t)ih)
        : (uint64_t)pitch * (uint64_t)ih;
    if (slice_stride == 0ull || slice_stride > (uint64_t)root->_g2NativeSize) return 0;
    const uint64_t base = (uint64_t)slice * slice_stride;
    const uint64_t row_off = (uint64_t)(y + h - 1u) * (uint64_t)pitch + (uint64_t)x * (uint64_t)bpp;
    if (row_off > UINT64_MAX - (uint64_t)w * (uint64_t)bpp) return 0;
    if (base > UINT64_MAX - row_off - (uint64_t)w * (uint64_t)bpp) return 0;
    if (base + row_off + (uint64_t)w * (uint64_t)bpp > root->_g2NativeSize) return 0;
    uint8_t *dst = (uint8_t *)nvmtl_vk_native_buf_host(root->_g2NativeBuf);
    if (!dst) return 0;
    for (uint32_t r = 0u; r < h; r++) {
        memcpy(dst + base + (uint64_t)(y + r) * (uint64_t)pitch + (uint64_t)x * (uint64_t)bpp,
               (const uint8_t *)bytes + (size_t)r * bytes_per_row, (size_t)w * (size_t)bpp);
    }
    /* Wave 18C W18C-NM3 (Item 273): only a positively proved full-plane upload (level 0, origin (0,0,0),
     * full width x height, every layer) clears a sticky RADV desync latch; partial uploads stay fail-closed. */
    nvmtl_vk_native_buf_mark_cpu_upload_ex(root->_g2NativeBuf, full_plane);
    return 1;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
    if ((_strictPitch || _strictResource) && self.storageMode == MTLStorageModePrivate) {
        nvlog("replaceRegion: CPU access to a strict private texture is refused");
        return;
    }
    if (_strictPitch) {
        [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:0];
        return;
    }
    if (!nvmtl_region_fits(region, level, 0)) { nvlog("replaceRegion: the region does not fit the copy path — REFUSED"); return; }
    if (level >= [self mipmapLevelCount]) { nvlog("replaceRegion: mip level %lu — this texture has %lu", (unsigned long)level, (unsigned long)[self mipmapLevelCount]); return; }
    if (region.size.depth > 1 || region.origin.z) { [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:row * region.size.height]; return; }
    { int was = nvtrace_scope([self nvi]->w, [self nvi]->h);
      if (nvmtl_trace_on()) { unsigned nz, nn; size_t valid = (size_t)region.size.width * [self nvi]->bpp; if (row && valid > row) valid = row;
        nvmtl_nonzero(bytes, row, valid, (uint32_t)region.size.height, &nz, &nn);
        nvtrace("REPLACE %lux%lu at %lu,%lu level %lu row %lu -> tex %ux%u surf %u | nonzero %u/%u sampled bytes", (unsigned long)region.size.width,
            (unsigned long)region.size.height, (unsigned long)region.origin.x, (unsigned long)region.origin.y, (unsigned long)level, (unsigned long)row,
            [self nvi]->w, [self nvi]->h, nvmtl_surf_id(self), nz, nn); }
      g_trace_mute = was; }
    NVMTLTexture *nbRoot = _parent ? _parent : self;
    void *nb = (nbRoot->_backBuf && nbRoot->_backBuf->_nativeBuf) ? nbRoot->_backBuf->_nativeBuf : NULL;
    if (nb) nvmtl_vk_native_buf_before_radv(nb);
    if (!bytes || row < (size_t)_i.w * (_i.bpp ? _i.bpp : 4) || !nvmtl_surface_full_overwrite(self, region, level, 0)) [self nvmtlSurfaceIn];
    if (nvmtl_vk_image_write_region_level_layer(_q, [self nvi], (const uint8_t *)bytes, row, (uint32_t)region.origin.x, (uint32_t)region.origin.y,
                                                (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)level + _baseLevel, _baseSlice)) {
        nvlog("replaceRegion: upload FAILED");
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
    } else {
        [self nvmtlSurfaceOut]; nvmtl_mip_autofill(self, bytes, row, region, level);
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 1);
        else if (bytes) {
            /* Wave 18C W18C-NM3 (Item 273): only a level-0, origin (0,0,0), full width x height upload covering
             * every layer may clear a sticky RADV desync latch; partial uploads pass full_plane = 0. */
            nvk_image *upl_im = [self nvi];
            const uint32_t upl_layers = (upl_im && upl_im->layers) ? upl_im->layers : 1u;
            const int upl_full = (upl_im && upl_im->mtl_type != 7u &&
                                  level == 0 && _baseLevel == 0u && _baseSlice == 0u &&
                                  region.origin.x == 0 && region.origin.y == 0 && region.origin.z == 0 &&
                                  (uint32_t)region.size.width == upl_im->w &&
                                  (uint32_t)region.size.height == upl_im->h &&
                                  upl_layers <= 1u) ? 1 : 0;
            (void)nvmtl_g2_native_buf_upload_region(nbRoot, (uint32_t)level + _baseLevel, _baseSlice,
                                                    region, bytes, row, upl_full);
        }
    }
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)img {
    if ((_strictPitch || _strictResource) && self.storageMode == MTLStorageModePrivate) {
        nvlog("replaceRegion:slice: CPU access to a strict private texture is refused");
        return;
    }
    if (_strictPitch) {
        [self strictCopyRegion:region level:level slice:slice source:bytes destination:NULL row:row image:img];
        return;
    }
    if (!nvmtl_region_fits(region, level, slice)) { nvlog("replaceRegion:slice: the region does not fit the copy path — REFUSED"); return; }
    if (_tbView) {
        id<MTLBuffer> bb = (id<MTLBuffer>)_backBuf; uint8_t *dst = (uint8_t *)[bb contents];
        if (!dst || region.origin.x > _i.w || region.size.width > _i.w - region.origin.x) { nvlog("replaceRegion: texture buffer is not CPU-visible or the region is outside it"); return; }
        const NSUInteger at = _backOff + region.origin.x * _i.bpp, len = region.size.width * _i.bpp; memcpy(dst + at, bytes, len);
        if (bb.storageMode == MTLStorageModeManaged) [bb didModifyRange:NSMakeRange(at, len)];
        return; }
    if (level >= [self mipmapLevelCount]) { nvlog("replaceRegion: mip level %lu — this texture has %lu", (unsigned long)level, (unsigned long)[self mipmapLevelCount]); return; }
    NVMTLTexture *nbRoot = _parent ? _parent : self;
    void *nb = (nbRoot->_backBuf && nbRoot->_backBuf->_nativeBuf) ? nbRoot->_backBuf->_nativeBuf : NULL;
    if (nb) nvmtl_vk_native_buf_before_radv(nb);
    if (!bytes || row < (size_t)_i.w * (_i.bpp ? _i.bpp : 4) || !nvmtl_surface_full_overwrite(self, region, level, slice)) [self nvmtlSurfaceIn];
    nvk_image *im = [self nvi]; BOOL vol = im->mtl_type == 7;
    /* Wave 18C W18C-NM2 (Item 273): 2DArray multi-slice CPU upload. A 2DArray (MTLTextureType2DArray,
     * mtl_type == 3) region with depth > 1 uploads every slice slice..slice+depth-1 (bounded by
     * arrayLength) using bytesPerImage (defaulting to bytesPerRow * height per Metal spec), mirroring the
     * exact same slices into the linear _g2NativeBuf plane. Non-3D/non-2DArray depth/z remains refused. */
    const BOOL arr2d = im->mtl_type == 3;
    NSUInteger nz = 1;
    if (vol) nz = region.size.depth ? region.size.depth : 1;
    else if (arr2d && region.size.depth > 1) nz = region.size.depth;
    else if (region.size.depth > 1 || region.origin.z) {
        nvlog("replaceRegion:slice: depth %lu@z%lu on a non-3D texture — REFUSED", (unsigned long)region.size.depth, (unsigned long)region.origin.z);
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
        return;
    }
    NSUInteger start = 0;
    if (vol) start = region.origin.z;
    else if (arr2d) start = slice + region.origin.z;
    const NSUInteger arr_len = arr2d ? (NSUInteger)[self arrayLength] : 1u;
    if (arr2d) {
        if (nz == 0 || start > arr_len || nz > arr_len - start) {
            nvlog("replaceRegion:slice: array slice range %lu+%lu exceeds arrayLength %lu — REFUSED",
                  (unsigned long)start, (unsigned long)nz, (unsigned long)arr_len);
            if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
            return;
        }
    }
    /* Wave 18C W18C-NM3 (Item 273): full-plane CPU upload proof (level 0, origin (0,0,0), full root
     * width x height, covering every layer). Single-layer 2D requires slice == 0; a 2DArray requires
     * depth == arrayLength starting at slice 0. Partial uploads and 3D volumes stay fail-closed. */
    const uint32_t root_layers = im->layers ? im->layers : 1u;
    const int full_geom = (!vol && level == 0 && _baseLevel == 0u && _baseSlice == 0u &&
                           region.origin.x == 0 && region.origin.y == 0 && region.origin.z == 0 &&
                           (uint32_t)region.size.width == im->w && (uint32_t)region.size.height == im->h);
    const int covered_all_layers = arr2d
        ? (slice == 0 && region.origin.z == 0 && start == 0 && arr_len > 0 && nz == arr_len)
        : (root_layers <= 1u && slice == 0);
    const int full_plane = (full_geom && covered_all_layers) ? 1 : 0;
    NSUInteger per = img;
    if (!per) {
        if (__builtin_mul_overflow(row, region.size.height, &per)) {
            nvlog("replaceRegion:slice: bytesPerImage overflow — REFUSED");
            if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
            return;
        }
    }
    if (nz > 1 && per > NSUIntegerMax / nz) {
        nvlog("replaceRegion:slice: bytesPerImage * depth overflow — REFUSED");
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
        return;
    }
    int rc = 0;
    for (NSUInteger zi = 0; zi < nz && !rc; zi++) {
        const uint32_t layer = (uint32_t)(vol ? region.origin.z + zi
                                              : (arr2d ? start + zi + _baseSlice : slice + _baseSlice));
        rc = nvmtl_vk_image_write_region_level_layer(_q, im, (const uint8_t *)bytes + zi * per, row,
                                                     (uint32_t)region.origin.x, (uint32_t)region.origin.y,
                                                     (uint32_t)region.size.width, (uint32_t)region.size.height,
                                                     (uint32_t)level + _baseLevel, layer);
    }
    if (rc) {
        nvlog("replaceRegion:slice: upload FAILED");
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);
    } else {
        [self nvmtlSurfaceOut]; if (!vol) nvmtl_mip_autofill(self, bytes, row, region, level);
        if (nb) nvmtl_vk_native_buf_after_radv(nb, 1);
        else if (bytes && !vol) {
            int upload_ok = 1;
            for (NSUInteger zi = 0; zi < nz; zi++) {
                const MTLRegion slice_region = MTLRegionMake2D(region.origin.x, region.origin.y,
                                                               region.size.width, region.size.height);
                const uint32_t dst_slice = (uint32_t)((arr2d ? start + zi : slice) + _baseSlice);
                /* Claim full_plane only on the final slice of a complete full-plane upload; if any slice
                 * upload failed, the partial/failed result must not clear a sticky desync latch. */
                const int slice_full = (full_plane && upload_ok && zi + 1u == nz) ? 1 : 0;
                if (!nvmtl_g2_native_buf_upload_region(nbRoot, (uint32_t)level + _baseLevel, dst_slice,
                                                       slice_region, (const uint8_t *)bytes + zi * per, row,
                                                       slice_full))
                    upload_ok = 0;
            }
        }
    }
}
// A view of a texture buffer is another texel-buffer view of the same bytes. Apple's GL asks for one whenever a buffer
// texture is sampled through a sampler of another type (Minecraft 26's R8Sint/R32Float buffer textures), every draw
// until it gets one.
static NVMTLTexture *nvmtl_texbuf_view(NVMTLTexture *t, MTLPixelFormat f) {
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (!t->_backBuf || nvmtl_pixfmt_public(f, &vkf, &bpp, &a8) || a8 || !bpp || !t->_backBPR || t->_backBPR % bpp) {
        nvlog("newTextureView: texture-buffer view as format %lu is not carried -> nil", (unsigned long)f); return nil; }
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:f width:t->_backBPR / bpp
                                                                            resourceOptions:[t->_backBuf resourceOptions] usage:t->_usage];
    return nvmtl_texbuf_make(t->_backBuf, d, t->_backOff);
}
- (id<MTLTexture>)nvmtlViewWithFormat:(MTLPixelFormat)f levels:(NSRange)levels {
    if (!levels.length || levels.location >= self.mipmapLevelCount || levels.length > self.mipmapLevelCount - levels.location) return nil;
    if ([self nvi]->mtl_type == 9) return nvmtl_texbuf_view(self, f);
    NVMTLTexture *v = [NVMTLTexture new];
    { NVMTLTexture *vp_ = _parent ? _parent : self; __atomic_fetch_add(&vp_->_nviews, 1, __ATOMIC_ACQ_REL); }  v->_parent = _parent ? _parent : self; v->_usage = [self usage];
    v->_q = _q; v->_fmt = f; v->_surf = _surf; v->_plane = _plane;
    v->_mips = (uint32_t)levels.length;
    v->_viewParent = self; v->_relativeLevel = (uint32_t)levels.location;
    v->_viewType = (uint32_t)self.textureType;
    v->_viewSlices = _parent ? _viewSlices : (v->_viewType == 7 ? 1 : ([self nvi]->layers ?: 1));
    v->_baseSlice = _baseSlice; v->_baseLevel = _baseLevel + (uint32_t)levels.location;
    v->_viewGen = (v->_parent ?: self)->_iGen;   // start in sync with the root image the handles were built against
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    extern int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect);
    uint32_t dvk = 0, dasp = 0;
    if (nvmtl_depthfmt_public(f, &dvk, &dasp) == 0) {
        if (nvmtl_vk_image_view_create_range_aspect([v nvi], dvk, 0, dasp, v->_baseLevel, v->_mips, v->_baseSlice, v->_viewSlices, v->_viewType, &v->_ownView)) { nvlog("newTextureView: depth/stencil view FAILED (format %lu)", (unsigned long)f); return nil; }
        v->_stex = NO;
        nvlog("newTextureView: depth/stencil view format %lu aspect %u -> %p", (unsigned long)f, dasp, (__bridge void *)v);
        return v;
    }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(f, &vkf, &bpp, &a8)) return nil;
    if (vkf != [v nvi]->fmt && bpp != [v nvi]->bpp) {
        nvlog("newTextureView: pixel format %lu is %u B per element, its texture's is %u B - nil", (unsigned long)f, bpp, [v nvi]->bpp); return nil; }
    if (nvmtl_vk_image_view_create_range([v nvi], vkf, a8, v->_baseLevel, v->_mips, v->_baseSlice, v->_viewSlices, v->_viewType, &v->_ownView)) {
        nvlog("newTextureView: view create FAILED"); return nil;
    }
    {
        nvk_image *bi = [v nvi];
        const int directSt = (!a8 && bi->storage) ? nvmtl_vk_format_is_storage(vkf) : 0;
        const uint32_t srgbTwin = (!directSt && !a8 && bi->storage) ? nvmtl_srgb_linear_twin(vkf) : 0u;
        const int twinSt = srgbTwin ? nvmtl_vk_format_is_storage(srgbTwin) : 0;
        int canStore = 0, needSep = 0; uint32_t stFmt = 0u;
        nvmtl_srgb_subview_storage_plan(vkf, a8, bi->storage != 0,
            (bi->vkflags & NVMTL_VK_IMG_CREATE_MUTABLE_BIT) != 0, bi->vpair, bi->fmt,
            directSt, twinSt, &canStore, &needSep, &stFmt);
        if (canStore && needSep && stFmt) {
            if (nvmtl_vk_image_view_create_range(bi, stFmt, 0, v->_baseLevel, v->_mips, v->_baseSlice, v->_viewSlices, v->_viewType, &v->_ownStorageView) == 0) {
                v->_stex = YES;
            } else {
                v->_stex = NO;
            }
        } else {
            v->_stex = canStore != 0;
        }
    }
    return v;
}
int nvmtl_vk_cmd_attachment_view_fmt(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t vkfmt, int a8,
                                     void **out, uint32_t *w, uint32_t *h);
static uint32_t nvmtl_tex_attach_vkfmt(NVMTLTexture *t, int *a8) {
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    uint32_t vk = 0, bpp = 0; *a8 = 0;
    if (!t->_fmt || nvmtl_pixfmt_public(t->_fmt, &vk, &bpp, a8)) { *a8 = 0; return 0; }
    return vk;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f {
    if (nvmtl_air_native_only()) {
        NSUInteger slices = self.textureType == MTLTextureTypeCube ? 6u : self.arrayLength;
        return [self newTextureViewWithPixelFormat:f textureType:self.textureType
            levels:NSMakeRange(0, 1) slices:NSMakeRange(0, slices)];
    }
    return [self nvmtlViewWithFormat:f levels:NSMakeRange(0, [self mipmapLevelCount])];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:(MTLTextureType)tt
                                         levels:(NSRange)levels slices:(NSRange)slices {
    if (nvmtl_air_native_only()) {
        const MTLTextureType sourceType = self.textureType;
        const BOOL array = sourceType == MTLTextureType1DArray || sourceType == MTLTextureType2DArray;
        const BOOL cube = sourceType == MTLTextureTypeCube;
        const NSUInteger available = array ? self.arrayLength : cube ? 6u : 1u;
        const BOOL compatible = tt == sourceType || (slices.length == 1u &&
            (((sourceType == MTLTextureType2DArray || cube) && tt == MTLTextureType2D) ||
             (sourceType == MTLTextureType1DArray && tt == MTLTextureType1D)));
        const BOOL twin = (_fmt == MTLPixelFormatRGBA8Unorm && f == MTLPixelFormatRGBA8Unorm_sRGB) ||
            (_fmt == MTLPixelFormatRGBA8Unorm_sRGB && f == MTLPixelFormatRGBA8Unorm) ||
            (_fmt == MTLPixelFormatBGRA8Unorm && f == MTLPixelFormatBGRA8Unorm_sRGB) ||
            (_fmt == MTLPixelFormatBGRA8Unorm_sRGB && f == MTLPixelFormatBGRA8Unorm);
        if (!_strictPitch || !_strictSlicePitch || (!(_strictResource || _strictMem || _surf)) ||
            !compatible || levels.location != 0u || levels.length != 1u ||
            !slices.length || slices.location >= available || slices.length > available - slices.location ||
            (tt == MTLTextureTypeCube && slices.length != 6u) ||
            (f != _fmt && (!twin || !(_usage & MTLTextureUsagePixelFormatView)))) return nil;
        uint64_t offset = (uint64_t)slices.location * _strictSlicePitch;
        uint32_t layers = sourceType == MTLTextureType3D ? _i.layers : (uint32_t)slices.length;
        uint64_t size = (uint64_t)layers * _strictSlicePitch;
        nvmtl_native_resource *resource = nvmtl_native_resource_alias(_strictResource, offset, size);
        if (!resource && (_strictResource || offset > _strictMemLen || size > _strictMemLen - offset)) return nil;
        NVMTLTexture *v = [NVMTLTexture new];
        v->_strictResource = resource;
        v->_strictMem = _strictMem ? (unsigned char *)_strictMem + offset : NULL;
        v->_strictMemLen = (size_t)size;
        v->_strictPitch = _strictPitch;
        v->_strictSlicePitch = _strictSlicePitch;
        v->_i = _i;
        v->_i.mtl_type = (uint32_t)tt;
        v->_i.layers = layers;
        v->_viewType = (uint32_t)tt;
        v->_viewSlices = layers;
        v->_mips = 1u;
        v->_fmt = f;
        v->_ropt = _ropt;
        v->_usage = _usage;
        v->_fbo = _fbo;
        v->_surf = _surf;
        v->_plane = _plane;
        v->_backBuf = _backBuf;
        v->_backOff = _backOff + (NSUInteger)offset;
        v->_backBPR = _backBPR;
        v->_relativeSlice = (uint32_t)slices.location;
        v->_viewParent = self;
        v->_parent = _parent ?: self;
        __atomic_fetch_add(&v->_parent->_nviews, 1, __ATOMIC_ACQ_REL);
        return v;
    }
    NSUInteger availableSlices = self.textureType == MTLTextureTypeCube ? 6 : self.textureType == MTLTextureTypeCubeArray ? self.arrayLength * 6 : self.arrayLength;
    if (!levels.length || levels.location >= self.mipmapLevelCount || levels.length > self.mipmapLevelCount - levels.location ||
        !slices.length || slices.location >= availableSlices || slices.length > availableSlices - slices.location) return nil;
    if (tt == MTLTextureType2D && !slices.location && slices.length <= 1 && [self nvi]->mtl_type == 2) return [self nvmtlViewWithFormat:f levels:levels];
    if (tt == MTLTextureType2DMultisample && !slices.location && slices.length <= 1 && [self nvi]->mtl_type == 4) return [self nvmtlViewWithFormat:f levels:levels];
    if (tt == MTLTextureTypeTextureBuffer || [self nvi]->mtl_type == 9)
        return tt == MTLTextureTypeTextureBuffer && [self nvi]->mtl_type == 9 ? nvmtl_texbuf_view(self, f) : nil;
    if (tt == MTLTextureType3D && [self nvi]->mtl_type == 7 && !slices.location) slices = NSMakeRange(0, 1);
    if (((tt == MTLTextureType1D || tt == MTLTextureType1DArray) && [self nvi]->mtl_type != (uint32_t)tt) || (tt == MTLTextureType2DMultisample && ([self nvi]->mtl_type != 4 && [self nvi]->mtl_type != 8)) || (tt == MTLTextureType2DMultisampleArray && [self nvi]->mtl_type != 8) || (([self nvi]->mtl_type == 4 || [self nvi]->mtl_type == 8) && tt != MTLTextureType2DMultisample && tt != MTLTextureType2DMultisampleArray) || (tt == MTLTextureType3D && [self nvi]->mtl_type != 7)) { nvlog("newTextureView: textureType %lu of a %u-typed texture — not carried", (unsigned long)tt, [self nvi]->mtl_type); return nil; }
    NVMTLTexture *v = [NVMTLTexture new];
    { NVMTLTexture *vp_ = _parent ? _parent : self; __atomic_fetch_add(&vp_->_nviews, 1, __ATOMIC_ACQ_REL); }  v->_parent = _parent ? _parent : self; v->_usage = [self usage];  v->_q = _q; v->_fmt = f; v->_surf = _surf; v->_plane = _plane; v->_mips = (uint32_t)levels.length;
    v->_viewParent = self; v->_relativeLevel = (uint32_t)levels.location; v->_relativeSlice = (uint32_t)slices.location;
    v->_viewType = (uint32_t)tt; v->_viewSlices = (uint32_t)slices.length;
    v->_baseSlice = _baseSlice + (uint32_t)slices.location; v->_baseLevel = _baseLevel + (uint32_t)levels.location;
    v->_viewGen = (v->_parent ?: self)->_iGen;   // start in sync with the root image the handles were built against
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    extern int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect);
    uint32_t depthFormat = 0, depthAspect = 0;
    if (!nvmtl_depthfmt_public(f, &depthFormat, &depthAspect)) {
        if (depthFormat != [v nvi]->fmt || nvmtl_vk_image_view_create_range_aspect([v nvi], depthFormat, 0, depthAspect, v->_baseLevel, v->_mips, v->_baseSlice, v->_viewSlices, (uint32_t)tt, &v->_ownView)) return nil;
        v->_stex = NO;
        return v;
    }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(f, &vkf, &bpp, &a8)) return nil;
    if (vkf != [v nvi]->fmt && bpp != [v nvi]->bpp) {
        nvlog("newTextureView: pixel format %lu is %u B per element, its texture's is %u B - nil", (unsigned long)f, bpp, [v nvi]->bpp); return nil; }
    uint32_t nslices = (uint32_t)slices.length;
    if (nvmtl_vk_image_view_create_range([v nvi], vkf, a8, v->_baseLevel, v->_mips, v->_baseSlice, nslices, (uint32_t)tt, &v->_ownView)) { nvlog("newTextureView: typed view FAILED"); return nil; }
    {
        nvk_image *bi = [v nvi];
        const int directSt = (!a8 && bi->storage) ? nvmtl_vk_format_is_storage(vkf) : 0;
        const uint32_t srgbTwin = (!directSt && !a8 && bi->storage) ? nvmtl_srgb_linear_twin(vkf) : 0u;
        const int twinSt = srgbTwin ? nvmtl_vk_format_is_storage(srgbTwin) : 0;
        int canStore = 0, needSep = 0; uint32_t stFmt = 0u;
        nvmtl_srgb_subview_storage_plan(vkf, a8, bi->storage != 0,
            (bi->vkflags & NVMTL_VK_IMG_CREATE_MUTABLE_BIT) != 0, bi->vpair, bi->fmt,
            directSt, twinSt, &canStore, &needSep, &stFmt);
        if (canStore && needSep && stFmt) {
            if (nvmtl_vk_image_view_create_range(bi, stFmt, 0, v->_baseLevel, v->_mips, v->_baseSlice, nslices, (uint32_t)tt, &v->_ownStorageView) == 0) {
                v->_stex = YES;
            } else {
                v->_stex = NO;
            }
        } else {
            v->_stex = canStore != 0;
        }
    }
    return v;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:(MTLTextureType)tt
                                         levels:(NSRange)levels slices:(NSRange)slices
                                        swizzle:(MTLTextureSwizzleChannels)sw {
    const BOOL identity = sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen && sw.blue == MTLTextureSwizzleBlue && sw.alpha == MTLTextureSwizzleAlpha;
    if (!identity && nvmtl_air_native_only()) return nil;
    if (!identity && [self nvi]->mtl_type == 9) {   // a Vulkan texel buffer has no component mapping
        static int said; if (!said++) nvlog("newTextureView:swizzle: a texture buffer cannot be swizzled -> nil (said once)");
        return nil; }
    NVMTLTexture *v = (NVMTLTexture *)[self newTextureViewWithPixelFormat:f textureType:tt levels:levels slices:slices];
    if (!v || identity) return v;
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    uint32_t vkf = 0, bpp = 0; int a8 = 0; void *nv = NULL;
    const uint8_t s4[4] = { (uint8_t)sw.red, (uint8_t)sw.green, (uint8_t)sw.blue, (uint8_t)sw.alpha };
    if (nvmtl_pixfmt_public(f, &vkf, &bpp, &a8) ||
        nvmtl_vk_image_view_create_range_swz([v nvi], vkf, a8, v->_baseLevel, v->_mips, v->_baseSlice, v->_viewSlices, v->_viewType, s4, &nv)) {
        nvlog("newTextureView:swizzle: par1 the swizzled view could not be built (format %lu) — the view keeps the identity mapping", (unsigned long)f);
        return v; }
    if (v->_ownView) nvmtl_vk_image_view_destroy(v->_ownView);
    if (v->_ownStorageView) { nvmtl_vk_image_view_destroy(v->_ownStorageView); v->_ownStorageView = NULL; }
    v->_ownView = nv; v->_stex = NO;
    v->_swz = sw; v->_hasSwz = YES;
    nvlog("newTextureView:swizzle: par1 view %p maps r,g,b,a <- %u,%u,%u,%u", (__bridge void *)v, s4[0], s4[1], s4[2], s4[3]);
    return v;
}
@end

NSArray<NSDictionary *> *nvmtl_argbuf_fields(NVMTLFunction *function, NSUInteger ownerBufferIndex);
NSArray<NSDictionary *> *nvmtl_air_argbuf_layout(NVMTLFunction *fn, NSUInteger bufferIndex, NSUInteger *size, NSUInteger *align);
BOOL nvmtl_needs_visible_link(NSString *air, NSString *why);
void nvmtl_fc_expect_link(int on);
NSData *nvmtl_translate_with_fc(NSString *air, NSString *stage, const uint32_t *idx, const uint32_t *sizes,
                                const uint8_t *const *payloads, size_t n, NSString **err);
NSData *nvmtl_translate_with_fc_cached(NSString *air, NSString *stage, NSString *name, NSDictionary *constants,
                                       const uint32_t *idx, const uint32_t *sizes,
                                       const uint8_t *const *payloads, size_t n, NSString **err);

#pragma mark - library / function
id gNVMTLMainDevice = nil;

extern NSData *nvmtl_translate_samplers(NVMTLFunction *, NSDictionary *, uint32_t, NSString **);
extern NSData *nvmtl_translate_variant(NVMTLFunction *, NSDictionary *, NSDictionary *, NSString **);
@interface NVMTLCIBinding : NSObject { @public NSString *_name; NVMTLType *_t; } @end
@implementation NVMTLCIBinding
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)type { return 18; }
- (MTLBindingAccess)access { return MTLBindingAccessReadOnly; }
- (NSUInteger)index { return 0; }
- (BOOL)isUsed { return YES; }
- (BOOL)isActive { return YES; }
- (BOOL)isArgument { return NO; }
- (NSUInteger)arrayLength { return 1; }
- (id)dataTypeDescription { return _t; }
- (MTLDataType)dataType { return _t ? _t->_dataType : MTLDataTypeNone; }
- (NSString *)description { return [NSString stringWithFormat:@"<CI binding %@ dataType %lu>", _name, (unsigned long)self.dataType]; }
@end
@interface NVMTLCIStructType : NVMTLStructType { @public NSString *_typeName; } @end
@implementation NVMTLCIStructType
- (NSString *)typeName { return _typeName ?: @""; }
@end
static NSString *nvmtl_ci_trim(NSString *t) { return [t stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"!\" "]]; }
static NSString *nvmtl_ci_wtrim(NSString *t) { return [t stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]; }
@interface NVMTLCIStitchBinding : NVMTLCIBinding { @public NSUInteger _bt; } @end
@implementation NVMTLCIStitchBinding
- (NSUInteger)type { return _bt; }
- (BOOL)isUsed { return NO; }
- (BOOL)isActive { return NO; }
@end
static MTLDataType nvmtl_datatype_for_air_name(NSString *t);
static char nvmtl_ci_key;
static NSString *nvmtl_ci_body(NSDictionary *nodes, NSString *ref) { return [ref isKindOfClass:[NSString class]] ? nodes[ref] : nil; }
static NSString *nvmtl_ci_quoted(NSString *body, NSString *tag) {
    NSString *needle = [NSString stringWithFormat:@"!\"%@\", !\"", tag];
    NSRange r = [body rangeOfString:needle]; if (r.location == NSNotFound) return nil;
    NSUInteger from = NSMaxRange(r);
    NSRange q = [body rangeOfString:@"\"" options:0 range:NSMakeRange(from, body.length - from)];
    return q.location == NSNotFound ? nil : [body substringWithRange:NSMakeRange(from, q.location - from)];
}
static NSArray *nvmtl_ci_refs(NSString *body) {
    NSMutableArray *out = [NSMutableArray new];
    for (NSString *p in [body componentsSeparatedByString:@","]) {
        NSString *t = [p stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([t hasPrefix:@"!"] && ![t hasPrefix:@"!\""]) [out addObject:t];
    }
    return out;
}
static NSDictionary *nvmtl_ci_entry(NVMTLFunction *fn)
{
    if (!fn || ![fn->_stage isEqualToString:@"visible"]) return nil;
    @synchronized (fn) {
        id have = objc_getAssociatedObject(fn, &nvmtl_ci_key);
        if (have) return have == [NSNull null] ? nil : have;
        NSDictionary *found = nil;
        NSString *ll = fn->_air, *fname = fn->_fname;
        if (ll.length && fname.length && [ll rangeOfString:@"\n!air.ci = "].location != NSNotFound) {
            NSMutableDictionary *nodes = [NSMutableDictionary new]; NSString *list = nil;
            for (NSString *line in [ll componentsSeparatedByString:@"\n"]) {
                if (![line hasPrefix:@"!"]) continue;
                NSRange eq = [line rangeOfString:@" = !{"]; if (eq.location == NSNotFound || ![line hasSuffix:@"}"]) continue;
                NSString *body = [line substringWithRange:NSMakeRange(NSMaxRange(eq), line.length - NSMaxRange(eq) - 1)];
                NSString *key = [line substringToIndex:eq.location];
                if ([key isEqualToString:@"!air.ci"]) list = body; else nodes[key] = body;
            }
            NSString *head = [NSString stringWithFormat:@"ptr @%@,", fname];
            for (NSString *ref in nvmtl_ci_refs(list ?: @"")) {
                NSString *entry = nodes[ref]; if (![entry hasPrefix:head]) continue;
                NSArray *parts = nvmtl_ci_refs([entry substringFromIndex:head.length]);
                if (parts.count < 2) break;
                NSString *retBody = nvmtl_ci_body(nodes, parts[0]);
                if (retBody && !nvmtl_ci_quoted(retBody, @"air.arg_type_name")) retBody = nvmtl_ci_body(nodes, nvmtl_ci_refs(retBody).firstObject);
                NVMTLType *ret = [NVMTLType new];
                NSString *rtn = retBody ? nvmtl_ci_quoted(retBody, @"air.arg_type_name") : nil;
                ret->_dataType = rtn ? nvmtl_datatype_for_air_name(rtn) : MTLDataTypeFloat4;
                NSMutableArray *args = [NSMutableArray new]; NSMutableString *say = [NSMutableString new];
                for (NSString *aref in nvmtl_ci_refs(nvmtl_ci_body(nodes, parts[1]) ?: @"")) {
                    NSString *ab = nodes[aref]; if (!ab) continue;
                    NSString *tn = nvmtl_ci_quoted(ab, @"air.arg_type_name") ?: @"";
                    BOOL builtin = [ab rangeOfString:@"!\"air.ci_builtin\""].location != NSNotFound;
                    NVMTLCIBinding *b = [NVMTLCIBinding new]; b->_t = [NVMTLType new];
                    b->_name = nvmtl_ci_quoted(ab, @"air.arg_name") ?: [NSString stringWithFormat:@"arg%lu", (unsigned long)args.count];
                    MTLDataType dt = nvmtl_datatype_for_air_name(tn);
                    if (!builtin && dt != MTLDataTypeTexture && dt != MTLDataTypeSampler) dt = MTLDataTypePointer;
                    b->_t->_dataType = dt;
                    [args addObject:b]; [say appendFormat:@" %@:%@=%lu", b->_name, tn, (unsigned long)dt];
                }
                found = @{ @"args": args, @"ret": ret };
                nvlog("CI REFL %s: functionType 4, returns %lu, %lu argument(s)%s", fname.UTF8String, (unsigned long)ret->_dataType, (unsigned long)args.count, say.UTF8String);
                break;
            }
        }
        objc_setAssociatedObject(fn, &nvmtl_ci_key, found ?: [NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return found;
    }
}
static MTLDataType nvmtl_ci_air_dtype(NSDictionary *nodes, NSString *ref) {
    NSString *b = ref ? nodes[ref] : nil; if (!b) return MTLDataTypeNone;
    NSArray *p = [b componentsSeparatedByString:@", "];
    NSUInteger n = 1; NSString *el = b;
    if ([b hasPrefix:@"!\"air.vector_type\""] && p.count >= 6) { n = (NSUInteger)[[p[5] stringByReplacingOccurrencesOfString:@"i32 " withString:@""] integerValue]; el = nodes[nvmtl_ci_wtrim(p[4])] ?: @""; }
    NSArray *q = [el componentsSeparatedByString:@", "];
    NSInteger sz = q.count > 1 ? [[q[1] stringByReplacingOccurrencesOfString:@"i32 " withString:@""] integerValue] : 0;
    if (n < 1 || n > 4) return MTLDataTypeNone;
    if ([el hasPrefix:@"!\"air.float_type\""]) return (MTLDataType)((sz == 2 ? MTLDataTypeHalf : MTLDataTypeFloat) + n - 1);
    return MTLDataTypeNone;
}
static char nvmtl_ci_stitch_key;
static NSDictionary *nvmtl_ci_stitch_entry(NVMTLFunction *fn)
{
    if (!fn || ![fn->_stage isEqualToString:@"visible"]) return nil;
    @synchronized (fn) {
        id have = objc_getAssociatedObject(fn, &nvmtl_ci_stitch_key);
        if (have) return have == [NSNull null] ? nil : have;
        NSDictionary *found = nil;
        NSString *ll = fn->_air, *fname = fn->_fname;
        if (ll.length && fname.length && [ll rangeOfString:@"\n!air.visible = "].location != NSNotFound
            && [ll rangeOfString:@"!\"air.stitching_info\""].location != NSNotFound) {
            NSMutableDictionary *nodes = [NSMutableDictionary new]; NSString *list = nil;
            for (NSString *line in [ll componentsSeparatedByString:@"\n"]) {
                if (![line hasPrefix:@"!"]) continue;
                NSRange eq = [line rangeOfString:@" = !{"]; if (eq.location == NSNotFound || ![line hasSuffix:@"}"]) continue;
                NSString *body = [line substringWithRange:NSMakeRange(NSMaxRange(eq), line.length - NSMaxRange(eq) - 1)];
                NSString *key = [line substringToIndex:eq.location];
                if ([key isEqualToString:@"!air.visible"]) list = body; else nodes[key] = body;
            }
            NSString *head = [NSString stringWithFormat:@"ptr @%@,", fname];
            for (NSString *ref in nvmtl_ci_refs(list ?: @"")) {
                NSString *entry = nodes[ref]; if (![entry hasPrefix:head]) continue;
                NSArray *parts = nvmtl_ci_refs([entry substringFromIndex:head.length]);
                if (parts.count < 3) break;
                NSString *outs = nvmtl_ci_body(nodes, parts[0]), *ins = nvmtl_ci_body(nodes, parts[1]), *si = nvmtl_ci_body(nodes, parts[2]);
                if (![si hasPrefix:@"!\"air.stitching_info\""]) break;
                NSString *ob = nvmtl_ci_body(nodes, nvmtl_ci_refs(outs ?: @"").firstObject);
                NVMTLType *ret = [NVMTLType new];
                NSString *rtn = ob ? nvmtl_ci_quoted(ob, @"air.arg_type_name") : nil;
                ret->_dataType = rtn ? nvmtl_datatype_for_air_name(rtn) : MTLDataTypeFloat4;
                NSArray *inRefs = nvmtl_ci_refs(ins ?: @""), *siRefs = nvmtl_ci_refs(si);
                NSMutableArray *args = [NSMutableArray new]; NSMutableString *say = [NSMutableString new];
                for (NSUInteger k = 1; k < siRefs.count; k++) {
                    NSString *sa = nvmtl_ci_body(nodes, siRefs[k]);
                    if (![sa hasPrefix:@"!\"air.stitching_argument\""]) continue;
                    NSArray *sp = [sa componentsSeparatedByString:@", "];
                    NSString *nm = sp.count >= 3 ? [sp[2] stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"!\" "]] : nil;
                    NSString *st = nvmtl_ci_body(nodes, sp.count >= 2 ? [sp[1] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]] : nil);
                    NSString *tt = nvmtl_ci_body(nodes, nvmtl_ci_refs(st ?: @"").firstObject);
                    NVMTLCIStitchBinding *b = [NVMTLCIStitchBinding new]; b->_t = [NVMTLType new];
                    b->_name = nm.length ? nm : [NSString stringWithFormat:@"arg%lu", (unsigned long)args.count];
                    if ([tt hasPrefix:@"!\"air.struct_type\""]) {
                        b->_bt = 29;
                        NVMTLCIStructType *T = [NVMTLCIStructType new]; T->_dataType = MTLDataTypeStruct;
                        NSArray *tp = [tt componentsSeparatedByString:@", "];
                        T->_typeName = tp.count >= 5 ? nvmtl_ci_trim(tp[4]) : @"";
                        NSString *fl = tp.count >= 6 ? nvmtl_ci_body(nodes, nvmtl_ci_wtrim(tp[5])) : nil;
                        NSMutableArray *ms = [NSMutableArray array];
                        for (NSString *fr in nvmtl_ci_refs(fl ?: @"")) {
                            NSString *fb = nvmtl_ci_body(nodes, fr); if (![fb hasPrefix:@"!\"air.record_field\""]) continue;
                            NSArray *fp = [fb componentsSeparatedByString:@", "];
                            NVMTLStructMember *m = [NVMTLStructMember new];
                            m->_offset = fp.count > 1 ? (NSUInteger)[[fp[1] stringByReplacingOccurrencesOfString:@"i32 " withString:@""] integerValue] : 0;
                            m->_name = fp.count > 4 ? nvmtl_ci_trim(fp[4]) : @"";
                            m->_dataType = nvmtl_ci_air_dtype(nodes, fp.count > 3 ? nvmtl_ci_wtrim(fp[3]) : nil);
                            m->_argIndex = ms.count; [ms addObject:m];
                        }
                        T->_members = ms; b->_t = T;
                    }
                    else {
                        NSUInteger pos = args.count;
                        NSString *ib = pos < inRefs.count ? nvmtl_ci_body(nodes, inRefs[pos]) : nil;
                        NSString *tn = ib ? nvmtl_ci_quoted(ib, @"air.arg_type_name") : nil;
                        b->_bt = 18; b->_t->_dataType = tn ? nvmtl_datatype_for_air_name(tn) : MTLDataTypeNone;
                    }
                    [args addObject:b]; [say appendFormat:@" %@:%lu/%lu", b->_name, (unsigned long)b->_bt, (unsigned long)b->_t->_dataType];
                }
                found = @{ @"args": args, @"ret": ret };
                nvlog("CI STITCH REFL %s: functionType 5, returns %lu, %lu argument(s)%s", fname.UTF8String, (unsigned long)ret->_dataType, (unsigned long)args.count, say.UTF8String);
                break;
            }
        }
        objc_setAssociatedObject(fn, &nvmtl_ci_stitch_key, found ?: [NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return found;
    }
}
@implementation NVMTLFunction
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary {
    static char key;
    NSDictionary *cached = objc_getAssociatedObject(self, &key);
    if (cached) return cached;
    NSMutableDictionary *d = [NSMutableDictionary new];
    Class ci = NSClassFromString(@"MTLFunctionConstantInternal");
    if (!_air.length) {
        static int said; if (!said++) nvlog("functionConstantsDictionary: \"%s\" has no retained AIR - answering EMPTY (said once)", _fname.UTF8String ?: "?");
    } else if (!ci || ![ci instancesRespondToSelector:@selector(initWithName:type:index:required:)]) {
        static int said; if (!said++) nvlog("functionConstantsDictionary: this Metal has no MTLFunctionConstantInternal initWithName:type:index:required: - answering EMPTY (said once)");
    } else {
        static NSRegularExpression *row, *any; static dispatch_once_t once;
        dispatch_once(&once, ^{
            row = [NSRegularExpression regularExpressionWithPattern:@"^![0-9]+ = !\\{[^\\n]*\\.MTL_FC_INIT_[^\\n]*, !\"([^\"]+)\", !\"([^\"]+)\", i32 ([0-9]+), i1 (true|false)\\}$" options:NSRegularExpressionAnchorsMatchLines error:NULL];
            any = [NSRegularExpression regularExpressionWithPattern:@"^![0-9]+ = !\\{[^\\n]*\\.MTL_FC_INIT_" options:NSRegularExpressionAnchorsMatchLines error:NULL];
        });
        NSRange all = NSMakeRange(0, _air.length);
        NSArray<NSTextCheckingResult *> *ms = [row matchesInString:_air options:0 range:all];
        NSUInteger rows = [any numberOfMatchesInString:_air options:0 range:all];
        if (rows != ms.count) { static int said; if (!said++) nvlog("functionConstantsDictionary: \"%s\" has %lu MTL_FC_INIT rows, %lu in the measured shape - the AIR row moved; the rest are NOT answered (said once)", _fname.UTF8String ?: "?", (unsigned long)rows, (unsigned long)ms.count); }
        for (NSTextCheckingResult *r in ms) {
            NSString *ty = [_air substringWithRange:[r rangeAtIndex:1]], *nm = [_air substringWithRange:[r rangeAtIndex:2]];
            NSUInteger ix = (NSUInteger)[[_air substringWithRange:[r rangeAtIndex:3]] longLongValue];
            BOOL req = [[_air substringWithRange:[r rangeAtIndex:4]] isEqualToString:@"true"];
            MTLDataType dt = nvmtl_air_fc_type(ty);
            if (dt == MTLDataTypeNone) { static int said; if (!said++) nvlog("functionConstantsDictionary: AIR type \"%s\" (constant %s) has no MTLDataType mapping - answered as None (said once)", ty.UTF8String, nm.UTF8String); }
            id c = [(id<NVMTLFunctionConstantInit>)[ci alloc] initWithName:nm type:(NSUInteger)dt index:ix required:req];
            if (c) d[nm] = c;
        }
    }
    NSDictionary *out = [d copy];
    objc_setAssociatedObject(self, &key, out, OBJC_ASSOCIATION_RETAIN);
    return out;
}
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (const void *)bitCodeHash {
    if (!_bcHashed) {
        NSMutableData *d = [NSMutableData data];
        [d appendData:[(_fname ?: @"") dataUsingEncoding:NSUTF8StringEncoding]];
        if (_air.length)         [d appendData:[_air dataUsingEncoding:NSUTF8StringEncoding]];
        else if (_spirv.length)  [d appendData:_spirv];
        if (_fc.count)           [d appendData:[[_fc description] dataUsingEncoding:NSUTF8StringEncoding]];
        CC_SHA256(d.bytes, (CC_LONG)d.length, _bcHash);
        _bcHashed = YES;
    }
    return _bcHash;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index {
    // The AIR layout names every member (constants and nested structs too) with Metal's [[id]] and offset; the
    // translator's fields add any resource the AIR walk did not reach.
    NSUInteger airSize = 0, airAlign = 0;
    NSMutableArray *fields = [nvmtl_air_argbuf_layout(self, index, &airSize, &airAlign) mutableCopy];
    NSMutableSet *ids = [NSMutableSet set]; for (NSDictionary *f in fields) [ids addObject:f[@"argument_index"]];
    for (NSDictionary *f in nvmtl_argbuf_fields(self, index)) if (![ids containsObject:@([f[@"argument_index"] unsignedLongValue])]) [fields addObject:f];
    if (!fields.count && !airSize) { nvlog("newArgumentEncoderWithBufferIndex:%lu — %s declares no argument buffer there", (unsigned long)index, _fname.UTF8String); return nil; }
    NVMTLArgumentEncoder *e = [NVMTLArgumentEncoder new];
    e->_fields = fields; e->_fieldByIndex = nvmtl_index_argument_fields(fields);
    e->_airSize = airSize; e->_airAlign = airAlign;
    return e;
}
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return (NSArray<MTLVertexAttribute *> *)nvmtl_vertex_attributes_for(self); }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return (NSArray<MTLAttribute *> *)nvmtl_vertex_attributes_for(self); }
- (MTLPatchType)patchType { uint32_t pt = 0, n = 0; return nvmtl_spirv_tess_info(_spirv.bytes, _spirv.length, &pt, &n) ? (MTLPatchType)pt : MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount {
    uint32_t pt = 0, n = 0; if (!nvmtl_spirv_tess_info(_spirv.bytes, _spirv.length, &pt, &n)) return -1;
    NSDictionary *tr = nvmtl_function_reflection(self)[@"tessellation"];
    NSNumber *k = [tr isKindOfClass:[NSDictionary class]] && [tr[@"control_point_count"] isKindOfClass:[NSNumber class]] ? tr[@"control_point_count"] : nil;
    return k.integerValue > 0 ? k.integerValue : (NSInteger)n;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) *reflection = (MTLArgument *)nvmtl_argument_for_buffer(self, index);
    id<MTLArgumentEncoder> e = [self newArgumentEncoderWithBufferIndex:index];
    nvlog("newArgumentEncoderWithBufferIndex:%lu reflection: -> %p (%s)", (unsigned long)index, (__bridge void *)e, _fname.UTF8String);
    return e;
}
- (NSString *)name { return _specName.length ? _specName : _fname; }
- (MTLFunctionType)functionType {
    if ([_stage isEqualToString:@"visible"] && _air.length && [_air rangeOfString:@"!air.intersection = "].location != NSNotFound) {
        __block BOOL isect = NO; NSString *key = [NSString stringWithFormat:@"ptr @%@,", _fname];
        [_air enumerateLinesUsingBlock:^(NSString *l, BOOL *stop) {
            if ([l hasPrefix:@"!"] && [l rangeOfString:key].location != NSNotFound &&
                ([l rangeOfString:@"!\"air.bounding_box\""].location != NSNotFound || [l rangeOfString:@"!\"air.triangle\""].location != NSNotFound)) { isect = YES; *stop = YES; } }];
        if (isect) return MTLFunctionTypeIntersection;
    }
    if ([_stage isEqualToString:@"visible"]) return nvmtl_ci_entry(self) ? (MTLFunctionType)4 : MTLFunctionTypeVisible;
    if ([_stage isEqualToString:@"kernel"] || [_stage isEqualToString:@"compute"]) return MTLFunctionTypeKernel;
    if ([_stage isEqualToString:@"fragment"]) return MTLFunctionTypeFragment;
    if ([_stage isEqualToString:@"mesh"]) return MTLFunctionTypeMesh;
    if ([_stage isEqualToString:@"object"]) return MTLFunctionTypeObject;
    return MTLFunctionTypeVertex;
}
- (NSArray *)arguments { return (nvmtl_ci_entry(self) ?: nvmtl_ci_stitch_entry(self))[@"args"]; }
- (id)returnType { return (nvmtl_ci_entry(self) ?: nvmtl_ci_stitch_entry(self))[@"ret"]; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
@end

/* Wave 10 (W10-NM3): forward a specialized NVMTLFunction's retained AIR and its MTLFunctionConstantValues-derived
 * FC specs into the opt-in AIR -> NIR Graphics ABI v2 compiler. Default path (no opt-in) returns
 * NVMTL_AIR_NIR_ERR_NOT_SELECTED without dlopen; the G2 bridge selection uses the dedicated g2_ex() entry. */
int nvmtl_function_air_nir_compile_graphics(NVMTLFunction *fn, uint32_t stage,
                                            nullarc_air_nir_graphics_result_t *out,
                                            char *err, size_t err_len)
{
    if (!fn || !out || fn->_air.length == 0)
        return NVMTL_AIR_NIR_ERR_ARG;
    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = stage;
    opts.wave_size = 32u;
    opts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
    const nullarc_air_nir_fc_spec_t *specs = NULL;
    uint32_t nspecs = 0u;
    if (fn->_airFcSpecs.length &&
        (fn->_airFcSpecs.length % sizeof(nullarc_air_nir_fc_spec_t)) == 0u) {
        specs = (const nullarc_air_nir_fc_spec_t *)fn->_airFcSpecs.bytes;
        nspecs = (uint32_t)(fn->_airFcSpecs.length / sizeof(nullarc_air_nir_fc_spec_t));
    }
    const char *spec_str = fn->_airFcSpecStr.length ? fn->_airFcSpecStr.UTF8String : NULL;
    if (nvmtl_air_nir_g2_air_nir_enabled() && !nvmtl_air_nir_graphics_enabled())
        return nvmtl_air_nir_compile_graphics_g2_ex(fn->_air.UTF8String, &opts, specs, nspecs, spec_str,
                                                    out, err, err_len);
    return nvmtl_air_nir_compile_graphics_ex(fn->_air.UTF8String, &opts, specs, nspecs, spec_str,
                                             out, err, err_len);
}

/* Wave 16 W16-NM3 (Item 266): I-1 FC specialization hand-off for the opt-in G2 pipeline capture. The loader
 * owns the NVMTL_AIR_COMPILER_FC=1 / NVMTL_AIR_COMPILER_PHASE15=1 gate (fail-closed when unset). When active,
 * the linked VS/PS function's retained nullarc_air_nir_fc_spec_t table and canonical spec string are returned
 * without copying; the additive nvmtl_g2_runtime_pipeline capture fields (I-1, owned by W16-NM2) consume them. */
/* Wave 18A-2 (Item 270): extract the retained AIR->NIR FC table from one function. Returns 1 for a valid table
 * or canonical spec string, 0 when the function carries none, and -1 when _airFcSpecs is malformed (callers
 * fail closed rather than reinterpreting it). */
static int nvmtl_fc_specs_of_function(NVMTLFunction *fn,
                                      const nullarc_air_nir_fc_spec_t **specs_out, uint32_t *count_out,
                                      const char **spec_str_out)
{
    if (specs_out) *specs_out = NULL;
    if (count_out) *count_out = 0u;
    if (spec_str_out) *spec_str_out = NULL;
    if (!fn || ![fn isKindOfClass:[NVMTLFunction class]]) return 0;
    const nullarc_air_nir_fc_spec_t *specs = NULL;
    uint32_t nspecs = 0u;
    if (fn->_airFcSpecs.length) {
        if ((fn->_airFcSpecs.length % sizeof(nullarc_air_nir_fc_spec_t)) != 0u)
            return -1;
        specs = (const nullarc_air_nir_fc_spec_t *)fn->_airFcSpecs.bytes;
        nspecs = (uint32_t)(fn->_airFcSpecs.length / sizeof(nullarc_air_nir_fc_spec_t));
    }
    const char *str = fn->_airFcSpecStr.length ? fn->_airFcSpecStr.UTF8String : NULL;
    if (!specs && !str) return 0;
    if (specs_out) *specs_out = specs;
    if (count_out) *count_out = nspecs;
    if (spec_str_out) *spec_str_out = str;
    return 1;
}

int nvmtl_g2_pipeline_fc_specs(NVMTLRenderPipelineState *p, int is_fragment,
                               const nullarc_air_nir_fc_spec_t **specs_out, uint32_t *count_out,
                               const char **spec_str_out)
{
    if (specs_out) *specs_out = NULL;
    if (count_out) *count_out = 0u;
    if (spec_str_out) *spec_str_out = NULL;
    if (!p) return 0;
    /* Wave 18A-2 (Item 270): use the loader's single FC opt-in gate so NVMTL_AIR_COMPILER_FC=0 overrides
     * NVMTL_AIR_COMPILER_PHASE15=1 exactly as it does in nvmtl_air_nir_loader.c (the G1 mirror
     * nvmtl_g1_runtime_fc_optin_enabled() has no FC=0 override over PHASE15=1). Exact-"1" opt-in until W18A-4. */
    if (!nvmtl_air_nir_fc_enabled())
        return 0;
    NVMTLFunction *primary = nil;
    id altId = nil;
    if (is_fragment) {
        primary = p->_linkedFrag;
        altId = p->_descriptor.fragmentFunction;
    } else {
        primary = p->_linkedVert;
        altId = p->_descriptor.vertexFunction;
    }
    NVMTLFunction *alt = [altId isKindOfClass:[NVMTLFunction class]] ? (NVMTLFunction *)altId : nil;
    if (!primary && alt) primary = alt;
    const nullarc_air_nir_fc_spec_t *pspecs = NULL, *aspecs = NULL;
    uint32_t pcount = 0u, acount = 0u;
    const char *pstr = NULL, *astr = NULL;
    const int have_primary = nvmtl_fc_specs_of_function(primary, &pspecs, &pcount, &pstr);
    const int have_alt = nvmtl_fc_specs_of_function(alt, &aspecs, &acount, &astr);
    if (have_primary < 0 || have_alt < 0) {
        static _Atomic int said_bad;
        if (atomic_fetch_add(&said_bad, 1) < 8)
            nvlog("g2 pipeline FC: %s function carries a malformed FC spec table - failing closed",
                  is_fragment ? "fragment" : "vertex");
        return 0;
    }
    if (have_primary && have_alt) {
        /* Both the linked stage and the descriptor's function carry FC metadata: they must agree. An ambiguous
         * specialization fails closed (no specs) instead of silently choosing one side. */
        int same = (pcount == acount) &&
                   ((pcount == 0u) || (pspecs && aspecs &&
                        memcmp(pspecs, aspecs, (size_t)pcount * sizeof(nullarc_air_nir_fc_spec_t)) == 0));
        if (same && (pstr != NULL) != (astr != NULL)) same = 0;
        if (same && pstr && astr && strcmp(pstr, astr) != 0) same = 0;
        if (!same) {
            static _Atomic int said;
            if (atomic_fetch_add(&said, 1) < 8)
                nvlog("g2 pipeline FC: linked and descriptor functions for %s disagree on function constants - failing closed",
                      is_fragment ? "fragment" : "vertex");
            return 0;
        }
    }
    const nullarc_air_nir_fc_spec_t *specs = have_primary ? pspecs : (have_alt ? aspecs : NULL);
    uint32_t nspecs = have_primary ? pcount : (have_alt ? acount : 0u);
    const char *str = have_primary ? pstr : (have_alt ? astr : NULL);
    if (!specs && !str) return 0;
    if (specs_out) *specs_out = specs;
    if (count_out) *count_out = nspecs;
    if (spec_str_out) *spec_str_out = str;
    return 1;
}

static MTLDataType nvmtl_datatype_for_air_name(NSString *t);
@implementation NVMTLType
- (MTLDataType)dataType { return _dataType; }
@end
@implementation NVMTLVertexAttribute
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)attributeIndex { return _index; }
- (MTLDataType)attributeType { return _dataType; }
- (BOOL)isActive { return YES; }
- (BOOL)isPatchData { return NO; }
- (BOOL)isPatchControlPointData { return NO; }
@end
static NSArray *nvmtl_vertex_attributes_for(NVMTLFunction *fn) {
    NSDictionary *refl = nvmtl_function_reflection(fn);
    NSMutableArray *out = [NSMutableArray new];
    for (NSDictionary *a in refl[@"vertex_attributes"]) {
        if (![a isKindOfClass:[NSDictionary class]]) continue;
        NVMTLVertexAttribute *v = [NVMTLVertexAttribute new];
        v->_index = [a[@"location"] unsignedLongValue];
        v->_name = [a[@"name"] isKindOfClass:[NSString class]] ? a[@"name"] : [NSString stringWithFormat:@"attribute%lu", (unsigned long)v->_index];
        v->_dataType = [a[@"type_name"] isKindOfClass:[NSString class]] ? nvmtl_datatype_for_air_name(a[@"type_name"]) : MTLDataTypeFloat4;
        [out addObject:v];
    }
    return out;
}
@implementation NVMTLTextureReferenceType
- (MTLDataType)textureDataType { return _texDataType; }
- (MTLTextureType)textureType { return _texType; }
- (MTLBindingAccess)access { return _access; }
- (BOOL)isDepthTexture { return _depth; }
@end
@implementation NVMTLStructType
- (NSArray *)members { return _members ?: @[]; }
- (id)memberByName:(NSString *)n { for (NVMTLStructMember *m in _members) if ([m->_name isEqualToString:n]) return m; return nil; }
@end
@implementation NVMTLPointerType
- (MTLDataType)elementType { return _elem; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)alignment { return _align ?: 16; }
- (NSUInteger)dataSize { return _size; }
- (BOOL)elementIsArgumentBuffer { return _isArgBuf; }
- (id)elementStructType { return _elemStruct; }
- (id)elementArrayType { return nil; }
@end
@implementation NVMTLStructMember
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (NSUInteger)argumentIndex { return _argIndex; }
- (id)structType { return _struct; }
- (id)arrayType { return nil; }
- (id)textureReferenceType { return _texRef; }
- (id)pointerType { return _ptr; }
- (NSString *)description { return [NSString stringWithFormat:@"<member %@ id %lu off %lu type %lu>", _name, (unsigned long)_argIndex, (unsigned long)_offset, (unsigned long)_dataType]; }
@end
@implementation NVMTLArgument
- (NSString *)name { return _name ?: @""; }
- (MTLArgumentType)type { return _type; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isActive { return _active; }
- (BOOL)isUsed { return _active; }
- (BOOL)isArgument { return YES; }
- (NSUInteger)arrayLength { return _arrayLength ?: 1; }
- (NSUInteger)bufferAlignment { return _bufAlign ?: 16; }
- (NSUInteger)bufferDataSize { return _bufSize; }
- (MTLDataType)bufferDataType { return _bufDataType; }
- (id)bufferStructType { return _bufStruct; }
- (id)bufferPointerType { return _bufPtr; }
- (MTLTextureType)textureType { return _texType; }
- (MTLDataType)textureDataType { return _texDataType; }
- (BOOL)isDepthTexture { return _depth; }
- (NSUInteger)threadgroupMemoryAlignment { return 16; }
- (NSUInteger)threadgroupMemoryDataSize { return 0; }
- (NSString *)description { return [NSString stringWithFormat:@"<arg %@ type %lu index %lu size %lu members %lu>", _name, (unsigned long)_type, (unsigned long)_index, (unsigned long)_bufSize, (unsigned long)_bufStruct->_members.count]; }
@end
@interface NVMTLBufferArgument : NVMTLArgument <MTLBufferBinding> @end
@implementation NVMTLBufferArgument @end
@interface NVMTLTextureArgument : NVMTLArgument <MTLTextureBinding> @end
@implementation NVMTLTextureArgument @end
@interface NVMTLStageInArgument : NVMTLBufferArgument @end
@implementation NVMTLStageInArgument
- (BOOL)isArgument { return NO; }
@end
@implementation NVMTLRenderPipelineReflection
- (NSArray *)vertexArguments { return _v ?: @[]; }
- (NSArray *)fragmentArguments { return _f ?: @[]; }
- (NSArray *)tileArguments { return @[]; }
- (NSArray *)vertexBindings { return _v ?: @[]; }
- (NSArray *)fragmentBindings { return _f ?: @[]; }
- (NSArray *)tileBindings { return @[]; }
- (NSArray *)objectBindings { return _o ?: @[]; }
- (NSArray *)meshBindings { return _m ?: @[]; }
@end
@implementation NVMTLComputePipelineReflection
- (NSArray *)arguments { return _a ?: @[]; }
- (NSArray *)bindings { return _a ?: @[]; }
@end

static MTLDataType nvmtl_datatype_for_air_name(NSString *t) {
    if (!t.length) return MTLDataTypeNone;
    if ([t hasPrefix:@"texture"] || [t hasPrefix:@"depth"]) return MTLDataTypeTexture;
    if ([t isEqualToString:@"sampler"]) return MTLDataTypeSampler;
    static NSDictionary *tab; static dispatch_once_t once;
    dispatch_once(&once, ^{ tab = @{
        @"float": @(MTLDataTypeFloat), @"float2": @(MTLDataTypeFloat2), @"float3": @(MTLDataTypeFloat3), @"float4": @(MTLDataTypeFloat4),
        @"float2x2": @(MTLDataTypeFloat2x2), @"float3x3": @(MTLDataTypeFloat3x3), @"float4x4": @(MTLDataTypeFloat4x4), @"float3x4": @(MTLDataTypeFloat3x4), @"float4x3": @(MTLDataTypeFloat4x3),
        @"half": @(MTLDataTypeHalf), @"half2": @(MTLDataTypeHalf2), @"half3": @(MTLDataTypeHalf3), @"half4": @(MTLDataTypeHalf4),
        @"int": @(MTLDataTypeInt), @"int2": @(MTLDataTypeInt2), @"int3": @(MTLDataTypeInt3), @"int4": @(MTLDataTypeInt4),
        @"uint": @(MTLDataTypeUInt), @"uint2": @(MTLDataTypeUInt2), @"uint3": @(MTLDataTypeUInt3), @"uint4": @(MTLDataTypeUInt4),
        @"short": @(MTLDataTypeShort), @"ushort": @(MTLDataTypeUShort), @"char": @(MTLDataTypeChar), @"uchar": @(MTLDataTypeUChar), @"bool": @(MTLDataTypeBool),
        @"long": @(MTLDataTypeLong), @"ulong": @(MTLDataTypeULong) }; });
    NSNumber *n = tab[t];
    if (n) return (MTLDataType)n.integerValue;
    if ([t hasSuffix:@"*"] || [t hasPrefix:@"device "] || [t hasPrefix:@"constant "]) return MTLDataTypePointer;
    return MTLDataTypeStruct;
}
static MTLBindingAccess nvmtl_access_for(id a) {
    NSString *s = [a isKindOfClass:[NSString class]] ? a : nil;
    if ([s isEqualToString:@"ReadWrite"] || [s isEqualToString:@"Storage"]) return MTLBindingAccessReadWrite;
    if ([s isEqualToString:@"WriteOnly"]) return MTLBindingAccessWriteOnly;
    return MTLBindingAccessReadOnly;
}
static MTLTextureType nvmtl_textype_for_shape(id shape) {
    NSString *s = [shape isKindOfClass:[NSString class]] ? shape : [shape description];
    if (!s.length) return MTLTextureType2D;
    if ([s rangeOfString:@"CubeArray"].location != NSNotFound) return MTLTextureTypeCubeArray;
    if ([s rangeOfString:@"Cube"].location != NSNotFound) return MTLTextureTypeCube;
    if ([s rangeOfString:@"3D"].location != NSNotFound || [s rangeOfString:@"3d"].location != NSNotFound || [s rangeOfString:@"Three"].location != NSNotFound) return MTLTextureType3D;
    if ([s rangeOfString:@"1D"].location != NSNotFound || [s rangeOfString:@"1d"].location != NSNotFound || [s rangeOfString:@"One"].location != NSNotFound)
        return [s rangeOfString:@"Array"].location != NSNotFound ? MTLTextureType1DArray : MTLTextureType1D;
    if ([s rangeOfString:@"Multisample"].location != NSNotFound || [s rangeOfString:@"MS"].location != NSNotFound) return MTLTextureType2DMultisample;
    return [s rangeOfString:@"Array"].location != NSNotFound ? MTLTextureType2DArray : MTLTextureType2D;
}
static BOOL nvmtl_binding_active(NSDictionary *b) { id acc = b[@"access"]; return !([acc isKindOfClass:[NSString class]] && [acc isEqualToString:@"Unused"]); }
static NVMTLArgument *nvmtl_build_buffer_argument(NVMTLFunction *fn, NSUInteger index, NSDictionary *binding, NSDictionary *refl, NSDictionary *names) {
    NVMTLArgument *a = [NVMTLBufferArgument new];
    a->_type = MTLArgumentTypeBuffer; a->_index = index; a->_active = nvmtl_binding_active(binding); a->_arrayLength = 1; a->_bufAlign = 16;
    NSString *key = [NSString stringWithFormat:@"buffer:%lu", (unsigned long)index];
    a->_name = names[@"args"][key] ?: [NSString stringWithFormat:@"buffer%lu", (unsigned long)index];
    a->_access = nvmtl_access_for(binding[@"access"]);
    id ds = binding[@"declared_size"]; a->_bufSize = [ds isKindOfClass:[NSNumber class]] ? [ds unsignedLongValue] : 0;
    NSMutableArray *members = [NSMutableArray new];
    NSDictionary *memberNames = names[@"members"], *types = names[@"types"];
    NSString *bufKeyPrefix = [NSString stringWithFormat:@"%lu:", (unsigned long)index];
    NSMutableDictionary *kindAt = [NSMutableDictionary new];
    for (NSDictionary *b in refl[@"bindings"]) {
        NSDictionary *src = b[@"embedded_source"]; if (![src isKindOfClass:[NSDictionary class]]) continue;
        if ([src[@"buffer_index"] unsignedLongValue] != index) continue;
        kindAt[src[@"field_offset"]] = [b[@"kind"] isEqualToString:@"EmbeddedArgBufferSampler"] ? @"sampler" : @"texture";
    }
    NSUInteger end = 0;
    for (NSDictionary *f0 in refl[@"argument_buffer_fields"]) {
        if ([f0[@"buffer_index"] unsignedLongValue] != index) continue;
        NVMTLStructMember *m = [NVMTLStructMember new];
        m->_offset = [f0[@"field_offset"] unsignedLongValue]; m->_argIndex = [f0[@"argument_index"] unsignedLongValue];
        NSString *mk = [bufKeyPrefix stringByAppendingFormat:@"%lu", (unsigned long)m->_argIndex];
        m->_name = memberNames[mk] ?: [NSString stringWithFormat:@"field%lu", (unsigned long)m->_argIndex];
        NSString *tn = types[mk]; NSString *kind = kindAt[f0[@"field_offset"]];
        if ([kind isEqualToString:@"sampler"]) m->_dataType = MTLDataTypeSampler;
        else if ([kind isEqualToString:@"texture"]) m->_dataType = MTLDataTypeTexture;
        else if ([f0[@"resource_buffer_index"] isKindOfClass:[NSNumber class]]) m->_dataType = MTLDataTypePointer;
        else m->_dataType = tn ? nvmtl_datatype_for_air_name(tn) : MTLDataTypePointer;
        if (m->_dataType == MTLDataTypeTexture) { m->_texRef = [NVMTLTextureReferenceType new]; m->_texRef->_dataType = MTLDataTypeTexture; m->_texRef->_texDataType = MTLDataTypeFloat;
            m->_texRef->_texType = [tn rangeOfString:@"cube"].location != NSNotFound ? MTLTextureTypeCube : [tn rangeOfString:@"3d"].location != NSNotFound ? MTLTextureType3D
                                 : [tn rangeOfString:@"2d_array"].location != NSNotFound ? MTLTextureType2DArray : MTLTextureType2D;
            m->_texRef->_depth = [tn hasPrefix:@"depth"]; }
        if (m->_dataType == MTLDataTypePointer) { m->_ptr = [NVMTLPointerType new]; m->_ptr->_dataType = MTLDataTypePointer; m->_ptr->_elem = MTLDataTypeStruct; m->_ptr->_align = 16; }
        NSUInteger e = m->_offset + (m->_dataType == MTLDataTypeFloat4x4 ? 64 : m->_dataType == MTLDataTypeFloat3x3 ? 48 : 8);
        if (e > end) end = e;
        [members addObject:m];
    }
    NSArray *airPlain = [names[@"plain"] isKindOfClass:[NSDictionary class]] ? names[@"plain"][@(index)] : nil;
    if (!members.count && [airPlain isKindOfClass:[NSArray class]] && airPlain.count) {
        NSUInteger i = 0;
        for (NSDictionary *am in airPlain) {
            NVMTLStructMember *m = [NVMTLStructMember new];
            m->_offset = [am[@"off"] unsignedLongValue]; m->_argIndex = i++; m->_name = am[@"name"];
            m->_dataType = nvmtl_datatype_for_air_name(am[@"type"]);
            if (m->_dataType == MTLDataTypeNone) m->_dataType = MTLDataTypeStruct;
            NSUInteger e = m->_offset + [am[@"size"] unsignedLongValue]; if (e > end) end = e;
            [members addObject:m];
        }
    }
    if (!members.count && [binding[@"type_layout"] isKindOfClass:[NSDictionary class]]) {
        NSArray *ms = binding[@"type_layout"][@"Struct"];
        NSUInteger i = 0;
        for (NSDictionary *am in ms) {
            if (![am isKindOfClass:[NSDictionary class]]) continue;
            NVMTLStructMember *m = [NVMTLStructMember new];
            m->_offset = [am[@"offset"] unsignedLongValue]; m->_argIndex = i;
            NSString *mk = [bufKeyPrefix stringByAppendingFormat:@"%lu", (unsigned long)i];
            m->_name = memberNames[mk] ?: [NSString stringWithFormat:@"m%lu", (unsigned long)i];
            NSString *tn = types[mk]; m->_dataType = tn ? nvmtl_datatype_for_air_name(tn) : MTLDataTypeFloat;
            [members addObject:m]; i++;
        }
    }
    if (members.count) {
        [members sortUsingComparator:^NSComparisonResult(NVMTLStructMember *x, NVMTLStructMember *y) { return x->_offset < y->_offset ? NSOrderedAscending : x->_offset > y->_offset ? NSOrderedDescending : NSOrderedSame; }];
        a->_bufDataType = MTLDataTypeStruct;
        a->_bufStruct = [NVMTLStructType new]; a->_bufStruct->_dataType = MTLDataTypeStruct; a->_bufStruct->_members = members;
        if (!a->_bufSize) a->_bufSize = end;
    } else {
        NSString *tn = names[@"types"][key];
        a->_bufDataType = tn ? nvmtl_datatype_for_air_name(tn) : MTLDataTypeStruct;
        if (a->_bufDataType == MTLDataTypeTexture || a->_bufDataType == MTLDataTypeSampler) a->_bufDataType = MTLDataTypeStruct;
    }
    a->_bufPtr = [NVMTLPointerType new]; a->_bufPtr->_dataType = MTLDataTypePointer; a->_bufPtr->_elem = a->_bufDataType; a->_bufPtr->_access = a->_access;
    a->_bufPtr->_align = 16; a->_bufPtr->_size = a->_bufSize; a->_bufPtr->_isArgBuf = kindAt.count > 0 || [refl[@"argument_buffer_fields"] count] > 0; a->_bufPtr->_elemStruct = a->_bufStruct;
    return a;
}
NSArray<NVMTLArgument *> *nvmtl_arguments_for_function(NVMTLFunction *fn)
{
    if (!fn) return @[];
    @synchronized (fn) {
        if (fn->_arguments) return fn->_arguments;
        NSDictionary *refl = nvmtl_function_reflection(fn);
        NSDictionary *names = nvmtl_air_names(fn) ?: @{ @"args": @{}, @"members": @{}, @"types": @{} };
        NSMutableArray *out = [NSMutableArray new];
        NSMutableSet *seenBuf = [NSMutableSet new];
        for (NSDictionary *b in refl[@"bindings"]) {
            if (![b isKindOfClass:[NSDictionary class]]) continue;
            if (![b[@"param_index"] isKindOfClass:[NSNumber class]]) continue;
            NSString *kind = b[@"kind"]; NSUInteger idx = [b[@"metal_index"] unsignedLongValue];
            if ([kind isEqualToString:@"Buffer"]) {
                if ([seenBuf containsObject:@(idx)]) continue;
                [seenBuf addObject:@(idx)];
                [out addObject:nvmtl_build_buffer_argument(fn, idx, b, refl, names)];
            } else if ([kind isEqualToString:@"Texture"] || [kind isEqualToString:@"TextureArray"] || [kind isEqualToString:@"StorageImage"]) {
                NVMTLArgument *a = [NVMTLTextureArgument new]; a->_type = MTLArgumentTypeTexture; a->_index = idx; a->_active = nvmtl_binding_active(b);
                a->_name = names[@"args"][[NSString stringWithFormat:@"texture:%lu", (unsigned long)idx]] ?: [NSString stringWithFormat:@"texture%lu", (unsigned long)idx];
                a->_access = [kind isEqualToString:@"StorageImage"] ? MTLBindingAccessReadWrite : nvmtl_access_for(b[@"access"]);
                a->_texType = nvmtl_textype_for_shape(b[@"texture_shape"]); a->_texDataType = MTLDataTypeFloat;
                id loc = b[@"descriptor"]; a->_arrayLength = [loc isKindOfClass:[NSDictionary class]] && [loc[@"count"] unsignedLongValue] > 1 ? [loc[@"count"] unsignedLongValue] : 1;
                [out addObject:a];
            } else if ([kind isEqualToString:@"Sampler"]) {
                NVMTLArgument *a = [NVMTLArgument new]; a->_type = MTLArgumentTypeSampler; a->_index = idx; a->_active = nvmtl_binding_active(b); a->_arrayLength = 1;
                a->_name = names[@"args"][[NSString stringWithFormat:@"sampler:%lu", (unsigned long)idx]] ?: [NSString stringWithFormat:@"sampler%lu", (unsigned long)idx];
                [out addObject:a];
            }
        }
        [out sortUsingComparator:^NSComparisonResult(NVMTLArgument *x, NVMTLArgument *y) {
            if (x->_type != y->_type) return x->_type < y->_type ? NSOrderedAscending : NSOrderedDescending;
            return x->_index < y->_index ? NSOrderedAscending : x->_index > y->_index ? NSOrderedDescending : NSOrderedSame; }];
        NSMutableString *s = [NSMutableString new];
        for (NVMTLArgument *a in out) [s appendFormat:@" %@(%lu)=%@%@", a->_type == MTLArgumentTypeBuffer ? @"buffer" : a->_type == MTLArgumentTypeTexture ? @"texture" : @"sampler",
                                       (unsigned long)a->_index, a->_name, a->_bufStruct ? [NSString stringWithFormat:@"[%lu members, %lu B]", (unsigned long)a->_bufStruct->_members.count, (unsigned long)a->_bufSize] : @""];
        nvlog("REFL %s (%s): %lu argument(s)%s", fn->_fname.UTF8String ?: "?", fn->_stage.UTF8String ?: "?", (unsigned long)out.count, s.UTF8String);
        fn->_arguments = out;
        return out;
    }
}
NVMTLArgument *nvmtl_argument_for_buffer(NVMTLFunction *fn, NSUInteger index)
{
    for (NVMTLArgument *a in nvmtl_arguments_for_function(fn)) if (a->_type == MTLArgumentTypeBuffer && a->_index == index) return a;
    return nil;
}
static NSArray *nvmtl_stage_in_arguments(MTLRenderPipelineDescriptor *d)
{
    MTLVertexDescriptor *vd = d.vertexDescriptor; if (!vd || !d.vertexFunction) return @[];
    NSMutableSet *used = [NSMutableSet set];
    for (NSDictionary *va in nvmtl_function_reflection((NVMTLFunction *)d.vertexFunction)[@"vertex_attributes"])
        if ([va isKindOfClass:[NSDictionary class]] && [va[@"location"] isKindOfClass:[NSNumber class]]) [used addObject:va[@"location"]];
    NSMutableIndexSet *bufs = [NSMutableIndexSet indexSet], *live = [NSMutableIndexSet indexSet];
    for (NSUInteger i = 0; i < 31; i++) {
        MTLVertexAttributeDescriptor *at = vd.attributes[i]; if (at.format == MTLVertexFormatInvalid) continue;
        [bufs addIndex:at.bufferIndex]; if ([used containsObject:@(i)]) [live addIndex:at.bufferIndex];
    }
    NSMutableArray *out = [NSMutableArray array]; __block NSUInteger n = 0;
    [bufs enumerateIndexesUsingBlock:^(NSUInteger bi, BOOL *stop) {
        NVMTLStageInArgument *a = [NVMTLStageInArgument new];
        a->_type = MTLArgumentTypeBuffer; a->_index = bi; a->_active = [live containsIndex:bi]; a->_arrayLength = 1; a->_bufAlign = 4;
        a->_access = MTLBindingAccessReadOnly; a->_bufSize = vd.layouts[bi].stride; a->_bufDataType = MTLDataTypeStruct;
        a->_name = [NSString stringWithFormat:@"vertexBuffer.%lu", (unsigned long)n++];
        [out addObject:a];
    }];
    return out;
}
id nvmtl_render_reflection(MTLRenderPipelineDescriptor *d)
{
    NVMTLRenderPipelineReflection *r = [NVMTLRenderPipelineReflection new];
    r->_v = [nvmtl_stage_in_arguments(d) arrayByAddingObjectsFromArray:nvmtl_arguments_for_function((NVMTLFunction *)d.vertexFunction)];
    r->_f = nvmtl_arguments_for_function((NVMTLFunction *)d.fragmentFunction);
    return r;
}
void nvmtl_gl_tag_compute_reflection(id r, id fn);
id nvmtl_compute_reflection(id<MTLFunction> fn)
{
    NVMTLComputePipelineReflection *r = [NVMTLComputePipelineReflection new];
    r->_a = nvmtl_arguments_for_function((NVMTLFunction *)fn);
    nvmtl_gl_tag_compute_reflection(r, fn);
    return r;
}

NSDictionary *nvmtl_index_argument_fields(NSArray *fields) {
    NSMutableDictionary *index = [NSMutableDictionary new];
    for (NSDictionary *field in fields) {
        NSNumber *key = @([field[@"argument_index"] unsignedLongValue]);
        if (!index[key]) index[key] = field;
    }
    return [index copy];
}
@implementation NVMTLArgumentEncoder
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSUInteger)encodedLength {
    NSUInteger end = 0;
    for (NSDictionary *f in _fields) {
        NSUInteger e = [f[@"field_offset"] unsignedLongValue] + 8;
        if (e > end) end = e;
    }
    return MAX(end, _airSize) ?: 8;
}
- (NSUInteger)alignment { return _airAlign ?: 8; }
- (void)setArgumentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLBuffer *ab = (NVMTLBuffer *)b;
        uint64_t ava = ab ? (ab->_nativeBuf ? nvmtl_vk_native_buf_va(ab->_nativeBuf) : nvmtl_vk_buffer_address(&ab->_b)) : 0ull;
        if (nvmtl_native_bus_objc_encode_argbuf_set((__bridge void *)self, ava,
                ab ? (uint64_t)ab->_b.size : 0ull, (uint64_t)off, (uint64_t)[self encodedLength], &dec) ==
            NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: setArgumentBuffer:offset: fail-closed reject (entry argbuf)");
            return;
        }
    }
    _dst = (NVMTLBuffer *)b; _dstOffset = off; nvtrace("AE argbuf %p off %lu (%lu fields)", (__bridge void *)b, (unsigned long)off, (unsigned long)_fields.count); }
- (void)setArgumentBuffer:(id<MTLBuffer>)b startOffset:(NSUInteger)off arrayElement:(NSUInteger)i {
    [self setArgumentBuffer:b offset:off + i * [self encodedLength]];
}
- (void)dealloc { free(_offAt); _offAt = NULL; }
- (NSDictionary *)nvmtlFieldAt:(NSUInteger)index {
    return _fieldByIndex[@(index)];
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)index {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLBuffer *bb = (NVMTLBuffer *)b, *ab = _dst;
        uint64_t bva = bb ? (bb->_nativeBuf ? nvmtl_vk_native_buf_va(bb->_nativeBuf) : nvmtl_vk_buffer_address(&bb->_b)) : 0ull;
        uint64_t ava = ab ? (ab->_nativeBuf ? nvmtl_vk_native_buf_va(ab->_nativeBuf) : nvmtl_vk_buffer_address(&ab->_b)) : 0ull;
        if (nvmtl_native_bus_objc_encode_argbuf_bind((__bridge void *)self, ava,
                ab ? (uint64_t)ab->_b.size : 0ull, (uint64_t)_dstOffset, (uint32_t)index,
                bva, bb ? (uint64_t)bb->_b.size : 0ull, (uint64_t)off, 4u, &dec) ==
            NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: setBuffer:offset:atIndex: fail-closed reject (entry argbuf)");
            return;
        }
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b;
    if (!_dst || !nvmtl_buf_cpu(_dst)) { nvlog("argument encoder: no argument buffer set (or it is not host-visible)"); return; }
    NSDictionary *f = [self nvmtlFieldAt:index];
    if (!f) { nvlog("argument encoder: this function has no [[id(%lu)]] field — REFUSED", (unsigned long)index); return; }
    // The binding path checks the offset against the buffer length (nvmtl_vk_bind_buffer); this path
    // computes an address the shader will dereference, so it has to check the same thing.
    if (nb && off > nb->_b.size) {
        nvlog("argument encoder: offset %lu is past the %zu-byte buffer at [[id(%lu)]] - REFUSED",
              (unsigned long)off, nb->_b.size, (unsigned long)index);
        return;
    }
    uint64_t addr = nb ? nvmtl_vk_buffer_address(&nb->_b) + off : 0;
    const NSUInteger fieldOffset = [f[@"field_offset"] unsignedLongValue];
    const size_t size = _dst->_b.size;
    if (_dstOffset > size || fieldOffset > size - _dstOffset || 8 > size - _dstOffset - fieldOffset) {
        nvlog("argument encoder: field offset %lu+%lu does not fit %zu bytes — REFUSED", (unsigned long)_dstOffset, (unsigned long)fieldOffset, size); return;
    }
    NSUInteger at = _dstOffset + fieldOffset;
    if (at + 8 > _dst->_b.size) { nvlog("argument encoder: field at %lu is past the argument buffer (%zu bytes)", (unsigned long)at, _dst->_b.size); return; }
    memcpy((uint8_t *)nvmtl_buf_cpu(_dst) + at, &addr, 8);
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atIndex:(NSUInteger)index {
    NVMTLAccelerationStructure *a = [(id)as isKindOfClass:[NVMTLAccelerationStructure class]] ? (NVMTLAccelerationStructure *)as : nil;
    if (!a) { if (!as) return; [self setBuffer:(id<MTLBuffer>)as offset:0 atIndex:index]; return; }
    if (!_dst || !nvmtl_buf_cpu(_dst)) { nvlog("argument encoder: no argument buffer set (or it is not host-visible)"); return; }
    NSDictionary *f = [self nvmtlFieldAt:index];
    if (!f) { nvlog("argument encoder: this function has no [[id(%lu)]] field — REFUSED", (unsigned long)index); return; }
    /* An acceleration structure's field is its AS device address (what gpuResourceID reports),
       not the backing VkBuffer address the generic buffer path would write. */
    uint64_t addr = a->_as.addr ? a->_as.addr : nvmtl_vk_buffer_address(&a->_b);
    const NSUInteger fieldOffset = [f[@"field_offset"] unsignedLongValue];
    const size_t size = _dst->_b.size;
    if (_dstOffset > size || fieldOffset > size - _dstOffset || 8 > size - _dstOffset - fieldOffset) {
        nvlog("argument encoder: acceleration structure field offset %lu+%lu does not fit %zu bytes — REFUSED", (unsigned long)_dstOffset, (unsigned long)fieldOffset, size); return;
    }
    NSUInteger at = _dstOffset + fieldOffset;
    memcpy((uint8_t *)nvmtl_buf_cpu(_dst) + at, &addr, 8);
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])bs offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setBuffer:bs[k] offset:offs ? offs[k] : 0 atIndex:r.location + k];
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)index {
    if (!_dst || !nvmtl_buf_cpu(_dst)) { nvlog("argument encoder: setTexture: no argument buffer set (or it is not host-visible)"); return; }
    NSDictionary *f = [self nvmtlFieldAt:index];
    if (!f) { nvlog("argument encoder: setTexture:atIndex:%lu — this function has no [[id(%lu)]] field — REFUSED", (unsigned long)index, (unsigned long)index); return; }
    uint64_t handle = t ? [t gpuResourceID]._impl : 0;
    const NSUInteger fieldOffset = [f[@"field_offset"] unsignedLongValue];
    const size_t size = _dst->_b.size;
    if (_dstOffset > size || fieldOffset > size - _dstOffset || 8 > size - _dstOffset - fieldOffset) {
        nvlog("argument encoder: field offset %lu+%lu does not fit %zu bytes — REFUSED", (unsigned long)_dstOffset, (unsigned long)fieldOffset, size); return;
    }
    NSUInteger at = _dstOffset + fieldOffset;
    if (at + 8 > _dst->_b.size) { nvlog("argument encoder: texture field at %lu is past the argument buffer (%zu bytes)", (unsigned long)at, _dst->_b.size); return; }
    memcpy((uint8_t *)nvmtl_buf_cpu(_dst) + at, &handle, 8);
    nvtrace("AE tex id %lu -> %p+%lu handle 0x%llx", (unsigned long)index, (__bridge void *)_dst, (unsigned long)at, (unsigned long long)handle);
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [self setTexture:t ? t[k] : nil atIndex:r.location + k]; }
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)index {
    if (!_dst || !nvmtl_buf_cpu(_dst)) { nvlog("argument encoder: setSamplerState: no argument buffer set (or it is not host-visible)"); return; }
    NSDictionary *f = [self nvmtlFieldAt:index];
    if (!f) { nvlog("argument encoder: setSamplerState:atIndex:%lu — this function has no [[id(%lu)]] field — REFUSED", (unsigned long)index, (unsigned long)index); return; }
    uint64_t handle = s ? [s gpuResourceID]._impl : 0;
    const NSUInteger fieldOffset = [f[@"field_offset"] unsignedLongValue];
    const size_t size = _dst->_b.size;
    if (_dstOffset > size || fieldOffset > size - _dstOffset || 8 > size - _dstOffset - fieldOffset) {
        nvlog("argument encoder: field offset %lu+%lu does not fit %zu bytes — REFUSED", (unsigned long)_dstOffset, (unsigned long)fieldOffset, size); return;
    }
    NSUInteger at = _dstOffset + fieldOffset;
    if (at + 8 > _dst->_b.size) { nvlog("argument encoder: sampler field at %lu is past the argument buffer (%zu bytes)", (unsigned long)at, _dst->_b.size); return; }
    memcpy((uint8_t *)nvmtl_buf_cpu(_dst) + at, &handle, 8);
    nvtrace("AE samp id %lu -> %p+%lu handle 0x%llx", (unsigned long)index, (__bridge void *)_dst, (unsigned long)at, (unsigned long long)handle);
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [self setSamplerState:s ? s[k] : nil atIndex:r.location + k]; }
- (void)nvmtlPutHandle:(uint64_t)h atIndex:(NSUInteger)index what:(const char *)what {
    if (!_dst || !nvmtl_buf_cpu(_dst)) { nvlog("argument encoder: set%s: no argument buffer set (or it is not host-visible)", what); return; }
    NSDictionary *f = [self nvmtlFieldAt:index];
    if (!f) { nvlog("argument encoder: set%s:atIndex:%lu — this function has no [[id(%lu)]] field — REFUSED", what, (unsigned long)index, (unsigned long)index); return; }
    const size_t size = _dst->_b.size; const NSUInteger fo = [f[@"field_offset"] unsignedLongValue];
    if (_dstOffset > size || fo > size - _dstOffset || 8 > size - _dstOffset - fo) {
        nvlog("argument encoder: %s field at %lu+%lu is past the argument buffer (%zu bytes)", what, (unsigned long)_dstOffset, (unsigned long)fo, size); return; }
    memcpy((uint8_t *)nvmtl_buf_cpu(_dst) + _dstOffset + fo, &h, 8);
    nvtrace("AE %s id %lu -> %p+%lu handle 0x%llx", what, (unsigned long)index, (__bridge void *)_dst, (unsigned long)(_dstOffset + fo), (unsigned long long)h);
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p atIndex:(NSUInteger)i { [self nvmtlPutHandle:p ? p.gpuResourceID._impl : 0 atIndex:i what:"RenderPipelineState"]; }
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __unsafe_unretained [])p withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setRenderPipelineState:p ? p[k] : nil atIndex:r.location + k]; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p atIndex:(NSUInteger)i { [self nvmtlPutHandle:p ? p.gpuResourceID._impl : 0 atIndex:i what:"ComputePipelineState"]; }
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __unsafe_unretained [])p withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setComputePipelineState:p ? p[k] : nil atIndex:r.location + k]; }
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb atIndex:(NSUInteger)index {
    { static int said; if (icb && !said++) nvlog("argument encoder: setIndirectCommandBuffer: writes the ICB's gpuResourceID; GPU-side ICB "
                                             "execution and encoding stay UNSUPPORTED (this ICB is a CPU replay list) (said once)"); }
    [self nvmtlPutHandle:icb ? icb.gpuResourceID._impl : 0 atIndex:index what:"IndirectCommandBuffer"];
}
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __unsafe_unretained [])b withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setIndirectCommandBuffer:b ? b[k] : nil atIndex:r.location + k]; }
- (void *)constantDataAtIndex:(NSUInteger)index {
    if (!_offAt) {
        NSUInteger mx = 0; for (NSDictionary *fd in _fields) { NSUInteger a = [fd[@"argument_index"] unsignedLongValue]; if (a > mx) mx = a; }
        int64_t *o = (int64_t *)malloc((mx + 1) * sizeof *o);
        if (o) { for (NSUInteger k = 0; k <= mx; k++) o[k] = -1;
                 for (NSDictionary *fd in _fields) { NSUInteger a = [fd[@"argument_index"] unsignedLongValue]; if (o[a] < 0) o[a] = (int64_t)[fd[@"field_offset"] unsignedLongValue]; }
                 _offN = mx + 1; _offAt = o; }
    }
    if (!_offAt || index >= _offN || _offAt[index] < 0 || !_dst || !nvmtl_buf_cpu(_dst)) return NULL;
    const NSUInteger fieldOffset = (NSUInteger)_offAt[index];
    const size_t size = _dst->_b.size;
    if (_dstOffset >= size || fieldOffset >= size - _dstOffset) return NULL;
    return (uint8_t *)nvmtl_buf_cpu(_dst) + _dstOffset + fieldOffset;
}
@end

extern NSData *nvmtl_compile_library_entry(NSData *, NSString *, NSString *, NSString *, NSString **);
extern NSData *nvmtl_compile_library_entry_fc(NSData *, NSString *, NSString *, NSString *,
                                              const nullarc_air_nir_fc_spec_t *, uint32_t, NSString **);
@implementation NVMTLLibrary
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSData *)nvmtlEntrySpirv:(NSString *)name error:(NSError **)error {
    @synchronized(self) {
        NSData *cached = _compiledFns[name];
        if (cached) return cached;
    }

    NSData *air = _fns[name];
    NSString *ll = _airs[name], *stage = _stages[name];
    NSString *why = nil;
    NSData *spv = nvmtl_compile_library_entry(air, ll, stage, name, &why);
    if (!spv) {
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:3
                                           userInfo:@{NSLocalizedDescriptionKey:why ?: @"entry translation failed"}];
        return nil;
    }

    @synchronized(self) {
        NSData *won = _compiledFns[name];
        if (won) return won;
        if (!_compiledFns) _compiledFns = [NSMutableDictionary new];
        _compiledFns[name] = spv;
    }
    return spv;
}
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    NSData *spv = [_fns objectForKey:name];
    if (!spv && !_airs[name]) { nvlog("library: no function \"%s\" (this library holds %lu, externs %lu)", name.UTF8String, (unsigned long)(_fns.count + _airs.count), (unsigned long)_externs.count); return nil; }
    if (nvmtl_air_native_only()) {
        /* Item 318: strict mode compiles only the guarded gateway subset into
         * the native NIR/ACO NVSC result. Never defer, never fall back to the
         * legacy translator/SPIR-V path on refusal or missing compiler. */
        if (!spv) {
            nvlog("library: strict AIR mode refused function \"%s\": no compiled entry (no legacy translator fallback)", name.UTF8String);
            return nil;
        }
        NSError *te = nil;
        NSData *es = [self nvmtlEntrySpirv:name error:&te];
        if (!es) {
            nvlog("library: strict AIR mode refused function \"%s\": %s (no legacy translator fallback)",
                  name.UTF8String, te.localizedDescription.UTF8String ?: "entry compile failed");
            return nil;
        }
        NVMTLFunction *f = [NVMTLFunction new];
        f->_spirv = es; f->_fname = name; f->_stage = (_stages[name] ?: @""); f->_air = _airs[name]; f->_lib = self;
        return f;
    }
    if (spv && ([_stages[name] isEqualToString:@"mesh"] || [_stages[name] isEqualToString:@"object"])) {
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fname = name; f->_stage = _stages[name];
        f->_air = _airs[name]; f->_lib = self; return f;
    }
    if (spv && [_airs[name] rangeOfString:@"@air.dyld_lib_table"].location != NSNotFound) {
        nvlog("library: \"%s\" was compiled against a dynamic library - DEFERRED to pipeline creation", name.UTF8String);
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fname = name; f->_stage = (_stages[name] ?: @"");
        f->_air = _airs[name]; f->_lib = self; f->_needsLink = YES; return f;
    }
    if (spv && [_airs[name] rangeOfString:@"!\"air.intersection_function_table\""].location != NSNotFound) {
        nvlog("library: \"%s\" takes an intersection function table - DEFERRED to pipeline creation", name.UTF8String);
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fname = name; f->_stage = (_stages[name] ?: @"");
        f->_air = _airs[name]; f->_lib = self; f->_needsLink = YES; return f;
    }
    if (spv) { NSError *te = nil; NSData *es = [self nvmtlEntrySpirv:name error:&te];
        if (!es && _airs[name] && nvmtl_needs_visible_link(_airs[name], te.localizedDescription)) {
            nvlog("library: \"%s\" calls a visible function (by reference or table) - DEFERRED to pipeline creation", name.UTF8String);
            NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fname = name; f->_stage = (_stages[name] ?: @"");
            f->_air = _airs[name]; f->_lib = self; f->_needsLink = YES; return f;
        }
        if (!es && _airs[name] && ([te.localizedDescription rangeOfString:@"`air.constant`"].location != NSNotFound || [name hasPrefix:@"__entry_"])) {
            nvlog("library: \"%s\" has a by-value (air.constant) parameter - DEFERRED to newFunctionWithPluginData (OpenCL via AMOGL)", name.UTF8String);
            NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fname = name; f->_stage = (_stages[name] ?: @"kernel");
            f->_air = _airs[name]; f->_lib = self; return f;
        }
        spv = es; if (!spv) return nil; }
    NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = spv; f->_fname = name; f->_stage = (_stages[name] ?: @""); f->_air = _airs[name]; f->_lib = self; return f;
}
/* Wave 18A-2 (Item 270): read one MTLIndexedConstantValue entry. The class is SPI (no public header), so prefer
 * the object's own index/dataType/data accessors when present and fall back to the documented ivar layout.
 * Returns 0 for any shape this driver cannot read; callers fail closed instead of dropping the constant. */
static int nvmtl_indexed_constant_read(id v, NSUInteger *index, NSUInteger *dtype, const void **data)
{
    if (!v || !index || !dtype || !data) return 0;
    SEL si = NSSelectorFromString(@"index");
    SEL st = NSSelectorFromString(@"dataType");
    SEL sd = NSSelectorFromString(@"data");
    if ([v respondsToSelector:si] && [v respondsToSelector:st] && [v respondsToSelector:sd]) {
        *index = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, si);
        *dtype = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, st);
        *data = ((const void *(*)(id, SEL))objc_msgSend)(v, sd);
        return 1;
    }
    Ivar ii = class_getInstanceVariable([v class], "_index");
    Ivar it = class_getInstanceVariable([v class], "_dataType");
    Ivar id_ = class_getInstanceVariable([v class], "_data");
    if (!ii || !it || !id_) return 0;
    ptrdiff_t oi = ivar_getOffset(ii), ot = ivar_getOffset(it), od = ivar_getOffset(id_);
    if (oi < 0 || ot < 0 || od < 0) return 0;
    const uint8_t *base = (const uint8_t *)(__bridge void *)v;
    *index = *(const NSUInteger *)(base + oi);
    *dtype = *(const NSUInteger *)(base + ot);
    *data = *(const void *const *)(base + od);
    return 1;
}

static size_t nvmtl_fc_width(NSUInteger dataType)
{
    const struct { NSUInteger base; size_t bytes; } families[] = {
        {MTLDataTypeFloat,4},{MTLDataTypeHalf,2},{MTLDataTypeInt,4},{MTLDataTypeUInt,4},
        {MTLDataTypeShort,2},{MTLDataTypeUShort,2},{MTLDataTypeChar,1},{MTLDataTypeUChar,1},
        {MTLDataTypeBool,1},{MTLDataTypeLong,8},{MTLDataTypeULong,8}};
    for(size_t i=0;i<sizeof(families)/sizeof(families[0]);i++)
        if(dataType>=families[i].base && dataType<=families[i].base+3)
            return families[i].bytes*(dataType-families[i].base+1);
    switch (dataType) {
        case MTLDataTypeBool:  case MTLDataTypeChar:  case MTLDataTypeUChar:  return 1;
        case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf:  return 2;
        case MTLDataTypeInt:   case MTLDataTypeUInt:  case MTLDataTypeFloat:  return 4;
        case MTLDataTypeLong:  case MTLDataTypeULong:                          return 8;
        default: return 0;
    }
}
static NSData *nvmtl_compile_fragment_constants(NSData *air, NSString *name, NSArray *indexed, NSString **error)
{
    if (!nvmtl_air_nir_fc_enabled() || !indexed.count ||
        indexed.count > NULLARC_AIR_NIR_MAX_FC_SPECS) {
        if (error) *error = @"strict AIR: function constant count is outside the supported range";
        return nil;
    }
    nvmtl_air_nir_fc_entry entries[NULLARC_AIR_NIR_MAX_FC_SPECS];
    nullarc_air_nir_fc_spec_t specs[NULLARC_AIR_NIR_MAX_FC_SPECS];
    NSUInteger n = 0;
    for (id value in indexed) {
        NSUInteger index = 0, type = 0;
        const void *data = NULL;
        if (!nvmtl_indexed_constant_read(value, &index, &type, &data) ||
            index > UINT32_MAX || !data || n >= NULLARC_AIR_NIR_MAX_FC_SPECS) {
            if (error) *error = @"strict AIR: malformed indexed function constant";
            return nil;
        }
        const size_t byte_size = nvmtl_fc_width(type);
        if (!byte_size || byte_size > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES) {
            if (error) *error = @"strict AIR: unsupported function constant data type";
            return nil;
        }
        entries[n++] = (nvmtl_air_nir_fc_entry){
            .index = (uint32_t)index, .mtl_data_type = (uint32_t)type,
            .bytes = data, .byte_size = byte_size,
        };
    }
    uint32_t count = 0;
    uint8_t digest[32];
    char specString[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
    char diagnostic[160];
    if (nvmtl_air_nir_fc_encode(entries, n, specs, (uint32_t)n, &count, specString, sizeof specString,
                               digest, diagnostic, sizeof diagnostic) != NVMTL_AIR_NIR_OK) return nil;
    return nvmtl_compile_library_entry_fc(air, nil, @"fragment", name, specs, count, error);
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv error:(NSError **)error {
    if (error) *error = nil;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NSArray *fvals = nil;
        SEL fsel = NSSelectorFromString(@"newIndexedConstantArray");
        if (cv && [cv respondsToSelector:fsel]) fvals = ((id (*)(id, SEL))objc_msgSend)(cv, fsel);
        NSUInteger fn = fvals.count;
        uint32_t *fidx = fn ? calloc(fn, sizeof(uint32_t)) : NULL;
        uint32_t *ftyp = fn ? calloc(fn, sizeof(uint32_t)) : NULL;
        uint32_t *fsz = fn ? calloc(fn, sizeof(uint32_t)) : NULL;
        const void **fpay = fn ? calloc(fn, sizeof(void *)) : NULL;
        NSUInteger fm = 0;
        for (id v in fvals) {
            NSUInteger vi = 0, vt = 0; const void *vd = NULL;
            if (fm >= fn || !nvmtl_indexed_constant_read(v, &vi, &vt, &vd) || vi > UINT32_MAX) continue;
            fidx[fm] = (uint32_t)vi;
            ftyp[fm] = (uint32_t)vt;
            fpay[fm] = vd;
            fsz[fm] = (uint32_t)nvmtl_fc_width(vt);
            if (fpay[fm] && fsz[fm]) fm++;
        }
        NSString *fstage = name ? _stages[name] : nil;
        uint32_t stg = [fstage isEqualToString:@"vertex"] ? 2u : [fstage isEqualToString:@"fragment"] ? 3u : 1u;
        nvmtl_native_bus_objc_gate fg = nvmtl_native_bus_objc_encode_funcconst_specialize(
            name.UTF8String ?: "", stg, fidx, ftyp, fsz, (const void *const *)fpay, (uint32_t)fm, &dec);
        free(fidx); free(ftyp); free(fsz); free(fpay);
        if (fg == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            if (error) *error = nvmtl_native_bus_objc_make_error(NVMTL_NATIVE_BUS_OBJC_ENTRY_FUNCCONST, &dec);
            return nil;
        }
    }
    NSData *spv = [_fns objectForKey:name];
    if (nvmtl_air_native_only()) {
        if (!spv) {
            if (error) *error = [NSError errorWithDomain:@"NVMTL" code:1
                                        userInfo:@{NSLocalizedDescriptionKey: @"strict AIR mode: function has no compiled entry (no legacy translator fallback)"}];
            return nil;
        }
        NSArray *svals = nil, *snamed = nil;
        SEL nidx = NSSelectorFromString(@"newIndexedConstantArray");
        if (cv && [cv respondsToSelector:nidx]) svals = ((id (*)(id, SEL))objc_msgSend)(cv, nidx);
        SEL nnamed = NSSelectorFromString(@"newNamedConstantArray");
        if (cv && [cv respondsToSelector:nnamed]) snamed = ((id (*)(id, SEL))objc_msgSend)(cv, nnamed);
        if (svals.count || snamed.count) {
            NSString *why = nil;
            NSString *stage = _stages[name];
            NSData *native = nil;
            if (!snamed.count && [stage isEqualToString:@"fragment"])
                native = nvmtl_compile_fragment_constants(spv, name, svals, &why);
            if (native) {
                NVMTLFunction *f = [NVMTLFunction new];
                f->_spirv = native; f->_fname = name; f->_stage = stage; f->_air = _airs[name]; f->_lib = self;
                return f;
            }
            nvlog("library: strict AIR mode refused constant specialization of \"%s\" (no legacy translator fallback)", name.UTF8String);
            if (error) *error = [NSError errorWithDomain:@"NVMTL" code:3
                                        userInfo:@{NSLocalizedDescriptionKey: why ?: @"strict AIR: function constant specialization is not supported (no legacy translator fallback)"}];
            return nil;
        }
        id<MTLFunction> vf = [self newFunctionWithName:name];
        if (!vf) {
            if (error) *error = [NSError errorWithDomain:@"NVMTL" code:3
                                        userInfo:@{NSLocalizedDescriptionKey: @"strict AIR: entry compile failed (no legacy translator fallback)"}];
            return nil;
        }
        if (cv && [(id)vf isKindOfClass:[NVMTLFunction class]]) ((NVMTLFunction *)vf)->_fcv = cv;
        return vf;
    }
    if (!spv && _airs[name]) {
        if (cv) nvlog("library: visible function \"%s\" asked with constant values — carried on the function",
                      name.UTF8String);
        id<MTLFunction> vf = [self newFunctionWithName:name];
        if (cv && [(id)vf isKindOfClass:[NVMTLFunction class]]) ((NVMTLFunction *)vf)->_fcv = cv;
        return vf;
    }
    if (!spv) { nvlog("library: no function \"%s\" (this library holds %lu, externs %lu)", name.UTF8String,
                      (unsigned long)(_fns.count + _airs.count), (unsigned long)_externs.count);
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:1 userInfo:@{NSLocalizedDescriptionKey: @"no such function"}];
        return nil; }
    NSArray *vals = nil;
    SEL sel = NSSelectorFromString(@"newIndexedConstantArray");
    if (cv && [cv respondsToSelector:sel]) vals = ((id (*)(id, SEL))objc_msgSend)(cv, sel);
    SEL namedSel=NSSelectorFromString(@"newNamedConstantArray");
    NSArray *named=(cv && [cv respondsToSelector:namedSel]) ? ((id(*)(id,SEL))objc_msgSend)(cv,namedSel) : nil;
    if(named.count) {
        NSString *air=_airs[name];
        if(!air){if(error)*error=[NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"named constants require retained AIR"}];return nil;}
        NSRegularExpression *re=[NSRegularExpression regularExpressionWithPattern:@"^![0-9]+ = !\\{[^\\n]*\\.MTL_FC_INIT_[^\\n]*, !\"[^\"]+\", !\"([^\"]+)\", i32 ([0-9]+), i1 (?:true|false)\\}$" options:NSRegularExpressionAnchorsMatchLines error:NULL];
        NSMutableDictionary *indices=[NSMutableDictionary new];
        for(NSTextCheckingResult *m in [re matchesInString:air options:0 range:NSMakeRange(0,air.length)])
            indices[[air substringWithRange:[m rangeAtIndex:1]]]=@([[air substringWithRange:[m rangeAtIndex:2]] longLongValue]);
        MTLFunctionConstantValues *merged=[MTLFunctionConstantValues new];
        NSUInteger applied=0;
        for(id v in named) {
            Ivar ni=class_getInstanceVariable([v class],"_name"),ti=class_getInstanceVariable([v class],"_dataType"),di=class_getInstanceVariable([v class],"_data");
            if(!ni || !ti || !di){if(error)*error=[NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"unrecognized named-constant representation"}];return nil;}
            NSString *key=object_getIvar(v,ni);NSNumber *index=indices[key];
            if(!index)continue;
            const uint8_t *base=(const uint8_t *)(__bridge void *)v;
            NSUInteger type=*(const NSUInteger *)(base+ivar_getOffset(ti));
            const void *data=*(const void *const *)(base+ivar_getOffset(di));
            if(!data || !nvmtl_fc_width(type)){if(error)*error=[NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"unsupported named-constant type"}];return nil;}
            [merged setConstantValue:data type:type atIndex:index.unsignedIntegerValue];applied++;
        }
        for(id v in vals) {
            NSUInteger vi = 0, vt = 0; const void *vd = NULL;
            if (!nvmtl_indexed_constant_read(v, &vi, &vt, &vd) || !vd || !nvmtl_fc_width(vt)) {
                if(error)*error=[NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"unrecognized or unsupported indexed-constant representation"}];return nil;
            }
            [merged setConstantValue:vd type:vt atIndex:vi];
        }
        vals=((id(*)(id,SEL))objc_msgSend)(merged,sel);
        nvlog("named constants: %s applied %lu of %lu, merged %lu",name.UTF8String,(unsigned long)applied,(unsigned long)named.count,(unsigned long)vals.count);
    }
    if (vals.count == 0 && ([_stages[name] isEqualToString:@"mesh"] || [_stages[name] isEqualToString:@"object"]) && _airs[name]) {
        nvlog("newFunctionWithName:constantValues: \"%s\" is a %s function - %zu constant(s) DEFERRED to the mesh pipeline",
              name.UTF8String, [_stages[name] UTF8String], (size_t)0);
        if (error) *error = nil;
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fc = nil; f->_fname = name; f->_stage = _stages[name];
        f->_air = _airs[name]; f->_lib = self; f->_fcv = cv; return f;
    }
    if (vals.count == 0) {
        spv = [self nvmtlEntrySpirv:name error:error]; if (!spv) return nil;
        NVMTLFunction *f0 = [NVMTLFunction new];
        f0->_spirv = spv; f0->_fname = name; f0->_stage = (_stages[name] ?: @""); f0->_air = _airs[name]; f0->_lib = self; f0->_fcv = cv;
        nvlog("newFunctionWithName:constantValues: \"%s\" - no constants, unspecialized module (%lu B)",
              name.UTF8String, (unsigned long)spv.length);
        return f0;
    }
    NSUInteger capacity = vals.count;
        __attribute__((objc_precise_lifetime)) NSMutableData *packed = nvmtl_fc_storage(capacity);
        uint32_t *idx = packed.mutableBytes, *sz = idx ? idx + capacity : NULL;
        const uint8_t **pay = sz ? (const uint8_t **)(sz + capacity) : NULL;
        __attribute__((objc_precise_lifetime)) NSMutableData *dtypeBuf =
            capacity ? [NSMutableData dataWithLength:capacity * sizeof(uint32_t)] : nil;
        uint32_t *dtypes = (uint32_t *)dtypeBuf.mutableBytes;
        (void)pay; size_t n = 0;
    if (!packed || (capacity && !dtypes)) { if(error)*error=[NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"function constant storage allocation failed"}]; return nil; }
    for (id v in vals) {
        NSUInteger index = 0, dtype = 0; const void *vd = NULL;
        if (!nvmtl_indexed_constant_read(v, &index, &dtype, &vd) || index > UINT32_MAX) {
            nvlog("function constants: MTLIndexedConstantValue has an unreadable index/dataType/data shape - fail closed");
            if (error) *error = [NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"unrecognized indexed-constant representation"}];
            return nil;
        }
        const uint8_t *data = (const uint8_t *)vd;
        size_t w = nvmtl_fc_width(dtype);
        if (!w || !data) { nvlog("function constants: index %lu has data type %lu, which this driver does not encode", (unsigned long)index, (unsigned long)dtype);
            if (error) *error = [NSError errorWithDomain:@"NVMTL" code:2 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"function constant %lu: unsupported data type %lu", (unsigned long)index, (unsigned long)dtype]}];
            return nil; }
        idx[n] = (uint32_t)index; dtypes[n] = (uint32_t)dtype; sz[n] = (uint32_t)w; pay[n] = data; n++;
    }
    if (n != vals.count) {
        nvlog("function constants: read %zu of %lu MTLIndexedConstantValue entries - fail closed", n, (unsigned long)vals.count);
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey:@"unrecognized indexed-constant representation"}];
        return nil;
    }
    /* Stage 3 Phase 15 / Wave 10 (W10-NM3): marshal Metal MTLFunctionConstantValues into the AIR->NIR ABI table
     * (deterministic sorted nullarc_air_nir_fc_spec_t[] + canonical string/SHA-256 key) when the Stage 3 opt-in
     * is active; on any unsupported type or error, leave airFcSpecs nil so the pipeline transparently falls back
     * to nvmtl_translate_with_fc_cached (translator SPIR-V). Zero cost when no constants are supplied. */
    NSData *airFcSpecs = nil;
    NSString *airFcSpecStr = nil;
    NSData *airFcHash = nil;
    /* Wave 18A-2 (Item 270) graduation audit: encode-time FC gating mirrors the loader's exact-"1" opt-in via
     * nvmtl_air_nir_fc_enabled() (NVMTL_AIR_COMPILER_FC=0 overrides NVMTL_AIR_COMPILER_PHASE15=1). W18A-4
     * flips the default in nvmtl_air_nir_fc_selected() and here once live 780M proof is recorded; unsupported
     * constant types still fail closed in the loop above. */
    const int stage3_fc_optin = nvmtl_air_nir_fc_enabled() &&
        (nvmtl_air_nir_enabled() || nvmtl_air_nir_graphics_enabled() ||
         nvmtl_air_nir_g2_air_nir_enabled() || nvmtl_air_nir_phase15_enabled());
    if (n > 0 && _airs[name].length && stage3_fc_optin) {
        nvmtl_air_nir_fc_entry *entries =
            (nvmtl_air_nir_fc_entry *)calloc(n, sizeof(nvmtl_air_nir_fc_entry));
        nullarc_air_nir_fc_spec_t *specs =
            (nullarc_air_nir_fc_spec_t *)calloc(n, sizeof(nullarc_air_nir_fc_spec_t));
        uint8_t fcDigest[32];
        char fcStr[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
        char fcErr[256] = {0};
        fcStr[0] = 0;
        if (entries && specs) {
            for (size_t k = 0; k < n; k++) {
                entries[k].index = idx[k];
                entries[k].mtl_data_type = dtypes[k];
                entries[k].byte_size = sz[k];
                entries[k].bytes = pay[k];
            }
            uint32_t nspecs = 0;
            if (nvmtl_air_nir_fc_encode(entries, n, specs, (uint32_t)n, &nspecs,
                                        fcStr, sizeof fcStr, fcDigest, fcErr, sizeof fcErr) == NVMTL_AIR_NIR_OK &&
                nspecs > 0) {
                airFcSpecs = [NSData dataWithBytes:specs length:(size_t)nspecs * sizeof(nullarc_air_nir_fc_spec_t)];
                airFcSpecStr = [NSString stringWithUTF8String:fcStr];
                airFcHash = [NSData dataWithBytes:fcDigest length:sizeof fcDigest];
                /* Wave 18C W18C-NM2 (Item 273): _airFcHash is otherwise unconsumed (the loader recomputes the
                 * authoritative airc_spec_digest); surface its 8-byte prefix under NVMTL_RENDER_G2_LOG=1. */
                if (airFcHash && nvmtl_g2_runtime_log_enabled()) {
                    const uint8_t *hb = (const uint8_t *)airFcHash.bytes;
                    char fline[160];
                    (void)snprintf(fline, sizeof fline,
                                   "nvmtl-g2: FC specs hash=%02x%02x%02x%02x%02x%02x%02x%02x n=%zu",
                                   hb[0], hb[1], hb[2], hb[3], hb[4], hb[5], hb[6], hb[7], n);
                    nvmtl_g2_runtime_log_line(fline);
                }
            } else {
                nvlog("newFunctionWithName:constantValues: \"%s\" Wave 10 AIR FC encode fallback to SPIR-V: %s",
                      name.UTF8String, fcErr[0] ? fcErr : "unsupported");
                /* Legacy fail-closed marshaller (kept for older Stage 3 builds; rejects duplicate indices). */
                uint32_t legacy_n = 0;
                char legacy_err[256] = {0};
                if (nvmtl_air_nir_fc_marshal_metal(idx, dtypes, sz, pay, n, specs, (uint32_t)n,
                                                   &legacy_n, legacy_err, sizeof legacy_err) == NVMTL_AIR_NIR_OK &&
                    legacy_n > 0) {
                    airFcSpecs = [NSData dataWithBytes:specs
                                                length:(size_t)legacy_n * sizeof(nullarc_air_nir_fc_spec_t)];
                }
            }
        }
        free(entries);
        free(specs);
    }
    NSString *e = nil;
    NSMutableDictionary *constants=[NSMutableDictionary new];
    for(size_t k=0;k<n;k++){NSMutableArray *bytes=[NSMutableArray new];for(uint32_t j=0;j<sz[k];j++)[bytes addObject:@(pay[k][j])];constants[[@(idx[k]) stringValue]]=bytes;}
    if (([_stages[name] isEqualToString:@"mesh"] || [_stages[name] isEqualToString:@"object"]) && _airs[name]) {
        nvlog("newFunctionWithName:constantValues: \"%s\" is a %s function - %zu constant(s) DEFERRED to the mesh pipeline",
              name.UTF8String, [_stages[name] UTF8String], n);
        if (error) *error = nil;
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fc = [constants copy]; f->_fname = name; f->_stage = _stages[name];
        f->_air = _airs[name]; f->_lib = self; f->_fcv = cv;
        f->_airFcSpecs = airFcSpecs; f->_airFcSpecStr = airFcSpecStr; f->_airFcHash = airFcHash; return f;
    }
    // a function calling visible functions translates only once they are linked in: asking the translator first cost
    // ~4.5 minutes on MPS's depthwise convolution before it failed, on every run (failures are not cached, 2026-10-26)
    const BOOL vref = _airs[name] && nvmtl_needs_visible_link(_airs[name], nil);
    nvmtl_fc_expect_link(1);
    NSData *spec = vref ? nil : nvmtl_translate_with_fc_cached(_airs[name], _stages[name], name, constants, idx, sz, pay, n, &e);
    nvmtl_fc_expect_link(0);
    if (!spec && _airs[name] && (vref || nvmtl_needs_visible_link(_airs[name], e))) {
        nvlog("newFunctionWithName:constantValues: \"%s\" has visible-function references - DEFERRED to pipeline creation (%zu constant(s))", name.UTF8String, n);
        if (error) *error = nil;
        NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = nil; f->_fc = [constants copy]; f->_fname = name; f->_stage = (_stages[name] ?: @"");
        f->_air = _airs[name]; f->_lib = self; f->_fcv = cv; f->_needsLink = YES;
        f->_airFcSpecs = airFcSpecs; f->_airFcSpecStr = airFcSpecStr; f->_airFcHash = airFcHash; return f;
    }
    if (!spec) {
        nvlog("newFunctionWithName:constantValues: \"%s\" — %s", name.UTF8String, e.UTF8String ?: "specialization failed");
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:3 userInfo:@{NSLocalizedDescriptionKey: e ?: @"specialization failed"}];
        return nil;
    }
    nvlog("newFunctionWithName:constantValues: \"%s\" specialized with %zu constant(s)", name.UTF8String, n);
    NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = spec; f->_fc = [constants copy]; f->_fname = name; f->_stage = (_stages[name] ?: @""); f->_air = _airs[name]; f->_lib = self; f->_fcv = cv; f->_airFcSpecs = airFcSpecs; f->_airFcSpecStr = airFcSpecStr; f->_airFcHash = airFcHash; return f;
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv
          completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    if (!handler) return;
    NSError *err = nil;
    id<MTLFunction> f = [self newFunctionWithName:name constantValues:cv error:&err];
    handler(f, err);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(id)desc error:(NSError **)error {
    if (error) *error = nil;
    if (!desc) {
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:1
                             userInfo:@{NSLocalizedDescriptionKey: @"newFunctionWithDescriptor: nil descriptor"}];
        nvlog("newFunctionWithDescriptor: nil descriptor");
        return nil;
    }
    NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
    NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
    id cv = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
    if (![name isKindOfClass:[NSString class]] || !name.length) {
        if (error) *error = [NSError errorWithDomain:@"NVMTL" code:2
                             userInfo:@{NSLocalizedDescriptionKey: @"newFunctionWithDescriptor: descriptor has no name"}];
        nvlog("newFunctionWithDescriptor: %s has no usable name", object_getClassName(desc));
        return nil;
    }
    nvlog("newFunctionWithDescriptor: \"%s\"%s%s%s", name.UTF8String,
          spec.length ? " specializedName \"" : "", spec.length ? spec.UTF8String : "", spec.length ? "\"" : "");
    id<MTLFunction> f = cv ? [self newFunctionWithName:name constantValues:(MTLFunctionConstantValues *)cv error:error]
                           : [self newFunctionWithName:name];
    if (spec.length && [(id)f isKindOfClass:[NVMTLFunction class]]) ((NVMTLFunction *)f)->_specName = [spec copy];
    if (cv) return f;
    if (!f && error)
        *error = [NSError errorWithDomain:@"NVMTL" code:3
                  userInfo:@{NSLocalizedDescriptionKey:
                             [NSString stringWithFormat:@"this library has no function named %@", name]}];
    return f;
}
- (void)newFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    if (!handler) return;
    NSError *err = nil;
    id<MTLFunction> f = [self newFunctionWithDescriptor:desc error:&err];
    handler(f, err);
}
- (NSArray<NSString *> *)externFunctionNames {
    NSSet<NSString *> *x = nvmtl_mtlb_extern_names(_raw);
    return x.count ? x.allObjects : (_externs ?: @[]);
}

- (NSArray<NSString *> *)functionNames {
    NSMutableSet<NSString *> *s = [NSMutableSet setWithArray:_fns.allKeys];
    [s addObjectsFromArray:_airs.allKeys];
    [s minusSet:nvmtl_mtlb_extern_names(_raw)];
    return s.allObjects;
}

- (id)newExternFunctionWithName:(NSString *)name {
    if (![nvmtl_mtlb_extern_names(_raw) containsObject:name]) {
        nvlog("newExternFunctionWithName: \"%s\" is not an extern function of this library (%lu are)", name.UTF8String,
              (unsigned long)nvmtl_mtlb_extern_names(_raw).count);
        return nil;
    }
    id twin;
    @synchronized (self) { twin = [(id)gNVMTLMainDevice nvmtlAppleTwinOf:self]; }
    id f = [twin respondsToSelector:@selector(newExternFunctionWithName:)] ? [twin newExternFunctionWithName:name] : nil;
    if (!f) nvlog("newExternFunctionWithName: \"%s\" - the Apple twin %s it; answering nil (CI reports the kernel missing)",
                  name.UTF8String, twin ? "refused" : "could not be built for");
    return f;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
@end

#define NVMTL_RESID_PIPE (1ull << 61)
static uint64_t nvmtl_resid_pipe(id o, uint64_t *slot) {
    static uint64_t seq;
    @synchronized (o) { if (!*slot) *slot = __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED) | NVMTL_RESID_PIPE; }
    return *slot;
}

#pragma mark - pipeline state
@implementation NVMTLRenderPipelineState
- (void)dealloc {
    if (_strictSubmitPipeline) { nvmtl_submit_pipeline_destroy(_strictSubmitPipeline); _strictSubmitPipeline = NULL; }
    if (_strictPipeline) { nvmtl_air_render_pipeline_destroy(_strictPipeline); _strictPipeline = NULL; }
    else if (!_strictSubmitPipeline) nvmtl_vk_pipeline_destroy(&_p);
}
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSString *)label { return _descriptor.label; }
- (BOOL)supportIndirectCommandBuffers { return _descriptor.supportIndirectCommandBuffers; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID r; r._impl = _descriptor.supportIndirectCommandBuffers ? nvmtl_resid_pipe(self, &_resid) : 0; return r; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return 0; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
@end

#pragma mark - encoder
static void nvmtl_retain_resource(NVMTLCommandBuffer *cb, id resource) {
    if (!resource) return;
    if (!cb->_resources) cb->_resources = [NVMTLResSet new];
    [cb->_resources addObject:resource];
}

@implementation NVMTLCounter
- (NSString *)name { return MTLCommonCounterTimestamp; }
@end
@implementation NVMTLCounterSet
- (NSString *)name { return MTLCommonCounterSetTimestamp; }
- (NSArray *)counters { return _counters; }
@end
id<MTLCounterSet> nvmtl_timestamp_counter_set(void)
{
    static NVMTLCounterSet *set; static dispatch_once_t once;
    dispatch_once(&once, ^{ NVMTLCounterSet *s = [NVMTLCounterSet new]; s->_counters = @[[NVMTLCounter new]]; set = s; });
    return set;
}
@implementation NVMTLCounterSampleBuffer
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label ?: @""; }
- (NSUInteger)sampleCount { return _count; }
- (NSData *)resolveCounterRange:(NSRange)r {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        const nvmtl_native_bus_objc_gate qg = nvmtl_native_bus_objc_encode_query_resolve(
            (__bridge void *)self, (uint64_t)_count, (uint64_t)r.location, (uint64_t)r.length, &dec);
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: resolveCounterRange: fail-closed reject (entry query)");
            return nil;
        }
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH)
            nvmtl_native_bus_objc_mark_unsupported((__bridge void *)self, "query.resolve");
    }
    if (!r.length || r.location > _count || r.length > _count - r.location) {
        nvlog("resolveCounterRange: %lu+%lu is outside this buffer's %lu samples - nil", (unsigned long)r.location, (unsigned long)r.length, (unsigned long)_count);
        return nil;
    }
    NSMutableData *d = [NSMutableData dataWithLength:r.length * 8];
    if (nvmtl_vk_ts_read(_pool, (uint32_t)r.location, (uint32_t)r.length, d.mutableBytes)) { nvlog("resolveCounterRange: read FAILED - nil"); return nil; }
    return d;
}
- (void)dealloc { nvmtl_vk_ts_pool_destroy(_pool); _pool = NULL; }
@end
static void nvmtl_counter_recording_failed(NVMTLCommandBuffer *cb)
{
    cb->_c.encoding_error = 1;
    [cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
        code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"Counter recording failed"}]];
}
static void nvmtl_sample_counter(NVMTLCommandBuffer *cb, id sb, NSUInteger i, id who, BOOL barrier)
{
    static int said_foreign, said_range, said_fail;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLCounterSampleBuffer *sbp = [sb isKindOfClass:[NVMTLCounterSampleBuffer class]] ? (NVMTLCounterSampleBuffer *)sb : nil;
        int qk = ([who isKindOfClass:[NVMTLComputeCommandEncoder class]] ||
                  [who isKindOfClass:[NVMTLBlitCommandEncoder class]]) ? 1 : 0;
        const nvmtl_native_bus_objc_gate qg = nvmtl_native_bus_objc_encode_query_sample(
            (__bridge void *)cb, (__bridge void *)sb,
            (uint64_t)i, sbp ? (uint64_t)sbp->_count : 0ull, qk, &dec);
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: sampleCountersInBuffer: fail-closed reject (entry query)");
            nvmtl_counter_recording_failed(cb);
            return;
        }
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH)
            nvmtl_native_bus_objc_mark_unsupported((__bridge void *)cb, "query.sample");
    }
    if (![sb isKindOfClass:[NVMTLCounterSampleBuffer class]]) {
        if (said_foreign++ < 4) nvlog("%s sampleCountersInBuffer: %s is not a sample buffer this device made - not sampled", object_getClassName(who), sb ? object_getClassName(sb) : "nil");
        nvmtl_counter_recording_failed(cb); return;
    }
    NVMTLCounterSampleBuffer *b = sb;
    if (i >= b->_count) {
        if (said_range++ < 4) nvlog("%s sampleCountersInBuffer: index %lu is past the buffer's %lu samples - not sampled", object_getClassName(who), (unsigned long)i, (unsigned long)b->_count);
        nvmtl_counter_recording_failed(cb); return;
    }
    if (!cb->_resources) cb->_resources = [NVMTLResSet new];
    [cb->_resources addObject:b];
    if (nvmtl_vk_cmd_ts_write(&cb->_c, b->_pool, (uint32_t)i, barrier)) {
        nvmtl_counter_recording_failed(cb);
        if (said_fail++ < 4) nvlog("%s sampleCountersInBuffer: index %lu - recording failed", object_getClassName(who), (unsigned long)i);
    }
}

unsigned nvmtl_apps1_resolve_miss, nvmtl_apps1_resolve_extra, nvmtl_apps1_ds_resolve_miss;
@interface NVMTLRenderCommandEncoder () {
    unsigned _groupDepth, _dumpDepth;
    NSString *_dumpName;
    BOOL _dumpPso;
    @public nvmtl_g1_shadow_encoder_t *_g1Shadow; /* G1b read-only shadow dry-run profiler (NULL unless NVMTL_RENDER_SHADOW_PROFILE=1) */
    @public nvmtl_g1_runtime_capture *_g1Cap;     /* Item 166: opt-in G1a native render capture (NULL unless NVMTL_RENDER_BACKEND=native) */
    @public nvmtl_g2_runtime_capture *_g2Cap;     /* Item 171: opt-in G2 3D native render capture (NULL unless NVMTL_RENDER_G2=1) */
    uint32_t _stencilRefF, _stencilRefB;          /* G2 3D stencil reference tracking */
    int _depthClipClamp;                          /* G2 3D depth clip mode: 0=clip, 1=clamp */
    NVMTLTexture *_strictTargets[NVMTL_AIR_RENDER_MAX_TARGETS];
    NVMTLTexture *_strictFragmentTextures[NVMTL_AIR_RENDER_MAX_TEXTURES];
    nvmtl_air_render_raster_state_t _strictRaster;
    uint32_t _strictPassFirstDraw;
    BOOL _strictClearOnLoad;
}
- (void)nvmtlDumpBoundFragmentBuffers;
@end

/* ---- Native Render G1b Read-Only Shadow Dry-Run Profiler Helpers (Item 150) ----
 * Strictly inert unless NVMTL_RENDER_SHADOW_PROFILE=1 (single cached atomic branch on default path).
 * Never alters any rendered pixel, command buffer, pipeline, or RADV submission. */
static void nvmtl_g1_shadow_nvlog_sink(const char *line, void *user)
{
    (void)user;
    if (line && line[0]) nvlog("%s", line);
}

static void nvmtl_g1_shadow_ensure_sink(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        nvmtl_g1_shadow_set_log_sink(nvmtl_g1_shadow_nvlog_sink, NULL);
    });
}

static void nvmtl_g1_shadow_fill_surface(NVMTLTexture *t,
                                         uint32_t level,
                                         uint32_t slice,
                                         int is_rt,
                                         nvmtl_g1_surface_desc *out)
{
    memset(out, 0, sizeof *out);
    if (!t) return;
    NVMTLTexture *root = t->_parent ? t->_parent : t;
    nvk_image *im = [t nvi];
    out->format = nvmtl_g1_shadow_map_mtl_pixel_format((uint32_t)t->_fmt);
    out->tex_type = nvmtl_g1_shadow_map_mtl_texture_type((uint32_t)[t textureType]);
    out->width = im ? im->w : (uint32_t)[t width];
    out->height = im ? im->h : (uint32_t)[t height];
    out->mip_level = t->_baseLevel + level;
    out->slice = t->_baseSlice + slice;
    out->mip_count = (uint32_t)[t mipmapLevelCount];
    out->array_length = (uint32_t)[t arrayLength];
    out->sample_count = (im && im->samples > 0u) ? im->samples : (uint32_t)[t sampleCount];
    if (out->sample_count == 0u) out->sample_count = 1u;
    out->last_owner = NVMTL_G1_OWNER_RADV;
    out->has_storage_write = (!is_rt && ((t->_usage & MTLTextureUsageShaderWrite) != 0 || t->_stex)) ? 1 : 0;

    if (root->_surf) {
        out->is_iosurface = 1;
        out->surface_id = (uint32_t)IOSurfaceGetID(root->_surf);
        out->plane = (uint32_t)root->_plane;
        out->generation = root->_ssGeneration;
        out->is_display_target = root->_drawable ? 1 : 0;
        out->surfshare_bound = (root->_ssBindEpoch != 0ull && root->_ssGeneration != 0u) ? 1 : 0;
        out->row_pitch_bytes = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(root->_surf, root->_plane);
        if (out->row_pitch_bytes == 0u) out->row_pitch_bytes = (uint32_t)IOSurfaceGetBytesPerRow(root->_surf);
        out->alloc_bytes = (uint64_t)IOSurfaceGetAllocSize(root->_surf);
        if (root->_hostOn) {
            out->tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
            /* Shadow-only synthetic canonical 256B-aligned VMID B probe VA when host-backed linear
             * IOSurface is ready for VMID B import (never emitted to any hardware IB in shadow mode). */
            const uint64_t sid_tag = ((uint64_t)(out->surface_id ? out->surface_id : 1u) << 16);
            out->vmid_b_va = 0xFFFF800010000000ull + (sid_tag & 0x0FFFFFFF00ull);
            out->vmid_a_va = nvmtl_vk_buffer_address(&root->_hostBuf);
        } else if (root->_hostCopy) {
            out->tiling = NVMTL_G1_TILING_PRIVATE_COPY;
        } else {
            out->tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
        }
    } else if (root->_backBuf) {
        out->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        out->row_pitch_bytes = (uint32_t)root->_backBPR;
        out->alloc_bytes = (uint64_t)(root->_backBuf->_b.size > root->_backOff
                                          ? (root->_backBuf->_b.size - root->_backOff)
                                          : 0u);
        out->vmid_a_va = nvmtl_vk_buffer_address(&root->_backBuf->_b) + (uint64_t)root->_backOff;
        if (root->_backBuf->_nativeBuf) {
            out->vmid_b_va = nvmtl_vk_native_buf_va(root->_backBuf->_nativeBuf) + (uint64_t)root->_backOff;
        }
        /* Wave 17 integration (Item 269): linear 2D-array slice stride = row pitch * height. */
        if (out->array_length > 1u)
            out->slice_stride_bytes = (uint64_t)out->row_pitch_bytes * (uint64_t)out->height;
    } else if (root->_g2NativeBuf && root->_g2NativeSize > 0ull && root->_g2NativePitch > 0u) {
        /* Wave 16 W16-NM3: plain color/sampled texture with a coherent linear VMID-B backing (planner I-2).
         * Emit the same LINEAR_BUFFER descriptor as the buffer-backed path so the T# encoder samples it.
         * Depth/stencil planes have _g2NativePitch == 0 and never take this branch. */
        out->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        out->row_pitch_bytes = root->_g2NativePitch;
        out->alloc_bytes = root->_g2NativeSize;
        out->vmid_b_va = nvmtl_vk_native_buf_va(root->_g2NativeBuf);
        out->vmid_a_va = 0ull;
        /* Wave 17 integration (Item 269): linear 2D-array plane slice stride (pitch * height). */
        if (out->array_length > 1u)
            out->slice_stride_bytes = root->_g2NativeSliceStride
                                          ? (uint64_t)root->_g2NativeSliceStride
                                          : (uint64_t)root->_g2NativePitch * (uint64_t)out->height;
    } else if (root->_g2NativeBuf && root->_g2NativeSize > 0ull && root->_g2NativePitch == 0u) {
        /* Wave 18A-4 (Item 270): private VMID-B G2 depth plane (D32F / D16; depth/stencil plans have
         * _g2NativePitch == 0, 64 KiB-aligned SW_64KB_Z_X backing). NVMTL_G1_TILING_TILED_64KB_Z_X carries
         * sw_mode 24 and row_pitch_bytes stays 0 (tiled planes have no linear pitch). Only the G2
         * sampled-depth seam consumes this tiling for D32F/D16; the G1 planner/runtime keeps it
         * fail-closed (NVMTL_G1_FB_TILED_SURFACE), and RADV-only planes below stay OPTIMAL_TILED. */
        out->tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
        out->row_pitch_bytes = 0u;
        out->alloc_bytes = root->_g2NativeSize;
        out->vmid_b_va = nvmtl_vk_native_buf_va(root->_g2NativeBuf);
        out->vmid_a_va = 0ull;
    } else {
        out->tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
        const uint32_t bpp = nvmtl_g1_format_bpp(out->format);
        out->row_pitch_bytes = bpp ? (((out->width * bpp) + 255u) & ~255u) : 0u;
        out->alloc_bytes = im ? (uint64_t)im->alloc : 0ull;
    }
}

static void nvmtl_g1_shadow_fill_pipeline(NVMTLRenderPipelineState *p,
                                          uint32_t frag_tex_count,
                                          int has_mask_tex,
                                          nvmtl_g1_pipeline_desc *out)
{
    memset(out, 0, sizeof *out);
    out->wave_size = 32u;
    out->color_write_mask = 0xFu;
    out->archetype = NVMTL_G1_SHADER_UNKNOWN;
    out->blend = NVMTL_G1_BLEND_OPAQUE;
    if (!p) return;

    MTLRenderPipelineDescriptor *d = p->_descriptor;
    MTLRenderPipelineColorAttachmentDescriptor *ca0 = d ? d.colorAttachments[0] : nil;
    if (ca0) {
        out->color_write_mask = (uint8_t)((uint32_t)ca0.writeMask & 0xFu);
        int uses_bc = 0;
        out->blend = nvmtl_g1_shadow_classify_mtl_blend(
            ca0.blendingEnabled ? 1 : 0,
            (uint32_t)ca0.rgbBlendOperation,
            (uint32_t)ca0.alphaBlendOperation,
            (uint32_t)ca0.sourceRGBBlendFactor,
            (uint32_t)ca0.destinationRGBBlendFactor,
            (uint32_t)ca0.sourceAlphaBlendFactor,
            (uint32_t)ca0.destinationAlphaBlendFactor,
            &uses_bc);
        out->uses_blend_color = uses_bc;
    }
    out->uses_fbfetch = (p->_p.fetch_mask != 0u) ? 1 : 0;
    out->uses_storage_write = (p->_p.stex_hi[1] != 0u) ? 1 : 0;
    out->is_tessellation = (p->_p.tess != 0u) ? 1 : 0;
    out->has_vertex_descriptor = (p->_p.vin_mask != 0u) ? 1 : 0;
    out->archetype = nvmtl_g1_shadow_infer_archetype(
        p->_vname ? p->_vname.UTF8String : NULL,
        p->_fname ? p->_fname.UTF8String : NULL,
        frag_tex_count,
        has_mask_tex,
        out->has_vertex_descriptor,
        out->is_tessellation);
}

static void nvmtl_g1_shadow_fill_sampler(NVMTLSamplerState *ns, nvmtl_g1_sampler_desc *out)
{
    memset(out, 0, sizeof *out);
    out->min_filter = NVMTL_G1_FILTER_NEAREST;
    out->mag_filter = NVMTL_G1_FILTER_NEAREST;
    out->address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    out->address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    out->max_anisotropy = 1u;
    if (!ns) return;
    out->unnormalized_coords = (ns->_pixelState != nil) ? 1 : 0;
    if (ns->_s.full_state) {
        const nvmtl_sampler_desc *sd = &ns->_s.desc;
        out->min_filter = sd->min_filter ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
        out->mag_filter = sd->mag_filter ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
        out->address_u = nvmtl_g1_shadow_map_mtl_wrap(sd->address_s);
        out->address_v = nvmtl_g1_shadow_map_mtl_wrap(sd->address_t);
        out->max_anisotropy = sd->max_anisotropy ? sd->max_anisotropy : 1u;
        out->compare_enable = (sd->compare_function != 0u) ? 1 : 0;
        out->custom_border_color = ((sd->address_s == 5u || sd->address_t == 5u) && sd->border_color > 2u) ? 1 : 0;
    } else {
        out->min_filter = ns->_s.linear ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
        out->mag_filter = ns->_s.linear ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
        out->address_u = ns->_s.repeat ? NVMTL_G1_WRAP_REPEAT : NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        out->address_v = ns->_s.repeat ? NVMTL_G1_WRAP_REPEAT : NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    }
}

static void nvmtl_g1_shadow_capture_pass(NVMTLRenderCommandEncoder *e,
                                         MTLRenderPassDescriptor *d,
                                         BOOL hasPriorEnc)
{
    if (!nvmtl_g1_shadow_enabled() || !e || !d) return;
    nvmtl_g1_shadow_ensure_sink();
    nvmtl_g1_shadow_encoder_t *sh = nvmtl_g1_shadow_encoder_create();
    if (!sh) return;
    e->_g1Shadow = sh;

    uint32_t ncol = 0u;
    for (uint32_t i = 0u; i < NVMTL_NCOL; i++) {
        if (d.colorAttachments[i].texture) ncol++;
    }
    const NSUInteger customSamples = [d getSamplePositions:NULL count:0];
    nvmtl_g1_shadow_encoder_set_pass_info(
        sh,
        ncol,
        d.depthAttachment.texture != nil ? 1 : 0,
        d.stencilAttachment.texture != nil ? 1 : 0,
        customSamples > 0 ? 1 : 0,
        (uint32_t)d.renderTargetWidth,
        (uint32_t)d.renderTargetHeight,
        (uint32_t)d.renderTargetArrayLength,
        d.visibilityResultBuffer != nil ? 1 : 0,
        hasPriorEnc ? 1 : 0);

    MTLRenderPassColorAttachmentDescriptor *ca0 = d.colorAttachments[0];
    if (ca0 && ca0.texture && [(id)ca0.texture isKindOfClass:[NVMTLTexture class]]) {
        nvmtl_g1_color_attachment_desc g1ca;
        memset(&g1ca, 0, sizeof g1ca);
        nvmtl_g1_shadow_fill_surface((NVMTLTexture *)ca0.texture,
                                     (uint32_t)ca0.level,
                                     (uint32_t)ca0.slice,
                                     1,
                                     &g1ca.surface);
        g1ca.load_action = nvmtl_g1_shadow_map_mtl_load_action((uint32_t)ca0.loadAction);
        g1ca.store_action = nvmtl_g1_shadow_map_mtl_store_action((uint32_t)ca0.storeAction);
        g1ca.has_resolve_texture = (ca0.resolveTexture != nil) ? 1 : 0;
        MTLClearColor cc = ca0.clearColor;
        g1ca.clear_color[0] = (float)cc.red;
        g1ca.clear_color[1] = (float)cc.green;
        g1ca.clear_color[2] = (float)cc.blue;
        g1ca.clear_color[3] = (float)cc.alpha;
        nvmtl_g1_shadow_encoder_set_color0(sh, &g1ca);
    }
}

/* ---- Item 166: Native Render G1a Offscreen Capture Helpers ----
 * Allocated per NVMTLRenderCommandEncoder ONLY when the strict opt-in gate is active
 * (NVMTL_RENDER_BACKEND=native + exact NVMTL_RENDER_ALLOW_PROC + no NVMTL_NO_NATIVE_RENDER=1).
 * Mirrors the exact encoder state into the pure-C capture so a single eligible pass can be
 * encoded/submitted on IP_GFX at commit; any refusal falls back to the untouched RADV path. */
static void nvmtl_g1_runtime_capture_pass(NVMTLRenderCommandEncoder *e,
                                          MTLRenderPassDescriptor *d,
                                          BOOL hasPriorEnc)
{
    if (!e || !d || !nvmtl_g1_runtime_enabled()) return;
    if (e->_cb) e->_cb->_nativeRenderUsed = YES;
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    e->_g1Cap = cap;
    if (!cap) return;

    uint32_t ncol = 0u;
    for (uint32_t i = 0u; i < NVMTL_NCOL; i++) {
        if (d.colorAttachments[i].texture) ncol++;
    }
    const NSUInteger customSamples = [d getSamplePositions:NULL count:0];
    nvmtl_g1_runtime_capture_set_pass_info(
        cap,
        ncol,
        d.depthAttachment.texture != nil ? 1 : 0,
        d.stencilAttachment.texture != nil ? 1 : 0,
        customSamples > 0 ? 1 : 0,
        (uint32_t)d.renderTargetWidth,
        (uint32_t)d.renderTargetHeight,
        (uint32_t)d.renderTargetArrayLength,
        d.visibilityResultBuffer != nil ? 1 : 0,
        hasPriorEnc ? 1 : 0);

    MTLRenderPassColorAttachmentDescriptor *ca0 = d.colorAttachments[0];
    if (ca0 && ca0.texture && [(id)ca0.texture isKindOfClass:[NVMTLTexture class]]) {
        NVMTLTexture *c0Tex = (NVMTLTexture *)ca0.texture;
        NVMTLTexture *c0Root = c0Tex->_parent ? c0Tex->_parent : c0Tex;
        if (c0Root->_surf && c0Root->_hostOn) {
            c0Root->_ssWantShare = YES;
            nvmtl_surface_ensure_shared(c0Root);
            (void)nvmtl_vk_native_iosurface_prepare_import((uint32_t)IOSurfaceGetID(c0Root->_surf),
                                                           (uint32_t)c0Root->_plane);
        }
        nvmtl_g1_color_attachment_desc g1ca;
        memset(&g1ca, 0, sizeof g1ca);
        nvmtl_g1_shadow_fill_surface(c0Tex,
                                     (uint32_t)ca0.level,
                                     (uint32_t)ca0.slice,
                                     1,
                                     &g1ca.surface);
        g1ca.load_action = nvmtl_g1_shadow_map_mtl_load_action((uint32_t)ca0.loadAction);
        g1ca.store_action = nvmtl_g1_shadow_map_mtl_store_action((uint32_t)ca0.storeAction);
        g1ca.has_resolve_texture = (ca0.resolveTexture != nil) ? 1 : 0;
        MTLClearColor cc = ca0.clearColor;
        g1ca.clear_color[0] = (float)cc.red;
        g1ca.clear_color[1] = (float)cc.green;
        g1ca.clear_color[2] = (float)cc.blue;
        g1ca.clear_color[3] = (float)cc.alpha;
        nvmtl_g1_runtime_capture_set_color0(cap, &g1ca);
        if (nvmtl_g1_shadow_diff_enabled() && e->_cb)
            e->_cb->_nativeRenderDiffColor0 = c0Tex;
    }
    const float zero_blend[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g1_runtime_capture_set_blend_color(cap, zero_blend);
}

static void nvmtl_g1_capture_bind_buffer(nvmtl_g1_runtime_capture *cap,
                                         int is_fragment,
                                         uint32_t slot,
                                         NVMTLBuffer *nb,
                                         uint64_t off)
{
    if (!cap || !nb) return;
    const uint64_t va_b = nb->_nativeBuf ? (nvmtl_vk_native_buf_va(nb->_nativeBuf) + off) : 0ull;
    const uint64_t va_a = nvmtl_vk_buffer_address(&nb->_b) + off;
    if (is_fragment)
        nvmtl_g1_runtime_capture_set_fragment_buffer(cap, slot, va_b, va_a, nb->_nativeBuf, (uint64_t)nb->_b.size, off);
    else
        nvmtl_g1_runtime_capture_set_vertex_buffer(cap, slot, va_b, va_a, nb->_nativeBuf, (uint64_t)nb->_b.size, off);
}

/* ---- Item 171: Native Render G2 3D Offscreen Capture Helpers ----
 * Allocated per NVMTLRenderCommandEncoder ONLY when the strict G2 opt-in gate is active (default OFF,
 * independent of G1). Mirrors 3D pass attachments and fixed-function state into the pure-C G2 capture;
 * any unsupported state fails closed to the untouched RADV path at commit. */
/* Wave 17 W17-NM1: per-CB G2 plane usage + encoder-order helpers (used by capture + commit). */
static void nvmtl_cb_g2_plane_note(NVMTLCommandBuffer *cb, void *native_buf, uint32_t flags)
{
    if (!cb || !native_buf) return;
    nvmtl_g2_plane_note(cb->_g2Planes, &cb->_g2PlaneCount, native_buf, flags);
}

static void nvmtl_cb_note_encoder(NVMTLCommandBuffer *cb, uint8_t kind)
{
    if (!cb) return;
    if (cb->_encSeqN < (unsigned)(sizeof(cb->_encSeq) / sizeof(cb->_encSeq[0])))
        cb->_encSeq[cb->_encSeqN++] = kind;
    else
        cb->_encSeqN = 0xFFFFFFFFu; /* overflow: mixed-CB sequence classification fails closed */
}

static int nvmtl_cb_prior_has_non_render(NVMTLCommandBuffer *cb)
{
    if (!cb) return 0;
    if (cb->_encSeqN == 0xFFFFFFFFu) return 1;
    for (unsigned i = 0u; i < cb->_encSeqN; i++)
        if (cb->_encSeq[i] != NVMTL_MIXED_ENC_KIND_RENDER) return 1;
    return 0;
}

static void nvmtl_g2_fill_color_att(NVMTLTexture *t,
                                    MTLRenderPassColorAttachmentDescriptor *ca,
                                    nvmtl_g2_runtime_color_attachment *out)
{
    memset(out, 0, sizeof *out);
    if (!t || !ca) return;
    out->width = (uint32_t)[t width];
    out->height = (uint32_t)[t height];
    out->format = (uint32_t)t.pixelFormat;
    out->sample_count = (uint32_t)t.sampleCount;
    if (out->sample_count == 0u) out->sample_count = 1u;
    out->load_action = (uint32_t)ca.loadAction;
    out->store_action = (uint32_t)ca.storeAction;
    out->has_resolve = (ca.resolveTexture != nil) ? 1 : 0;
    MTLClearColor cc = ca.clearColor;
    out->clear_color[0] = (float)cc.red;
    out->clear_color[1] = (float)cc.green;
    out->clear_color[2] = (float)cc.blue;
    out->clear_color[3] = (float)cc.alpha;
    /* Wave 8A / W8-N2: linear host-backed IOSurface color target. The pure-C runtime resolves
     * its selector-23 VMID-B mapping (pinning a lease) from this descriptor; an unavailable
     * cache/cookie/import fails closed there with gpu_va == 0. */
    if (!t->_parent && !t->_viewParent && t->_surf && t->_hostOn) {
        nvmtl_g1_surface_desc gs;
        memset(&gs, 0, sizeof gs);
        nvmtl_g1_shadow_fill_surface(t, 0u, 0u, 1, &gs);
        out->is_iosurface = 1;
        out->iosurf = gs;
        out->width = gs.width;
        out->height = gs.height;
        out->pitch_bytes = gs.row_pitch_bytes;
        out->vmid_a_va = gs.vmid_a_va;
        out->vmid_a_bytes = gs.vmid_a_va ? gs.alloc_bytes : 0ull;
        out->gpu_va = 0ull; /* resolved fail-closed in nvmtl_g2_runtime_capture_set_color_attachment */
        return;
    }
    /* Only buffer-backed linear or opt-in G2 4x MSAA VMID-B surfaces are eligible (views fail closed). */
    if (t->_parent || t->_viewParent) return;
    NVMTLBuffer *bb = t->_backBuf;
    if (bb && bb->_nativeBuf && bb->_b.size > t->_backOff) {
        const uint64_t nbva = nvmtl_vk_native_buf_va(bb->_nativeBuf);
        const uint64_t rem = (uint64_t)(bb->_b.size - t->_backOff);
        out->native_buf = bb->_nativeBuf;
        out->native_buf_va = nbva;
        out->native_buf_size = (uint64_t)bb->_b.size;
        out->gpu_va = nbva + (uint64_t)t->_backOff;
        out->vmid_a_va = nvmtl_vk_buffer_address(&bb->_b) + (uint64_t)t->_backOff;
        out->pitch_bytes = (uint32_t)t->_backBPR;
        uint64_t span = (uint64_t)out->pitch_bytes * (uint64_t)out->height;
        if (span == 0ull || span > rem) span = rem;
        out->vmid_a_bytes = span;
    } else if (t->_g2NativeBuf && t->_g2NativeSize > 0ull && t->_g2NativePitch > 0u) {
        /* Wave 16 W16-NM3: plain color attachment with a coherent linear VMID-B backing allocated by the
         * I-2 color surface planner (non-multisample 2D color formats). Fail closed unless pitch*height fits
         * inside the allocated VMID-B plane. */
        const uint64_t span = (uint64_t)t->_g2NativePitch * (uint64_t)out->height;
        if (span == 0ull || span > t->_g2NativeSize) return;
        const uint64_t nbva = nvmtl_vk_native_buf_va(t->_g2NativeBuf);
        if (nbva == 0ull) return;
        out->native_buf = t->_g2NativeBuf;
        out->native_buf_va = nbva;
        out->native_buf_size = t->_g2NativeSize;
        out->gpu_va = nbva;
        out->vmid_a_va = 0ull;
        out->vmid_a_bytes = 0ull;
        out->pitch_bytes = t->_g2NativePitch;
    } else {
        return;
    }
    /* Wave 7C / P10-3b: optional 4x -> 1x resolve target backing (buffer-backed linear only). */
    if (ca.resolveTexture && [(id)ca.resolveTexture isKindOfClass:[NVMTLTexture class]]) {
        NVMTLTexture *rt = (NVMTLTexture *)ca.resolveTexture;
        out->resolve_format = (uint32_t)rt.pixelFormat;
        out->resolve_width = (uint32_t)[rt width];
        out->resolve_height = (uint32_t)[rt height];
        if (!rt->_parent && !rt->_viewParent) {
            NVMTLBuffer *rb = rt->_backBuf;
            if (rb && rb->_nativeBuf && rb->_b.size > rt->_backOff) {
                const uint64_t rva = nvmtl_vk_native_buf_va(rb->_nativeBuf) + (uint64_t)rt->_backOff;
                const uint64_t rrem = (uint64_t)(rb->_b.size - rt->_backOff);
                out->resolve_native_buf = rb->_nativeBuf;
                out->resolve_native_buf_va = nvmtl_vk_native_buf_va(rb->_nativeBuf);
                out->resolve_native_buf_size = (uint64_t)rb->_b.size;
                out->resolve_gpu_va = rva;
                out->resolve_vmid_a_va = nvmtl_vk_buffer_address(&rb->_b) + (uint64_t)rt->_backOff;
                out->resolve_pitch_bytes = (uint32_t)rt->_backBPR;
                uint64_t rspan = (uint64_t)out->resolve_pitch_bytes * (uint64_t)out->resolve_height;
                if (rspan == 0ull || rspan > rrem) rspan = rrem;
                out->resolve_vmid_a_bytes = rspan;
            }
        }
    }
}

static void nvmtl_g2_fill_depth_plane(NVMTLTexture *t,
                                      uint64_t *gpu_va, uint64_t *va_a, uint64_t *va_a_bytes,
                                      void **native_buf, uint64_t *native_buf_va, uint64_t *native_buf_size)
{
    *gpu_va = 0ull; *va_a = 0ull; *va_a_bytes = 0ull;
    *native_buf = NULL; *native_buf_va = 0ull; *native_buf_size = 0ull;
    if (!t || t->_parent || t->_viewParent) return;
    NVMTLBuffer *bb = t->_backBuf;
    if (bb && bb->_nativeBuf && bb->_b.size > t->_backOff) {
        const uint64_t nbva = nvmtl_vk_native_buf_va(bb->_nativeBuf);
        const uint64_t rem = (uint64_t)(bb->_b.size - t->_backOff);
        *native_buf = bb->_nativeBuf;
        *native_buf_va = nbva;
        *native_buf_size = (uint64_t)bb->_b.size;
        *gpu_va = nbva + (uint64_t)t->_backOff;
        *va_a = nvmtl_vk_buffer_address(&bb->_b) + (uint64_t)t->_backOff;
        uint64_t span = (uint64_t)t->_backBPR * (uint64_t)[t height];
        if (span == 0ull || span > rem) span = rem;
        *va_a_bytes = span;
        return;
    }
    if (t->_g2NativeBuf && t->_g2NativeSize > 0ull) {
        const uint64_t nbva = nvmtl_vk_native_buf_va(t->_g2NativeBuf);
        *native_buf = t->_g2NativeBuf;
        *native_buf_va = nbva;
        *native_buf_size = t->_g2NativeSize;
        *gpu_va = nbva;
    }
}

static void nvmtl_g2_runtime_capture_pass(NVMTLRenderCommandEncoder *e,
                                          MTLRenderPassDescriptor *d,
                                          BOOL hasPriorEnc)
{
    if (!e || !d || !nvmtl_g2_runtime_enabled()) return;
    if (e->_cb) e->_cb->_nativeRenderG2Used = YES;
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    e->_g2Cap = cap;
    if (!cap) return;

    uint32_t ncol = 0u;
    for (uint32_t i = 0u; i < NVMTL_NCOL; i++) {
        if (d.colorAttachments[i].texture) ncol++;
    }
    const NSUInteger customSamples = [d getSamplePositions:NULL count:0];
    nvmtl_g2_runtime_capture_set_pass_info(
        cap,
        ncol,
        d.depthAttachment.texture != nil ? 1 : 0,
        d.stencilAttachment.texture != nil ? 1 : 0,
        customSamples > 0 ? 1 : 0,
        (uint32_t)d.renderTargetWidth,
        (uint32_t)d.renderTargetHeight,
        (uint32_t)d.renderTargetArrayLength,
        d.visibilityResultBuffer != nil ? 1 : 0,
        hasPriorEnc ? 1 : 0);

    for (uint32_t i = 0u; i < NVMTL_NCOL && i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        nvmtl_g2_runtime_color_attachment g2ca;
        if ([(id)ca.texture isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *g2t = (NVMTLTexture *)ca.texture;
            NVMTLTexture *g2rt = g2t->_parent ? g2t->_parent : g2t;
            if (g2rt->_surf && g2rt->_hostOn) {
                g2rt->_ssWantShare = YES;
                nvmtl_surface_ensure_shared(g2rt);
                (void)nvmtl_vk_native_iosurface_prepare_import((uint32_t)IOSurfaceGetID(g2rt->_surf),
                                                               (uint32_t)g2rt->_plane);
            }
            nvmtl_g2_fill_color_att(g2t, ca, &g2ca);
            /* Wave 17 W17-NM1: classify this plane for overwrite-aware desync recovery. Only a full-overwrite
             * attachment (Clear, or DontCare with full Store) is recoverable; Load/DontCare-discard stays unsafe. */
            if (g2ca.native_buf) {
                const uint32_t pf = nvmtl_g2_plane_action_is_full_overwrite(g2ca.load_action, g2ca.store_action)
                    ? NVMTL_G2_PLANE_F_OVERWRITE : NVMTL_G2_PLANE_F_UNSAFE;
                nvmtl_cb_g2_plane_note(e->_cb, g2ca.native_buf, pf);
                /* Wave 18C W18C-NM3 (Item 273): color render-target attachment write. */
                nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, g2ca.native_buf);
            }
            if (g2ca.resolve_native_buf) {
                nvmtl_cb_g2_plane_note(e->_cb, g2ca.resolve_native_buf, NVMTL_G2_PLANE_F_UNSAFE);
                nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, g2ca.resolve_native_buf);
            }
            /* Wave 16 W16-NM3: fail closed on any non-zero attachment subresource (render-to-mip/slice/plane is
             * not modeled by G2 yet — never silently target mip 0 / slice 0). */
            if (!nvmtl_g2_attachment_subresource_supported((uint32_t)ca.level, (uint32_t)ca.slice,
                                                           (uint32_t)ca.depthPlane)) {
                /* Wave 18B (Item 272): record the offending color attachment/plane subresource. */
                nvmtl_g2_runtime_capture_note_attachment_subresource(cap, 0u, i, (uint32_t)ca.level,
                                                                     (uint32_t)ca.slice,
                                                                     (uint32_t)ca.depthPlane);
                nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
                g2ca.gpu_va = 0ull;
            }
            if (i == 0u && nvmtl_g1_shadow_diff_enabled() && e->_cb)
                e->_cb->_nativeRenderDiffColor0 = g2t;
        } else {
            memset(&g2ca, 0, sizeof g2ca);
            g2ca.width = (uint32_t)ca.texture.width;
            g2ca.height = (uint32_t)ca.texture.height;
            g2ca.format = (uint32_t)ca.texture.pixelFormat;
            g2ca.sample_count = (uint32_t)(ca.texture.sampleCount ? ca.texture.sampleCount : 1u);
            g2ca.load_action = (uint32_t)ca.loadAction;
            g2ca.store_action = (uint32_t)ca.storeAction;
            g2ca.has_resolve = (ca.resolveTexture != nil) ? 1 : 0;
        }
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &g2ca);
    }

    id<MTLTexture> dt = d.depthAttachment.texture;
    id<MTLTexture> st = d.stencilAttachment.texture;
    if (dt || st) {
        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        id<MTLTexture> dm = dt ? dt : st;
        da.width = (uint32_t)dm.width;
        da.height = (uint32_t)dm.height;
        da.sample_count = (uint32_t)(dm.sampleCount ? dm.sampleCount : 1u);
        da.format = dt ? (uint32_t)dt.pixelFormat : 0u;
        da.stencil_format = st ? (uint32_t)st.pixelFormat : 0u;
        da.load_action = dt ? (uint32_t)d.depthAttachment.loadAction : 0u;
        da.store_action = dt ? (uint32_t)d.depthAttachment.storeAction : 0u;
        da.stencil_load_action = st ? (uint32_t)d.stencilAttachment.loadAction : 0u;
        da.stencil_store_action = st ? (uint32_t)d.stencilAttachment.storeAction : 0u;
        da.clear_depth = (float)d.depthAttachment.clearDepth;
        da.clear_stencil = (uint8_t)((uint32_t)d.stencilAttachment.clearStencil & 0xFFu);
        da.has_resolve = ((dt && d.depthAttachment.resolveTexture != nil) ||
                          (st && d.stencilAttachment.resolveTexture != nil)) ? 1 : 0;
        da.stencil_separate = (dt && st && dt != st) ? 1 : 0;
        if (dt && [(id)dt isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *dtex = (NVMTLTexture *)dt;
            nvmtl_g2_fill_depth_plane(dtex, &da.z_gpu_va, &da.z_vmid_a_va, &da.z_vmid_a_bytes,
                                      &da.z_native_buf, &da.z_native_buf_va, &da.z_native_buf_size);
            /* Wave 11 W11-NM3: when a Metal Depth32Float_Stencil8 texture has split GFX11 Z + S8
             * VMID-B planes allocated, bind the dedicated 64 KiB-aligned S8 plane cleanly. */
            if (!da.stencil_separate && dtex->_g2StencilNativeBuf && dtex->_g2StencilNativeSize > 0ull &&
                (!st || st == dt)) {
                const uint64_t sva = nvmtl_vk_native_buf_va(dtex->_g2StencilNativeBuf);
                da.stencil_separate = 1;
                da.stencil_gpu_va = sva;
                da.stencil_native_buf = dtex->_g2StencilNativeBuf;
                da.stencil_native_buf_va = sva;
                da.stencil_native_buf_size = dtex->_g2StencilNativeSize;
            }
        }
        if (da.stencil_separate && da.stencil_gpu_va == 0ull && st && [(id)st isKindOfClass:[NVMTLTexture class]]) {
            nvmtl_g2_fill_depth_plane((NVMTLTexture *)st, &da.stencil_gpu_va, &da.stencil_vmid_a_va,
                                      &da.stencil_vmid_a_bytes, &da.stencil_native_buf,
                                      &da.stencil_native_buf_va, &da.stencil_native_buf_size);
        }
        /* Wave 16 W16-NM3: fail closed on non-zero depth/stencil attachment level/slice/depthPlane.
         * Wave 18B (Item 272): record the offending attachment/plane subresource for diagnostics. */
        {
            const int depth_sub_bad = dt && !nvmtl_g2_attachment_subresource_supported(
                (uint32_t)d.depthAttachment.level, (uint32_t)d.depthAttachment.slice,
                (uint32_t)d.depthAttachment.depthPlane);
            const int stencil_sub_bad = st && !nvmtl_g2_attachment_subresource_supported(
                (uint32_t)d.stencilAttachment.level, (uint32_t)d.stencilAttachment.slice,
                (uint32_t)d.stencilAttachment.depthPlane);
            if (depth_sub_bad || stencil_sub_bad) {
                if (depth_sub_bad)
                    nvmtl_g2_runtime_capture_note_attachment_subresource(
                        cap, 1u, 0u, (uint32_t)d.depthAttachment.level,
                        (uint32_t)d.depthAttachment.slice, (uint32_t)d.depthAttachment.depthPlane);
                else
                    nvmtl_g2_runtime_capture_note_attachment_subresource(
                        cap, 2u, 0u, (uint32_t)d.stencilAttachment.level,
                        (uint32_t)d.stencilAttachment.slice, (uint32_t)d.stencilAttachment.depthPlane);
                nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
                da.z_gpu_va = 0ull;
                da.stencil_gpu_va = 0ull;
            }
        }
        /* Wave 17 W17-NM1: classify depth/stencil planes for overwrite-aware desync recovery. */
        if (da.z_native_buf) {
            const uint32_t zf = nvmtl_g2_plane_action_is_full_overwrite(da.load_action, da.store_action)
                ? NVMTL_G2_PLANE_F_OVERWRITE : NVMTL_G2_PLANE_F_UNSAFE;
            nvmtl_cb_g2_plane_note(e->_cb, da.z_native_buf, zf);
            nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, da.z_native_buf);
        }
        if (da.stencil_native_buf) {
            uint32_t sf = NVMTL_G2_PLANE_F_UNSAFE;
            if (da.stencil_separate &&
                nvmtl_g2_plane_action_is_full_overwrite(da.stencil_load_action, da.stencil_store_action))
                sf = NVMTL_G2_PLANE_F_OVERWRITE;
            nvmtl_cb_g2_plane_note(e->_cb, da.stencil_native_buf, sf);
            nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, da.stencil_native_buf);
        }
        nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    }
    const float zero_blend[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g2_runtime_capture_set_blend_color(cap, zero_blend);
}

/*
 * G2 capture binding helper for buffer slots.
 */
static void nvmtl_g2_capture_bind_buffer(NVMTLCommandBuffer *cb,
                                         nvmtl_g2_runtime_capture *cap,
                                         int is_fragment,
                                         uint32_t slot,
                                         NVMTLBuffer *nb,
                                         uint64_t off,
                                         uint32_t stride)
{
    if (!cap || !nb) return;
    /* A plane bound as a vertex/fragment buffer is read by the pass: never overwrite-recoverable. */
    if (nb->_nativeBuf) {
        nvmtl_cb_g2_plane_note(cb, nb->_nativeBuf, NVMTL_G2_PLANE_F_UNSAFE);
        nvmtl_cb_g2_plane_mark_read((__bridge void *)cb, nb->_nativeBuf);
    }
    const uint64_t va_b = nb->_nativeBuf ? (nvmtl_vk_native_buf_va(nb->_nativeBuf) + off) : 0ull;
    const uint64_t va_a = nvmtl_vk_buffer_address(&nb->_b) + off;
    /* Item 275: a Private binding is G2-admissible only through its G2 private mirror; mark the
     * slot even when the mirror is absent so G2 refuses compute-P3-only private backings. */
    const int is_priv = (nb->_storage == MTLStorageModePrivate) ? 1 : 0;
    void *pm = is_priv ? nvmtl_vk_native_buf_g2_private_mirror(nb->_nativeBuf) : NULL;
    /* Item 287: a Managed binding is G2-admissible only through the ordered shadow snapshot mirror
     * (selected by the default-OFF exact-"1" gate). Mark the slot when the gate is active even if
     * allocation failed so validation refuses with the managed-mirror diagnostic. No copy here. */
    const int is_managed = (nb->_storage == MTLStorageModeManaged &&
                            nvmtl_vk_native_render_g2_managed_buf_optin_process()) ? 1 : 0;
    void *mm = is_managed ? nvmtl_vk_native_buf_g2_managed_mirror(nb->_nativeBuf) : NULL;
    if (is_fragment)
        nvmtl_g2_runtime_capture_set_fragment_buffer(cap, slot, va_b, va_a, nb->_nativeBuf,
                                                     (uint64_t)nb->_b.size, off);
    else
        nvmtl_g2_runtime_capture_set_vertex_buffer(cap, slot, va_b, va_a, nb->_nativeBuf,
                                                   (uint64_t)nb->_b.size, off, stride);
    /* Item 294: capture the real Metal storage class for the read-only binding diagnostic regardless of
     * whether the Private/Managed mirror gates are off (diagnostic metadata only; no behavior change). */
    const uint32_t storage_class = (nb->_storage == MTLStorageModePrivate) ? NVMTL_G2_BUF_STORAGE_PRIVATE
                                 : (nb->_storage == MTLStorageModeManaged) ? NVMTL_G2_BUF_STORAGE_MANAGED
                                 : (nb->_storage == MTLStorageModeShared) ? NVMTL_G2_BUF_STORAGE_SHARED
                                 : NVMTL_G2_BUF_STORAGE_UNKNOWN;
    nvmtl_g2_runtime_capture_mark_buffer_storage(cap, is_fragment, slot, storage_class);
    if (is_priv) nvmtl_g2_runtime_capture_mark_private_mirror(cap, is_fragment, slot, pm);
    if (is_managed) nvmtl_g2_runtime_capture_mark_managed_mirror(cap, is_fragment, slot, mm);
}

/* Current dynamic vertex stride for a buffer slot (0 = unset/static). */
static inline uint32_t nvmtl_capture_vstride(const NVMTLRenderCommandEncoder *e, NSUInteger i)
{
    if (!e || i >= NVMTL_NVIN) return 0u;
    return ((e->_vstrideSet & (1u << i)) != 0u) ? e->_vstride[i] : 0u;
}

@interface NVMTLRenderCommandEncoder () { @public nvmtl_ws_enc_state *_wsState; } @end

static inline nvmtl_ws_enc_state *nvmtl_ws_enc_ensure(NVMTLRenderCommandEncoder *e) {
    if (!e || !nvmtl_ws_hotpath_enabled()) return NULL;
    if (!e->_wsState) e->_wsState = nvmtl_ws_enc_pool_acquire(nvmtl_ws_default_enc_pool());
    return e->_wsState;
}

static inline int nvmtl_ws_enc_apply_topology(NVMTLRenderCommandEncoder *e, unsigned type) {
    nvmtl_ws_enc_state *ws = e->_wsState;
    if (ws && !e->_cb->_c.nobind && !nvmtl_ws_enc_set_topology(ws, type)) return 0;
    int rc = nvmtl_vk_cmd_set_topology(&e->_cb->_c, type);
    if (ws && (rc != 0 || e->_cb->_c.nobind)) nvmtl_ws_enc_invalidate_topology(ws);
    return rc;
}

/* Item 325: strict AIR offline render capture helpers. The render encoder
 * records pass/pipeline/bindings/draws into the pure-C capture and never enters
 * the Vulkan/RADV command buffer or native transport in strict mode. */
static void nvmtl_strict_render_enc_fail(NVMTLCommandBuffer *cb, NSString *msg)
{
    nvlog("strict AIR render encoder refused: %s", msg.UTF8String ?: "?");
    if (!cb) return;
    NSError *e = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                     code:MTLCommandBufferErrorInternal
                                 userInfo:@{ NSLocalizedDescriptionKey: (msg ?: @"strict AIR render encoder refused") }];
    [cb nvmtlRecordEncodingError:e];
}

static void nvmtl_strict_render_bind_samplers(NVMTLRenderCommandEncoder *enc, uint32_t stage,
                                             const id<MTLSamplerState> __unsafe_unretained samplers[],
                                             const float *lo, const float *hi, BOOL clamped, NSRange range)
{
    if (enc->_strictEnded) {
        nvmtl_strict_render_enc_fail(enc->_cb, @"strict AIR render encoder: operation after endEncoding is refused");
        return;
    }
    const BOOL fragment = stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT;
    if (range.location > NVMTL_AIR_RENDER_MAX_SAMPLERS ||
        range.length > NVMTL_AIR_RENDER_MAX_SAMPLERS - range.location ||
        (range.length && (!samplers || (clamped && (!lo || !hi))))) {
        nvmtl_strict_render_enc_fail(enc->_cb, fragment ? @"strict AIR render: invalid fragment sampler range" :
                                                         @"strict AIR render: invalid vertex sampler range");
        return;
    }

    nvmtl_g1_sampler_desc states[NVMTL_AIR_RENDER_MAX_SAMPLERS];
    const nvmtl_g1_sampler_desc *bindings[NVMTL_AIR_RENDER_MAX_SAMPLERS] = {0};
    NSString *why = fragment ? @"strict AIR render: invalid fragment sampler binding" :
                               @"strict AIR render: invalid vertex sampler binding";
    if (fragment && range.location == 0u && range.length == 1u)
        why = @"strict AIR render: invalid S0 sampler binding";
    for (NSUInteger i = 0; i < range.length; i++) {
        NVMTLSamplerState *sampler = (NVMTLSamplerState *)samplers[i];
        if (!sampler) continue;
        if (![sampler isKindOfClass:[NVMTLSamplerState class]] || !sampler->_strictSampler) {
            nvmtl_strict_render_enc_fail(enc->_cb, why);
            return;
        }
        states[i] = sampler->_strictSamplerDesc;
        if (clamped) {
            states[i].min_lod = lo[i];
            states[i].max_lod = hi[i];
        }
        bindings[i] = &states[i];
    }
    if (nvmtl_air_render_capture_bind_samplers(enc->_cb->_strictRenderCapture, stage,
            (uint32_t)range.location, (uint32_t)range.length, bindings) != NVMTL_AIR_RENDER_OK)
        nvmtl_strict_render_enc_fail(enc->_cb, why);
}

@implementation NVMTLRenderCommandEncoder
- (void)dealloc {
    if (_wsState) {
        nvmtl_ws_enc_pool_release(nvmtl_ws_default_enc_pool(), _wsState);
        _wsState = NULL;
    }
    if (_g1Shadow) {
        nvmtl_g1_shadow_encoder_destroy(_g1Shadow);
        _g1Shadow = NULL;
    }
    if (_g1Cap) {
        nvmtl_g1_runtime_capture_destroy(_g1Cap);
        _g1Cap = NULL;
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_capture_destroy(_g2Cap);
        _g2Cap = NULL;
    }
}
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
- (unsigned long long)globalTraceObjectID { return nvmtl_global_trace_id(self); }
static NSMutableDictionary *g_sampvar; static pthread_mutex_t g_sampvar_lock = PTHREAD_MUTEX_INITIALIZER;
extern unsigned char *CC_SHA256(const void *data, uint32_t len, unsigned char *md);
static char kNVMTLSampvarAir;
static NSString *nvmtl_air_digest(NVMTLFunction *f) {
    if (!f) return @"-";
    NSString *h = objc_getAssociatedObject(f, &kNVMTLSampvarAir); if (h) return h;
    NSData *u = [f->_air dataUsingEncoding:NSUTF8StringEncoding]; unsigned char md[32];
    CC_SHA256(u.bytes, (uint32_t)u.length, md);
    NSMutableString *x = [NSMutableString stringWithCapacity:64]; for (int i = 0; i < 32; i++) [x appendFormat:@"%02x", md[i]];
    objc_setAssociatedObject(f, &kNVMTLSampvarAir, x, OBJC_ASSOCIATION_RETAIN_NONATOMIC); return x;
}
static NSString *nvmtl_sampvar_key(MTLRenderPipelineDescriptor *d, NVMTLFunction *vf, NVMTLFunction *ff, NSData *skey) {
    static int off = -1; if (off < 0) off = getenv("NVMTL_NO_SAMPVAR") != NULL;
    if (off || !d || !vf || !vf->_air || (ff && !ff->_air)) return nil;
    MTLRenderPipelineDescriptor *c = [d copy]; c.vertexFunction = nil; c.fragmentFunction = nil; c.label = @"";
    for (MTLLinkedFunctions *lf in @[c.vertexLinkedFunctions ?: (id)[NSNull null], c.fragmentLinkedFunctions ?: (id)[NSNull null]]) {
        if ((id)lf == [NSNull null]) continue;
        if (lf.functions.count || lf.binaryFunctions.count || lf.groups.count || lf.privateFunctions.count) return nil;
    }
    NSString *ds = c.description; NSRange nl = [ds rangeOfString:@"\n"];
    if (nl.location != NSNotFound) ds = [ds substringFromIndex:nl.location];
    static NSRegularExpression *addr; static dispatch_once_t once;
    dispatch_once(&once, ^{ addr = [NSRegularExpression regularExpressionWithPattern:@"0x[0-9a-fA-F]+" options:0 error:NULL]; });
    ds = [addr stringByReplacingMatchesInString:ds options:0 range:NSMakeRange(0, ds.length) withTemplate:@"@"];
    NSString *sk = [[NSString alloc] initWithData:skey encoding:NSUTF8StringEncoding] ?: @"";
    return [NSString stringWithFormat:@"%@|%@|%@|%@||%@|%@|%@|%@||%@||%@", nvmtl_air_digest(vf), vf->_fname, vf->_stage, vf->_fc ?: @{},
            nvmtl_air_digest(ff), ff ? ff->_fname : @"", ff ? ff->_stage : @"", ff ? (ff->_fc ?: @{}) : @{}, sk, ds];
}
static id nvmtl_sampvar_get(NSString *k) {
    if (!k) return nil;
    pthread_mutex_lock(&g_sampvar_lock); id e = g_sampvar[k]; pthread_mutex_unlock(&g_sampvar_lock);
    if (e) nvlog("sampvar: device cache HIT - a new pipeline state of the same shaders + samplers + descriptor reuses its variant");
    return e;
}
static void nvmtl_sampvar_put(NSString *k, id ps, NVMTLFunction *vf, NVMTLFunction *ff) {
    if (!k || !ps) return;
    pthread_mutex_lock(&g_sampvar_lock);
    if (!g_sampvar) g_sampvar = [NSMutableDictionary new];
    if (g_sampvar.count >= 1024) { [g_sampvar removeAllObjects]; nvlog("sampvar: device cache reached 1024 variants - cleared"); }
    g_sampvar[k] = ps;
    pthread_mutex_unlock(&g_sampvar_lock);
}
static NSDictionary *nvmtl_pixel_sampler_norm(NSDictionary *m) {
    static int off = -1; if (off < 0) off = getenv("NVMTL_NO_SAMPKEY") != NULL;
    if (off || !m.count) return m ?: @{};
    NSMutableDictionary *o = [NSMutableDictionary dictionaryWithCapacity:m.count];
    for (NSString *k in m) { NSMutableDictionary *st = [m[k] mutableCopy]; st[@"lod_max_clamp"] = @65504.0f; o[k] = st; }
    return o;
}
static BOOL nvmtl_pixel_sampler_update(NSMutableDictionary *states, NSString *index, NSDictionary *state) {
    NSDictionary *old = states[index];
    if (old == state || [old isEqual:state]) return NO;
    if (state) states[index] = state; else [states removeObjectForKey:index];
    return YES;
}
- (NVMTLRenderPipelineState *)nvmtlSamplerPipeline {
    NVMTLRenderPipelineState *selected=_ps;
    {
        NSDictionary *vS=nil,*fS=nil;
        if (!_pixelSamplerKey) {
            NSDictionary *vertex=_vertexSamplers ?: @{}, *fragment=_fragmentSamplers ?: @{};
            for (NSArray *entry in _pixelSamplerKeys) {
                if ([entry[0] isEqual:vertex] && [entry[1] isEqual:fragment]) { _pixelSamplerKey=entry[2]; break; }
            }
            if (!_pixelSamplerKey) {
                vS=nvmtl_pixel_sampler_norm(vertex); fS=nvmtl_pixel_sampler_norm(fragment);
                _pixelSamplerKey=[NSJSONSerialization dataWithJSONObject:@[vS,fS] options:NSJSONWritingSortedKeys error:NULL];
                if (!_pixelSamplerKeys) _pixelSamplerKeys=[NSMutableArray new];
                if (_pixelSamplerKeys.count == 8) [_pixelSamplerKeys removeObjectAtIndex:0];
                [_pixelSamplerKeys addObject:@[[vertex copy],[fragment copy],_pixelSamplerKey]];
            }
        }
        NSData *key=_pixelSamplerKey;
        @synchronized(_ps) {
            if(!_ps->_samplerVariants) _ps->_samplerVariants=[NSMutableDictionary new];
            id cached=_ps->_samplerVariants[key];
            if(cached==[NSNull null]) return nil;
            selected=cached;
            if(!selected) {
                // Reusing the key across pipelines still performs each pipeline's own variant lookup.
                if (!vS) vS=nvmtl_pixel_sampler_norm(_vertexSamplers);
                if (!fS) fS=nvmtl_pixel_sampler_norm(_fragmentSamplers);
                NVMTLFunction *vf=_ps->_linkedVert?:(id)_ps->_descriptor.vertexFunction,*ff=_ps->_linkedFrag?:(id)_ps->_descriptor.fragmentFunction;
                NSString *why=nil;
                NSString *gk=nvmtl_sampvar_key(_ps->_descriptor,vf,ff,key); selected=nvmtl_sampvar_get(gk);
                NSData *v=selected?nil:nvmtl_translate_samplers(vf,vS,0,&why),*f=(selected||!v)?nil:(ff?nvmtl_translate_samplers(ff,fS,_ps->_a8mask,&why):[NSData data]);
                if(v && f) {
                    NVMTLFunction *vs=[NVMTLFunction new],*fs=ff?[NVMTLFunction new]:nil;
                    vs->_spirv=v;vs->_fname=vf->_fname;vs->_stage=vf->_stage;
                    if(fs){fs->_spirv=f;fs->_fname=ff->_fname;fs->_stage=ff->_stage;}
                    MTLRenderPipelineDescriptor *desc=[_ps->_descriptor copy];desc.vertexFunction=vs;desc.fragmentFunction=fs;
                    NSError *error=nil;selected=(id)[(id<MTLDevice>)gNVMTLMainDevice newRenderPipelineStateWithDescriptor:desc error:&error];
                    if(!selected)why=error.description;
                    else nvmtl_sampvar_put(gk,selected,vf,ff);
                }
                if(!selected){nvlog("pixel sampler specialization REFUSED %s: %s",_ps->_fname.UTF8String,why.UTF8String);_ps->_samplerVariants[key]=[NSNull null];return nil;}
                _ps->_samplerVariants[key]=selected;
                nvlog("pixel sampler variant built: %s / %s",_ps->_vname.UTF8String,_ps->_fname.UTF8String);
            }
        }
    }
    return selected;
}
- (BOOL)nvmtlBindSamplerPipeline {
    if (!_ps) return NO;
    NVMTLRenderPipelineState *selected=_ps;
    if (_vertexSamplers.count || _fragmentSamplers.count) {
        selected=[self nvmtlSamplerPipeline];
        if (!selected) return NO;
    }
    nvmtl_ws_enc_state *ws = _wsState;
    if (!ws || nvmtl_ws_enc_mark_pipeline_retained(ws, (__bridge const void *)selected)) {
        if(!_cb->_resources)_cb->_resources=[NVMTLResSet new];
        [_cb->_resources addObject:selected];
    }
    if (!ws || nvmtl_ws_enc_set_pipeline(ws, (__bridge const void *)selected, selected->_p.pipe, selected->_p.tess != 0u)) {
        nvmtl_vk_cmd_bind_pipeline(&_cb->_c,&selected->_p);
    }
    NVMTLFunction *vf = (NVMTLFunction *)_ps->_descriptor.vertexFunction;
    NVMTLFunction *ff = (NVMTLFunction *)_ps->_descriptor.fragmentFunction;
    nvmtl_bind_embedded(_cb, NVMTL_SET_VERTEX,   vf, _vbufAt, _vbufOff);
    nvmtl_bind_embedded(_cb, NVMTL_SET_FRAGMENT, ff, _fbufAt, _fbufOff);
    if (ws) {
        if (vf && [vf isKindOfClass:[NVMTLFunction class]] && vf->_embedded.count)
            nvmtl_ws_enc_invalidate_stage_tex_samp(ws, NVMTL_WS_STAGE_VERTEX);
        if (ff && [ff isKindOfClass:[NVMTLFunction class]] && ff->_embedded.count)
            nvmtl_ws_enc_invalidate_stage_tex_samp(ws, NVMTL_WS_STAGE_FRAGMENT);
    }
    nvmtl_vk_cmd_bind_set(&_cb->_c,&selected->_p);
    return YES;
}
- (BOOL)nvmtlSamplePositionError:(NSString *)message {
    _refused = YES;
    nvlog("%s", message.UTF8String);
    [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
        code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:message}]];
    return NO;
}
- (BOOL)nvmtlBuildPass:(MTLRenderPassDescriptor *)d {
    NVMTLCommandBuffer *cb = _cb;
    memset(&_pass, 0, sizeof _pass); cb->_c.depth_view = NULL;
    MTLSamplePosition sample[8];
    NSUInteger sampleCount = [d getSamplePositions:NULL count:0];
    if (sampleCount && sampleCount <= 8) [d getSamplePositions:sample count:sampleCount];
    if (sampleCount == 1) return [self nvmtlSamplePositionError:@"sample positions: custom single-sample pattern is not a Metal descriptor contract"];
    if (sampleCount > 8) return [self nvmtlSamplePositionError:@"sample positions: more than eight positions; pass refused"];
    if (sampleCount) {
        _pass.sample_pattern.count = (uint32_t)sampleCount;
        for (NSUInteger i = 0; i < sampleCount; ++i)
            _pass.sample_pattern.position[i] = (nvmtl_sample_position){ sample[i].x, sample[i].y };
        if (!nvmtl_sample_pattern_valid(&_pass.sample_pattern)) return [self nvmtlSamplePositionError:@"sample positions: invalid positions; pass refused"];
    }
    _pass.depth_store_options = (uint32_t)d.depthAttachment.storeActionOptions;
    if (d.depthAttachment.storeAction == MTLStoreActionCustomSampleDepthStore)
        _pass.depth_store_options |= MTLStoreActionOptionCustomSamplePositions;
    _pass.stencil_store_options = (uint32_t)d.stencilAttachment.storeActionOptions;
    if (d.stencilAttachment.texture && _pass.stencil_store_options)
        return [self nvmtlSamplePositionError:@"sample positions: stencil store options are illegal"];
    if ((_pass.depth_store_options | _pass.stencil_store_options) & ~MTLStoreActionOptionCustomSamplePositions)
        return [self nvmtlSamplePositionError:@"sample positions: unknown depth/stencil store options"];

    if (!cb->_resources) cb->_resources = [NVMTLResSet new];
    uint32_t load = 0, w = UINT32_MAX, h = UINT32_MAX; BOOL any = NO;
    const uint32_t NL = d.renderTargetArrayLength > 1 ? (uint32_t)d.renderTargetArrayLength : 1u;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        id<MTLTexture> tx = ca.texture, rx = ca.resolveTexture;
        if (!tx) continue;
        if (![(id)tx isKindOfClass:[NVMTLTexture class]]) { nvlog("encoder: apps2 colour %u is a %s, not our texture — pass REFUSED", i, object_getClassName(tx)); return NO; }
        NVMTLTexture *t = (NVMTLTexture *)tx; uint32_t cw = 0, ch = 0;
        uint32_t zslice = [t nvi]->mtl_type == 7 ? (uint32_t)ca.depthPlane : (uint32_t)ca.slice;
        if (ca.depthPlane && [t nvi]->mtl_type != 7) { static int said;
            if (said++ < 4) nvlog("encoder: apps2 colour %u sets depthPlane %lu on a texture of type %u, which is not 3D — depthPlane IGNORED, its slice %lu is used", i, (unsigned long)ca.depthPlane, [t nvi]->mtl_type, (unsigned long)ca.slice); }
        int ta8 = 0; uint32_t tvk = nvmtl_tex_attach_vkfmt(t, &ta8);
        if (nvmtl_vk_cmd_attachment_view_n(&cb->_c, [t nvi], 0, t->_baseLevel + (uint32_t)ca.level, t->_baseSlice + zslice, NL, tvk, ta8, &_pass.colview[i], &cw, &ch)) return NO;
        _pass.col[i] = [t nvi]; _pass.colw[i] = cw; _pass.colh[i] = ch;
        _pass.col_level[i] = t->_baseLevel + (uint32_t)ca.level; _pass.col_layer[i] = t->_baseSlice + zslice;
        if (_pass.col_level[i]) (t->_parent ?: t)->_mipsWritten = YES;
        _pass.colfmt[i] = tvk;
        MTLClearColor cc = ca.clearColor;   // an A8 target keeps Metal's alpha in its red lane, its clear too
        _pass.clear[i][0] = ta8 ? (float)cc.alpha : (float)cc.red; _pass.clear[i][1] = (float)cc.green; _pass.clear[i][2] = (float)cc.blue; _pass.clear[i][3] = (float)cc.alpha;
        if (nvmtl_load_keeps(ca.loadAction)) load |= NVMTL_LOAD_COLOUR(i);
        if (cw < w) w = cw;
        if (ch < h) h = ch;
        any = YES;
        if (i) {
            [cb->_resources addObject:t];
            NVMTLTexture *sr = t->_parent ? t->_parent : t;
            if (sr->_surf) {
                // A cleared attachment does not prove the whole root backing was overwritten.
                nvmtl_surface_in_for_cb(cb, sr);
                nvmtl_surf_dirty(cb, sr); }
            else if (sr->_bufCopy) { nvmtl_surface_in_for_cb(cb, sr); nvmtl_surf_dirty(cb, sr); }
        }
        MTLStoreAction sa = ca.storeAction;
        if ((sa == MTLStoreActionMultisampleResolve || sa == MTLStoreActionStoreAndMultisampleResolve || sa == MTLStoreActionUnknown) && rx) {
            if (![(id)rx isKindOfClass:[NVMTLTexture class]]) { nvlog("encoder: apps2 resolve %u is a %s, not our texture — pass REFUSED", i, object_getClassName(rx)); return NO; }
            NVMTLTexture *r = (NVMTLTexture *)rx; uint32_t rw = 0, rh = 0;
            int ra8 = 0; uint32_t rvk = nvmtl_tex_attach_vkfmt(r, &ra8);
            if (nvmtl_vk_cmd_attachment_view_n(&cb->_c, [r nvi], 0, r->_baseLevel + (uint32_t)ca.resolveLevel, r->_baseSlice + (uint32_t)ca.resolveSlice, NL, rvk, ra8, &_pass.resview[i], &rw, &rh)) return NO;
            _pass.res[i] = [r nvi]; _pass.resw[i] = rw; _pass.resh[i] = rh;
            _pass.resfmt[i] = rvk;
            if (i) { [cb->_resources addObject:r]; NVMTLTexture *rs = r->_parent ? r->_parent : r; if (rs->_surf) nvmtl_surf_dirty(cb, rs); }
        }
    }
    MTLRenderPassDepthAttachmentDescriptor *da = d.depthAttachment; MTLRenderPassStencilAttachmentDescriptor *sa = d.stencilAttachment;
    id<MTLTexture> dtx = da.texture ? da.texture : sa.texture;
    if (dtx) {
        if (![(id)dtx isKindOfClass:[NVMTLTexture class]]) { nvlog("encoder: apps2 depth/stencil is a %s, not our texture — pass REFUSED", object_getClassName(dtx)); return NO; }
        if (da.texture && sa.texture && da.texture != sa.texture) { static int said; if (!said++) nvlog("encoder: apps2 separate depth and stencil textures — the stencil texture is NOT attached (one depth/stencil attachment)"); }
        MTLRenderPassAttachmentDescriptor *which = da.texture ? (MTLRenderPassAttachmentDescriptor *)da : (MTLRenderPassAttachmentDescriptor *)sa;
        NVMTLTexture *dt = (NVMTLTexture *)dtx; uint32_t dw = 0, dh = 0;
        if (nvmtl_vk_cmd_attachment_view_n(&cb->_c, [dt nvi], 1, dt->_baseLevel + (uint32_t)which.level, dt->_baseSlice + (uint32_t)which.slice, NL, 0, 0, &_pass.dsview, &dw, &dh)) return NO;
        {
            MTLStoreAction dsa = da.storeAction, ssa = sa.storeAction;
            BOOL dr = da.texture && da.resolveTexture && (dsa == MTLStoreActionMultisampleResolve || dsa == MTLStoreActionStoreAndMultisampleResolve || dsa == MTLStoreActionUnknown);
            BOOL sr = sa.texture && sa.resolveTexture && (ssa == MTLStoreActionMultisampleResolve || ssa == MTLStoreActionStoreAndMultisampleResolve || ssa == MTLStoreActionUnknown);
            id<MTLTexture> drx = dr ? da.resolveTexture : sr ? sa.resolveTexture : nil;
            if (drx && [(id)drx isKindOfClass:[NVMTLTexture class]]) {
                NVMTLTexture *r = (NVMTLTexture *)drx; uint32_t rw = 0, rh = 0;
                MTLRenderPassAttachmentDescriptor *rw_ = dr ? (MTLRenderPassAttachmentDescriptor *)da : (MTLRenderPassAttachmentDescriptor *)sa;
                if (nvmtl_vk_cmd_attachment_view_n(&cb->_c, [r nvi], 1, r->_baseLevel + (uint32_t)rw_.resolveLevel, r->_baseSlice + (uint32_t)rw_.resolveSlice, NL, 0, 0, &_pass.dresview, &rw, &rh)) return NO;
                _pass.dres = [r nvi];
                _pass.dresmode = dr ? 1u + (uint32_t)da.depthResolveFilter : 0u;
                _pass.sresmode = sr ? 1u + (uint32_t)sa.stencilResolveFilter : 0u;
                [cb->_resources addObject:r];
            } else if (drx) { nvlog("encoder: par1 depth/stencil resolve texture is a %s, not our texture — pass REFUSED", object_getClassName(drx)); return NO; }
        }
        _pass.ds = [dt nvi];
        _pass.ds_level = dt->_baseLevel + (uint32_t)which.level;
        _pass.ds_layer = dt->_baseSlice + (uint32_t)which.slice;
        if (sa.texture) [cb->_resources addObject:sa.texture];
        if (dw < w) w = dw;
        if (dh < h) h = dh;
        any = YES;
        if (da.texture && nvmtl_load_keeps(da.loadAction)) load |= NVMTL_LOAD_DEPTH;
        if (sa.texture && nvmtl_load_keeps(sa.loadAction)) load |= NVMTL_LOAD_STENCIL;
    }
    _pass.clear_depth = (float)da.clearDepth; _pass.clear_stencil = sa.clearStencil;
    if (!any) {
        // A pass with no attachments: the fragment shader writes through images or buffers only, sized by the descriptor's
        // renderTargetWidth/Height (Blender Eevee's shadow pages, 8192x8192 with image atomics). Vulkan draws it as a render
        // pass with no attachments and a framebuffer of that size. Refusing it crashed Blender on its first shadowed frame
        // (#152). Metal requires the size for such a pass, so a pass without one is still refused.
        if (!d.renderTargetWidth || !d.renderTargetHeight) {
            nvlog("encoder: apps2 a render pass with no attachments and no renderTargetWidth/Height — pass REFUSED"); return NO; }
        w = (uint32_t)d.renderTargetWidth; h = (uint32_t)d.renderTargetHeight;
        static int said; if (said++ < 4) nvlog("encoder: render pass with no attachments, %ux%u (writes through images/buffers only)", w, h);
    }
    if (d.renderTargetWidth && d.renderTargetWidth < w) w = (uint32_t)d.renderTargetWidth;
    if (d.renderTargetHeight && d.renderTargetHeight < h) h = (uint32_t)d.renderTargetHeight;
    _pass.load = _load = load; _pass.w = w; _pass.h = h; _pass.layers = NL;
    { static uint32_t seen[16]; static unsigned nseen;
      const uint32_t shape = (uint32_t)d.colorAttachments[0].loadAction
                           | ((uint32_t)(da.texture ? da.loadAction + 1 : 0) << 4)
                           | ((uint32_t)(sa.texture ? sa.loadAction + 1 : 0) << 8)
                           | (load << 12);
      unsigned k = 0; for (; k < nseen; k++) if (seen[k] == shape) break;
      if (k == nseen && nseen < 16) {
        seen[nseen++] = shape;
        nvlog("encoder: dontcare pass shape — colour0 load action %lu, depth %s action %lu, stencil %s action %lu, load bits 0x%x (DontCare %s)",
              (unsigned long)d.colorAttachments[0].loadAction,
              da.texture ? "present" : "absent", (unsigned long)da.loadAction,
              sa.texture ? "present" : "absent", (unsigned long)sa.loadAction,
              load, nvmtl_dontcare_clears() ? "CLEARS (old behaviour)" : "keeps, as on Apple");
      } }
    cb->_c.depth_view = _pass.dsview;
    return YES;
}
- (BOOL)nvmtlBeginPassLoad:(uint32_t)load {
    if (_refused || !_ps) return NO;
    uint32_t keep = _pass.load; _pass.load = load;
    int rc = nvmtl_vk_cmd_begin_pass(&_cb->_c, &_pass, &_ps->_p);
    _pass.load = keep;
    return rc == 0;
}
- (void)nvmtlApplyDepthStencil {
    if (!_begun || !_ps || !_ps->_p.has_depth) return;
    nvmtl_vk_cmd_set_depth(&_cb->_c, _ds ? 1 : 0, _ds ? _ds->_write : 0, _ds ? _ds->_compare : 7);
    if (!_ps->_p.has_stencil) return;
    static const uint32_t off[6] = { 7, 0, 0, 0, 0xff, 0xff };
    nvmtl_vk_cmd_set_stencil(&_cb->_c, _ds && _ds->_stencil, _ds ? _ds->_sf : off, _ds ? _ds->_sb : off);
    if (!_hasRef) { nvmtl_vk_cmd_set_stencil_ref(&_cb->_c, 0, 0); _hasRef = YES; }
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)ps {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        NVMTLRenderPipelineState *sps = (NVMTLRenderPipelineState *)ps;
        if (!ps || ![ps isKindOfClass:[NVMTLRenderPipelineState class]] ||
            !sps->_strictOnly || !sps->_strictPipeline) {
            _ps = nil;
            nvmtl_strict_render_enc_fail(_cb, @"setRenderPipelineState requires a strict native NVSC render pipeline state (no legacy SPIR-V/Vulkan fallback)");
            return;
        }
        char e[256]; e[0] = 0;
        int rc = nvmtl_air_render_capture_set_pipeline(_cb->_strictRenderCapture, sps->_strictPipeline, e, sizeof e);
        if (rc == NVMTL_AIR_RENDER_OK)
            rc = nvmtl_air_render_capture_set_vertex_layouts(_cb->_strictRenderCapture,
                sps->_strictAttributeMask, sps->_strictAttributes);
        if (rc != NVMTL_AIR_RENDER_OK) {
            _ps = nil;
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict render pipeline capture refused (%s): %s",
                                              nvmtl_air_render_status_str(rc), e[0] ? e : "invalid pipeline"]);
            return;
        }
        _ps = sps;
        nvmtl_retain_resource(_cb, ps);
        return;
    }
    // NVMTL_DUMP_PSO=<text>: the first encoder that sets a pipeline whose label contains it has the fragment buffers bound
    // at its end dumped, as NVMTL_DUMP_GROUP does, for apps that label pipelines but push no debug groups (diagnostic)
    static const char *want; static int once; static _Atomic int armed;
    if (!once) { once = 1; want = getenv("NVMTL_DUMP_PSO"); }
    if (want) {
      NSString *lbl = ps.label;
      if (!strcmp(want, "?") && lbl) { static NSMutableSet *seen; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
          pthread_mutex_lock(&mu); if (!seen) seen = [NSMutableSet new]; BOOL n = ![seen containsObject:lbl]; if (n) [seen addObject:lbl];
          pthread_mutex_unlock(&mu); if (n) nvlog("NVMTL_DUMP_PSO: pipeline label %s", lbl.UTF8String); }
      if (*want && lbl && strstr(lbl.UTF8String ?: "", want) && !atomic_exchange(&armed, 1)) { _dumpPso = YES; _dumpName = [lbl copy]; } }
    NVMTLRenderPipelineState *p = (NVMTLRenderPipelineState *)ps;
    if (!p) { nvlog("encoder: nil render pipeline refused"); return; }
    if (_begun && _ps == p && !_g1Shadow && !_g1Cap && !_g2Cap && !_cb->_c.pt_open && !nvmtl_trace_on()) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws && !nvmtl_ws_enc_set_pipeline(ws, (__bridge const void *)p, p->_p.pipe, p->_p.tess != 0u)) {
            return;
        }
    }
    { NVMTLRenderPipelineState *p_ = p;
      if (p_ && nvmtl_trace_on()) {
          extern int nvmtl_vk_pipeline_stats(void *pipe, char *out, size_t n);
          uint32_t hv = 0, hf = 0;
          for (int s = 0; s < 2; s++) {
              id f = s ? p_->_descriptor.fragmentFunction : p_->_descriptor.vertexFunction;
              if (![f isKindOfClass:[NVMTLFunction class]]) continue;
              NSData *d = ((NVMTLFunction *)f)->_spirv; if (!d.length) continue;
              uint32_t h = 2166136261u; const uint8_t *b = d.bytes; for (NSUInteger i = 0; i < d.length; i++) { h ^= b[i]; h *= 16777619u; }
              if (s) hf = h; else hv = h;
              static NSMutableSet *saved; static os_unfair_lock sl = OS_UNFAIR_LOCK_INIT; BOOL fresh = NO;
              os_unfair_lock_lock(&sl); if (!saved) saved = [NSMutableSet new]; if (![saved containsObject:@(h)]) { [saved addObject:@(h)]; fresh = YES; } os_unfair_lock_unlock(&sl);
              if (fresh) { NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/nvmtl/pstat"];
                  [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
                  NSString *pth = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%08x.%s.spv", h, s ? "frag" : "vert"]];
                  if (![[NSFileManager defaultManager] fileExistsAtPath:pth]) [d writeToFile:pth atomically:YES]; }
          }
          char st[600]; nvmtl_vk_pipeline_stats(p_->_p.pipe, st, sizeof st);
          nvtrace("PSO %p %s / %s vs %08x fs %08x | %s", (__bridge void *)ps, p_->_vname.UTF8String ?: "?", p_->_fname.UTF8String ?: "?", hv, hf, st);
          { id f = p_->_descriptor.fragmentFunction;   // what the fragment function's own reflection expects (diagnostic)
            if ([f isKindOfClass:[NVMTLFunction class]]) { NVMTLFunction *ff = (NVMTLFunction *)f;
                NSArray *bs = nvmtl_function_reflection(ff)[@"bindings"]; NSMutableString *tx = [NSMutableString string];
                for (NSDictionary *b in [bs isKindOfClass:[NSArray class]] ? bs : @[]) {
                    NSString *k = b[@"kind"]; if (![k isKindOfClass:[NSString class]]) continue;
                    if ([k isEqualToString:@"Texture"] || [k isEqualToString:@"Sampler"] || [k isEqualToString:@"StaticSampler"])
                        [tx appendFormat:@" %@%@>%@", [k isEqualToString:@"Texture"] ? @"T" : [k isEqualToString:@"Sampler"] ? @"S" : @"C", b[@"metal_index"], b[@"descriptor"][@"binding"]]; }
                nvtrace("  REFL fs %s fc %lu air %lu spv %lu:%s", ff->_fname.UTF8String, (unsigned long)ff->_fc.count, (unsigned long)ff->_air.length,
                        (unsigned long)ff->_spirv.length, tx.UTF8String); } }
      } }
    if (_begun && !nvmtl_vk_pipeline_compatible(&_passSig, &p->_p)) {
        nvlog("encoder: incompatible render pipeline refused before changing draw state"); return;
    }
    _ps = p;
    nvmtl_retain_resource(_cb, p);
    if (!_begun) {
        if (_refused) return;
        if (nvmtl_vk_cmd_begin_pass(&_cb->_c, &_pass, &p->_p)) {
            nvlog("encoder: begin render FAILED — nothing is recorded for this pipeline");
            if (_pass.sample_pattern.count) [self nvmtlSamplePositionError:@"sample positions: cannot begin requested render pass"];
            return; }
        _begun = YES; [self nvmtlBeginVisibility]; _passFmt = p->_p.cfmt; _passDepth = p->_p.has_depth; _passSamples = p->_p.samples; nvmtl_vk_pipeline_sig(&p->_p, &_passSig);
        if (_resolve) { NVMTLTexture *rs = _resolve->_parent ? _resolve->_parent : _resolve; if (rs->_surf) nvmtl_surf_dirty(_cb, rs); }
        nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
        if (_hasVP) nvmtl_vk_cmd_set_viewport(&_cb->_c, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
        if (_hasSC) nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)_sc[0], (int32_t)_sc[1], _sc[2], _sc[3]);
        [self nvmtlApplyDepthStencil];
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            (void)nvmtl_ws_enc_set_pipeline(ws, (__bridge const void *)p, p->_p.pipe, p->_p.tess != 0u);
            (void)nvmtl_ws_enc_mark_pipeline_retained(ws, (__bridge const void *)p);
            (void)nvmtl_ws_enc_set_cull(ws, _cull);
            if (_hasVP) (void)nvmtl_ws_enc_set_viewport(ws, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
            if (_hasSC) (void)nvmtl_ws_enc_set_scissor(ws, _sc[0], _sc[1], _sc[2], _sc[3]);
        }
    } else if (!nvmtl_vk_pipeline_compatible(&_passSig, &p->_p)) {
        static int said; if (said++ < 8) nvlog("G12 setRenderPipelineState: pipeline (fmt %u depth %d) does NOT match the pass in progress "
            "(fmt %u depth %d) — NOT bound, the earlier pipeline keeps drawing", p->_p.cfmt, p->_p.has_depth, _passFmt, _passDepth);
    } else {
        nvmtl_vk_cmd_bind_pipeline(&_cb->_c, &p->_p);
        /* G12 multi-pipeline state isolation: re-apply encoder dynamic state on pipeline switch
         * so a second pipeline inside the same render pass never observes stale cull, viewport,
         * scissor, or depth/stencil state (including 4x MSAA + DEPTH32F passes). */
        nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
        if (_hasVP) nvmtl_vk_cmd_set_viewport(&_cb->_c, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
        if (_hasSC) nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)_sc[0], (int32_t)_sc[1], _sc[2], _sc[3]);
        [self nvmtlApplyDepthStencil];
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            (void)nvmtl_ws_enc_set_pipeline(ws, (__bridge const void *)p, p->_p.pipe, p->_p.tess != 0u);
            (void)nvmtl_ws_enc_mark_pipeline_retained(ws, (__bridge const void *)p);
            (void)nvmtl_ws_enc_set_cull(ws, _cull);
            if (_hasVP) (void)nvmtl_ws_enc_set_viewport(ws, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
            if (_hasSC) (void)nvmtl_ws_enc_set_scissor(ws, _sc[0], _sc[1], _sc[2], _sc[3]);
        }
        static int told; if (!told++) nvlog("G12 a second pipeline was bound inside one encoder (first time in this process)");
    }
    if (_g1Shadow) {
        uint32_t nft = 0u; int hasMask = 0;
        for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_TEXTURES; s++) {
            if ((_g1Shadow->frag_tex_mask & (1u << s)) != 0u) {
                nft++;
                if (_g1Shadow->frag_textures[s].format == NVMTL_G1_FMT_A8_UNORM ||
                    _g1Shadow->frag_textures[s].format == NVMTL_G1_FMT_R8_UNORM) hasMask = 1;
            }
        }
        nvmtl_g1_pipeline_desc gpd;
        nvmtl_g1_shadow_fill_pipeline(p, nft, hasMask, &gpd);
        nvmtl_g1_shadow_encoder_set_pipeline(_g1Shadow, &gpd);
    }
    if (_g1Cap) {
        uint32_t nft = 0u; int hasMask = 0;
        nvmtl_g1_runtime_capture_frag_tex_stats(_g1Cap, &nft, &hasMask);
        nvmtl_g1_pipeline_desc gpd;
        nvmtl_g1_shadow_fill_pipeline(p, nft, hasMask, &gpd);
        nvmtl_g1_mtl_blend_desc g1b;
        memset(&g1b, 0, sizeof g1b);
        g1b.mtl_write_mask = NVMTL_G1_MTL_WRITE_MASK_ALL;
        MTLRenderPipelineDescriptor *g1rpd = p->_descriptor;
        MTLRenderPipelineColorAttachmentDescriptor *g1ca0 = g1rpd ? g1rpd.colorAttachments[0] : nil;
        if (g1ca0) {
            g1b.blending_enabled = g1ca0.blendingEnabled ? 1 : 0;
            g1b.rgb_op = (uint32_t)g1ca0.rgbBlendOperation;
            g1b.alpha_op = (uint32_t)g1ca0.alphaBlendOperation;
            g1b.src_rgb = (uint32_t)g1ca0.sourceRGBBlendFactor;
            g1b.dst_rgb = (uint32_t)g1ca0.destinationRGBBlendFactor;
            g1b.src_alpha = (uint32_t)g1ca0.sourceAlphaBlendFactor;
            g1b.dst_alpha = (uint32_t)g1ca0.destinationAlphaBlendFactor;
            g1b.mtl_write_mask = (uint32_t)g1ca0.writeMask;
        }
        NVMTLFunction *vf = p->_linkedVert ?: (NVMTLFunction *)p->_descriptor.vertexFunction;
        NVMTLFunction *ff = p->_linkedFrag ?: (NVMTLFunction *)p->_descriptor.fragmentFunction;
        const char *vair = ([vf isKindOfClass:[NVMTLFunction class]] && vf->_air.length) ? vf->_air.UTF8String : NULL;
        const char *pair = ([ff isKindOfClass:[NVMTLFunction class]] && ff->_air.length) ? ff->_air.UTF8String : NULL;
        nvmtl_g1_runtime_capture_set_pipeline_blend(_g1Cap, &gpd, g1ca0 ? &g1b : NULL, vair, pair);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_pipeline g2pd;
        memset(&g2pd, 0, sizeof g2pd);
        MTLRenderPipelineDescriptor *g2rpd = p->_descriptor;
        uint32_t g2cnt = 0u;
        for (uint32_t ci = 0u; ci < NVMTL_NCOL && ci < 8u; ci++) {
            MTLRenderPipelineColorAttachmentDescriptor *ca = g2rpd ? g2rpd.colorAttachments[ci] : nil;
            if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
            g2cnt++;
            if (ci < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) {
                g2pd.color_pixel_format[ci] = (uint32_t)ca.pixelFormat;
                g2pd.color_write_mask[ci] = (uint32_t)ca.writeMask;
                g2pd.color_blending_enabled[ci] = ca.blendingEnabled ? 1u : 0u;
                g2pd.color_rgb_op[ci] = (uint32_t)ca.rgbBlendOperation;
                g2pd.color_alpha_op[ci] = (uint32_t)ca.alphaBlendOperation;
                g2pd.color_src_rgb[ci] = (uint32_t)ca.sourceRGBBlendFactor;
                g2pd.color_dst_rgb[ci] = (uint32_t)ca.destinationRGBBlendFactor;
                g2pd.color_src_alpha[ci] = (uint32_t)ca.sourceAlphaBlendFactor;
                g2pd.color_dst_alpha[ci] = (uint32_t)ca.destinationAlphaBlendFactor;
            }
        }
        g2pd.color_attachment_count = g2cnt;
        g2pd.sample_count = g2rpd ? (uint32_t)g2rpd.rasterSampleCount : 1u;
        g2pd.has_tessellation = (p->_p.tess != 0u) ? 1 : 0;
        g2pd.has_fbfetch = (p->_p.fetch_mask != 0u) ? 1 : 0;
        g2pd.has_storage_write = (p->_p.stex_hi[1] != 0u) ? 1 : 0;
        /* Wave 10 W10-NM1: bounded MTLVertexDescriptor capture ([[stage_in]]). */
        MTLVertexDescriptor *g2vd = g2rpd ? g2rpd.vertexDescriptor : nil;
        g2pd.vertex_attr_count = 0u;
        g2pd.vertex_layout_count = 0u;
        if (g2vd) {
            for (NSUInteger a = 0u; a < 31u && g2pd.vertex_attr_count < NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS; a++) {
                MTLVertexAttributeDescriptor *ad = g2vd.attributes[a];
                if (!ad || ad.format == MTLVertexFormatInvalid) continue;
                nvmtl_g2_runtime_vertex_attr *ga = &g2pd.vertex_attrs[g2pd.vertex_attr_count++];
                ga->attribute_index = (uint32_t)a;
                ga->buffer_index = (uint32_t)ad.bufferIndex;
                ga->format = (uint32_t)ad.format;
                ga->offset = (uint32_t)ad.offset;
            }
            /* Wave 18B (Item 272): capture sparse MTLVertexDescriptor layouts for Metal bufferIndex 0..30;
             * active layouts are remapped to compact G2 slots 0..7 at encode/compile validation time. */
            for (NSUInteger b = 0u; b < NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS; b++) {
                BOOL used = NO;
                for (uint32_t ai = 0u; ai < g2pd.vertex_attr_count; ai++)
                    if (g2pd.vertex_attrs[ai].buffer_index == (uint32_t)b) { used = YES; break; }
                if (!used) continue;
                MTLVertexBufferLayoutDescriptor *ld = g2vd.layouts[b];
                if (!ld) continue;
                nvmtl_g2_runtime_vertex_layout *ly = &g2pd.vertex_layouts[b];
                ly->present = 1u;
                ly->stride_dynamic = (ld.stride == MTLBufferLayoutStrideDynamic) ? 1u : 0u;
                ly->stride_bytes = ly->stride_dynamic ? 0u : (uint32_t)ld.stride;
                ly->step_function = (uint32_t)ld.stepFunction;
                ly->step_rate = (uint32_t)ld.stepRate;
                g2pd.vertex_layout_count++;
            }
        }
        g2pd.has_vertex_descriptor = (g2pd.vertex_attr_count > 0u) ? 1 : 0;
        NVMTLFunction *g2vf = p->_linkedVert ?: (NVMTLFunction *)p->_descriptor.vertexFunction;
        NVMTLFunction *g2ff = p->_linkedFrag ?: (NVMTLFunction *)p->_descriptor.fragmentFunction;
        const char *g2vair = ([g2vf isKindOfClass:[NVMTLFunction class]] && g2vf->_air.length) ? g2vf->_air.UTF8String : NULL;
        const char *g2pair = ([g2ff isKindOfClass:[NVMTLFunction class]] && g2ff->_air.length) ? g2ff->_air.UTF8String : NULL;
        /* Wave 16 integration (Item 266): I-1 FC hand-off. Populate W16-NM2's per-stage pipeline FC tables from
         * the linked functions only when the loader's NVMTL_AIR_COMPILER_FC=1 / PHASE15=1 opt-in is active
         * (nvmtl_g2_pipeline_fc_specs() fails closed otherwise). VS and PS function constants are independent
         * Metal/AIR tables, so each stage's specs are forwarded only to that stage's compile. */
        {
            const nullarc_air_nir_fc_spec_t *g2_vfc = NULL;
            const nullarc_air_nir_fc_spec_t *g2_pfc = NULL;
            uint32_t g2_vfc_n = 0u, g2_pfc_n = 0u;
            if (nvmtl_g2_pipeline_fc_specs(p, 0, &g2_vfc, &g2_vfc_n, NULL) &&
                g2_vfc && g2_vfc_n > 0u) {
                g2pd.fc_specs_vs = g2_vfc;
                g2pd.fc_specs_vs_len = g2_vfc_n;
            }
            if (nvmtl_g2_pipeline_fc_specs(p, 1, &g2_pfc, &g2_pfc_n, NULL) &&
                g2_pfc && g2_pfc_n > 0u) {
                g2pd.fc_specs_ps = g2_pfc;
                g2pd.fc_specs_ps_len = g2_pfc_n;
            }
        }
        nvmtl_g2_runtime_capture_set_pipeline(_g2Cap, &g2pd, g2vair, g2pair);
    }
    if (_cb->_c.pt_open && _cb->_c.pt_pool) {
        static const char kPtHash = 0; NSNumber *hn = objc_getAssociatedObject(p, &kPtHash);
        if (!hn) {
            uint32_t hv = 0, hf = 0;
            for (int s = 0; s < 2; s++) {
                id f = s ? p->_descriptor.fragmentFunction : p->_descriptor.vertexFunction;
                if (![f isKindOfClass:[NVMTLFunction class]]) continue;
                NSData *d = ((NVMTLFunction *)f)->_spirv; if (!d.length) continue;
                uint32_t h = 2166136261u; const uint8_t *b = d.bytes; for (NSUInteger i = 0; i < d.length; i++) { h ^= b[i]; h *= 16777619u; }
                if (s) hf = h; else hv = h;
                NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/nvmtl/pstat"];
                NSString *pth = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%08x.%s.spv", h, s ? "frag" : "vert"]];
                if (![[NSFileManager defaultManager] fileExistsAtPath:pth]) {
                    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
                    [d writeToFile:pth atomically:YES]; }
            }
            hn = @(((uint64_t)hv << 32) | hf);
            objc_setAssociatedObject(p, &kPtHash, hn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            extern int nvmtl_vk_pipeline_stats(void *pipe, char *out, size_t n);
            char st[600]; nvmtl_vk_pipeline_stats(p->_p.pipe, st, sizeof st);
            nvlog("ptpso: vs %08x fs %08x | %s", hv, hf, st);
        }
        extern void nvmtl_vk_pt_note(nvk_cmdbuf *c, uint32_t fs);
        nvmtl_vk_pt_note(&_cb->_c, (uint32_t)(hn.unsignedLongLongValue & 0xffffffffu));
    }
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (i >= 31u || (b && ![b isKindOfClass:[NVMTLBuffer class]])) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setVertexBuffer refused: out-of-range index or non-NVMTL buffer");
            return;
        }
        if (!b) {
            _vbufAt[i] = nil;
            _vbufOff[i] = 0u;
            _strictVertexBytesMask &= ~(1u << i);
            (void)nvmtl_air_render_capture_unbind_buffer(_cb->_strictRenderCapture, NVMTL_AIR_RENDER_STAGE_VERTEX, (uint32_t)i, NULL, 0);
            return;
        }
        NVMTLBuffer *sb = (NVMTLBuffer *)b;
        uint64_t base = (uint64_t)(uintptr_t)sb->_strictMem;
        nvmtl_native_resource_info ri;
        if (!base && sb->_strictResource && nvmtl_native_resource_get(sb->_strictResource, &ri) == 0)
            base = ri.gpu_va;
        const uint64_t length = sb.length;
        if (!base || !length) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setVertexBuffer refused: buffer has no strict host backing or native resource");
            return;
        }
        if (off > length) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setVertexBuffer refused: offset outside buffer bounds");
            return;
        }
        const uint64_t rid = (uint64_t)(uintptr_t)sb;
        int rc = nvmtl_air_render_capture_resource_add(_cb->_strictRenderCapture, rid, base, length);
        char e[256]; e[0] = 0;
        if (rc == NVMTL_AIR_RENDER_OK)
            rc = nvmtl_air_render_capture_bind_buffer(_cb->_strictRenderCapture, NVMTL_AIR_RENDER_STAGE_VERTEX, (uint32_t)i, rid, (uint64_t)off, length, e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict render setVertexBuffer[%lu] capture refused (%s): %s",
                                              (unsigned long)i, nvmtl_air_render_status_str(rc), e[0] ? e : "invalid binding"]);
            return;
        }
        _vbufAt[i] = sb;
        _vbufOff[i] = off;
        _strictVertexBytesMask &= ~(1u << i);
        nvmtl_retain_resource(_cb, b);
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b;
    if (!nb) { nvlog("setVertexBuffer: nil at index %lu", (unsigned long)i); return; }
    if (!_g1Shadow && !_g1Cap && !_g2Cap && !nvmtl_trace_on() &&
        i < NVMTL_WS_ENC_BUF_SLOTS && nb->_b.buf && off < nb->_b.size) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws && !nvmtl_ws_enc_set_buffer(ws, NVMTL_WS_STAGE_VERTEX, (uint32_t)i,
                                           (__bridge const void *)nb, nb->_b.buf,
                                           (uint64_t)off, (uint64_t)nb->_b.size)) {
            return;
        }
    } else if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:nb];
    if (i < NVMTL_NBUFAT) { _vbufAt[i] = nb; _vbufOff[i] = off; }
    nvtrace_floats("VB", (unsigned long)i, (unsigned long)off, nb->_b.map, 24);
    if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &nb->_b, off)) {
        nvlog("setVertexBuffer: bind FAILED");
        if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
            nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    if (_g1Shadow && i < NVMTL_G1_MAX_VERTEX_BUFFERS) {
        const uint64_t va_b = nb->_nativeBuf ? (nvmtl_vk_native_buf_va(nb->_nativeBuf) + (uint64_t)off) : 0ull;
        const uint64_t va_a = nvmtl_vk_buffer_address(&nb->_b) + (uint64_t)off;
        nvmtl_g1_shadow_encoder_set_vertex_buffer(_g1Shadow, (uint32_t)i, va_b, va_a);
    }
    if (_g1Cap) {
        if (i < NVMTL_G1_MAX_VERTEX_BUFFERS) nvmtl_g1_capture_bind_buffer(_g1Cap, 0, (uint32_t)i, nb, (uint64_t)off);
        else nvmtl_g1_runtime_capture_note_ineligible(_g1Cap, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
    }
    if (_g2Cap) {
        nvmtl_g2_capture_bind_buffer(_cb, _g2Cap, 0, (uint32_t)i, nb, (uint64_t)off, nvmtl_capture_vstride(self, i));
    }
}
- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)i {
    if (!_cb) return;
    if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    NVMTLAccelerationStructure *a = (NVMTLAccelerationStructure *)as;
    if (!a) {
        nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, NULL);
        if (i < NVMTL_NBUFAT) { _vbufAt[i] = nil; _vbufOff[i] = 0; }
        return;
    }
    if (![(id)a isKindOfClass:[NVMTLAccelerationStructure class]]) { nvlog("setVertexAccelerationStructure: buffer index %lu is not an acceleration structure", (unsigned long)i); return; }
    nvmtl_retain_resource(_cb, a);
    if (i < NVMTL_NBUFAT) { _vbufAt[i] = a; _vbufOff[i] = 0; }
    if (nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &a->_as)) nvlog("setVertexAccelerationStructure: bind FAILED");
    if (a->_uid.buf) {
        nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 31, &a->_uid, 0);
        if (_wsState) nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, 31u);
    }
}
- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)i {
    if (!_cb) return;
    if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    NVMTLAccelerationStructure *a = (NVMTLAccelerationStructure *)as;
    if (!a) {
        nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, NULL);
        if (i < NVMTL_NBUFAT) { _fbufAt[i] = nil; _fbufOff[i] = 0; }
        return;
    }
    if (![(id)a isKindOfClass:[NVMTLAccelerationStructure class]]) { nvlog("setFragmentAccelerationStructure: buffer index %lu is not an acceleration structure", (unsigned long)i); return; }
    nvmtl_retain_resource(_cb, a);
    if (i < NVMTL_NBUFAT) { _fbufAt[i] = a; _fbufOff[i] = 0; }
    if (nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, &a->_as)) nvlog("setFragmentAccelerationStructure: bind FAILED");
    if (a->_uid.buf) {
        nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_FRAGMENT, 31, &a->_uid, 0);
        if (_wsState) nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, 31u);
    }
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (i >= NVMTL_AIR_RENDER_MAX_BINDINGS || (b && ![b isKindOfClass:[NVMTLBuffer class]])) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setFragmentBuffer refused: out-of-range index or non-NVMTL buffer");
            return;
        }
        if (!b) {
            _fbufAt[i] = nil;
            (void)nvmtl_air_render_capture_unbind_buffer(_cb->_strictRenderCapture, NVMTL_AIR_RENDER_STAGE_FRAGMENT, (uint32_t)i, NULL, 0);
            return;
        }
        NVMTLBuffer *sb = (NVMTLBuffer *)b;
        const uint64_t length = sb.length;
        uint64_t base = (uint64_t)(uintptr_t)sb->_strictMem;
        nvmtl_native_resource_info ri;
        if (!base && sb->_strictResource && nvmtl_native_resource_get(sb->_strictResource, &ri) == 0)
            base = ri.gpu_va;
        if (!base || !length) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setFragmentBuffer refused: buffer has no strict host backing or native resource");
            return;
        }
        const uint64_t rid = (uint64_t)(uintptr_t)sb;
        int rc = nvmtl_air_render_capture_resource_add(_cb->_strictRenderCapture, rid, base, length);
        char e[256]; e[0] = 0;
        if (rc == NVMTL_AIR_RENDER_OK)
            rc = nvmtl_air_render_capture_bind_buffer(_cb->_strictRenderCapture, NVMTL_AIR_RENDER_STAGE_FRAGMENT, (uint32_t)i, rid, (uint64_t)off, length, e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict render setFragmentBuffer[%lu] capture refused (%s): %s",
                                              (unsigned long)i, nvmtl_air_render_status_str(rc), e[0] ? e : "invalid binding"]);
            return;
        }
        _fbufAt[i] = sb;
        nvmtl_retain_resource(_cb, b);
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b;
    if (!nb) { nvlog("setFragmentBuffer: nil at index %lu", (unsigned long)i); return; }
    if (!_g1Cap && !_g2Cap && !nvmtl_trace_on() &&
        i < NVMTL_WS_ENC_BUF_SLOTS && nb->_b.buf && off < nb->_b.size) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws && !nvmtl_ws_enc_set_buffer(ws, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i,
                                           (__bridge const void *)nb, nb->_b.buf,
                                           (uint64_t)off, (uint64_t)nb->_b.size)) {
            return;
        }
    } else if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:nb];
    if (i < NVMTL_NBUFAT) { _fbufAt[i] = nb; _fbufOff[i] = off; }
    nvtrace_floats("FB", (unsigned long)i, (unsigned long)off, nb->_b.map, 16);
    if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, &nb->_b, off)) {
        nvlog("setFragmentBuffer: bind FAILED");
        if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
            nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    if (_g1Cap) {
        if (i < NVMTL_G1_MAX_VERTEX_BUFFERS) nvmtl_g1_capture_bind_buffer(_g1Cap, 1, (uint32_t)i, nb, (uint64_t)off);
        else nvmtl_g1_runtime_capture_note_ineligible(_g1Cap, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
    }
    if (_g2Cap) {
        nvmtl_g2_capture_bind_buffer(_cb, _g2Cap, 1, (uint32_t)i, nb, (uint64_t)off, 0u);
    }
}
static NVMTLBuffer *nvmtl_bytes_ring(NVMTLCommandBuffer *cb, NSUInteger len, size_t *off);
- (void)nvmtlBindBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)i set:(uint32_t)set {
    if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS && (set == NVMTL_SET_VERTEX || set == NVMTL_SET_FRAGMENT)) {
        nvmtl_ws_enc_invalidate_buffer(_wsState,
                                       set == NVMTL_SET_VERTEX ? NVMTL_WS_STAGE_VERTEX : NVMTL_WS_STAGE_FRAGMENT,
                                       (uint32_t)i);
    }
    size_t roff = 0;
    NVMTLBuffer *nb = nvmtl_bytes_ring(_cb, len, &roff);
    const BOOL ring = nb != nil;
    if (!ring) {
        nb = [NVMTLBuffer new];
        if (nvmtl_vk_buffer_create(len < 16 ? 16 : len, 1, &nb->_b)) { nvlog("setBytes: buffer create FAILED"); return; }
    }
    if (nb->_b.map) memcpy((uint8_t *)nb->_b.map + roff, bytes, len);
    /* Wave 10 W10-NM1: give a setBytes ring/scratch buffer a native VMID-B backing so G2 can bind it. */
    if (_g2Cap && !nb->_nativeBuf && nb->_b.map)
        nb->_nativeBuf = nvmtl_vk_native_buf_create(NULL, nb->_b.map, nb->_b.size);
    /* Wave 15B (Item 264): the setBytes ring chunk is reused across calls within one command buffer and its
     * VMID-B BO is seeded only once at creation. Mirror every later write into the native host mapping so G2
     * draws never read stale/zero vertex or fragment constants from a reused ring offset. */
    if (nb->_nativeBuf) {
        void *nh = nvmtl_vk_native_buf_host(nb->_nativeBuf);
        if (nh && (uint64_t)roff + (uint64_t)len <= nvmtl_vk_native_buf_size(nb->_nativeBuf)) {
            memcpy((uint8_t *)nh + roff, bytes, len);
            nvmtl_vk_native_buf_touch(nb->_nativeBuf);
        }
    }
    if (nvmtl_vk_bind_buffer(&_cb->_c, set, (uint32_t)i, &nb->_b, roff)) nvlog("setBytes: bind FAILED");
    nvtrace_floats(set == NVMTL_SET_VERTEX ? "VBYTES" : "FBYTES", (unsigned long)i, 0, len >= 4 ? bytes : NULL, (int)(len / 4 > 24 ? 24 : len / 4));
    if (!ring) {
        if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
        [_cb->_scratch addObject:nb];
    }
    if (i < NVMTL_NBUFAT && set == NVMTL_SET_VERTEX)        { _vbufAt[i] = nb; _vbufOff[i] = roff; }
    else if (i < NVMTL_NBUFAT && set == NVMTL_SET_FRAGMENT) { _fbufAt[i] = nb; _fbufOff[i] = roff; }
    if (_g1Cap && (set == NVMTL_SET_VERTEX || set == NVMTL_SET_FRAGMENT)) {
        if (i < NVMTL_G1_MAX_VERTEX_BUFFERS)
            nvmtl_g1_capture_bind_buffer(_g1Cap, set == NVMTL_SET_FRAGMENT, (uint32_t)i, nb, (uint64_t)roff);
        else
            nvmtl_g1_runtime_capture_note_ineligible(_g1Cap, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
    }
    if (_g2Cap && (set == NVMTL_SET_VERTEX || set == NVMTL_SET_FRAGMENT)) {
        nvmtl_g2_capture_bind_buffer(_cb, _g2Cap, set == NVMTL_SET_FRAGMENT, (uint32_t)i, nb, (uint64_t)roff,
                                     (set == NVMTL_SET_VERTEX) ? nvmtl_capture_vstride(self, i) : 0u);
    }
}
- (void)nvmtlBindStrictInlineBytes:(const void *)bytes length:(NSUInteger)length
                           atIndex:(NSUInteger)index fragment:(BOOL)fragment {
    if (_strictEnded) {
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused");
        return;
    }
    NSString *operation = fragment ? @"setFragmentBytes" : @"setVertexBytes";
    if (!bytes || !length || length > 4096u || index >= 31u) {
        nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:
            @"strict render %@ refused: invalid bytes, length or index", operation]);
        return;
    }
    NVMTLBuffer *buffer = (NVMTLBuffer *)[_cb->_queue->_dev newBufferWithLength:length
                                                                        options:MTLResourceStorageModeShared];
    void *contents = buffer.contents;
    if (!contents || (_cb->_strictSubmitBuffer && !buffer->_strictResource)) {
        nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:
            @"strict render %@ allocation refused", operation]);
        return;
    }
    memcpy(contents, bytes, length);
    /* The regular setters retain the buffer for recorded draws after rebinding. */
    if (fragment) {
        [self setFragmentBuffer:buffer offset:0 atIndex:index];
    } else {
        [self setVertexBuffer:buffer offset:0 atIndex:index];
        if (_vbufAt[index] == buffer) _strictVertexBytesMask |= 1u << index;
    }
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlBindStrictInlineBytes:b length:l atIndex:i fragment:NO];
        return;
    }
    [self nvmtlBindBytes:b length:l atIndex:i set:NVMTL_SET_VERTEX];
}
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlBindStrictInlineBytes:b length:l atIndex:i fragment:YES];
        return;
    }
    [self nvmtlBindBytes:b length:l atIndex:i set:NVMTL_SET_FRAGMENT];
}
- (void)nvmtlStrictBindTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i stage:(uint32_t)stage {
    if (_strictEnded) {
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused");
        return;
    }
    NVMTLTexture *tex = (NVMTLTexture *)t;

    if (i >= NVMTL_AIR_RENDER_MAX_TEXTURES || (t && (![(id)t isKindOfClass:[NVMTLTexture class]] ||
        tex->_fbo || (tex->_i.mtl_type != MTLTextureType2D && tex->_i.mtl_type != MTLTextureType1DArray) ||
        tex->_i.samples != 1u || tex->_i.mips != 1u ||
        (tex->_usage && !(tex->_usage & MTLTextureUsageShaderRead)) ||
        (tex->_usage & MTLTextureUsageShaderWrite)))) {
        nvmtl_strict_render_enc_fail(_cb, i == 0u ? @"strict AIR render: invalid T0 texture binding" :
            [NSString stringWithFormat:@"strict AIR render: invalid T%lu texture binding", (unsigned long)i]);
        return;
    }
    int rc = NVMTL_AIR_RENDER_OK;
    const uint64_t rid = (uint64_t)(uintptr_t)tex;
    uint64_t length = 0u, base = 0u;
    if (tex) {
        nvmtl_native_resource_info ri;
        if (tex->_strictResource && nvmtl_native_resource_get(tex->_strictResource, &ri) == 0) {
            base = ri.gpu_va;
            length = ri.size;
        } else if (!_cb->_strictSubmitBuffer) {
            base = (uint64_t)(uintptr_t)nvmtl_strict_texture_host_address(tex);
            length = tex->_strictMemLen;
        }
        rc = nvmtl_air_render_capture_resource_add(_cb->_strictRenderCapture, rid, base, length);
    }
    if (rc == NVMTL_AIR_RENDER_OK)
        rc = nvmtl_air_render_capture_bind_stage_texture(_cb->_strictRenderCapture, stage, (uint32_t)i, rid,
            tex ? tex->_i.w : 0u, tex ? tex->_i.h : 0u, tex ? tex->_strictPitch : 0u,
            tex ? (uint32_t)tex->_fmt : 0u, tex && tex->_i.mtl_type == MTLTextureType1DArray ? NVMTL_G1_TEX_1D_ARRAY : NVMTL_G1_TEX_2D,
            tex ? tex->_i.layers : 0u);
    if (rc != NVMTL_AIR_RENDER_OK) {
        nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:
            @"strict AIR render: T%lu binding refused pixelFormat=%lu (%s)",
            (unsigned long)i, (unsigned long)t.pixelFormat, nvmtl_air_render_status_str(rc)]);
        return;
    }
    if (stage == NVMTL_AIR_RENDER_STAGE_FRAGMENT) _strictFragmentTextures[i] = tex;
    if (tex) nvmtl_retain_resource(_cb, tex);
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlStrictBindTexture:t atIndex:i stage:NVMTL_AIR_RENDER_STAGE_VERTEX];
        return;
    }
    NVMTLTexture *nt = (NVMTLTexture *)t;
    if (!nt) { nvlog("setVertexTexture: nil at index %lu", (unsigned long)i); return; }
    NVMTLTexture *rt = nt->_parent ? nt->_parent : nt;
    /* Wave 18C W18C-NM3 (Item 273): a sampled vertex texture is a positive read of the G2 plane. */
    if (rt->_g2NativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_g2NativeBuf);
    if (rt->_backBuf && rt->_backBuf->_nativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_backBuf->_nativeBuf);
    const BOOL wsTexEligible = (i < NVMTL_WS_ENC_TEX_SLOTS) && !nt->_tbView &&
        !(nt->_stex && !_cb->_c.in_rp) && !rt->_hostCopy && !rt->_vramOn && !rt->_bufCopy &&
        (!rt->_surf || nvmtl_ss_epoch() == rt->_ssBindEpoch);
    if (wsTexEligible && !nvmtl_trace_on()) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            const uint64_t igen = __atomic_load_n(&rt->_iGen, __ATOMIC_ACQUIRE);
            void *sv = nt->_swzView ? nt->_swzView : (nt->_ownView ? nt->_ownView : rt->_i.view);
            void *stv = nt->_stex ? (nt->_ownStorageView ? nt->_ownStorageView :
                (nt->_ownView ? nt->_ownView : nvmtl_srgb_select_view(1, rt->_i.view, rt->_i.storage_view))) : NULL;
            if (sv && !nvmtl_ws_enc_set_texture(ws, NVMTL_WS_STAGE_VERTEX, (uint32_t)i,
                                                (__bridge const void *)nt, sv, stv, igen, 0u)) {
                return;
            }
        }
    } else if (_wsState && i < NVMTL_WS_ENC_TEX_SLOTS) {
        nvmtl_ws_enc_invalidate_texture(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    nvmtl_retain_resource(_cb, nt);
    nvmtl_surface_in_for_cb(_cb, nt);
    // Item 265 P1: record the bound IOSurface ID for the first-failure attribution line (bounded, no allocation).
    if (nt->_surf) nvmtl_vk_cmd_note_surface(&_cb->_c, (uint32_t)IOSurfaceGetID(nt->_surf));
    if (nt->_tbView) nvmtl_vk_bind_texel_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, nt->_tbView, nt->_tbStorage);
    else {
    if (nt->_stex && !_cb->_c.in_rp) (void)nvmtl_vk_cmd_prepare_sampled_image(&_cb->_c, [nt nvi], 1);
    if (nvmtl_vk_bind_texture_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, [nt nvsampleview])) {
        nvlog("setVertexTexture: bind FAILED");
        if (_wsState && i < NVMTL_WS_ENC_TEX_SLOTS)
            nvmtl_ws_enc_invalidate_texture(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    nvmtl_vk_bind_storage_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, nt->_stex ? [nt nvstorageview] : NULL);
    }
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        const id<MTLSamplerState> __unsafe_unretained sampler = s;
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_FRAGMENT, &sampler, NULL, NULL, NO, NSMakeRange(i, 1));
        return;
    }
    NVMTLSamplerState *ns = (NVMTLSamplerState *)s;
    if (i < NVMTL_WS_ENC_SAMPLER_SLOTS && !_g1Shadow && !_g1Cap && !nvmtl_trace_on()) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            const void *vks = ns ? ns->_s.s : NULL;
            const float lo = ns ? ns->_s.desc.lod_min : 0.0f;
            const float hi = ns ? ns->_s.desc.lod_max : 0.0f;
            if (!nvmtl_ws_enc_set_sampler(ws, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i,
                                          (__bridge const void *)ns, vks, lo, hi)) {
                return;
            }
        }
    } else if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS) {
        nvmtl_ws_enc_invalidate_sampler(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    if (i >= 16 || nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, ns ? &ns->_s : NULL)) {
        nvlog("setFragmentSamplerState: invalid index or bind failure");
        if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS)
            nvmtl_ws_enc_invalidate_sampler(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
        return;
    }
    NSDictionary *psDict = ns ? ns->_pixelState : nil;
    if (psDict || _fragmentSamplers) {
        if (!_fragmentSamplers) _fragmentSamplers=[NSMutableDictionary new];
        NSString *key=nvmtl_sampler_index_key(i);
        if (nvmtl_pixel_sampler_update(_fragmentSamplers,key,psDict)) _pixelSamplerKey=nil;
    }
    nvtrace("FRAGMENT SAMPLER[%lu] pixel=%d bound=%d %p min %u mag %u mip %u lod %.2f..%.2f",(unsigned long)i,psDict!=nil,ns!=nil,(__bridge void *)ns,
            ns ? ns->_s.desc.min_filter : 9u, ns ? ns->_s.desc.mag_filter : 9u, ns ? ns->_s.desc.mip_filter : 9u, ns ? ns->_s.desc.lod_min : 0.f, ns ? ns->_s.desc.lod_max : 0.f);
    if(ns) { if (!_cb->_resources) _cb->_resources=[NVMTLResSet new];[_cb->_resources addObject:ns]; }
    if (_g1Shadow) {
        if (ns) {
            nvmtl_g1_sampler_desc gsd;
            nvmtl_g1_shadow_fill_sampler(ns, &gsd);
            nvmtl_g1_shadow_encoder_set_frag_sampler(_g1Shadow, (uint32_t)i, &gsd);
        } else {
            nvmtl_g1_shadow_encoder_set_frag_sampler(_g1Shadow, (uint32_t)i, NULL);
        }
    }
    if (_g1Cap) {
        if (ns) {
            nvmtl_g1_sampler_desc gsd;
            nvmtl_g1_shadow_fill_sampler(ns, &gsd);
            nvmtl_g1_runtime_capture_set_frag_sampler(_g1Cap, (uint32_t)i, &gsd);
        } else {
            nvmtl_g1_runtime_capture_set_frag_sampler(_g1Cap, (uint32_t)i, NULL);
        }
    }
    if (_g2Cap) {
        if (ns) {
            nvmtl_g1_sampler_desc gsd;
            nvmtl_g1_shadow_fill_sampler(ns, &gsd);
            nvmtl_g2_runtime_capture_set_frag_sampler(_g2Cap, (uint32_t)i, &gsd);
            /* Wave 17 integration (Item 269): forward the Metal compare function (MTLCompareFunction raw 0..7;
             * 0 = Never/disabled) into the G2 S# DEPTH_COMPARE_FUNC field. Without this compare samplers fail
             * closed at S# encode. Only full-state (normalized) samplers carry a descriptor compare function. */
            const uint32_t cmp = (ns->_s.full_state) ? (uint32_t)ns->_s.desc.compare_function : 0u;
            nvmtl_g2_runtime_capture_set_frag_sampler_compare(_g2Cap, (uint32_t)i, cmp);
        } else {
            nvmtl_g2_runtime_capture_set_frag_sampler(_g2Cap, (uint32_t)i, NULL);
            nvmtl_g2_runtime_capture_set_frag_sampler_compare(_g2Cap, (uint32_t)i, 0u);
        }
    }
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        const id<MTLSamplerState> __unsafe_unretained sampler = s;
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_VERTEX, &sampler, NULL, NULL, NO, NSMakeRange(i, 1));
        return;
    }
    NVMTLSamplerState *ns = (NVMTLSamplerState *)s;
    if (i < NVMTL_WS_ENC_SAMPLER_SLOTS && !nvmtl_trace_on()) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            const void *vks = ns ? ns->_s.s : NULL;
            const float lo = ns ? ns->_s.desc.lod_min : 0.0f;
            const float hi = ns ? ns->_s.desc.lod_max : 0.0f;
            if (!nvmtl_ws_enc_set_sampler(ws, NVMTL_WS_STAGE_VERTEX, (uint32_t)i,
                                          (__bridge const void *)ns, vks, lo, hi)) {
                return;
            }
        }
    } else if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS) {
        nvmtl_ws_enc_invalidate_sampler(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    if (i >= 16 || nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, ns ? &ns->_s : NULL)) {
        nvlog("setVertexSamplerState: invalid index or bind failure");
        if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS)
            nvmtl_ws_enc_invalidate_sampler(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
        return;
    }
    NSDictionary *psDict = ns ? ns->_pixelState : nil;
    if (psDict || _vertexSamplers) {
        if (!_vertexSamplers) _vertexSamplers=[NSMutableDictionary new];
        NSString *key=nvmtl_sampler_index_key(i);
        if (nvmtl_pixel_sampler_update(_vertexSamplers,key,psDict)) _pixelSamplerKey=nil;
    }
    nvtrace("VERTEX SAMPLER[%lu] pixel=%d bound=%d",(unsigned long)i,psDict!=nil,ns!=nil);
    if(ns) { if (!_cb->_resources) _cb->_resources=[NVMTLResSet new];[_cb->_resources addObject:ns]; }
}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlStrictBindTexture:t atIndex:i stage:NVMTL_AIR_RENDER_STAGE_FRAGMENT];
        return;
    }
    NVMTLTexture *nt = (NVMTLTexture *)t;
    if (!nt) { nvlog("setFragmentTexture: nil at index %lu", (unsigned long)i); return; }
    NVMTLTexture *rt = nt->_parent ? nt->_parent : nt;
    /* Wave 18C W18C-NM3 (Item 273): classify the fragment texture binding for the RADV boundary.
     * A storage/write image (ShaderWrite usage or a storage view) is a write; any other sampled
     * texture is a positive read. mark_write always overrides mark_read in the per-CB classifier,
     * and an unmarked plane defaults fail-closed to write. */
    if (rt->_g2NativeBuf) {
        if (nt->_stex || rt->_stex || (rt->_usage & MTLTextureUsageShaderWrite) != 0u)
            nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, rt->_g2NativeBuf);
        else
            nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_g2NativeBuf);
    }
    if (rt->_backBuf && rt->_backBuf->_nativeBuf)
        nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_backBuf->_nativeBuf);
    const BOOL wsTexEligible = (i < NVMTL_WS_ENC_TEX_SLOTS) && !nt->_tbView &&
        !(nt->_stex && !_cb->_c.in_rp) && !rt->_hostCopy && !rt->_vramOn && !rt->_bufCopy &&
        (!rt->_surf || nvmtl_ss_epoch() == rt->_ssBindEpoch);
    if (wsTexEligible && !_g1Shadow && !_g1Cap && !nvmtl_trace_on()) {
        nvmtl_ws_enc_state *ws = nvmtl_ws_enc_ensure(self);
        if (ws) {
            const uint64_t igen = __atomic_load_n(&rt->_iGen, __ATOMIC_ACQUIRE);
            void *sv = nt->_swzView ? nt->_swzView : (nt->_ownView ? nt->_ownView : rt->_i.view);
            void *stv = nt->_stex ? (nt->_ownStorageView ? nt->_ownStorageView :
                (nt->_ownView ? nt->_ownView : nvmtl_srgb_select_view(1, rt->_i.view, rt->_i.storage_view))) : NULL;
            if (sv && !nvmtl_ws_enc_set_texture(ws, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i,
                                                (__bridge const void *)nt, sv, stv, igen, 0u)) {
                return;
            }
        }
    } else if (_wsState && i < NVMTL_WS_ENC_TEX_SLOTS) {
        nvmtl_ws_enc_invalidate_texture(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    nvmtl_retain_resource(_cb, nt);
    nvmtl_surface_cpu_dump(rt);
    nvmtl_surface_in_for_cb(_cb, nt);
    { nvtrace("FTEX[%lu] %ux%u surf %u view %d", (unsigned long)i, [nt nvi]->w, [nt nvi]->h,
        rt->_surf ? (unsigned)IOSurfaceGetID(rt->_surf) : 0u, nt->_parent != nil); }
    if (nt->_surf) nvmtl_vk_cmd_note_surface(&_cb->_c, (uint32_t)IOSurfaceGetID(nt->_surf));
    if (nt->_tbView) nvmtl_vk_bind_texel_view(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, nt->_tbView, nt->_tbStorage);
    else {
    if (nt->_stex && !_cb->_c.in_rp) (void)nvmtl_vk_cmd_prepare_sampled_image(&_cb->_c, [nt nvi], 1);
    if (nvmtl_vk_bind_texture_view(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, [nt nvsampleview])) {
        nvlog("setFragmentTexture: bind FAILED");
        if (_wsState && i < NVMTL_WS_ENC_TEX_SLOTS)
            nvmtl_ws_enc_invalidate_texture(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    nvmtl_vk_bind_storage_view(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, nt->_stex ? [nt nvstorageview] : NULL);
    if (!nt->_stex && (nt.usage & MTLTextureUsageShaderWrite)) {
        // a fragment shader writing a texture that has no storage view writes the dummy: say which texture, once per shape
        static NSMutableSet *seen; static os_unfair_lock sl = OS_UNFAIR_LOCK_INIT;
        NSString *k = [NSString stringWithFormat:@"%lu/%lu/%lu", (unsigned long)nt.pixelFormat, (unsigned long)nt.usage, (unsigned long)nt.textureType];
        os_unfair_lock_lock(&sl); if (!seen) seen = [NSMutableSet new]; BOOL fresh = ![seen containsObject:k]; if (fresh) [seen addObject:k]; os_unfair_lock_unlock(&sl);
        if (fresh) nvlog("setFragmentTexture: texture %lu is ShaderWrite but has no storage view (pixelFormat %lu, usage 0x%lx, type %lu, image storage %u) - a fragment write to it goes to the dummy",
                         (unsigned long)i, (unsigned long)nt.pixelFormat, (unsigned long)nt.usage, (unsigned long)nt.textureType, [nt nvi]->storage);
    }
    }
    if (_g1Shadow) {
        nvmtl_g1_surface_desc gsurf;
        nvmtl_g1_shadow_fill_surface(nt, 0u, 0u, 0, &gsurf);
        nvmtl_g1_shadow_encoder_set_frag_texture(_g1Shadow, (uint32_t)i, &gsurf);
    }
    if (_g1Cap) {
        NVMTLTexture *fRoot = (nt && nt->_parent) ? nt->_parent : nt;
        if (fRoot && fRoot->_surf && fRoot->_hostOn) {
            fRoot->_ssWantShare = YES;
            nvmtl_surface_ensure_shared(fRoot);
            (void)nvmtl_vk_native_iosurface_prepare_import((uint32_t)IOSurfaceGetID(fRoot->_surf),
                                                           (uint32_t)fRoot->_plane);
        }
        nvmtl_g1_surface_desc gsurf;
        nvmtl_g1_shadow_fill_surface(nt, 0u, 0u, 0, &gsurf);
        /* Wave 16 W16-NM3: sampled T# encoding models only 1-mip, non-array, 1x 2D textures. */
        if (!nvmtl_g2_sampled_texture_supported((uint32_t)[nt textureType], (uint32_t)[nt mipmapLevelCount],
                                                (uint32_t)[nt arrayLength], (uint32_t)[nt sampleCount]))
            nvmtl_g1_runtime_capture_note_ineligible(_g1Cap, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        nvmtl_g1_runtime_capture_set_frag_texture(_g1Cap, (uint32_t)i, &gsurf);
        if (fRoot && fRoot->_g2NativeBuf)
            nvmtl_g1_runtime_capture_add_native_buf(_g1Cap, fRoot->_g2NativeBuf,
                                                    nvmtl_vk_native_buf_va(fRoot->_g2NativeBuf),
                                                    fRoot->_g2NativeSize);
    }
    if (_g2Cap) {
        NVMTLTexture *fRoot = (nt && nt->_parent) ? nt->_parent : nt;
        /* Wave 18C W18C-NM2 (Item 273): texture-view fail-closed guard. The G2 T# encoder can only
         * describe the root slice 0 / mip 0 / root pixel format / root texture type. A view that selects
         * a nonzero base slice or mip level, or changes pixel format/texture type, would silently sample
         * the wrong subresource/format natively, so it is rejected (capture latched UNSUPPORTED_TEXTURE
         * and the view is NOT admitted into _g2Cap). A same-layout identity view (baseSlice==0,
         * baseLevel==0, view fmt/type == root fmt/type) remains safe. */
        const uint32_t view_base_slice = nt ? nt->_baseSlice : 0u;
        const uint32_t view_base_level = nt ? nt->_baseLevel : 0u;
        const uint32_t view_fmt = (uint32_t)[nt pixelFormat];
        const uint32_t root_fmt = (uint32_t)[fRoot pixelFormat];
        const uint32_t view_type = (uint32_t)[nt textureType];
        const uint32_t root_type = (uint32_t)[fRoot textureType];
        const int view_rejected = (view_base_slice != 0u || view_base_level != 0u ||
                                   view_fmt != root_fmt || view_type != root_type);
        if (view_rejected) {
            nvmtl_g2_runtime_capture_note_texture_shape(_g2Cap, (uint32_t)i, view_type,
                                                        (uint32_t)[nt mipmapLevelCount],
                                                        (uint32_t)[nt arrayLength],
                                                        (uint32_t)[nt sampleCount], view_fmt);
            nvmtl_g2_runtime_capture_note_ineligible(_g2Cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
            if (nvmtl_g2_runtime_log_enabled()) {
                char vline[256];
                (void)snprintf(vline, sizeof vline,
                               "nvmtl-g2: texture view rejected slot=%u baseSlice=%u baseLevel=%u viewFmt=%u rootFmt=%u viewType=%u rootType=%u",
                               (unsigned)i, view_base_slice, view_base_level, view_fmt, root_fmt,
                               view_type, root_type);
                nvmtl_g2_runtime_log_line(vline);
            }
        } else {
        if (fRoot && fRoot->_surf && fRoot->_hostOn) {
            fRoot->_ssWantShare = YES;
            nvmtl_surface_ensure_shared(fRoot);
            (void)nvmtl_vk_native_iosurface_prepare_import((uint32_t)IOSurfaceGetID(fRoot->_surf),
                                                           (uint32_t)fRoot->_plane);
        }
        nvmtl_g1_surface_desc gsurf;
        nvmtl_g1_shadow_fill_surface(nt, 0u, 0u, 0, &gsurf);
        /* Wave 16 W16-NM3 + Wave 17 integration (Item 269): sampled-texture admission. 1-mip 1x 2D stays
         * default-on; linear 2D-array is admitted ONLY when the exact NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 (or
         * NVMTL_AIR_COMPILER_TEX=1) opt-in is active, bounded to 2..NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS layers.
         * Non-2D / mipmapped / arrayed / multisampled textures stay strictly fail-closed without the token. */
        const int gfx_tex_ext = nvmtl_air_nir_gfx_tex_ext_enabled();
        /* Wave 19 / Item 292: the sampled-texture shape verdict is DEFERRED to encode-time PS liveness.
         * A bound texture slot the compiled PS never declares (SceneKit binds a 2DArray texture to an AIR
         * !"air.arg_unused" texture argument) is inert and pruned; a live declared slot still fails closed
         * with UNSUPPORTED_TEXTURE / non2d_or_mip_tex. */
        const int tex_shape_ok = nvmtl_g2_sampled_texture_supported_ex((uint32_t)[nt textureType],
                                                                       (uint32_t)[nt mipmapLevelCount],
                                                                       (uint32_t)[nt arrayLength],
                                                                       (uint32_t)[nt sampleCount],
                                                                       gfx_tex_ext);
        if (!tex_shape_ok) {
            /* Wave 18B (Item 272): record the exact rejected texture shape for capture diagnostics. */
            nvmtl_g2_runtime_capture_note_texture_shape(_g2Cap, (uint32_t)i,
                                                        (uint32_t)[nt textureType],
                                                        (uint32_t)[nt mipmapLevelCount],
                                                        (uint32_t)[nt arrayLength],
                                                        (uint32_t)[nt sampleCount],
                                                        (uint32_t)[nt pixelFormat]);
        }
        /* Wave 17 integration: explicit-format T# forwarding (R16F/RG16F/R32F/R32UInt/R32SInt/BGR10A2/sRGB/
         * RGBA32F and sampleable linear D32F/D16). Unsupported formats map to INVALID (0) and fall back to the
         * legacy surface-format path; non-linear tiling fails closed inside the runtime T# encode. */
        const uint32_t g2_fmt = (uint32_t)nvmtl_g2_runtime_tex_format_from_mtl((uint32_t)[nt pixelFormat]);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(_g2Cap, (uint32_t)i, &gsurf, g2_fmt);
        if (!tex_shape_ok)
            nvmtl_g2_runtime_capture_note_texture_shape_deferred(_g2Cap, (uint32_t)i,
                                                                 (uint32_t)[nt textureType],
                                                                 (uint32_t)[nt mipmapLevelCount],
                                                                 (uint32_t)[nt arrayLength],
                                                                 (uint32_t)[nt sampleCount],
                                                                 (uint32_t)[nt pixelFormat]);
        if (fRoot && fRoot->_backBuf && fRoot->_backBuf->_nativeBuf) {
            nvmtl_g2_runtime_capture_add_native_buf(_g2Cap,
                                                    fRoot->_backBuf->_nativeBuf,
                                                    nvmtl_vk_native_buf_va(fRoot->_backBuf->_nativeBuf),
                                                    (uint64_t)fRoot->_backBuf->_b.size);
            nvmtl_cb_g2_plane_note(_cb, fRoot->_backBuf->_nativeBuf, NVMTL_G2_PLANE_F_UNSAFE);
        }
        if (fRoot && fRoot->_g2NativeBuf) {
            nvmtl_g2_runtime_capture_add_native_buf(_g2Cap, fRoot->_g2NativeBuf,
                                                    nvmtl_vk_native_buf_va(fRoot->_g2NativeBuf),
                                                    fRoot->_g2NativeSize);
            /* Wave 17 W17-NM1: a sampled plane is never overwrite-recoverable. */
            nvmtl_cb_g2_plane_note(_cb, fRoot->_g2NativeBuf, NVMTL_G2_PLANE_F_UNSAFE);
        }
        }
    }
}
static uint64_t nvmtl_strict_render_buffer_handle(NVMTLBuffer *buffer) {
    nvmtl_native_resource_info info;
    return buffer && buffer->_strictResource && nvmtl_native_resource_get(buffer->_strictResource, &info) == 0
        ? info.handle : 0u;
}

- (void)nvmtlStrictSubmitDraw:(uint32_t)drawIndex indexSnapshot:(NSData *)indices {
    if (!_cb->_strictSubmitBuffer) return;
    nvmtl_air_render_draw_record_t draw;
    if (nvmtl_air_render_capture_draw_record(_cb->_strictRenderCapture, drawIndex, &draw) != NVMTL_AIR_RENDER_OK) {
        nvmtl_strict_render_enc_fail(_cb, @"strict native render draw record unavailable");
        return;
    }
    uint64_t targets[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        if (!(draw.target_mask & (1u << i))) continue;
        NVMTLTexture *texture = _strictTargets[i];
        nvmtl_native_resource_info ri;
        if (!texture || !texture->_strictResource ||
            draw.targets[i].resource_id != (uint64_t)(uintptr_t)texture ||
            nvmtl_native_resource_get(texture->_strictResource, &ri) != 0 || !ri.handle) {
            nvmtl_strict_render_enc_fail(_cb, @"strict native render draw requires a native render target");
            return;
        }
        targets[i] = ri.handle;
    }
    if (!nvmtl_air_render_draw_has_native_layout(&draw)) {
        nvmtl_strict_render_enc_fail(_cb, @"strict native render: vertex input conversion or stepping requires a matching shader ABI");
        return;
    }
    uint64_t vertices[NVMTL_AIR_RENDER_MAX_VS_BUFFERS] = {0};
    for (uint32_t i = 0; i < draw.vertex_buffer_count; i++)
        vertices[i] = nvmtl_strict_render_buffer_handle(_vbufAt[draw.vertex_buffers[i].binding]);
    uint64_t fragments[NVMTL_AIR_NVSC_MAX_BUFFERS] = {0};
    for (uint32_t i = 0; i < draw.fragment_buffer_count; i++)
        fragments[i] = nvmtl_strict_render_buffer_handle(_fbufAt[draw.fragment_binding[i]]);
    uint64_t attributes[NVMTL_AIR_RENDER_MAX_ATTRIBUTES] = {0};
    for (uint32_t i = 0; i < draw.pipeline.vs.num_inputs; i++)
        attributes[i] = nvmtl_strict_render_buffer_handle(_vbufAt[draw.vertex_layouts[i].slot]);
    uint64_t sampledHandles[NVMTL_AIR_RENDER_MAX_TEXTURES] = {0};
    for (uint32_t i = 0; i < NVMTL_AIR_RENDER_MAX_TEXTURES; i++) {
        if (!(draw.pipeline.ps.texture_mask & (1u << i))) continue;
        NVMTLTexture *tex = _strictFragmentTextures[i];
        nvmtl_native_resource_info ri;
        if (!tex || draw.textures[i].resource_id != (uint64_t)(uintptr_t)tex || !tex->_strictResource ||
            nvmtl_native_resource_get(tex->_strictResource, &ri) != 0 || !ri.handle) {
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:
                @"strict native render draw requires a native T%u texture", i]);
            return;
        }
        sampledHandles[i] = ri.handle;
    }
    nvmtl_native_status submit = nvmtl_submit_render_captured_draw_targets(_cb->_strictSubmitBuffer,
        _ps->_strictPipeline, &draw, targets, vertices, fragments, sampledHandles, attributes, indices.bytes, indices.length);
    if (submit != 0)
        nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict native captured draw rejected (%d)", submit]);
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (type > UINT32_MAX || start > UINT32_MAX || count > UINT32_MAX ||
            instances > UINT32_MAX || baseInstance > UINT32_MAX) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render draw arguments exceed the capture range");
            return;
        }
        char e[256]; e[0] = 0;
        const uint32_t drawIndex = nvmtl_air_render_capture_draw_count(_cb->_strictRenderCapture);
        const int rc = nvmtl_air_render_capture_draw(_cb->_strictRenderCapture, (uint32_t)type,
                                                     (uint32_t)start, (uint32_t)count,
                                                     (uint32_t)instances, (uint32_t)baseInstance,
                                                     e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK)
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict AIR render draw capture refused (%s): %s",
                                              nvmtl_air_render_status_str(rc), e[0] ? e : "invalid draw"]);
        else
            [self nvmtlStrictSubmitDraw:drawIndex indexSnapshot:nil];
        return;
    }
    if (!_begun) { nvlog("encoder: draw with no pipeline set"); return; }
    if (![self nvmtlBindSamplerPipeline]) return;
    nvtrace("DRAW type %u | vs %s | fs %s | blend %s", (unsigned)type, _ps ? _ps->_vname.UTF8String : "-", _ps ? _ps->_fname.UTF8String : "-", _ps ? _ps->_blend.UTF8String : "-");
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  BUFS%s", bufs_);
        extern void nvmtl_vk_trace_samplers(nvk_cmdbuf *, char *, size_t); nvmtl_vk_trace_samplers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  FSLOTS%s", bufs_); }
    if (nvmtl_ws_enc_apply_topology(self, (unsigned)type)) return;
    if ([self nvmtlVertexInputs]) return;
    nvtrace("  direct start %lu count %lu instances %lu", (unsigned long)start, (unsigned long)count, (unsigned long)instances);
    nvmtl_vk_cmd_draw(&_cb->_c, (uint32_t)start, (uint32_t)count, (uint32_t)instances, (uint32_t)baseInstance);
    if (_g1Shadow) {
        nvmtl_g1_shadow_encoder_record_draw(_g1Shadow, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                            0, 0, (uint32_t)count, (uint32_t)instances, 0ull, 0ull);
    }
    if (_g1Cap) {
        nvmtl_g1_runtime_capture_record_draw(_g1Cap, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                             0, 0, (uint32_t)count, (uint32_t)instances, 0ull, 0ull,
                                             (uint64_t)start, (uint64_t)baseInstance);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_draw_desc g2dd;
        memset(&g2dd, 0, sizeof g2dd);
        g2dd.mtl_prim_type = (uint32_t)type;
        g2dd.instance_count = (uint32_t)instances;
        g2dd.vertex_count = (uint32_t)count;
        g2dd.vertex_start = (uint64_t)start;
        g2dd.base_instance = (uint64_t)baseInstance;
        nvmtl_g2_runtime_capture_record_draw(_g2Cap, &g2dd);
    }
}
- (int)nvmtlVertexInputs {
    if (_ps && _ps->_p.tess) { static int said; if (said++ < 8) nvlog("tess: a primitive draw on a tessellation pipeline (%s) — NOT drawn "
        "(Metal requires drawPatches:)", _ps->_vname.UTF8String ?: "?"); return -1; }
    if (!_ps || !_ps->_p.vin_mask) return 0;
    nvtrace("  VIN%s", _ps->_vdesc.UTF8String ?: " ?");
    int r = nvmtl_vk_cmd_vertex_inputs(&_cb->_c, &_ps->_p, _vstride, _vstrideSet);
    if (r) nvtrace("  NOT DRAWN: a vertex buffer the descriptor names is not bound, or its dynamic stride is unset or too large");
    return r;
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)i {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:1 baseInstance:0];
}
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)instanceStride {
    NVMTLBuffer *nb = (NVMTLBuffer *)buffer;
    if (nb && ![(id)nb isKindOfClass:[NVMTLBuffer class]]) { nvlog("setTessellationFactorBuffer: not our buffer (%s) — ignored", object_getClassName(buffer)); nb = nil; }
    if (nb) nvmtl_retain_resource(_cb, nb);
    _tfb = nb; _tfbOff = offset; _tfbStride = instanceStride;
}
- (void)setTessellationFactorScale:(float)scale { _tfScale = scale; _tfScaleSet = YES; }
- (BOOL)nvmtlTessAddress:(id<MTLBuffer>)buf offset:(NSUInteger)off align:(uint64_t)al what:(const char *)what out:(uint64_t *)out {
    *out = 0; if (!buf) return YES;
    if (![(id)buf isKindOfClass:[NVMTLBuffer class]]) { nvlog("tess draw: the %s is not our buffer (%s) — NOT drawn", what, object_getClassName(buf)); return NO; }
    NVMTLBuffer *nb = (NVMTLBuffer *)buf;
    if (off >= nb->_b.size) { nvlog("tess draw: %s offset %lu is outside its %zu bytes — NOT drawn", what, (unsigned long)off, nb->_b.size); return NO; }
    nvmtl_retain_resource(_cb, nb);
    uint64_t a = nvmtl_vk_buffer_address(&nb->_b);
    if (!a) { nvlog("tess draw: the %s has no device address — NOT drawn", what); return NO; }
    a += off;
    if (a & (al - 1)) { nvlog("tess draw: the %s at offset %lu is not %llu-byte aligned — NOT drawn", what, (unsigned long)off, (unsigned long long)al); return NO; }
    *out = a; return YES;
}
- (void)nvmtlPatches:(NSUInteger)n start:(NSUInteger)start count:(NSUInteger)count pib:(id<MTLBuffer>)pib pibOff:(NSUInteger)pibOff
                cpib:(id<MTLBuffer>)cpib cpibOff:(NSUInteger)cpibOff indexed:(BOOL)indexed instances:(NSUInteger)instances
                base:(NSUInteger)base indirect:(id<MTLBuffer>)ind indOff:(NSUInteger)indOff {
    if (!_begun) { nvlog("encoder: patch draw with no pipeline set"); return; }
    if (!_ps || !_ps->_p.tess) { nvlog("tess draw: the pipeline (%s) has no post-tessellation vertex function — NOT drawn", _ps ? _ps->_vname.UTF8String : "-"); return; }
    if (n != _ps->_p.tess_n) { nvlog("tess draw: %lu control points per patch, %s takes %u — NOT drawn", (unsigned long)n, _ps->_vname.UTF8String ?: "?", _ps->_p.tess_n); return; }
    if (!_tfb) { nvlog("tess draw: no tessellation factor buffer is set — NOT drawn"); return; }
    if (indexed != (_ps->_p.tess_cpidx != 0)) { nvlog("tess draw: a%s draw on a pipeline whose tessellationControlPointIndexType is %u — NOT drawn",
        indexed ? "n indexed" : " non-indexed", _ps->_p.tess_cpidx); return; }
    if (indexed && !cpib) { nvlog("tess draw: drawIndexedPatches: with no control-point index buffer — NOT drawn"); return; }
    if (_tfbStride & 3) { nvlog("tess draw: factor instanceStride %lu is not a multiple of 4 — NOT drawn", (unsigned long)_tfbStride); return; }
    uint64_t fac = 0, cpx = 0, pix = 0, ia = 0;
    if (![self nvmtlTessAddress:_tfb offset:_tfbOff align:4 what:"tessellation factor buffer" out:&fac] ||
        ![self nvmtlTessAddress:pib offset:pibOff align:4 what:"patch index buffer" out:&pix] ||
        ![self nvmtlTessAddress:cpib offset:cpibOff align:(_ps->_p.tess_cpidx == 1 ? 2 : 4) what:"control-point index buffer" out:&cpx] ||
        ![self nvmtlTessAddress:ind offset:indOff align:4 what:"indirect patch-draw buffer" out:&ia]) return;
    {
        nvmtl_tess_draw_bounds tb;
        memset(&tb, 0, sizeof tb);
        tb.fsz = _ps->_p.tess_fsz ? _ps->_p.tess_fsz : 12u;
        tb.stepfn = _ps->_p.tess_stepfn;
        tb.indexed = indexed ? 1u : 0u;
        tb.cpidx = _ps->_p.tess_cpidx;
        tb.n = _ps->_p.tess_n;
        tb.has_pib = pib != nil; tb.has_cpib = cpib != nil; tb.has_ind = ind != nil;
        tb.fac_size = ((NVMTLBuffer *)_tfb)->_b.size; tb.fac_off = _tfbOff; tb.istride = _tfbStride;
        tb.pib_size = pib ? ((NVMTLBuffer *)pib)->_b.size : 0; tb.pib_off = pibOff;
        tb.cpib_size = cpib ? ((NVMTLBuffer *)cpib)->_b.size : 0; tb.cpib_off = cpibOff;
        tb.ind_size = ind ? ((NVMTLBuffer *)ind)->_b.size : 0; tb.ind_off = indOff;
        tb.start = start; tb.count = count; tb.instances = instances; tb.base = base;
        const int tb_err = nvmtl_tess_draw_bounds_check(&tb);
        if (tb_err) {
            static const char *const what[] = { "", "tessellation factor buffer", "patch index buffer",
                                                "control-point index buffer", "indirect patch-draw buffer" };
            const size_t have = tb_err == NVMTL_TESS_DRAW_FACTOR ? tb.fac_size :
                                tb_err == NVMTL_TESS_DRAW_PATCH_INDEX ? tb.pib_size :
                                tb_err == NVMTL_TESS_DRAW_CONTROL_POINT_INDEX ? tb.cpib_size : tb.ind_size;
            nvlog("tess draw: the %s is too small for this draw (needs %llu bytes, has %zu) — NOT drawn",
                  (unsigned)tb_err <= (unsigned)NVMTL_TESS_DRAW_INDIRECT ? what[tb_err] : "tessellation buffer",
                  (unsigned long long)tb.need, have);
            return;
        }
    }
    if (![self nvmtlBindSamplerPipeline]) return;
    nvtrace("DRAW patches %lu cp | vs %s | fs %s | blend %s", (unsigned long)n, _ps->_vname.UTF8String, _ps->_fname.UTF8String, _ps->_blend.UTF8String);
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  BUFS%s", bufs_);
        extern void nvmtl_vk_trace_samplers(nvk_cmdbuf *, char *, size_t); nvmtl_vk_trace_samplers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  FSLOTS%s", bufs_); }
    if (ind) nvtrace("  indirect patches @%lu, pib %s", (unsigned long)indOff, pib ? "yes" : "no");
    else nvtrace("  patches start %lu count %lu instances %lu base %lu, pib %s", (unsigned long)start, (unsigned long)count,
                 (unsigned long)instances, (unsigned long)base, pib ? "yes" : "no");
    if (nvmtl_vk_cmd_draw_patches(&_cb->_c, &_ps->_p, fac, (uint32_t)_tfbStride, _tfScaleSet ? _tfScale : 1.0f, cpx, pix, (uint32_t)start,
                                  (uint32_t)count, (uint32_t)instances, (uint32_t)base, ind ? &((NVMTLBuffer *)ind)->_b : NULL, indOff))
        nvtrace("  NOT DRAWN: a vertex buffer the tessellation pipeline pulls is not bound");
    const int direct_ok = ind || nvmtl_tess_direct_draw_ok((uint32_t)count, (uint32_t)instances);
    if (_g1Shadow && direct_ok) {
        nvmtl_g1_shadow_encoder_record_draw(_g1Shadow, NVMTL_G1_PRIM_PATCH, indexed ? 1 : 0, ind != nil ? 1 : 0,
                                            ind ? 1u : (uint32_t)count, ind ? 1u : (uint32_t)instances,
                                            0ull, 0ull);
    }
    if (_g1Cap && direct_ok) {
        nvmtl_g1_runtime_capture_record_draw(_g1Cap, NVMTL_G1_PRIM_PATCH, indexed ? 1 : 0, ind != nil ? 1 : 0,
                                             ind ? 1u : (uint32_t)count, ind ? 1u : (uint32_t)instances,
                                             0ull, 0ull, (uint64_t)start, (uint64_t)base);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_draw_desc g2dd;
        memset(&g2dd, 0, sizeof g2dd);
        g2dd.mtl_prim_type = (uint32_t)NVMTL_G2_MTL_PRIM_TRIANGLE;
        g2dd.indexed = indexed ? 1 : 0;
        g2dd.indirect = ind != nil ? 1 : 0;
        g2dd.tessellation = 1;
        g2dd.vertex_count = (uint32_t)(count ? count : 1u);
        g2dd.instance_count = (uint32_t)(instances ? instances : 1u);
        g2dd.vertex_start = (uint64_t)start;
        g2dd.base_instance = (uint64_t)base;
        nvmtl_g2_runtime_capture_record_draw(_g2Cap, &g2dd);
    }
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)start patchCount:(NSUInteger)count patchIndexBuffer:(id<MTLBuffer>)pib
    patchIndexBufferOffset:(NSUInteger)pibOff instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    [self nvmtlPatches:n start:start count:count pib:pib pibOff:pibOff cpib:nil cpibOff:0 indexed:NO instances:instances base:base indirect:nil indOff:0];
}
- (void)drawPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pib patchIndexBufferOffset:(NSUInteger)pibOff
     indirectBuffer:(id<MTLBuffer>)ind indirectBufferOffset:(NSUInteger)indOff {
    if (!ind) { nvlog("drawPatches:indirectBuffer: nil"); return; }
    [self nvmtlPatches:n start:0 count:0 pib:pib pibOff:pibOff cpib:nil cpibOff:0 indexed:NO instances:0 base:0 indirect:ind indOff:indOff];
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)start patchCount:(NSUInteger)count patchIndexBuffer:(id<MTLBuffer>)pib
    patchIndexBufferOffset:(NSUInteger)pibOff controlPointIndexBuffer:(id<MTLBuffer>)cpib controlPointIndexBufferOffset:(NSUInteger)cpibOff
             instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    [self nvmtlPatches:n start:start count:count pib:pib pibOff:pibOff cpib:cpib cpibOff:cpibOff indexed:YES instances:instances base:base indirect:nil indOff:0];
}
- (void)drawIndexedPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pib patchIndexBufferOffset:(NSUInteger)pibOff
    controlPointIndexBuffer:(id<MTLBuffer>)cpib controlPointIndexBufferOffset:(NSUInteger)cpibOff
             indirectBuffer:(id<MTLBuffer>)ind indirectBufferOffset:(NSUInteger)indOff {
    if (!ind) { nvlog("drawIndexedPatches:indirectBuffer: nil"); return; }
    [self nvmtlPatches:n start:0 count:0 pib:pib pibOff:pibOff cpib:cpib cpibOff:cpibOff indexed:YES instances:0 base:0 indirect:ind indOff:indOff];
}
- (void)nvmtlVisibilityError:(NSString *)message {
    nvlog("%s", message.UTF8String);
    [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
        code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey: message}]];
}
- (void)nvmtlCloseVisibility {
    if (_visActive) {
        nvmtl_vk_cmd_end_occlusion(&_cb->_c, _visSlot);
        if (!_visRecords) _visRecords = [NSMutableArray new];
        [_visRecords addObject:@[@(_visSlot), @(_visOffset)]];
        _visActive = NO;
    } else if (_visPending) {
        if (!_visRecords) _visRecords = [NSMutableArray new];
        [_visRecords addObject:@[@(UINT32_MAX), @(_visOffset)]];
    }
    _visPending = NO;
}
- (void)nvmtlBeginVisibility {
    if (!_visPending || !_begun) return;
    uint32_t query;
    if (nvmtl_vk_cmd_alloc_occlusion(&_cb->_c, &query) ||
        nvmtl_vk_cmd_begin_occlusion(&_cb->_c, query)) {
        [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: query allocation failed at offset %zu - pass refused", (size_t)_visOffset]];
        _refused = YES; return;
    }
    _visSlot = query; _visActive = YES; _visPending = NO;
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    [self nvmtlCloseVisibility];
    if (mode == MTLVisibilityResultModeDisabled) return;
    if (!_visBuf || (offset & 7) || offset > _visBuf->_b.size ||
        _visBuf->_b.size - offset < sizeof(uint64_t) || offset > 262144) {
        [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: invalid byte offset %zu", (size_t)offset]]; return;
    }
    _visOffset = offset; _visPending = YES;
    [self nvmtlBeginVisibility];
    if (_g1Shadow) nvmtl_g1_shadow_encoder_note_visibility_or_counter(_g1Shadow, 1, 0);
    if (_g1Cap) nvmtl_g1_runtime_capture_note_visibility_or_counter(_g1Cap, 1, 0);
    if (_g2Cap) nvmtl_g2_runtime_capture_note_visibility_or_counter(_g2Cap, 1, 0);
}
- (void)endEncoding {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) return;
        _strictEnded = YES;
        _cb->_nEnd++;
        if (_cb->_strictSubmitBuffer && _strictClearOnLoad &&
            _strictPassFirstDraw == nvmtl_air_render_capture_draw_count(_cb->_strictRenderCapture))
            nvmtl_strict_render_enc_fail(_cb, @"strict native render clear requires a recorded draw");
        char e[256]; e[0] = 0;
        const int rc = nvmtl_air_render_capture_end(_cb->_strictRenderCapture, e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK)
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict AIR render endEncoding refused (%s): %s",
                                              nvmtl_air_render_status_str(rc), e[0] ? e : "invalid render pass"]);
        return;
    }
    if (_g1Shadow) {
        nvmtl_g1_shadow_encoder_end(_g1Shadow, NULL);
        nvmtl_g1_shadow_encoder_destroy(_g1Shadow);
        _g1Shadow = NULL;
    }
    if (_g1Cap) {
        nvmtl_g1_runtime_capture_end(_g1Cap);
        if (_cb) {
            if (!_cb->_nativeRenderMP && !_cb->_nativeRender) {
                _cb->_nativeRender = _g1Cap;
            } else {
                /* Wave 15 W15-NM1: move the prior pass into the unified multi-pass capture ONCE and
                 * transfer ownership so the CB pointer is cleared (a 3rd encoder appends to
                 * _nativeRenderMP instead of starting a new single-pass capture; no duplicate pass 1,
                 * no leak). If the multi-pass bridge is OFF, latch the whole CB ineligible exactly as
                 * before so the single-pass path fails closed. */
                if (!_cb->_nativeRenderMP)
                    _cb->_nativeRenderMP = nvmtl_mp_cb_capture_create();
                if (_cb->_nativeRenderMP) {
                    if (_cb->_nativeRender) {
                        if (nvmtl_mp_cb_capture_add_g1_pass(_cb->_nativeRenderMP, _cb->_nativeRender, 1) != 0)
                            nvmtl_g1_runtime_capture_destroy(_cb->_nativeRender);
                        _cb->_nativeRender = NULL;
                    }
                    if (nvmtl_mp_cb_capture_add_g1_pass(_cb->_nativeRenderMP, _g1Cap, 1) != 0)
                        nvmtl_g1_runtime_capture_destroy(_g1Cap);
                    if (nvmtl_mp_bridge_enabled() == 0)
                        nvmtl_mp_cb_capture_note_ineligible(_cb->_nativeRenderMP,
                                                            NVMTL_MP_FB_MIXED_UNSUPPORTED);
                    else if (nvmtl_cb_prior_has_non_render(_cb))
                        nvmtl_mp_cb_capture_note_ineligible(_cb->_nativeRenderMP,
                                                            NVMTL_MP_FB_MIXED_UNSUPPORTED);
                } else {
                    nvmtl_g1_runtime_capture_destroy(_g1Cap);
                }
            }
        } else {
            nvmtl_g1_runtime_capture_destroy(_g1Cap);
        }
        _g1Cap = NULL;
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_capture_end(_g2Cap);
        /* Item 294: capture-only bounded VS/PS buffer-binding diagnostic. Exact NVMTL_RENDER_G2_LOG=1 only
         * (default OFF); reads already-captured metadata, never acquires native buffers or changes
         * validation/commit behavior. */
        (void)nvmtl_g2_runtime_capture_log_buffer_bindings(_g2Cap);
        if (_cb) {
            if (!_cb->_nativeRenderMP && !_cb->_nativeRenderG2) {
                _cb->_nativeRenderG2 = _g2Cap;
            } else {
                if (!_cb->_nativeRenderMP)
                    _cb->_nativeRenderMP = nvmtl_mp_cb_capture_create();
                if (_cb->_nativeRenderMP) {
                    if (_cb->_nativeRenderG2) {
                        if (nvmtl_mp_cb_capture_add_g2_pass(_cb->_nativeRenderMP, _cb->_nativeRenderG2, 1) != 0)
                            nvmtl_g2_runtime_capture_destroy(_cb->_nativeRenderG2);
                        _cb->_nativeRenderG2 = NULL;
                    }
                    if (nvmtl_mp_cb_capture_add_g2_pass(_cb->_nativeRenderMP, _g2Cap, 1) != 0)
                        nvmtl_g2_runtime_capture_destroy(_g2Cap);
                    if (nvmtl_mp_bridge_enabled() == 0)
                        nvmtl_mp_cb_capture_note_ineligible(_cb->_nativeRenderMP,
                                                            NVMTL_MP_FB_MIXED_UNSUPPORTED);
                    else if (nvmtl_cb_prior_has_non_render(_cb))
                        nvmtl_mp_cb_capture_note_ineligible(_cb->_nativeRenderMP,
                                                            NVMTL_MP_FB_MIXED_UNSUPPORTED);
                } else {
                    nvmtl_g2_runtime_capture_destroy(_g2Cap);
                }
            }
        } else {
            nvmtl_g2_runtime_capture_destroy(_g2Cap);
        }
        _g2Cap = NULL;
    }
    _cb->_nEnd++;
    if (_dumpPso) { _dumpPso = NO; [self nvmtlDumpBoundFragmentBuffers]; }
    [self nvmtlCloseVisibility];
    if (_begun) nvmtl_vk_cmd_end_render(&_cb->_c);
    if (_wsState) {
        nvmtl_ws_enc_pool_release(nvmtl_ws_default_enc_pool(), _wsState);
        _wsState = NULL;
    }
    if (_visRecords.count) {
    NSMutableDictionary *groups = [NSMutableDictionary new];
    BOOL needScratch = NO;
    for (NSArray *record in _visRecords) {
        NSNumber *offset = record[1];
        NSMutableArray *queries = groups[offset];
        if (!queries) { queries = [NSMutableArray new]; groups[offset] = queries; }
        [queries addObject:record[0]];
        if (queries.count > 1) needScratch = YES;
    }
    NVMTLBuffer *scratch = nil;
    if (needScratch) {
        scratch = [NVMTLBuffer new];
        if (nvmtl_vk_buffer_create(_visRecords.count * 8, 0, &scratch->_b)) {
            [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: accumulation scratch allocation failed"]]; scratch = nil;
        } else {
            if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
            [_cb->_scratch addObject:scratch];
        }
    }
    size_t cursor = 0;
    for (NSNumber *key in groups) {
        NSArray *queries = groups[key]; size_t offset = key.unsignedLongLongValue;
        if (queries.count > 1 && !scratch) continue;
        nvk_buffer *dst = queries.count > 1 ? &scratch->_b : &_visBuf->_b;
        size_t first = cursor;
        for (NSNumber *value in queries) {
            uint32_t query = value.unsignedIntValue;
            size_t out = queries.count > 1 ? cursor++ * 8 : offset;
            if (query == UINT32_MAX) {
                if (nvmtl_vk_cmd_write_word(&_cb->_c, dst, out, 0) ||
                    nvmtl_vk_cmd_write_word(&_cb->_c, dst, out + 4, 0))
                    [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: empty result write failed at offset %zu", out]];
            } else if (nvmtl_vk_cmd_copy_occlusion(&_cb->_c, query, 1, dst, out))
                [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: result copy failed at offset %zu", out]];
        }
        if (queries.count > 1 && nvmtl_vk_cmd_sum_occlusion(&_cb->_c, &scratch->_b, first,
                                                          (uint32_t)queries.count, &_visBuf->_b, offset))
            [self nvmtlVisibilityError:[NSString stringWithFormat:@"visibility: accumulation failed at offset %zu", offset]];
    }
    _visRecords = nil;
    }
    if (_begun) return;
    if (_refused) return;
    switch (nvmtl_vk_pass_kind(&_pass)) {
        case 1: { static int said; if (!said++) nvlog("encoder: apps2 a pass with no draws loads everything and resolves nothing — left untouched"); return; }
        case 2:
            if (nvmtl_vk_cmd_empty_pass(&_cb->_c, &_pass)) nvlog("encoder: apps2 empty pass FAILED — its clears and resolves are NOT applied");
            else { static int said; if (said++ < 4) nvlog("encoder: apps2 empty pass (the clears/resolves of a pass with no draws)"); }
            if (_resolve) { NVMTLTexture *rs = _resolve->_parent ? _resolve->_parent : _resolve; if (rs->_surf) nvmtl_surf_dirty(_cb, rs); }
            return;
        default: break;
    }
    if (_load & 1u) { static int said; if (!said++) nvlog("encoder: a Load pass with no draws — target left untouched"); return; }
    if (_target && nvmtl_vk_cmd_clear_image(&_cb->_c, [_target nvi], _clear))
        nvlog("encoder: clear-only pass FAILED");
    else if (_target)
        nvlog("encoder: clear-only pass (%.2f %.2f %.2f %.2f)", _clear[0], _clear[1], _clear[2], _clear[3]);
}
- (void)setViewport:(MTLViewport)v {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        float vp[6] = { (float)v.originX, (float)v.originY, (float)v.width, (float)v.height, (float)v.znear, (float)v.zfar };
        char e[256]; e[0] = 0;
        const int rc = nvmtl_air_render_capture_set_viewport(_cb->_strictRenderCapture, vp, e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK)
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict AIR render viewport refused (%s): %s",
                                              nvmtl_air_render_status_str(rc), e[0] ? e : "invalid viewport"]);
        return;
    }
    nvtrace("VP %.4g %.4g %.4g %.4g z %.3g %.3g", v.originX, v.originY, v.width, v.height, v.znear, v.zfar);
    _vp[0] = (float)v.originX; _vp[1] = (float)v.originY; _vp[2] = (float)v.width; _vp[3] = (float)v.height; _vp[4] = (float)v.znear; _vp[5] = (float)v.zfar; _hasVP = YES;
    if (_begun) {
        nvmtl_ws_enc_state *ws = (!_g1Shadow && !_g1Cap && !_g2Cap) ? nvmtl_ws_enc_ensure(self) : NULL;
        if (!ws || nvmtl_ws_enc_set_viewport(ws, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]))
            nvmtl_vk_cmd_set_viewport(&_cb->_c, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
    }
    if (_g1Shadow) {
        nvmtl_g1_viewport gvp = { _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5] };
        nvmtl_g1_shadow_encoder_set_viewport(_g1Shadow, &gvp);
    }
    if (_g1Cap) {
        nvmtl_g1_viewport gvp = { _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5] };
        nvmtl_g1_runtime_capture_set_viewport(_g1Cap, &gvp);
    }
    if (_g2Cap) {
        nvmtl_g2_viewport_t g2vp = { _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5] };
        nvmtl_g2_runtime_capture_set_viewport(_g2Cap, &g2vp);
    }
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n { if (v && n) [self setViewport:v[0]]; }
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n { if (r && n) [self setScissorRect:r[0]]; }
- (void)setScissorRect:(MTLScissorRect)r {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        uint32_t sc[4] = { (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height };
        char e[256]; e[0] = 0;
        const int rc = nvmtl_air_render_capture_set_scissor(_cb->_strictRenderCapture, sc, e, sizeof e);
        if (rc != NVMTL_AIR_RENDER_OK)
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict AIR render scissor refused (%s): %s",
                                              nvmtl_air_render_status_str(rc), e[0] ? e : "invalid scissor"]);
        return;
    }
    nvtrace("SC %lu %lu %lu %lu", (unsigned long)r.x, (unsigned long)r.y, (unsigned long)r.width, (unsigned long)r.height);
    _sc[0] = (uint32_t)r.x; _sc[1] = (uint32_t)r.y; _sc[2] = (uint32_t)r.width; _sc[3] = (uint32_t)r.height; _hasSC = YES;
    if (_g1Shadow) {
        nvmtl_g1_scissor gsc = { (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height };
        nvmtl_g1_shadow_encoder_set_scissor(_g1Shadow, &gsc);
    }
    if (_g1Cap) {
        nvmtl_g1_scissor gsc = { (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height };
        nvmtl_g1_runtime_capture_set_scissor(_g1Cap, &gsc);
    }
    if (_g2Cap) {
        nvmtl_g2_scissor_t g2sc = { (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height };
        nvmtl_g2_runtime_capture_set_scissor(_g2Cap, &g2sc);
    }
    if (!_begun) return;
    nvmtl_ws_enc_state *ws = (!_g1Shadow && !_g1Cap && !_g2Cap) ? nvmtl_ws_enc_ensure(self) : NULL;
    if (!ws || nvmtl_ws_enc_set_scissor(ws, _sc[0], _sc[1], _sc[2], _sc[3]))
        nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)r.x, (int32_t)r.y, (uint32_t)r.width, (uint32_t)r.height);
}
- (void)setCullMode:(MTLCullMode)mode {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_air_render_raster_state_t state = _strictRaster;
        state.cull_mode = (uint32_t)mode;
        if (_strictEnded || mode > MTLCullModeBack ||
            nvmtl_air_render_capture_set_raster(_cb->_strictRenderCapture, &state) != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid setCullMode state or encoder order");
        } else {
            _strictRaster = state;
        }
        return;
    }
    _cull = (_cull & 4) | (mode == MTLCullModeFront ? 1 : mode == MTLCullModeBack ? 2 : 0);
    if (_begun) {
        nvmtl_ws_enc_state *ws = !_g2Cap ? nvmtl_ws_enc_ensure(self) : NULL;
        if (!ws || nvmtl_ws_enc_set_cull(ws, _cull)) nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
    }
    if (_g2Cap) {
        uint32_t g2cull = NVMTL_G2_MTL_CULL_NONE;
        if (mode == MTLCullModeFront) g2cull = NVMTL_G2_MTL_CULL_FRONT;
        else if (mode == MTLCullModeBack) g2cull = NVMTL_G2_MTL_CULL_BACK;
        nvmtl_g2_runtime_capture_set_cull_mode(_g2Cap, g2cull);
    }
}
- (void)setFrontFacingWinding:(MTLWinding)w {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_air_render_raster_state_t state = _strictRaster;
        state.winding = (uint32_t)w;
        if (_strictEnded || w > MTLWindingCounterClockwise ||
            nvmtl_air_render_capture_set_raster(_cb->_strictRenderCapture, &state) != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid setFrontFacingWinding state or encoder order");
        } else {
            _strictRaster = state;
        }
        return;
    }
    _cull = (_cull & 3) | (w == MTLWindingCounterClockwise ? 4 : 0);
    if (_begun) {
        nvmtl_ws_enc_state *ws = !_g2Cap ? nvmtl_ws_enc_ensure(self) : NULL;
        if (!ws || nvmtl_ws_enc_set_cull(ws, _cull)) nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
    }
    if (_g2Cap) {
        const uint32_t rw = (uint32_t)w;
        const uint32_t g2w = (rw == 0u) ? NVMTL_G2_MTL_WINDING_CW :
                             ((rw == 1u) ? NVMTL_G2_MTL_WINDING_CCW : rw);
        nvmtl_g2_runtime_capture_set_front_facing_winding(_g2Cap, g2w);
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {
    NVMTLIndirectCommandBuffer *b = (NVMTLIndirectCommandBuffer *)icb;
    if (!b) { nvlog("executeCommandsInBuffer: nil"); return; }
    NSUInteger n = 0;
    for (NSUInteger i = r.location; i < r.location + r.length && i < b->_cmds.count; i++) {
        NVMTLIndirectCommand *c = b->_cmds[i];
        if (!c->_armed || c->_isCompute) continue;
        if (c->_ps) [self setRenderPipelineState:c->_ps];
        if (c->_hasCull) [self setCullMode:c->_cull];
        if (c->_hasWinding) [self setFrontFacingWinding:c->_winding];
        if (c->_hasFill) [self setTriangleFillMode:c->_fill];
        if (c->_hasClip) [self setDepthClipMode:c->_clip];
        if (c->_ds) [self setDepthStencilState:c->_ds];
        if (c->_hasBias) [self setDepthBias:c->_bias slopeScale:c->_slope clamp:c->_clamp];
        for (NSArray *e in c->_vbufs) {
            if (e.count > 3) [self setVertexBuffer:e[0] offset:[e[1] unsignedLongValue] attributeStride:[e[3] unsignedLongValue] atIndex:[e[2] unsignedLongValue]];
            else [self setVertexBuffer:e[0] offset:[e[1] unsignedLongValue] atIndex:[e[2] unsignedLongValue]]; }
        for (NSArray *e in c->_fbufs) [self setFragmentBuffer:e[0] offset:[e[1] unsignedLongValue] atIndex:[e[2] unsignedLongValue]];
        if (c->_indexed)
            [self drawIndexedPrimitives:c->_type indexCount:c->_count indexType:c->_itype indexBuffer:c->_ibuf
                      indexBufferOffset:c->_ioff instanceCount:c->_instances baseVertex:c->_baseVertex baseInstance:c->_baseInstance];
        else
            [self drawPrimitives:c->_type vertexStart:c->_start vertexCount:c->_count
                   instanceCount:c->_instances baseInstance:c->_baseInstance];
        n++;
    }
    nvlog("executeCommandsInBuffer: replayed %lu of %lu slot(s)", (unsigned long)n, (unsigned long)r.length);
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    _depthClipClamp = (mode == MTLDepthClipModeClamp) ? 1 : 0;
    if (_g2Cap) nvmtl_g2_runtime_capture_set_depth_clip_mode(_g2Cap, (uint32_t)mode);
    if (nvmtl_vk_cmd_set_depth_clip(&_cb->_c, mode == MTLDepthClipModeClip))
        nvlog("setDepthClipMode:%lu REFUSED — VK_EXT_depth_clip_enable is not enabled on this device",
              (unsigned long)mode);
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_air_render_raster_state_t state = _strictRaster;
        state.fill_mode = (uint32_t)mode;
        if (_strictEnded || mode > MTLTriangleFillModeLines ||
            nvmtl_air_render_capture_set_raster(_cb->_strictRenderCapture, &state) != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid setTriangleFillMode state or encoder order");
        } else {
            _strictRaster = state;
        }
        return;
    }
    if (_g1Shadow) nvmtl_g1_shadow_encoder_set_raster_flags(_g1Shadow, mode == MTLTriangleFillModeLines ? 1 : 0, -1);
    if (_g1Cap) nvmtl_g1_runtime_capture_set_raster_flags(_g1Cap, mode == MTLTriangleFillModeLines ? 1 : 0, -1);
    if (_g2Cap) nvmtl_g2_runtime_capture_set_line_fill(_g2Cap, mode == MTLTriangleFillModeLines ? 1 : 0);
    if (nvmtl_vk_cmd_set_polygon_mode(&_cb->_c, mode == MTLTriangleFillModeLines))
        nvlog("setTriangleFillMode:%lu REFUSED — VK_EXT_extended_dynamic_state3 is not enabled on this device",
              (unsigned long)mode);
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (s) nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: depth/stencil state is not supported by the guarded subset");
        return;
    }
    _ds = (NVMTLDepthStencilState *)s;
    [self nvmtlApplyDepthStencil];
    if (_g1Shadow) {
        const int dt = (_ds && _ds->_compare != 7) ? 1 : 0;
        const int dw = (_ds && _ds->_write != 0) ? 1 : 0;
        const int st = (_ds && _ds->_stencil != 0) ? 1 : 0;
        nvmtl_g1_shadow_encoder_set_depth_stencil(_g1Shadow, dt, dw, st);
    }
    if (_g1Cap) {
        const int dt = (_ds && _ds->_compare != 7) ? 1 : 0;
        const int dw = (_ds && _ds->_write != 0) ? 1 : 0;
        const int st = (_ds && _ds->_stencil != 0) ? 1 : 0;
        nvmtl_g1_runtime_capture_set_depth_stencil(_g1Cap, dt, dw, st);
    }
    if (_g2Cap) {
        if (!_ds) {
            nvmtl_g2_runtime_capture_set_depth_stencil(_g2Cap, NULL);
        } else {
            nvmtl_g2_runtime_depth_stencil gd;
            memset(&gd, 0, sizeof gd);
            gd.depth_write_enable = _ds->_write ? 1u : 0u;
            gd.depth_compare_function = (uint32_t)_ds->_compare;
            gd.stencil_active = _ds->_stencil ? 1u : 0u;
            gd.backface_stencil_enable = (memcmp(_ds->_sf, _ds->_sb, sizeof _ds->_sf) != 0) ? 1u : 0u;
            gd.front_compare = _ds->_sf[0];
            gd.front_fail = _ds->_sf[1];
            gd.front_depth_fail = _ds->_sf[2];
            gd.front_pass = _ds->_sf[3];
            gd.front_read_mask = _ds->_sf[4];
            gd.front_write_mask = _ds->_sf[5];
            gd.back_compare = _ds->_sb[0];
            gd.back_fail = _ds->_sb[1];
            gd.back_depth_fail = _ds->_sb[2];
            gd.back_pass = _ds->_sb[3];
            gd.back_read_mask = _ds->_sb[4];
            gd.back_write_mask = _ds->_sb[5];
            gd.front_reference = _stencilRefF;
            gd.back_reference = _stencilRefB;
            gd.depth_clip_clamp = _depthClipClamp ? 1u : 0u;
            nvmtl_g2_runtime_capture_set_depth_stencil(_g2Cap, &gd);
        }
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)off
                instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused");
            return;
        }
        if (type > UINT32_MAX || count > UINT32_MAX || it > MTLIndexTypeUInt32 ||
            ![ib isKindOfClass:[NVMTLBuffer class]] || instances > UINT32_MAX || baseInstance > UINT32_MAX ||
            baseVertex < INT32_MIN || baseVertex > INT32_MAX) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid indexed draw arguments or index buffer");
            return;
        }
        NVMTLBuffer *index = (NVMTLBuffer *)ib;
        const uint64_t elem = it == MTLIndexTypeUInt32 ? 4u : 2u;
        const uint64_t bytes = count * elem, length = index.length;
        if (count < 3u || (off & (elem - 1u)) || off > length || bytes > length - off ||
            bytes > NVMTL_AIR_RENDER_MAX_INDEX_BYTES) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: indexed draw range or offset alignment is invalid");
            return;
        }
        const uint8_t *cpu = index.contents;
        if (!cpu) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: index buffer requires CPU-readable backing for vertex range validation");
            return;
        }
        NSData *indices = [[NSData alloc] initWithBytes:cpu + off length:(NSUInteger)bytes];
        const uint64_t rid = (uint64_t)(uintptr_t)index;
        char error[256] = {0};
        const uint32_t drawIndex = nvmtl_air_render_capture_draw_count(_cb->_strictRenderCapture);
        int rc = nvmtl_air_render_capture_resource_add(_cb->_strictRenderCapture, rid, (uint64_t)(uintptr_t)cpu, length);
        if (rc == NVMTL_AIR_RENDER_OK)
            rc = nvmtl_air_render_capture_draw_indexed(_cb->_strictRenderCapture, (uint32_t)type,
                (uint32_t)count, (uint32_t)it, rid, off, indices.bytes, indices.length, (uint32_t)instances,
                (int32_t)baseVertex, (uint32_t)baseInstance, error, sizeof error);
        if (rc != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(_cb, [NSString stringWithFormat:@"strict AIR render indexed draw refused (%s): %s",
                nvmtl_air_render_status_str(rc), error[0] ? error : "invalid indexed draw"]);
            return;
        }
        nvmtl_retain_resource(_cb, index);
        [self nvmtlStrictSubmitDraw:drawIndex indexSnapshot:indices];
        return;
    }
    if (!_begun) { nvlog("drawIndexedPrimitives with no pipeline set"); return; }
    NVMTLBuffer *b = (NVMTLBuffer *)ib;
    if (!b) { nvlog("drawIndexedPrimitives with no index buffer"); return; }
    nvmtl_retain_resource(_cb, b);
    if (![self nvmtlBindSamplerPipeline]) return;
    nvtrace("DRAW type %u | vs %s | fs %s | blend %s", (unsigned)type, _ps ? _ps->_vname.UTF8String : "-", _ps ? _ps->_fname.UTF8String : "-", _ps ? _ps->_blend.UTF8String : "-");
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  BUFS%s", bufs_);
        extern void nvmtl_vk_trace_samplers(nvk_cmdbuf *, char *, size_t); nvmtl_vk_trace_samplers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  FSLOTS%s", bufs_); }
    if (nvmtl_ws_enc_apply_topology(self, (unsigned)type)) return;
    if ([self nvmtlVertexInputs]) return;
    nvtrace("  indexed count %lu u32 %d off %lu instances %lu baseVertex %ld", (unsigned long)count, it == MTLIndexTypeUInt32, (unsigned long)off, (unsigned long)instances, (long)baseVertex);
    nvmtl_vk_cmd_draw_indexed(&_cb->_c, &b->_b, off, (uint32_t)count, it == MTLIndexTypeUInt32,
                              (uint32_t)instances, (int32_t)baseVertex, (uint32_t)baseInstance);
    if (_g1Shadow) {
        const uint64_t iba = b->_nativeBuf ? (nvmtl_vk_native_buf_va(b->_nativeBuf) + (uint64_t)off) : 0ull;
        const uint64_t ibva = nvmtl_vk_buffer_address(&b->_b) + (uint64_t)off;
        nvmtl_g1_shadow_encoder_record_draw(_g1Shadow, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                            1, 0, (uint32_t)count, (uint32_t)instances, iba, ibva);
    }
    if (_g1Cap) {
        const uint64_t iba = b->_nativeBuf ? (nvmtl_vk_native_buf_va(b->_nativeBuf) + (uint64_t)off) : 0ull;
        const uint64_t ibva = nvmtl_vk_buffer_address(&b->_b) + (uint64_t)off;
        nvmtl_g1_runtime_capture_record_draw(_g1Cap, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                             1, 0, (uint32_t)count, (uint32_t)instances, iba, ibva,
                                             (uint64_t)baseVertex, (uint64_t)baseInstance);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_draw_desc g2dd;
        memset(&g2dd, 0, sizeof g2dd);
        g2dd.mtl_prim_type = (uint32_t)type;
        g2dd.mtl_index_type = (it == MTLIndexTypeUInt32) ? NVMTL_G2_MTL_INDEX_UINT32 :
                              ((it == MTLIndexTypeUInt16) ? NVMTL_G2_MTL_INDEX_UINT16 : (uint32_t)it);
        g2dd.indexed = 1;
        g2dd.index_count = (uint32_t)count;
        g2dd.instance_count = (uint32_t)instances;
        g2dd.base_vertex = (int64_t)baseVertex;
        g2dd.base_instance = (uint64_t)baseInstance;
        g2dd.ibo_native_buf = b->_nativeBuf;
        g2dd.ibo_va_b = b->_nativeBuf ? (nvmtl_vk_native_buf_va(b->_nativeBuf) + (uint64_t)off) : 0ull;
        g2dd.ibo_va_a = nvmtl_vk_buffer_address(&b->_b) + (uint64_t)off;
        g2dd.ibo_buf_size = (uint64_t)b->_b.size;
        g2dd.ibo_offset = (uint64_t)off;
        g2dd.ibo_is_private = (b->_storage == MTLStorageModePrivate) ? 1 : 0;
        g2dd.ibo_private_mirror = g2dd.ibo_is_private
            ? nvmtl_vk_native_buf_g2_private_mirror(b->_nativeBuf) : NULL;
        g2dd.ibo_is_managed = (b->_storage == MTLStorageModeManaged &&
                               nvmtl_vk_native_render_g2_managed_buf_optin_process()) ? 1 : 0;
        g2dd.ibo_managed_mirror = g2dd.ibo_is_managed
            ? nvmtl_vk_native_buf_g2_managed_mirror(b->_nativeBuf) : NULL;
        /* Item 295: capture the real Metal storage class of the indexed draw's IBO for the read-only
         * binding diagnostic regardless of whether the Private/Managed mirror gates are off. Diagnostic
         * metadata only; no IBO validation/commit behavior change. */
        g2dd.ibo_storage_class = (b->_storage == MTLStorageModePrivate) ? NVMTL_G2_BUF_STORAGE_PRIVATE
                               : (b->_storage == MTLStorageModeManaged) ? NVMTL_G2_BUF_STORAGE_MANAGED
                               : (b->_storage == MTLStorageModeShared) ? NVMTL_G2_BUF_STORAGE_SHARED
                               : NVMTL_G2_BUF_STORAGE_UNKNOWN;
        nvmtl_g2_runtime_capture_record_draw(_g2Cap, &g2dd);
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)off instanceCount:(NSUInteger)i {
    [self drawIndexedPrimitives:t indexCount:n indexType:it indexBuffer:ib indexBufferOffset:off
                  instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)off {
    [self drawIndexedPrimitives:t indexCount:n indexType:it indexBuffer:ib indexBufferOffset:off
                  instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)setStencilReferenceValue:(uint32_t)ref {
    nvmtl_vk_cmd_set_stencil_ref(&_cb->_c, ref, ref); _hasRef = YES;
    _stencilRefF = ref; _stencilRefB = ref;
    if (_g2Cap) nvmtl_g2_runtime_capture_set_stencil_reference(_g2Cap, ref, ref);
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    nvmtl_vk_cmd_set_stencil_ref(&_cb->_c, f, b); _hasRef = YES;
    _stencilRefF = f; _stencilRefB = b;
    if (_g2Cap) nvmtl_g2_runtime_capture_set_stencil_reference(_g2Cap, f, b);
}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    nvmtl_vk_cmd_set_depth_bias(&_cb->_c, bias, slope, clamp);
    if (_g1Shadow) nvmtl_g1_shadow_encoder_set_raster_flags(_g1Shadow, -1, (bias != 0.0f || slope != 0.0f) ? 1 : 0);
    if (_g1Cap) nvmtl_g1_runtime_capture_set_raster_flags(_g1Cap, -1, (bias != 0.0f || slope != 0.0f) ? 1 : 0);
    if (_g2Cap) nvmtl_g2_runtime_capture_set_depth_bias(_g2Cap, (bias != 0.0f || slope != 0.0f) ? 1 : 0);
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    const float rgba[4] = { r, g, b, a };
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (nvmtl_air_render_capture_set_blend_color(_cb->_strictRenderCapture, rgba) != NVMTL_AIR_RENDER_OK)
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid blend color");
        return;
    }
    nvmtl_vk_cmd_set_blend_color(&_cb->_c, rgba);
    if (_g1Shadow) nvmtl_g1_shadow_encoder_set_blend_color(_g1Shadow, rgba);
    if (_g1Cap) nvmtl_g1_runtime_capture_set_blend_color(_g1Cap, rgba);
    if (_g2Cap) nvmtl_g2_runtime_capture_set_blend_color(_g2Cap, rgba);
}
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (_ps && !_ps->_strictAttributeMask) {
            nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: setVertexBufferOffset is not supported by this pipeline");
            return;
        }
        if (i >= 31u || !_vbufAt[i] || (_strictVertexBytesMask & (1u << i))) {
            nvmtl_strict_render_enc_fail(_cb, @"strict render setVertexBufferOffset requires a bound vertex buffer");
            return;
        }
        [self setVertexBuffer:_vbufAt[i] offset:off atIndex:i];
        return;
    }
    nvtrace("VBOFF[%lu] -> %lu", (unsigned long)i, (unsigned long)off);
    if (!_g1Cap && !_g2Cap && !nvmtl_trace_on() && _wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        if (!nvmtl_ws_enc_set_buffer_offset(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i, (uint64_t)off))
            return;
    } else if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    if (i < NVMTL_NBUFAT && _vbufAt[i]) _vbufOff[i] = off;
    if (nvmtl_vk_bind_buffer_offset(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, off)) {
        nvlog("setVertexBufferOffset: nothing bound at vertex index %lu", (unsigned long)i);
        if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
            nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i);
    }
    if (_g1Cap && i < NVMTL_G1_MAX_VERTEX_BUFFERS && i < NVMTL_NBUFAT && _vbufAt[i] &&
        [(id)_vbufAt[i] isKindOfClass:[NVMTLBuffer class]])
        nvmtl_g1_capture_bind_buffer(_g1Cap, 0, (uint32_t)i, _vbufAt[i], (uint64_t)off);
    if (_g2Cap && i < NVMTL_NBUFAT && _vbufAt[i] && [(id)_vbufAt[i] isKindOfClass:[NVMTLBuffer class]])
        nvmtl_g2_capture_bind_buffer(_cb, _g2Cap, 0, (uint32_t)i, _vbufAt[i], (uint64_t)off, nvmtl_capture_vstride(self, i));
}
- (void)nvmtlVertexStride:(NSUInteger)st atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        if (st != MTLAttributeStrideStatic) nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: dynamic vertex attribute strides are not supported by the constant VS subset");
        return;
    }
    if (i >= NVMTL_NVIN) { nvlog("apps-dyn: attributeStride at vertex buffer index %lu is outside [0,%d) — ignored", (unsigned long)i, NVMTL_NVIN); return; }
    if (st == MTLAttributeStrideStatic) { _vstrideSet &= ~(1u << i);
        if (_g2Cap && i < NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) nvmtl_g2_runtime_capture_set_vertex_stride(_g2Cap, (uint32_t)i, 0u);
        return; }
    if (st > UINT32_MAX) { nvlog("apps-dyn: attributeStride %lu at vertex buffer index %lu does not fit — the index keeps NO stride", (unsigned long)st, (unsigned long)i);
        _vstrideSet &= ~(1u << i);
        if (_g2Cap && i < NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) nvmtl_g2_runtime_capture_set_vertex_stride(_g2Cap, (uint32_t)i, 0u);
        return; }
    _vstride[i] = (uint32_t)st; _vstrideSet |= 1u << i;
    if (_g2Cap && i < NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) nvmtl_g2_runtime_capture_set_vertex_stride(_g2Cap, (uint32_t)i, (uint32_t)st);
    nvtrace("VBSTRIDE[%lu] -> %lu", (unsigned long)i, (unsigned long)st);
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self setVertexBuffer:b offset:off atIndex:i]; [self nvmtlVertexStride:st atIndex:i]; }
- (void)setVertexBufferOffset:(NSUInteger)off attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self setVertexBufferOffset:off atIndex:i]; [self nvmtlVertexStride:st atIndex:i]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])bufs offsets:(const NSUInteger *)offs
        attributeStrides:(const NSUInteger *)sts withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) if (bufs[k])
        [self setVertexBuffer:bufs[k] offset:offs ? offs[k] : 0 attributeStride:sts ? sts[k] : MTLAttributeStrideStatic atIndex:r.location + k]; }
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self setVertexBytes:b length:l atIndex:i]; [self nvmtlVertexStride:st atIndex:i]; }
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: setFragmentBufferOffset is not supported; call setFragmentBuffer:offset:atIndex:");
        return;
    }
    nvtrace("FBOFF[%lu] -> %lu", (unsigned long)i, (unsigned long)off);
    if (!_g1Cap && !_g2Cap && !nvmtl_trace_on() && _wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        if (!nvmtl_ws_enc_set_buffer_offset(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i, (uint64_t)off))
            return;
    } else if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS) {
        nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    if (i < NVMTL_NBUFAT && _fbufAt[i]) _fbufOff[i] = off;
    if (nvmtl_vk_bind_buffer_offset(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, off)) {
        nvlog("setFragmentBufferOffset: nothing bound at fragment index %lu", (unsigned long)i);
        if (_wsState && i < NVMTL_WS_ENC_BUF_SLOTS)
            nvmtl_ws_enc_invalidate_buffer(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i);
    }
    if (_g1Cap && i < NVMTL_G1_MAX_VERTEX_BUFFERS && i < NVMTL_NBUFAT && _fbufAt[i] &&
        [(id)_fbufAt[i] isKindOfClass:[NVMTLBuffer class]])
        nvmtl_g1_capture_bind_buffer(_g1Cap, 1, (uint32_t)i, _fbufAt[i], (uint64_t)off);
    if (_g2Cap && i < NVMTL_NBUFAT && _fbufAt[i] && [(id)_fbufAt[i] isKindOfClass:[NVMTLBuffer class]])
        nvmtl_g2_capture_bind_buffer(_cb, _g2Cap, 1, (uint32_t)i, _fbufAt[i], (uint64_t)off, 0u);
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) if (bufs[k]) [self setVertexBuffer:bufs[k] offset:offs ? offs[k] : 0 atIndex:r.location + k];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) if (bufs[k]) [self setFragmentBuffer:bufs[k] offset:offs ? offs[k] : 0 atIndex:r.location + k];
}
- (void)nvmtlStrictBindTextures:(const id<MTLTexture> __unsafe_unretained [])textures
                        range:(NSRange)range stage:(uint32_t)stage {
    if (range.location > NVMTL_AIR_RENDER_MAX_TEXTURES ||
        range.length > NVMTL_AIR_RENDER_MAX_TEXTURES - range.location || (range.length && !textures)) {
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: invalid texture binding range");
        return;
    }
    for (NSUInteger i = 0; i < range.length; i++)
        [self nvmtlStrictBindTexture:textures[i] atIndex:range.location + i stage:stage];
}
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlStrictBindTextures:t range:r stage:NVMTL_AIR_RENDER_STAGE_VERTEX];
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++) if (t[k]) [self setVertexTexture:t[k] atIndex:r.location + k];
}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        [self nvmtlStrictBindTextures:t range:r stage:NVMTL_AIR_RENDER_STAGE_FRAGMENT];
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++) if (t[k]) [self setFragmentTexture:t[k] atIndex:r.location + k];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])ss withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_VERTEX, ss, NULL, NULL, NO, r);
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++) [self setVertexSamplerState:ss[k] atIndex:r.location + k];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])ss withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_FRAGMENT, ss, NULL, NULL, NO, r);
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++) [self setFragmentSamplerState:ss[k] atIndex:r.location + k];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)ss lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        const id<MTLSamplerState> __unsafe_unretained sampler = ss;
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_FRAGMENT, &sampler, &lo, &hi, YES, NSMakeRange(i, 1));
        return;
    }
    [self setFragmentSamplerState:ss atIndex:i];
    NVMTLSamplerState *ns = (NVMTLSamplerState *)ss;
    nvtrace("FRAGMENT SAMPLER[%lu] clamp %.2f..%.2f", (unsigned long)i, lo, hi);
    if (ns && i < 16) {
        const nvk_sampler *v = [ns nvmtlClampedLo:lo hi:hi];
        if (v != &ns->_s) {
            nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_FRAGMENT, (uint32_t)i, v);
            if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS)
                (void)nvmtl_ws_enc_set_sampler(_wsState, NVMTL_WS_STAGE_FRAGMENT, (uint32_t)i,
                                               (__bridge const void *)ns, v->s, lo, hi);
        }
    }
    NSString *key=nvmtl_sampler_index_key(i);
    if(_fragmentSamplers[key]) {
        NSMutableDictionary *state=[_fragmentSamplers[key] mutableCopy];
        state[@"lod_min_clamp"]=@(lo);state[@"lod_max_clamp"]=@(hi);
        if (nvmtl_pixel_sampler_update(_fragmentSamplers,key,state)) _pixelSamplerKey=nil;
    }
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)ss lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictRenderCapture) {
        const id<MTLSamplerState> __unsafe_unretained sampler = ss;
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_VERTEX, &sampler, &lo, &hi, YES, NSMakeRange(i, 1));
        return;
    }
    [self setVertexSamplerState:ss atIndex:i];
    NVMTLSamplerState *ns = (NVMTLSamplerState *)ss;
    if (ns && i < 16) {
        const nvk_sampler *v = [ns nvmtlClampedLo:lo hi:hi];
        if (v != &ns->_s) {
            nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, v);
            if (_wsState && i < NVMTL_WS_ENC_SAMPLER_SLOTS)
                (void)nvmtl_ws_enc_set_sampler(_wsState, NVMTL_WS_STAGE_VERTEX, (uint32_t)i,
                                               (__bridge const void *)ns, v->s, lo, hi);
        }
    }
    NSString *key=nvmtl_sampler_index_key(i);
    if(_vertexSamplers[key]) {
        NSMutableDictionary *state=[_vertexSamplers[key] mutableCopy];
        state[@"lod_min_clamp"]=@(lo);state[@"lod_max_clamp"]=@(hi);
        if (nvmtl_pixel_sampler_update(_vertexSamplers,key,state)) _pixelSamplerKey=nil;
    }
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])ss lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_FRAGMENT, ss, lo, hi, YES, r);
        return;
    }
    for(NSUInteger k=0;k<r.length;k++) [self setFragmentSamplerState:ss[k] lodMinClamp:lo[k] lodMaxClamp:hi[k] atIndex:r.location+k];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])ss lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_strict_render_bind_samplers(self, NVMTL_AIR_RENDER_STAGE_VERTEX, ss, lo, hi, YES, r);
        return;
    }
    for(NSUInteger k=0;k<r.length;k++) [self setVertexSamplerState:ss[k] lodMinClamp:lo[k] lodMaxClamp:hi[k] atIndex:r.location+k];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { nvmtl_retain_resource(_cb, r); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n {}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n stages:(MTLRenderStages)st { nvtrace("USEHEAPS %lu stages %lu", (unsigned long)n, (unsigned long)st); }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)st { nvmtl_retain_resource(_cb, r); nvtrace("USERES %s %p usage %lu stages %lu", object_getClassName(r), (__bridge void *)r, (unsigned long)u, (unsigned long)st); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i=0;i<n;i++) nvmtl_retain_resource(_cb,r[i]); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)st { for (NSUInteger i=0;i<n;i++) nvmtl_retain_resource(_cb,r[i]); nvtrace("USERES x%lu usage %lu stages %lu", (unsigned long)n, (unsigned long)u, (unsigned long)st); }
- (void)useHeap:(id<MTLHeap>)h {}
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)st {}
- (void)sampleCountersInBuffer:(id)sb atSampleIndex:(NSUInteger)i withBarrier:(BOOL)b {
    nvmtl_sample_counter(_cb, sb, i, self, b);
    if (_g1Shadow) nvmtl_g1_shadow_encoder_note_visibility_or_counter(_g1Shadow, 0, 1);
    if (_g1Cap) nvmtl_g1_runtime_capture_note_visibility_or_counter(_g1Cap, 0, 1);
    if (_g2Cap) nvmtl_g2_runtime_capture_note_visibility_or_counter(_g2Cap, 0, 1);
}
- (void)textureBarrier { nvmtl_vk_cmd_barrier(&_cb->_c); }
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)st {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_fence_update((__bridge void *)_cb, (__bridge void *)f, 0, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT)
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
    }
}
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)st {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_fence_wait((__bridge void *)_cb, (__bridge void *)f, 0, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
            return;
        }
    }
    nvmtl_vk_cmd_barrier(&_cb->_c);
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b { nvmtl_vk_cmd_barrier(&_cb->_c); }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b { nvmtl_vk_cmd_barrier(&_cb->_c); }
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)buf indirectBufferOffset:(NSUInteger)off {
    if (_cb && _cb->_strictRenderCapture) {
        if (_strictEnded) { nvmtl_strict_render_enc_fail(_cb, @"strict AIR render encoder: operation after endEncoding is refused"); return; }
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: indirect draws are not supported by the guarded subset");
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)buf;
    if (!nb) { nvlog("drawPrimitives:indirectBuffer: nil"); return; }
    nvmtl_retain_resource(_cb, nb);
    if (!_begun) { nvlog("drawPrimitives:indirectBuffer: no render pass"); return; }
    if (![self nvmtlBindSamplerPipeline]) return;
    nvtrace("DRAW type %u | vs %s | fs %s | blend %s", (unsigned)type, _ps ? _ps->_vname.UTF8String : "-", _ps ? _ps->_fname.UTF8String : "-", _ps ? _ps->_blend.UTF8String : "-");
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  BUFS%s", bufs_);
        extern void nvmtl_vk_trace_samplers(nvk_cmdbuf *, char *, size_t); nvmtl_vk_trace_samplers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  FSLOTS%s", bufs_); }
    if (nvmtl_ws_enc_apply_topology(self, (unsigned)type)) return;
    if ([self nvmtlVertexInputs]) return;
    nvmtl_vk_cmd_draw_indirect(&_cb->_c, &nb->_b, off);
    if (_g1Shadow) {
        nvmtl_g1_shadow_encoder_record_draw(_g1Shadow, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                            0, 1, 1u, 1u, 0ull, 0ull);
    }
    if (_g1Cap) {
        nvmtl_g1_runtime_capture_record_draw(_g1Cap, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                             0, 1, 1u, 1u, 0ull, 0ull, 0ull, 0ull);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_draw_desc g2dd;
        memset(&g2dd, 0, sizeof g2dd);
        g2dd.mtl_prim_type = (uint32_t)type;
        g2dd.indirect = 1;
        g2dd.vertex_count = 1u;
        g2dd.instance_count = 1u;
        nvmtl_g2_runtime_capture_record_draw(_g2Cap, &g2dd);
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)idx
          indexBufferOffset:(NSUInteger)ioff indirectBuffer:(id<MTLBuffer>)buf indirectBufferOffset:(NSUInteger)off {
    if (_cb && _cb->_strictRenderCapture) {
        nvmtl_strict_render_enc_fail(_cb, @"strict AIR render: indirect indexed draws require an unsupported native layout");
        return;
    }
    NVMTLBuffer *ni = (NVMTLBuffer *)idx, *nb = (NVMTLBuffer *)buf;
    if (!ni || !nb) { nvlog("drawIndexedPrimitives:indirectBuffer: nil"); return; }
    nvmtl_retain_resource(_cb, ni);
    nvmtl_retain_resource(_cb, nb);
    if (!_begun) { nvlog("drawIndexedPrimitives:indirectBuffer: no render pass"); return; }
    if (![self nvmtlBindSamplerPipeline]) return;
    nvtrace("DRAW type %u | vs %s | fs %s | blend %s", (unsigned)type, _ps ? _ps->_vname.UTF8String : "-", _ps ? _ps->_fname.UTF8String : "-", _ps ? _ps->_blend.UTF8String : "-");
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  BUFS%s", bufs_);
        extern void nvmtl_vk_trace_samplers(nvk_cmdbuf *, char *, size_t); nvmtl_vk_trace_samplers(&_cb->_c, bufs_, sizeof bufs_); nvtrace("  FSLOTS%s", bufs_); }
    if (nvmtl_ws_enc_apply_topology(self, (unsigned)type)) return;
    if ([self nvmtlVertexInputs]) return;
    nvmtl_vk_cmd_draw_indexed_indirect(&_cb->_c, &ni->_b, ioff, it == MTLIndexTypeUInt32, &nb->_b, off);
    if (_g1Shadow) {
        nvmtl_g1_shadow_encoder_record_draw(_g1Shadow, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                            1, 1, 1u, 1u, 0ull, 0ull);
    }
    if (_g1Cap) {
        nvmtl_g1_runtime_capture_record_draw(_g1Cap, nvmtl_g1_shadow_map_mtl_prim_type((uint32_t)type),
                                             1, 1, 1u, 1u, 0ull, 0ull, 0ull, 0ull);
    }
    if (_g2Cap) {
        nvmtl_g2_runtime_draw_desc g2dd;
        memset(&g2dd, 0, sizeof g2dd);
        g2dd.mtl_prim_type = (uint32_t)type;
        g2dd.mtl_index_type = (it == MTLIndexTypeUInt32) ? NVMTL_G2_MTL_INDEX_UINT32 :
                              ((it == MTLIndexTypeUInt16) ? NVMTL_G2_MTL_INDEX_UINT16 : (uint32_t)it);
        g2dd.indexed = 1;
        g2dd.indirect = 1;
        g2dd.index_count = 1u;
        g2dd.instance_count = 1u;
        nvmtl_g2_runtime_capture_record_draw(_g2Cap, &g2dd);
    }
}
- (void)pushDebugGroup:(NSString *)g {
    nvtrace("GROUP %s", g.UTF8String ?: "?");
    // NVMTL_SKIP_GROUP=<text>: draws inside a debug group whose name contains it are not recorded (finds a hanging shader)
    static const char *skip; static int once; if (!once) { once = 1; skip = getenv("NVMTL_SKIP_GROUP"); }
    _groupDepth++;
    if (skip && *skip && !_cb->_c.skip_group && strstr(g.UTF8String ?: "", skip)) { _cb->_c.skip_group = _groupDepth; nvlog("NVMTL_SKIP_GROUP: skipping %s", g.UTF8String); }
    // NVMTL_DUMP_GROUP=<text>: the first time a debug group containing it opens, the fragment buffers bound at that moment
    // are copied out after this command buffer completes, up to 64 KB each, to $TMPDIR/dump-f<index>.bin (diagnostic)
    static const char *dump; static int donce; static _Atomic int dumped; if (!donce) { donce = 1; dump = getenv("NVMTL_DUMP_GROUP"); }
    if (dump && *dump && strstr(g.UTF8String ?: "", dump) && !atomic_exchange(&dumped, 1)) { _dumpDepth = _groupDepth; _dumpName = [g copy]; }
}
- (void)nvmtlDumpBoundFragmentBuffers {
    {
        NSMutableDictionary *bound = [NSMutableDictionary new]; NSString *name = _dumpName;
        for (NSUInteger i = 0; i < NVMTL_NBUFAT; i++) if (_fbufAt[i]) bound[@(i)] = @[_fbufAt[i], @(_fbufOff[i])];
        [_cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                id<MTLDevice> dev = done.device; id<MTLCommandQueue> q = [dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; NSMutableDictionary *outs = [NSMutableDictionary new];
                for (NSNumber *k in bound) { NVMTLBuffer *b = bound[k][0]; NSUInteger off = [bound[k][1] unsignedLongValue];
                    if (off >= b.length) continue; NSUInteger n = MIN(b.length - off, (NSUInteger)65536);
                    id<MTLBuffer> o = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
                    [be copyFromBuffer:b sourceOffset:off toBuffer:o destinationOffset:0 size:n]; outs[k] = o; }
                [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
                for (NSNumber *k in outs) { id<MTLBuffer> o = outs[k];
                    NSString *path = [NSTemporaryDirectory() stringByAppendingFormat:@"dump-f%@.bin", k];
                    [[NSData dataWithBytes:o.contents length:o.length] writeToFile:path atomically:YES]; }
                nvlog("NVMTL_DUMP_GROUP: %lu fragment buffer(s) of '%s' written to %s (command buffer status %ld)", (unsigned long)outs.count,
                      name.UTF8String, NSTemporaryDirectory().UTF8String, (long)done.status);
            });
        }];
    }
}
- (void)popDebugGroup { if (_dumpDepth && _dumpDepth == _groupDepth) { [self nvmtlDumpBoundFragmentBuffers]; _dumpDepth = 0; }
    if (_cb->_c.skip_group == _groupDepth) _cb->_c.skip_group = 0; if (_groupDepth) _groupDepth--; }
- (void)insertDebugSignpost:(NSString *)s {}
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { id<MTLDevice> d = _cb ? [_cb device] : nil; return d ? d : (id<MTLDevice>)gNVMTLMainDevice; }
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i {
    if (_g1Shadow && i == 0) nvmtl_g1_shadow_encoder_note_store_action0(_g1Shadow, nvmtl_g1_shadow_map_mtl_store_action((uint32_t)a));
    if (_g1Cap && i == 0) nvmtl_g1_runtime_capture_note_store_action0(_g1Cap, nvmtl_g1_shadow_map_mtl_store_action((uint32_t)a));
    if (_g2Cap) nvmtl_g2_runtime_capture_note_color_store_action(_g2Cap, (uint32_t)i, (uint32_t)a);
    BOOL resolve = a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve;
    BOOL planned = i < NVMTL_NCOL && _pass.res[i] != NULL;
    if (resolve && !planned) { nvmtl_apps1_resolve_miss++; static int said; if (said++ < 4)
        nvlog("encoder: apps1 setColorStoreAction:%lu atIndex:%lu — the pass began with no resolve texture on that slot: resolve NOT applied (apps3)", (unsigned long)a, (unsigned long)i); }
    else if (!resolve && planned) { nvmtl_apps1_resolve_extra++; static int said; if (said++ < 4)
        nvlog("encoder: apps1 setColorStoreAction:%lu atIndex:%lu — the resolve planned for MTLStoreActionUnknown stays: the resolve texture IS written", (unsigned long)a, (unsigned long)i); }
}
- (void)setDepthStoreAction:(MTLStoreAction)a {
    if (_g2Cap) nvmtl_g2_runtime_capture_note_depth_store_action(_g2Cap, (uint32_t)a);
    if (a == MTLStoreActionCustomSampleDepthStore) _pass.depth_store_options |= MTLStoreActionOptionCustomSamplePositions;
    if (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve) { nvmtl_apps1_ds_resolve_miss++; static int said;
        if (said++ < 4) nvlog("encoder: apps1 setDepthStoreAction:%lu — depth resolve is not built: depth is stored, NOT resolved (apps3)", (unsigned long)a); }
}
- (void)setStencilStoreAction:(MTLStoreAction)a {
    if (_g2Cap) nvmtl_g2_runtime_capture_note_stencil_store_action(_g2Cap, (uint32_t)a);
    if (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve) { nvmtl_apps1_ds_resolve_miss++; static int said;
        if (said++ < 4) nvlog("encoder: apps1 setStencilStoreAction:%lu — stencil resolve is not built: stencil is stored, NOT resolved (apps3)", (unsigned long)a); }
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)x atIndex:(NSUInteger)i {
    if (x & ~MTLStoreActionOptionCustomSamplePositions) [self nvmtlSamplePositionError:@"unknown color store options"];
    (void)i;
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)x {
    _pass.depth_store_options = (uint32_t)x;
    if (x & ~MTLStoreActionOptionCustomSamplePositions) [self nvmtlSamplePositionError:@"unknown depth store options"];
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)x {
    _pass.stencil_store_options = (uint32_t)x;
    if (x) [self nvmtlSamplePositionError:@"stencil store options are illegal"];
}
@end

@implementation NVMTLFence
- (void)dealloc { if (_strictSync) { nvmtl_native_sync_release(_strictSync); _strictSync = NULL; } }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
@end

static _Atomic uint64_t gHAPlaced, gHAGiven, gHALive, gHAFallback, gHABacked, gHABackedBytes;
static int nvmtl_heap_grow(NVMTLHeap *h) {
    if (h->_nfr < h->_cfr) return 0;
    uint32_t nc = h->_cfr ? h->_cfr * 2 : 8;
    NSUInteger *n = realloc(h->_fr, (size_t)nc * 2 * sizeof(NSUInteger));
    if (!n) return -1;
    h->_fr = n; h->_cfr = nc; return 0;
}
static NSUInteger nvmtl_heap_take(NVMTLHeap *h, NSUInteger size, NSUInteger al) {
    NSUInteger got = NSUIntegerMax;
    if (!al) al = 1;
    os_unfair_lock_lock(&h->_fl);
    for (uint32_t i = 0; i < h->_nfr; i++) {
        NSUInteger ro = h->_fr[2 * i], rl = h->_fr[2 * i + 1], o = (ro + al - 1) / al * al;
        if (o < ro || o + size < o || o + size > ro + rl) continue;
        NSUInteger lo = o - ro, hi = ro + rl - (o + size);
        if (lo && hi) {
            if (nvmtl_heap_grow(h)) break;
            memmove(&h->_fr[2 * (i + 1)], &h->_fr[2 * i], (size_t)(h->_nfr - i) * 2 * sizeof(NSUInteger));
            h->_fr[2 * i + 1] = lo; h->_fr[2 * (i + 1)] = o + size; h->_fr[2 * (i + 1) + 1] = hi; h->_nfr++;
        } else if (lo) h->_fr[2 * i + 1] = lo;
        else if (hi) { h->_fr[2 * i] = o + size; h->_fr[2 * i + 1] = hi; }
        else { memmove(&h->_fr[2 * i], &h->_fr[2 * (i + 1)], (size_t)(h->_nfr - i - 1) * 2 * sizeof(NSUInteger)); h->_nfr--; }
        got = o; break;
    }
    os_unfair_lock_unlock(&h->_fl);
    return got;
}
static const char *nvmtl_heap_give(NVMTLHeap *h, NSUInteger o, NSUInteger n) {
    const char *why = NULL;
    os_unfair_lock_lock(&h->_fl);
    uint32_t i = 0; while (i < h->_nfr && h->_fr[2 * i] < o) i++;
    int hasP = i > 0, hasN = i < h->_nfr;
    if (!n || o + n < o || o + n > h->_size) why = "outside the heap";
    else if (hasP && h->_fr[2 * (i - 1)] + h->_fr[2 * (i - 1) + 1] > o) why = "overlaps the free range before it (a double give)";
    else if (hasN && o + n > h->_fr[2 * i]) why = "overlaps the free range after it (a double give)";
    else {
        int mP = hasP && h->_fr[2 * (i - 1)] + h->_fr[2 * (i - 1) + 1] == o, mN = hasN && o + n == h->_fr[2 * i];
        if (mP && mN) { h->_fr[2 * (i - 1) + 1] += n + h->_fr[2 * i + 1];
                        memmove(&h->_fr[2 * i], &h->_fr[2 * (i + 1)], (size_t)(h->_nfr - i - 1) * 2 * sizeof(NSUInteger)); h->_nfr--; }
        else if (mP) h->_fr[2 * (i - 1) + 1] += n;
        else if (mN) { h->_fr[2 * i] = o; h->_fr[2 * i + 1] += n; }
        else if (nvmtl_heap_grow(h)) why = "the free list could not grow (the range stays out of circulation)";
        else { memmove(&h->_fr[2 * (i + 1)], &h->_fr[2 * i], (size_t)(h->_nfr - i) * 2 * sizeof(NSUInteger));
               h->_fr[2 * i] = o; h->_fr[2 * i + 1] = n; h->_nfr++; }
    }
    os_unfair_lock_unlock(&h->_fl);
    return why;
}
static int nvmtl_heap_take_at_locked(NVMTLHeap *h, NSUInteger o, NSUInteger size) {
    if (!size || o + size < o) return -1;
    for (uint32_t i = 0; i < h->_nfr; i++) {
        NSUInteger ro = h->_fr[2 * i], rl = h->_fr[2 * i + 1];
        if (ro > o) break;
        if (o + size > ro + rl) continue;
        NSUInteger lo = o - ro, hi = ro + rl - (o + size);
        if (lo && hi) {
            if (nvmtl_heap_grow(h)) return -1;
            memmove(&h->_fr[2 * (i + 1)], &h->_fr[2 * i], (size_t)(h->_nfr - i) * 2 * sizeof(NSUInteger));
            h->_fr[2 * i + 1] = lo; h->_fr[2 * (i + 1)] = o + size; h->_fr[2 * (i + 1) + 1] = hi; h->_nfr++;
        } else if (lo) h->_fr[2 * i + 1] = lo;
        else if (hi) { h->_fr[2 * i] = o + size; h->_fr[2 * i + 1] = hi; }
        else { memmove(&h->_fr[2 * i], &h->_fr[2 * (i + 1)], (size_t)(h->_nfr - i - 1) * 2 * sizeof(NSUInteger)); h->_nfr--; }
        return 0;
    }
    return -1;
}
#define NVMTL_HEAPPARK 8
static _Atomic uint64_t gHTPlaced, gHTRecycled, gHTParked, gHTEvicted, gHTFallback, gHTMisfit;
static void nvmtl_heaptex_census(const char *what) {
    const uint64_t n = atomic_load(&gHTPlaced) + atomic_load(&gHTRecycled) + atomic_load(&gHTFallback);
    if (n & (n - 1)) return;
    nvlog("heap texture (%s): %llu placed new, %llu recycled, %llu parked, %llu evicted, %llu took the legacy fresh path, %llu misfit",
          what, (unsigned long long)atomic_load(&gHTPlaced), (unsigned long long)atomic_load(&gHTRecycled),
          (unsigned long long)atomic_load(&gHTParked), (unsigned long long)atomic_load(&gHTEvicted),
          (unsigned long long)atomic_load(&gHTFallback), (unsigned long long)atomic_load(&gHTMisfit));
}
static int nvmtl_heap_unpark(NVMTLHeap *h, const uint32_t *key, nvk_image *out, NSUInteger *off, NSUInteger *len) {
    int got = -1;
    os_unfair_lock_lock(&h->_fl);
    for (uint32_t k = h->_npk; k-- > 0; ) {
        nvmtl_park_t *p = &h->_pk[k];
        if (memcmp(p->key, key, sizeof p->key) || nvmtl_heap_take_at_locked(h, p->off, p->len)) continue;
        *out = p->img; *off = p->off; *len = p->len;
        memmove(p, p + 1, (size_t)(h->_npk - k - 1) * sizeof *p); h->_npk--; got = 0; break;
    }
    os_unfair_lock_unlock(&h->_fl);
    return got;
}
static void nvmtl_heap_park(NVMTLHeap *h, nvk_image *img, const uint32_t *key, NSUInteger off, NSUInteger len) {
    nvk_image ev; int evict = 0, parked = 0;
    os_unfair_lock_lock(&h->_fl);
    if (!h->_pk) h->_pk = calloc(NVMTL_HEAPPARK, sizeof *h->_pk);
    if (h->_pk) {
        if (h->_npk == NVMTL_HEAPPARK) { ev = h->_pk[0].img; evict = 1;
            memmove(&h->_pk[0], &h->_pk[1], (NVMTL_HEAPPARK - 1) * sizeof *h->_pk); h->_npk--; }
        nvmtl_park_t *p = &h->_pk[h->_npk++]; p->img = *img; memcpy(p->key, key, sizeof p->key); p->off = off; p->len = len;
        parked = 1;
    }
    os_unfair_lock_unlock(&h->_fl);
    if (parked) { memset(img, 0, sizeof *img); atomic_fetch_add(&gHTParked, 1); }
    if (evict) { nvmtl_vk_image_destroy(&ev); atomic_fetch_add(&gHTEvicted, 1); }
}
static void nvmtl_heap_census(const char *what) {
    nvlog("heap alias (%s): %llu placed, %llu given back, %llu live = %llu MB bound in %llu backed heaps of %llu MB;"
          " %llu took the legacy fresh path", what,
          (unsigned long long)atomic_load(&gHAPlaced), (unsigned long long)atomic_load(&gHAGiven),
          (unsigned long long)(atomic_load(&gHAPlaced) - atomic_load(&gHAGiven)), (unsigned long long)(atomic_load(&gHALive) >> 20),
          (unsigned long long)atomic_load(&gHABacked), (unsigned long long)(atomic_load(&gHABackedBytes) >> 20),
          (unsigned long long)atomic_load(&gHAFallback));
}
void nvmtl_heap_back(NVMTLHeap *h, NSUInteger size, int shared) {
    if (nvmtl_vk_heap_create(size, shared, &h->_hm)) {
        nvlog("heap alias: an automatic %s heap of %lu bytes got no memory of its own - its resources take the legacy fresh path",
              shared ? "shared" : "private", (unsigned long)size);
        return;
    }
    h->_fl = OS_UNFAIR_LOCK_INIT; h->_nfr = 0; h->_cfr = 0; h->_fr = NULL;
    if (nvmtl_heap_grow(h)) { nvmtl_vk_heap_destroy(&h->_hm); nvlog("heap alias: no free list for a %lu-byte heap - legacy path", (unsigned long)size); return; }
    h->_fr[0] = 0; h->_fr[1] = size; h->_nfr = 1; h->_backed = YES;
    atomic_fetch_add(&gHABacked, 1); atomic_fetch_add(&gHABackedBytes, size);
}
@implementation NVMTLHeap
- (void)nvmtlReleaseStrictAllocation:(uint32_t)allocation length:(NSUInteger)length {
    @synchronized (self) {
        if (nvmtl_native_heap_free(_strictHeap, allocation, 0) == 0) _used -= length;
    }
}
- (nvmtl_native_resource *)nvmtlStrictAllocate:(NSUInteger)size offset:(NSUInteger)offset
                                     explicit:(BOOL)placement info:(nvmtl_native_heap_alloc_info *)info {
    if (!size || size > _size || placement != (_type == MTLHeapTypePlacement) ||
        (placement && (offset > _size - size || offset % 256u))) return NULL;
    @synchronized (self) {
        const int rc = placement
            ? nvmtl_native_heap_alloc_placement(_strictHeap, offset, size, 256u, (uint32_t)_hazard, info)
            : nvmtl_native_heap_alloc(_strictHeap, size, 256u, (uint32_t)_hazard, info);
        if (rc != 0) return NULL;
        nvmtl_native_resource *resource = nvmtl_native_heap_resource_alias(_strictHeap, info);
        if (!resource || (_storage != MTLStorageModePrivate && !nvmtl_native_resource_contents(resource))) {
            nvmtl_native_resource_release(resource);
            nvmtl_native_heap_free(_strictHeap, info->allocation_id, 0);
            return NULL;
        }
        _used += info->size;
        return resource;
    }
}
- (id<MTLBuffer>)nvmtlStrictBuffer:(NSUInteger)len options:(MTLResourceOptions)options
                            offset:(NSUInteger)offset explicit:(BOOL)placement {
    if (((options >> MTLResourceStorageModeShift) & 0xFu) != _storage) return nil;
    nvmtl_native_heap_alloc_info info;
    nvmtl_native_resource *resource = [self nvmtlStrictAllocate:len offset:offset explicit:placement info:&info];
    if (!resource) return nil;
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = _storage;
    b->_ropt = options;
    b->_strictResource = resource;
    b->_strictMem = _storage == MTLStorageModePrivate ? NULL : nvmtl_native_resource_contents(resource);
    b->_strictMemLen = len;
    b->_b.size = len;
    b->_subHeap = self;
    b->_subCharge = info.size;
    b->_strictHeapAllocId = info.allocation_id;
    b->_heapOffset = info.offset;
    return b;
}
- (id<MTLTexture>)nvmtlStrictTexture:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset explicit:(BOOL)placement {
    if (!desc || desc.storageMode != _storage) return nil;
    NVMTLTexture *t = nvmtl_strict_texture_layout(desc);
    if (!t) return nil;
    nvmtl_native_heap_alloc_info info;
    t->_strictResource = [self nvmtlStrictAllocate:t->_strictMemLen offset:offset explicit:placement info:&info];
    if (!t->_strictResource) return nil;
    t->_strictMem = _storage == MTLStorageModePrivate ? NULL : nvmtl_native_resource_contents(t->_strictResource);
    t->_subHeap = self;
    t->_subCharge = info.size;
    t->_strictHeapAllocId = info.allocation_id;
    t->_heapOffset = info.offset;
    return t;
}
- (void)nvmtlGiveRange:(NSUInteger)off length:(NSUInteger)len {
    const char *why = nvmtl_heap_give(self, off, len);
    if (why) { nvlog("heap alias: range %lu+%lu NOT given back - %s", (unsigned long)off, (unsigned long)len, why); return; }
    atomic_fetch_add(&gHAGiven, 1); atomic_fetch_sub(&gHALive, len);
}
- (id<MTLBuffer>)nvmtlPlacedBuffer:(NSUInteger)len options:(MTLResourceOptions)opt charge:(NSUInteger)charge {
    MTLStorageMode sm = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
    if (sm != _storage) {
        static int said; if (said++ < 2) nvlog("heap alias: a storage-%d buffer from a storage-%d heap - legacy path", (int)sm, (int)_storage);
        return nil;
    }
    NSUInteger al = [_dev heapBufferSizeAndAlignWithLength:len options:opt].align;
    NSUInteger off = nvmtl_heap_take(self, charge, al);
    if (off == NSUIntegerMax) {
        nvlog("heap alias: no free range of %lu (align %lu) in a %lu-byte heap with %lu charged - legacy path",
              (unsigned long)charge, (unsigned long)al, (unsigned long)_size, (unsigned long)_used);
        return nil;
    }
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = sm;
    b->_ropt = opt & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
    if (nvmtl_vk_buffer_create_placed(len, &_hm, off, &b->_b)) {
        const char *why = nvmtl_heap_give(self, off, charge);
        nvlog("heap alias: bind of %lu at %lu FAILED - legacy path%s%s", (unsigned long)len, (unsigned long)off, why ? "; range kept out: " : "", why ? why : "");
        return nil;
    }
    b->_subHeap = self; b->_subCharge = charge; b->_subPlaced = YES; b->_heapOffset = off; _used += charge;
    atomic_fetch_add(&gHAPlaced, 1); atomic_fetch_add(&gHALive, charge);
    nvmtl_heap_census("placed");
    return b;
}
- (unsigned long long)protectionOptions { return 0; }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize {
    if (_strictHeap) { @synchronized (self) { return _used; } }
    return _used;
}
- (NSUInteger)currentAllocatedSize { return _size; }
- (MTLStorageMode)storageMode { return _storage; }
- (MTLCPUCacheMode)cpuCacheMode { return _cache; }
- (MTLHeapType)type { return _type; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazard == MTLHazardTrackingModeTracked ? MTLHazardTrackingModeTracked : MTLHazardTrackingModeUntracked; }
- (MTLResourceOptions)resourceOptions { return ((MTLResourceOptions)_storage << MTLResourceStorageModeShift) | (MTLResourceOptions)_cache
                                            | ((MTLResourceOptions)[self hazardTrackingMode] << MTLResourceHazardTrackingModeShift); }
- (NSUInteger)allocatedSize { return _size; }
- (void)dealloc { for (uint32_t k = 0; k < _npk; k++) nvmtl_vk_image_destroy(&_pk[k].img);
                  if (_strictHeap) { nvmtl_native_heap_release(_strictHeap); _strictHeap = NULL; }
                  free(_pk); _pk = NULL; _npk = 0;
                  nvmtl_vk_heap_destroy(&_hm); free(_fr); _fr = NULL; }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt offset:(NSUInteger)off {
    if (_strictHeap) return [self nvmtlStrictBuffer:len options:opt offset:off explicit:YES];
    if (_type != MTLHeapTypePlacement) { nvlog("heap newBufferWithLength:offset: on a non-placement heap"); return nil; }
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
    if (nvmtl_vk_buffer_create_placed(len, &_hm, off, &b->_b)) { nvlog("heap newBufferWithLength:%lu offset:%lu FAILED", (unsigned long)len, (unsigned long)off); return nil; }
    b->_heap = self; b->_heapOffset = off; if (off + len > _used) _used = off + len;
    nvlog("heap newBufferWithLength:%lu offset:%lu -> %p", (unsigned long)len, (unsigned long)off, (__bridge void *)b);
    return b;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off {
    if (_strictHeap) return [self nvmtlStrictTexture:d offset:off explicit:YES];
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    extern int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect);
    extern nvk_queue *nvmtl_device_queue(void);
    if (_type != MTLHeapTypePlacement) { nvlog("heap newTextureWithDescriptor:offset: on a non-placement heap"); return nil; }
    if (!d) return nil;
    NVMTLTexture *t = [NVMTLTexture new];
    t->_fmt = d.pixelFormat; t->_mips = (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1);
    t->_usage = d.usage;
    uint32_t dvk = 0, dasp = 0;
    if (nvmtl_depthfmt_public(d.pixelFormat, &dvk, &dasp) == 0) {
        if (nvmtl_vk_depth_create_ex_placed((uint32_t)d.width, (uint32_t)d.height, dvk, dasp, &_hm, off, &t->_i)) { nvlog("heap depth texture FAILED (format %lu offset %lu)", (unsigned long)d.pixelFormat, (unsigned long)off); return nil; }
        t->_q = nvmtl_device_queue(); t->_heap = self; t->_heapOffset = off;
        nvlog("heap newTextureWithDescriptor: %lux%lu DEPTH offset:%lu -> %p", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)off, (__bridge void *)t);
        return t;
    }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    if (nvmtl_vk_image_create_typed_placed((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, a8, (uint32_t)d.mipmapLevelCount, wantStex,
                                            (uint32_t)d.textureType, nvmtl_vk_layers_for_desc((uint32_t)d.textureType, (uint32_t)d.arrayLength, (uint32_t)d.depth), &_hm, off, &t->_i)) {
        nvlog("heap newTextureWithDescriptor: %lux%lu offset:%lu FAILED", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)off); return nil; }
    t->_q = nvmtl_device_queue(); t->_stex = t->_i.storage != 0; t->_heap = self; t->_heapOffset = off;
    nvmtl_texture_desc_swizzle(t, d);
    nvlog("heap newTextureWithDescriptor: %lux%lu%s offset:%lu -> %p", (unsigned long)d.width, (unsigned long)d.height, t->_stex ? " +storage" : "", (unsigned long)off, (__bridge void *)t);
    return t;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return nvmtl_purge(&_purge, s); }
- (void)nvmtlReleaseSubAllocation:(NSUInteger)bytes {
    if (bytes > _used) {
        nvlog("heap release %lu but only %lu charged - accounting underflow, clamped to 0", (unsigned long)bytes, (unsigned long)_used);
        _used = 0; return;
    }
    _used -= bytes;
}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)a {
    if (_strictHeap) {
        if (a > UINT32_MAX) return 0;
        @synchronized (self) {
            return (NSUInteger)nvmtl_native_heap_max_available(_strictHeap,
                (uint32_t)MAX(a, NVMTL_HEAP_MIN_ALIGN));
        }
    }
    const NSUInteger used = self.usedSize;
    NSUInteger left = _size > used ? _size - used : 0;
    return (a > 1 && left % a) ? left - (left % a) : left;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    if (_strictHeap) return [self nvmtlStrictBuffer:len options:opt offset:0 explicit:NO];
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_heap_alloc((__bridge void *)self, (uint64_t)_size,
                (int)(_type == MTLHeapTypePlacement ? 1 : 0), 0, (uint64_t)len, 256u, &dec) ==
            NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: heap newBufferWithLength: fail-closed reject");
            return nil;
        }
    }
    NSUInteger charge = [_dev heapBufferSizeAndAlignWithLength:len options:opt].size;
    if (charge < len) charge = len;
    if (charge > [self maxAvailableSizeWithAlignment:0]) { nvlog("heap newBufferWithLength:%lu (charge %lu) — only %lu left of %lu", (unsigned long)len, (unsigned long)charge, (unsigned long)(_size > _used ? _size - _used : 0), (unsigned long)_size); return nil; }
    if (_backed) { id<MTLBuffer> pb = [self nvmtlPlacedBuffer:len options:opt charge:charge]; if (pb) return pb;
                   atomic_fetch_add(&gHAFallback, 1); nvmtl_heap_census("fallback"); }
    const int prevNoNative = gNoNativeBuf; gNoNativeBuf = 1;
    gZeroSkip = 1; id<MTLBuffer> b = [_dev newBufferWithLength:len options:opt]; gZeroSkip = 0;
    gNoNativeBuf = prevNoNative;
    if (!b) return nil;
    if (![(id)b isKindOfClass:[NVMTLBuffer class]]) {
        static int said; if (said++ < 2) nvlog("heap sub-allocation is a %s, not ours — UNCHARGED, usedSize will under-report", [NSStringFromClass([(id)b class]) UTF8String]);
        return b;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b; nb->_subHeap = self; nb->_subCharge = charge; _used += charge;
    return b;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    NSUInteger charge = [_dev heapAccelerationStructureSizeAndAlignWithSize:size].size;
    if (charge < size) charge = size;
    if (charge > [self maxAvailableSizeWithAlignment:0]) { nvlog("heap newAccelerationStructureWithSize:%lu (charge %lu) - only %lu left of %lu", (unsigned long)size, (unsigned long)charge, (unsigned long)(_size > _used ? _size - _used : 0), (unsigned long)_size); return nil; }
    id<MTLAccelerationStructure> as = [_dev newAccelerationStructureWithSize:size];
    if (!as) return nil;
    if (![(id)as isKindOfClass:[NVMTLAccelerationStructure class]]) {
        static int said; if (said++ < 2) nvlog("heap structure is a %s, not ours - UNCHARGED, usedSize will under-report", [NSStringFromClass([(id)as class]) UTF8String]);
        return as;
    }
    NVMTLAccelerationStructure *na = (NVMTLAccelerationStructure *)as; na->_subHeap = self; na->_subCharge = charge; _used += charge;
    nvlog("heap newAccelerationStructureWithSize:%lu (charge %lu) -> %p", (unsigned long)size, (unsigned long)charge, (__bridge void *)na);
    return as;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = [_dev accelerationStructureSizesWithDescriptor:desc];
    return s.accelerationStructureSize ? [self newAccelerationStructureWithSize:s.accelerationStructureSize] : nil;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)off {
    if (_type != MTLHeapTypePlacement) { nvlog("heap newAccelerationStructureWithSize:offset: on a non-placement heap"); return nil; }
    if (nvmtl_vk_init() || !nvmtl_vk_rt_available()) { nvlog("heap newAccelerationStructureWithSize:offset: no ray tracing on this NVK"); return nil; }
    if (off & 255) { nvlog("heap newAccelerationStructureWithSize:%lu offset:%lu - offset is not 256-aligned (heapAccelerationStructureSizeAndAlign says 256) - REFUSED", (unsigned long)size, (unsigned long)off); return nil; }
    const size_t len = size < 256 ? 256 : size;
    NVMTLAccelerationStructure *a = [NVMTLAccelerationStructure new];
    a->_storage = MTLStorageModePrivate;
    if (nvmtl_vk_buffer_create_placed(len, &_hm, off, &a->_b)) { nvlog("heap newAccelerationStructureWithSize:%lu offset:%lu FAILED", (unsigned long)size, (unsigned long)off); return nil; }
    a->_heap = self; a->_heapOffset = off; if (off + len > _used) _used = off + len;
    nvlog("heap newAccelerationStructureWithSize:%lu offset:%lu -> %p", (unsigned long)size, (unsigned long)off, (__bridge void *)a);
    return a;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)desc offset:(NSUInteger)off {
    MTLAccelerationStructureSizes s = [_dev accelerationStructureSizesWithDescriptor:desc];
    return s.accelerationStructureSize ? [self newAccelerationStructureWithSize:s.accelerationStructureSize offset:off] : nil;
}
- (id<MTLTexture>)nvmtlPlacedTexture:(MTLTextureDescriptor *)d charge:(NSUInteger)charge align:(NSUInteger)al {
    extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
    extern int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect);
    extern nvk_queue *nvmtl_device_queue(void);
    static int noPlace = -1, noRecycle = -1;
    if (noPlace < 0) { noPlace = getenv("NVMTL_NO_HEAPTEX_PLACE") != NULL; noRecycle = getenv("NVMTL_NO_HEAPTEX_RECYCLE") != NULL;
        nvlog("heap texture: dres R1 placement %s, recycle %s", noPlace ? "OFF (NVMTL_NO_HEAPTEX_PLACE)" : "ON",
              noRecycle ? "OFF (NVMTL_NO_HEAPTEX_RECYCLE)" : "ON"); }
    if (noPlace) return nil;
    if (_storage != MTLStorageModePrivate || d.storageMode != MTLStorageModePrivate
        || d.textureType == MTLTextureType2DMultisample || d.sampleCount > 1
        || !d.width || !d.height || d.width > UINT32_MAX || d.height > UINT32_MAX) return nil;
    uint32_t dvk = 0, dasp = 0, vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_depthfmt_public(d.pixelFormat, &dvk, &dasp) == 0 || nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    const uint32_t w = (uint32_t)d.width, hh = (uint32_t)d.height, mips = (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1);
    const uint32_t type = (uint32_t)d.textureType, layers = nvmtl_vk_layers_for_desc(type, (uint32_t)d.arrayLength, (uint32_t)d.depth);
    // Automatic heaps can use a standalone image when their backing would bypass the Phoenix workaround.
    if (nvmtl_phoenix_color_gtt(vkf, type)) return nil;
    const int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    const uint32_t key[12] = { 1, w, hh, vkf, bpp, (uint32_t)a8, mips, (uint32_t)wantStex, type, layers, 0, 0 };
    NVMTLTexture *t = [NVMTLTexture new];
    NSUInteger off = 0, len = charge; BOOL rec = NO;
    if (!noRecycle && _npk && nvmtl_heap_unpark(self, key, &t->_i, &off, &len) == 0) {
        rec = YES; t->_i.layout = 0;
    } else {
        off = nvmtl_heap_take(self, charge, al);
        if (off == NSUIntegerMax) {
            static int said; if (said++ < 4) nvlog("heap texture: no free range of %lu (align %lu) in a %lu-byte heap with %lu charged - legacy path",
                                                   (unsigned long)charge, (unsigned long)al, (unsigned long)_size, (unsigned long)_used);
            return nil; }
        if (nvmtl_vk_image_create_typed_placed(w, hh, vkf, bpp, a8, mips, wantStex, type, layers, &_hm, off, &t->_i)
            || !nvmtl_vk_image_placed_fits(&t->_i, charge)) {
            if (t->_i.img) { nvmtl_vk_image_destroy(&t->_i); atomic_fetch_add(&gHTMisfit, 1); }
            const char *why = nvmtl_heap_give(self, off, charge);
            nvlog("heap texture: %ux%u fmt %lu at %lu NOT placed - legacy path%s%s", w, hh, (unsigned long)d.pixelFormat, (unsigned long)off,
                  why ? "; range kept out: " : "", why ? why : "");
            return nil; }
    }
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift)
             | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fmt = d.pixelFormat; t->_mips = mips; t->_usage = d.usage;
    t->_q = nvmtl_device_queue(); t->_stex = t->_i.storage != 0;
    t->_subHeap = self; t->_subCharge = len; t->_subPlaced = YES; t->_heapOffset = off;
    t->_parkable = !noRecycle; memcpy(t->_pkey, key, sizeof key); t->_pkLen = len;
    _used += len;
    atomic_fetch_add(&gHAPlaced, 1); atomic_fetch_add(&gHALive, len);
    atomic_fetch_add(rec ? &gHTRecycled : &gHTPlaced, 1); nvmtl_heaptex_census(rec ? "recycled" : "placed");
    return t;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
    if (_strictHeap) return [self nvmtlStrictTexture:d offset:0 explicit:NO];
    if (!d) return nil;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        MTLSizeAndAlign hsa = [_dev heapTextureSizeAndAlignWithDescriptor:d];
        uint64_t hcharge = hsa.size ? (uint64_t)hsa.size : (uint64_t)(d.width * d.height * 4);
        if (nvmtl_native_bus_objc_encode_heap_alloc((__bridge void *)self, (uint64_t)_size,
                (int)(_type == MTLHeapTypePlacement ? 1 : 0), 0, hcharge, (uint64_t)hsa.align, &dec) ==
            NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: heap newTextureWithDescriptor: fail-closed reject");
            return nil;
        }
    }
    MTLSizeAndAlign sa = [_dev heapTextureSizeAndAlignWithDescriptor:d];
    NSUInteger charge = sa.size;
    if (_backed && charge) { id<MTLTexture> pt = [self nvmtlPlacedTexture:d charge:charge align:sa.align]; if (pt) return pt;
                             atomic_fetch_add(&gHTFallback, 1); nvmtl_heaptex_census("fallback"); }
    if (!charge) charge = d.width * d.height * 4;
    id<MTLTexture> t = [_dev newTextureWithDescriptor:d];
    if (!t) return nil;
    if (![(id)t isKindOfClass:[NVMTLTexture class]]) {
        static int said; if (said++ < 2) nvlog("heap sub-allocation is a %s, not ours — UNCHARGED, usedSize will under-report", [NSStringFromClass([(id)t class]) UTF8String]);
        return t;
    }
    NVMTLTexture *nt = (NVMTLTexture *)t; nt->_subHeap = self; nt->_subCharge = charge; _used += charge;
    return t;
}
@end

@implementation NVMTLDepthStencilState
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (void)setLabel:(NSString *)l {}
- (BOOL)readsDepth { return _compare != 7 || _write; }
- (BOOL)writesDepth { return _write != 0; }
- (BOOL)readsStencil { return _stencil != 0; }
- (BOOL)writesStencil { if (!_stencil) return NO; for (int k = 1; k <= 3; k++) if ((_sf[k] && _sf[5]) || (_sb[k] && _sb[5])) return YES; return NO; }
@end

// setXSamplerState:lodMinClamp:lodMaxClamp:atIndex: binds the sampler with those LOD clamps in place of its own. They
// were ignored for every normalized sampler: CoreAnimation reads Liquid Glass backdrops through a sampler whose clamps
// pick a reduced level, and without them the GPU took the magnification filter (nearest) - the glass showed its
// backdrop in 4-pixel blocks (2026-10-20). Variants live as long as the sampler (command buffers retain it).
@interface NVMTLSamplerState () { nvk_sampler _clamp[8]; unsigned _nclamp; os_unfair_lock _clampLock; } @end
@implementation NVMTLSamplerState
- (const nvk_sampler *)nvmtlClampedLo:(float)lo hi:(float)hi {
    if (!_s.full_state || _pixelState) return &_s;
    if (hi < lo) hi = lo;
    if (lo == _s.desc.lod_min && hi == _s.desc.lod_max) return &_s;
    const nvk_sampler *got = &_s;
    os_unfair_lock_lock(&_clampLock);
    unsigned k = 0;
    while (k < _nclamp && !(_clamp[k].desc.lod_min == lo && _clamp[k].desc.lod_max == hi)) k++;
    if (k < _nclamp) got = &_clamp[k];
    else if (_nclamp < 8) {
        nvmtl_sampler_desc d = _s.desc; d.lod_min = lo; d.lod_max = hi;
        if (!nvmtl_vk_sampler_create_desc(&d, &_clamp[_nclamp])) got = &_clamp[_nclamp++];
    } else { static int said; if (!said++) nvlog("sampler LOD clamps: a sampler used with more than 8 clamp pairs - the rest keep its own"); }
    os_unfair_lock_unlock(&_clampLock);
    return got;
}
- (MTLResourceID)gpuResourceID {
    @synchronized (self) { if (!_resid) _resid = nvmtl_resid_for_sampler(self); }
    MTLResourceID rid; rid._impl = _resid; return rid;
}
- (void)dealloc {
    if (!_strictSampler) {
        for (unsigned k = 0; k < _nclamp; k++) nvmtl_vk_sampler_destroy(&_clamp[k]);
        nvmtl_vk_sampler_destroy(&_s);
    }
}
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
@end

#pragma mark - compute / blit
@implementation NVMTLComputePipelineState
- (void)dealloc {
    if (_strictSubmitPipeline) { nvmtl_submit_pipeline_destroy(_strictSubmitPipeline); _strictSubmitPipeline = NULL; }
    if (_strictPipeline) { nvmtl_air_compute_pipeline_destroy(_strictPipeline); _strictPipeline = NULL; }
    else if (!_strictSubmitPipeline) nvmtl_vk_pipeline_destroy(&_p);
}
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID r; r._impl = _icb ? nvmtl_resid_pipe(self, &_resid) : 0; return r; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return 0; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
static NSUInteger nvmtl_env_uint(NSString *k, NSUInteger dflt) {
    NSString *s = [[NSProcessInfo processInfo] environment][k];
    return s.length ? (NSUInteger)s.integerValue : dflt;
}
static NSUInteger nvmtl_compute_maxt(void) { static NSUInteger v; if (!v) v = nvmtl_env_uint(@"NVMTL_MAXT", 1024); return v; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { NSUInteger v = nvmtl_compute_maxt(), n = _attrT ?: _askT; return n && n < v ? n : v; }
- (NSUInteger)threadExecutionWidth { static NSUInteger v; if (!v) v = nvmtl_env_uint(@"NVMTL_TEW", 32); return v; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l {}
@end

@implementation NVMTLIndirectCommand
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)ps { _ps = ps; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (!_vbufs) _vbufs = [NSMutableArray new];
    if (b) [_vbufs addObject:@[b, @(o), @(i)]];
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    if (!_vbufs) _vbufs = [NSMutableArray new];
    if (b) [_vbufs addObject:@[b, @(o), @(i), @(st)]];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (!_fbufs) _fbufs = [NSMutableArray new];
    if (b) [_fbufs addObject:@[b, @(o), @(i)]];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c
         instanceCount:(NSUInteger)n baseInstance:(NSUInteger)bi {
    _type = type; _start = s; _count = c; _instances = n; _baseInstance = bi; _indexed = NO; _armed = YES;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)c indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io
                instanceCount:(NSUInteger)n baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    _type = type; _count = c; _itype = it; _ibuf = ib; _ioff = io;
    _instances = n; _baseVertex = bv; _baseInstance = bi; _indexed = YES; _armed = YES;
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)ps { _cps = ps; _isCompute = YES; }
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (!_kbufs) _kbufs = [NSMutableArray new];
    if (b) [_kbufs addObject:@[b, @(o), @(i)]];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    _grid = grid; _tg = tg; _isCompute = YES; _armed = YES;
}
- (void)concurrentDispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    MTLSize g = { (threads.width + tg.width - 1) / tg.width,
                  (threads.height + tg.height - 1) / tg.height,
                  (threads.depth + tg.depth - 1) / tg.depth };
    [self concurrentDispatchThreadgroups:g threadsPerThreadgroup:tg];
}
- (void)setBarrier {}
- (void)clearBarrier {}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i {
    if (len) nvlog("indirect command setThreadgroupMemoryLength:%lu — dynamic threadgroup memory is not wired; IGNORED", (unsigned long)len);
}
- (void)setStageInRegion:(MTLRegion)r {}
- (void)setCullMode:(MTLCullMode)m { _cull = m; _hasCull = YES; }
- (void)setFrontFacingWinding:(MTLWinding)w { _winding = w; _hasWinding = YES; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)f { _fill = f; _hasFill = YES; }
- (void)setDepthClipMode:(MTLDepthClipMode)c { _clip = c; _hasClip = YES; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)d { _ds = d; }
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c { _bias = b; _slope = s; _clamp = c; _hasBias = YES; }
- (void)nvmtlCopyFrom:(NVMTLIndirectCommand *)o {
    if (!o || o == self) return;
    _ps = o->_ps; _vbufs = [o->_vbufs mutableCopy]; _fbufs = [o->_fbufs mutableCopy];
    _type = o->_type; _start = o->_start; _count = o->_count; _instances = o->_instances; _baseInstance = o->_baseInstance;
    _ibuf = o->_ibuf; _ioff = o->_ioff; _itype = o->_itype; _baseVertex = o->_baseVertex; _indexed = o->_indexed; _armed = o->_armed;
    _cull = o->_cull; _hasCull = o->_hasCull; _winding = o->_winding; _hasWinding = o->_hasWinding; _fill = o->_fill; _hasFill = o->_hasFill;
    _clip = o->_clip; _hasClip = o->_hasClip; _ds = o->_ds; _bias = o->_bias; _slope = o->_slope; _clamp = o->_clamp; _hasBias = o->_hasBias;
    _cps = o->_cps; _kbufs = [o->_kbufs mutableCopy]; _grid = o->_grid; _tg = o->_tg; _isCompute = o->_isCompute;
}
- (void)reset {
    _ps = nil; [_vbufs removeAllObjects]; [_fbufs removeAllObjects]; _ibuf = nil; _armed = NO;
    _hasCull = _hasWinding = _hasFill = _hasClip = _hasBias = NO; _ds = nil;
    _cps = nil; [_kbufs removeAllObjects]; _isCompute = NO;
}
@end

@implementation NVMTLIndirectCommandBuffer
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSUInteger)size { return _cmds.count; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = nvmtl_resid_pipe(self, &_resid); return r; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_opts >> MTLResourceStorageModeShift) & 0xF); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_opts & 0xF); }
- (MTLHazardTrackingMode)hazardTrackingMode { return nvmtl_res_hazard(nil, _opts); }
- (MTLResourceOptions)resourceOptions { return ((MTLResourceOptions)[self storageMode] << MTLResourceStorageModeShift) | (MTLResourceOptions)[self cpuCacheMode]
                                            | ((MTLResourceOptions)[self hazardTrackingMode] << MTLResourceHazardTrackingModeShift); }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (NSUInteger)allocatedSize { return 0; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)t { return nvmtl_owner_check(t); }
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)i {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_icb_range((__bridge void *)self, (uint64_t)_cmds.count,
                (uint64_t)i, 1ull, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: indirectComputeCommandAtIndex: fail-closed reject");
            return nil;
        }
    }
    if (i >= _cmds.count) { nvlog("indirectComputeCommandAtIndex:%lu — this buffer holds %lu", (unsigned long)i, (unsigned long)_cmds.count); return nil; }
    return _cmds[i];
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)i {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_icb_range((__bridge void *)self, (uint64_t)_cmds.count,
                (uint64_t)i, 1ull, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: indirectRenderCommandAtIndex: fail-closed reject");
            return nil;
        }
    }
    if (i >= _cmds.count) { nvlog("indirectRenderCommandAtIndex:%lu — this buffer holds %lu", (unsigned long)i, (unsigned long)_cmds.count); return nil; }
    return _cmds[i];
}
- (void)resetWithRange:(NSRange)r {
    for (NSUInteger i = r.location; i < r.location + r.length && i < _cmds.count; i++) [_cmds[i] reset];
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return nvmtl_purge(&_purge, s); }
@end

enum { NVMTL_E78_H3 = 1, NVMTL_E78_H4 = 2, NVMTL_E78_H5 = 4, NVMTL_E78_P1 = 8, NVMTL_E78_H7 = 16 };
enum { E78C_ENC, E78C_DISP, E78C_FULL, E78C_NARROW, E78C_NONE, E78C_ENDFULL, E78C_SETNEW, E78C_SETREUSE, E78C_WRITES,
       E78C_RING, E78C_RINGBYTES, E78C_RINGCHUNK, E78C_BYTESOLD, E78C_VARHIT, E78C_VARMISS, E78C_CONC, E78C_N };
static uint64_t g_e78c[E78C_N];
static int g_e78_off = -1, g_e78_census = -1;
static int nvmtl_enc78_on(int row) {
    int off = __atomic_load_n(&g_e78_off, __ATOMIC_RELAXED);
    if (off < 0) {
        const char *e = getenv("NVMTL_ENC78_OFF"); off = 0;
        if (e) {
            if (strstr(e, "all")) off = 31;
            if (strstr(e, "h3")) off |= NVMTL_E78_H3;
            if (strstr(e, "h4")) off |= NVMTL_E78_H4;
            if (strstr(e, "h5")) off |= NVMTL_E78_H5;
            if (strstr(e, "p1")) off |= NVMTL_E78_P1;
            if (strstr(e, "h7")) off |= NVMTL_E78_H7;
            nvlog("denc: NVMTL_ENC78_OFF=%s -> rows off 0x%x", e, off);
        }
        __atomic_store_n(&g_e78_off, off, __ATOMIC_RELAXED);
    }
    return !(off & row);
}
static void nvmtl_enc78_count(int k, uint64_t n) { if (k >= 0 && k < E78C_N) __atomic_fetch_add(&g_e78c[k], n, __ATOMIC_RELAXED); }
static void nvmtl_enc78_census(void) {
    if (g_e78_census < 0) { const char *e = getenv("NVMTL_ENC78_CENSUS"); g_e78_census = e ? atoi(e) : 0; }
    uint64_t n = __atomic_add_fetch(&g_e78c[E78C_ENC], 1, __ATOMIC_RELAXED);
    if (!g_e78_census || (g_e78_census < 2 && (n & (n - 1)))) return;
    uint64_t v[E78C_N]; for (int k = 0; k < E78C_N; k++) v[k] = __atomic_load_n(&g_e78c[k], __ATOMIC_RELAXED);
    fprintf(stderr, "ENC78 enc %llu disp %llu full %llu narrow %llu none %llu endfull %llu setnew %llu setreuse %llu writes %llu "
            "ring %llu ringbytes %llu ringchunk %llu bytesold %llu varhit %llu varmiss %llu conc %llu rowsoff 0x%x\n",
            v[E78C_ENC], v[E78C_DISP], v[E78C_FULL], v[E78C_NARROW], v[E78C_NONE], v[E78C_ENDFULL], v[E78C_SETNEW],
            v[E78C_SETREUSE], v[E78C_WRITES], v[E78C_RING], v[E78C_RINGBYTES], v[E78C_RINGCHUNK], v[E78C_BYTESOLD],
            v[E78C_VARHIT], v[E78C_VARMISS], v[E78C_CONC], g_e78_off < 0 ? 0 : g_e78_off);
}
void nvmtl_vk_cmd_barrier_c2c(nvk_cmdbuf *c);
@interface NVMTLCommandBuffer () { @public NVMTLBuffer *_e78Ring; size_t _e78RingOff; } @end
/* Stage 2D: the opt-in native compute record (NULL by default; allocated only when NVMTL_COMPUTE_BACKEND=native). */
@interface NVMTLCommandBuffer () {
    @public nvmtl_drv_native_rec *_native; BOOL _nativeIneligible;
    nvmtl_drv_blit_rec *_nativeBlit; BOOL _nativeBlitIneligible;
    BOOL _nativeBlitUsed; nvmtl_blit_fallback_reason _nativeBlitWhy;
    NSMutableArray *_busIosurfLeases;
} @end

/* Wave 14D (Item 257): host-backed IOSurface VMID-B import leases referenced by an in-flight unified-bus
 * blit or present IB are pinned on the command buffer until completion. This matches the G2 commit bridge's
 * lease-retention contract so a cache LRU eviction or texture dealloc cannot free a BO the GPU still reads. */
@interface NVMTLBusIosurfLease : NSObject {
@public
    nvmtl_iosurface_vmidb_cache *cache;
    nvmtl_iosurface_vmidb_lease  lease;
}
@end
@implementation NVMTLBusIosurfLease
- (void)dealloc {
    if (cache && lease.entry_id != 0ull)
        nvmtl_iosurface_vmidb_release(cache, &lease);
    cache = NULL;
    memset(&lease, 0, sizeof lease);
}
@end

static int nvmtl_bus_iosurf_lease_pin(NVMTLCommandBuffer *cb,
                                      nvmtl_iosurface_vmidb_cache *cache,
                                      const nvmtl_iosurface_vmidb_lease *lease)
{
    if (!cb || !cache || !lease || lease->entry_id == 0ull) return 0;
    if (!cb->_busIosurfLeases) cb->_busIosurfLeases = [NSMutableArray new];
    NVMTLBusIosurfLease *holder = [NVMTLBusIosurfLease new];
    holder->cache = cache;
    holder->lease = *lease;
    [cb->_busIosurfLeases addObject:holder];
    return 1;
}

static void nvmtl_bus_iosurf_leases_clear(NVMTLCommandBuffer *cb)
{
    if (!cb || !cb->_busIosurfLeases) return;
    [cb->_busIosurfLeases removeAllObjects];
    cb->_busIosurfLeases = nil;
}

/* Wave 14D (Item 257): a non-compute encoder latches the compute record ineligible. An event-only
 * record created by encodeWaitForEvent:/encodeSignalEvent: before this encoder has no dispatches and
 * can never submit; drop it so it does not block the dedicated native render path or count a
 * spurious compute fallback. A record with real dispatches keeps the ineligible latch (unchanged). */
static void nvmtl_cb_mark_native_ineligible(NVMTLCommandBuffer *cb, nvmtl_native_fallback why)
{
    if (!cb || !nvmtl_vk_native_optin_process()) return;
    cb->_nativeIneligible = YES;
    if (!cb->_native) return;
    if (cb->_native->n_disp == 0u) {
        nvmtl_vk_native_rec_free(cb->_native);
        cb->_native = NULL;
    } else {
        nvmtl_vk_native_rec_note_ineligible(cb->_native, why);
    }
}

/* Resolve and pin the selector-23 VMID-B import lease for a host-backed linear IOSurface texture.
 * Mirrors the native present/G2 path: ensure the SurfaceShare grant/cookie, arm the selector-23 import
 * cache, acquire a VMID-B lease, and keep it on the command buffer until completion. Returns 0 when
 * unavailable (fail-closed; callers fall back to the existing path). */
static uint64_t nvmtl_bus_iosurf_vmidb_pin(NVMTLCommandBuffer *cb, NVMTLTexture *t)
{
    if (!t) return 0ull;
    NVMTLTexture *root = t->_parent ? t->_parent : t;
    if (!root->_surf || !root->_hostOn) return 0ull;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(root->_surf);
    root->_ssWantShare = YES;
    nvmtl_surface_ensure_shared(root);
    (void)nvmtl_vk_native_iosurface_prepare_import(sid, (uint32_t)root->_plane);
    nvmtl_iosurface_vmidb_cache *ic = nvmtl_g1_runtime_get_iosurface_vmidb_cache();
    if (!ic) return 0ull;
    nvmtl_g1_surface_desc gs;
    nvmtl_g1_shadow_fill_surface(t, 0u, 0u, 1, &gs);
    nvmtl_iosurface_vmidb_desc idesc;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&gs, &idesc);
    nvmtl_iosurface_vmidb_lease il;
    uint64_t fb_mask = NVMTL_G1_FB_NONE;
    if (nvmtl_iosurface_vmidb_acquire(ic, &idesc, &il, &fb_mask) != NVMTL_IOSURF_VMIDB_OK ||
        il.gpu_va == 0ull)
        return 0ull;
    if (!cb || !nvmtl_bus_iosurf_lease_pin(cb, ic, &il)) {
        nvmtl_iosurface_vmidb_release(ic, &il);
        return 0ull;
    }
    return il.gpu_va;
}
@interface NVMTLCommandBuffer () { @public BOOL _g79Owed, _g79C2C; NSMutableArray *_g79Sig, *_g79Promised; } @end
enum { NVMTL_G79_DUPIDX = 32, NVMTL_G79_DUPMAX = 64 };
@interface NVMTLCommandBuffer () { @public __unsafe_unretained NVMTLBuffer *_g79BRing[NVMTL_G79_DUPIDX]; size_t _g79BOff[NVMTL_G79_DUPIDX];
    uint32_t _g79BLen[NVMTL_G79_DUPIDX]; uint8_t _g79B[NVMTL_G79_DUPIDX][NVMTL_G79_DUPMAX]; } @end
enum { NVMTL_G79_BAR = 1, NVMTL_G79_ENC = 2, NVMTL_G79_EV = 4, NVMTL_G79_DUP = 8, NVMTL_G79_WFOLD = 16, NVMTL_G79_SUB = 32 };
enum { G79C_ENCNARROW, G79C_ENCFULL, G79C_BARLAZY, G79C_BARFOLD, G79C_OWEDPAID, G79C_SIGRIDE, G79C_WAITSELF, G79C_WAITHELD, G79C_WAITSPLIT, G79C_BYTESDUP, G79C_WAITFOLD, G79C_ENDS, G79C_N };
static uint64_t g_g79c[G79C_N];
static int g_g79_off = -1;
static int nvmtl_g79_on(int row) {
    int off = __atomic_load_n(&g_g79_off, __ATOMIC_RELAXED);
    if (off < 0) {
        const char *e = getenv("NVMTL_G79_OFF"); off = 0;
        if (e) {
            if (strstr(e, "all")) off = 63;
            if (strstr(e, "bar")) off |= NVMTL_G79_BAR;
            if (strstr(e, "enc")) off |= NVMTL_G79_ENC;
            if (strstr(e, "ev")) off |= NVMTL_G79_EV;
            if (strstr(e, "dup")) off |= NVMTL_G79_DUP;
            if (strstr(e, "wfold")) off |= NVMTL_G79_WFOLD;
            if (strstr(e, "sub")) off |= NVMTL_G79_SUB;
            nvlog("gsub: NVMTL_G79_OFF=%s -> rows off 0x%x", e, off);
        }
        __atomic_store_n(&g_g79_off, off, __ATOMIC_RELAXED);
    }
    return !(off & row);
}
static void nvmtl_g79_count(int k) { __atomic_fetch_add(&g_g79c[k], 1, __ATOMIC_RELAXED); }
static void nvmtl_g79_census(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_G79_CENSUS"); on = e ? atoi(e) : 0; }
    uint64_t n = __atomic_add_fetch(&g_g79c[G79C_ENDS], 1, __ATOMIC_RELAXED);
    if (!on || (on < 2 && (n & (n - 1)))) return;
    fprintf(stderr, "G79 ends %llu encnarrow %llu encfull %llu barlazy %llu barfold %llu owedpaid %llu sigride %llu waitself %llu "
            "waitheld %llu waitsplit %llu bytesdup %llu waitfold %llu rowsoff 0x%x\n",
            n, g_g79c[G79C_ENCNARROW], g_g79c[G79C_ENCFULL], g_g79c[G79C_BARLAZY], g_g79c[G79C_BARFOLD], g_g79c[G79C_OWEDPAID],
            g_g79c[G79C_SIGRIDE], g_g79c[G79C_WAITSELF], g_g79c[G79C_WAITHELD], g_g79c[G79C_WAITSPLIT],
            g_g79c[G79C_BYTESDUP], g_g79c[G79C_WAITFOLD], g_g79_off < 0 ? 0 : g_g79_off);
}
static void nvmtl_g79_flush(NVMTLCommandBuffer *cb) {
    if (!cb) return;
    if (cb->_g79Owed) { nvmtl_vk_cmd_barrier(&cb->_c); cb->_g79Owed = NO; nvmtl_g79_count(G79C_OWEDPAID); }
    cb->_g79C2C = NO;
}
@interface NVMTLComputeCommandEncoder () {
@public
    NSData *_e78Key;
    NVMTLComputePipelineState *_e78VarFor, *_e78VarSel;
    NSUInteger _e78NDisp; BOOL _e78Concurrent, _e78Loose;
    BOOL _g79Bar;
    BOOL _nativeBarrier;   /* a memory barrier was recorded before the next dispatch */
}
@end
enum { NVMTL_E78_RING = 64 * 1024, NVMTL_E78_RING_ALIGN = 256, NVMTL_E78_RING_MAX = 16 * 1024 };
static NVMTLBuffer *nvmtl_bytes_ring(NVMTLCommandBuffer *cb, NSUInteger len, size_t *off) {
    size_t need = len < 16 ? 16 : len;
    if (!cb || need > NVMTL_E78_RING_MAX || !nvmtl_enc78_on(NVMTL_E78_H4)) return nil;
    size_t at = (cb->_e78RingOff + NVMTL_E78_RING_ALIGN - 1) & ~(size_t)(NVMTL_E78_RING_ALIGN - 1);
    if (!cb->_e78Ring || at + need > cb->_e78Ring->_b.size) {
        NVMTLBuffer *r = [NVMTLBuffer new];
        if (nvmtl_vk_buffer_create(NVMTL_E78_RING, 1, &r->_b) || !r->_b.map) {
            static int said; if (!said++) nvlog("denc: setBytes ring chunk create failed - per-call buffers instead");
            return nil;
        }
        if (!cb->_scratch) cb->_scratch = [NSMutableArray new];
        [cb->_scratch addObject:r];
        cb->_e78Ring = r; at = 0;
        nvmtl_enc78_count(E78C_RINGCHUNK, 1);
    }
    cb->_e78RingOff = at + need; *off = at;
    return cb->_e78Ring;
}

#include "nvconv_lib.h"
@interface NVMTLComputeCommandEncoder () { @public uint8_t _nvcKP[528]; uint32_t _nvcKPLen; uint8_t _nvcCP[272]; uint32_t _nvcCPLen; BOOL _nvcIn; } @end
static id<MTLComputePipelineState> g_nvc_ps[7];
#define NVC_CMP 6
#define NVC_NVAR 5
static NSMutableDictionary *g_nvc_state;
static pthread_mutex_t g_nvc_lk = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long g_nvc_ran, g_nvc_verified, g_nvc_refused, g_nvc_skips;
#define NVC_SKIP(why) do { const unsigned long k_ = ++g_nvc_skips; if (k_ <= 16) nvlog("nvconv: not taken - %s (%lu)", why, k_); return 0; } while (0)
static BOOL nvmtl_nvconv_ready(id<MTLDevice> dev) {
    static int on = -1;
    if (on >= 0) return on;
    pthread_mutex_lock(&g_nvc_lk);
    if (on < 0) {
        const char *e = getenv("NVMTL_NVCONV"); on = !(e && e[0] == '0');
        if (on) {
            NSError *err = nil;
            dispatch_data_t dd = dispatch_data_create(nvconv_metallib, nvconv_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
            NSString *names[7] = { @"nvconv3_b", @"nvconv3_s", @"nvconv4_b", @"nvconv4_s", @"nvconv5_b", @"nvconv5_s", @"nvconv_cmp" };
            for (int i = 0; i < 7 && on; i++) {
                id<MTLFunction> f = [lib newFunctionWithName:names[i]];
                g_nvc_ps[i] = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
                if (!g_nvc_ps[i]) { on = 0; nvlog("nvconv: %s did not build (%s) - MPS's conv stays everywhere", names[i].UTF8String, err.description.UTF8String); }
            }
            g_nvc_state = [NSMutableDictionary new];
        }
        nvlog("nvconv: verified MPS-conv fast path %s (NVMTL_NVCONV=%s)", on ? "ON" : "OFF", e ? e : "unset");
    }
    pthread_mutex_unlock(&g_nvc_lk);
    return on;
}
static void nvmtl_nvconv_run(NVMTLComputeCommandEncoder *e, id<MTLComputePipelineState> ps, MTLSize grid, uint32_t variant) {
    NVMTLComputePipelineState *saved = e->_ps; NSMutableDictionary *savedTG = e->_tgLen;
    e->_ps = (NVMTLComputePipelineState *)ps; e->_tgLen = nil; e->_nvcIn = YES;
    [e setBytes:&variant length:4 atIndex:30];
    [e dispatchThreadgroups:grid threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    e->_nvcIn = NO; e->_ps = saved; e->_tgLen = savedTG;
}
static int nvmtl_nvconv_try(NVMTLComputeCommandEncoder *e, MTLSize grid, MTLSize tg) {
    if (e->_nvcIn || !e->_ps || !e->_ps->_function || ![e->_ps->_function->_fname isEqualToString:@"ndArrayConvolution2D"]) return 0;
    const uint32_t nar = e->_nvcKPLen == 368 ? 3 : e->_nvcKPLen == 448 ? 4 : e->_nvcKPLen == 528 ? 5 : 0;
    if (!nar || e->_nvcCPLen != 272) {
        char why[200]; const uint32_t *w = (const uint32_t *)e->_nvcKP;
        snprintf(why, sizeof why, "parameter blocks %u / %u bytes (first array sizes %u,%u,%u,%u, second %u,%u,%u,%u)", e->_nvcKPLen, e->_nvcCPLen,
                 w[4], w[5], w[6], w[7], w[24], w[25], w[26], w[27]);
        NVC_SKIP(why);
    }
    id<MTLDevice> dev = [e->_cb device];
    if (!nvmtl_nvconv_ready(dev)) return 0;
    const uint32_t *kp = (const uint32_t *)e->_nvcKP, *cp = (const uint32_t *)e->_nvcCP;
    const uint32_t cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], groups = cp[36], batch = cp[37], sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    if (groups != 1 || !cin || !cout || !kw || !kh || !batch || !sw || !sh || !dw || !dh) NVC_SKIP("groups/dims");
    for (uint32_t a = 0; a < nar; a++) if (kp[a * 20] | kp[a * 20 + 1] | kp[a * 20 + 2] | kp[a * 20 + 3]) NVC_SKIP("array offset");
    const uint32_t ob = (nar - 1) * 20;
    if (kp[4] != cin || kp[5] != sw || kp[6] != sh || kp[7] != batch || kp[8] != 1) NVC_SKIP("input descriptor");
    if (kp[24] != cout || kp[25] != cin || kp[26] != kw || kp[27] != kh || kp[28] != 1) NVC_SKIP("weights descriptor");
    if (kp[ob + 4] != cout || kp[ob + 5] != dw || kp[ob + 6] != dh || kp[ob + 7] != batch) NVC_SKIP("output sizes");
    if (kp[ob + 8] != 1 || (dw > 1 && kp[ob + 9] != cout) || (dh > 1 && kp[ob + 10] != cout * dw) || (batch > 1 && kp[ob + 11] != cout * dw * dh)) {
        char why[160]; snprintf(why, sizeof why, "output strides %u,%u,%u,%u for cout %u x %u x %u (sizes %u,%u,%u,%u)",
                                kp[ob + 8], kp[ob + 9], kp[ob + 10], kp[ob + 11], cout, dw, dh, kp[ob + 4], kp[ob + 5], kp[ob + 6], kp[ob + 7]);
        NVC_SKIP(why); }
    if (nar >= 4 && (kp[44] != cout || kp[48] != 1)) NVC_SKIP("bias descriptor");
    if (nar == 5 && (kp[64] != cout || kp[65] != dw || kp[66] != dh || kp[67] != batch || kp[68] != 1 || (dw > 1 && kp[69] != cout) || (dh > 1 && kp[70] != cout * dw)))
        NVC_SKIP("residual descriptor");
    NSArray *bi = e->_bufAt[@0], *bw = e->_bufAt[@1], *bo = e->_bufAt[@(nar - 1)], *bb = nar >= 4 ? e->_bufAt[@2] : nil, *br = nar == 5 ? e->_bufAt[@3] : nil;
    if (!bi || !bw || !bo || (nar >= 4 && !bb) || (nar == 5 && !br)) NVC_SKIP("buffer slot unbound");
    #define NVC_ROOM(arr, need) ([(id<MTLBuffer>)arr[0] length] >= [arr[1] unsignedLongValue] + (uint64_t)(need) * 4)
    const uint64_t nin = (uint64_t)(cin - 1) * kp[8] + (uint64_t)(sw - 1) * kp[9] + (uint64_t)(sh - 1) * kp[10] + (uint64_t)(batch - 1) * kp[11] + 1;
    const uint64_t nwt = (uint64_t)(cout - 1) * kp[28] + (uint64_t)(cin - 1) * kp[29] + (uint64_t)(kw - 1) * kp[30] + (uint64_t)(kh - 1) * kp[31] + 1;
    const uint64_t nout = (uint64_t)cout * dw * dh * batch;
    if (!NVC_ROOM(bi, nin) || !NVC_ROOM(bw, nwt) || !NVC_ROOM(bo, nout) || (bb && !NVC_ROOM(bb, cout)) || (br && !NVC_ROOM(br, nout)) || nout > 0xffffffffull) NVC_SKIP("buffer too short for f32");
    #undef NVC_ROOM
    const uint64_t M = (uint64_t)batch * dh * dw;
    const BOOL small = ((M + 127) / 128) * ((cout + 63) / 64) < 60;
    id<MTLComputePipelineState> ours = g_nvc_ps[(nar - 3) * 2 + (small ? 1 : 0)];
    const MTLSize og = small ? MTLSizeMake((M + 63) / 64, (cout + 31) / 32, 1) : MTLSizeMake((M + 127) / 128, (cout + 63) / 64, 1);
    NSMutableData *key = [NSMutableData dataWithBytes:&e->_ps length:sizeof(void *)];
    for (uint32_t a = 0; a < nar; a++) [key appendBytes:kp + a * 20 + 4 length:8 * 4];
    [key appendBytes:cp + 32 length:18 * 4];
    pthread_mutex_lock(&g_nvc_lk); NSNumber *st = g_nvc_state[key]; if (!st) g_nvc_state[key] = @0; pthread_mutex_unlock(&g_nvc_lk);
    if (st.intValue > 0) { nvmtl_nvconv_run(e, ours, og, (uint32_t)(st.intValue - 1)); g_nvc_ran++; return 1; }
    if (st) { static _Atomic unsigned long pend; if (st.intValue == 0 && ++pend <= 8) nvlog("nvconv: still pending (%lu)", (unsigned long)pend); return 0; }
    e->_nvcIn = YES; [e dispatchThreadgroups:grid threadsPerThreadgroup:tg]; e->_nvcIn = NO;
    id<MTLBuffer> outBuf = bo[0]; const NSUInteger outOff = [bo[1] unsignedLongValue];
    id<MTLBuffer> res = [dev newBufferWithLength:32 + 48 options:MTLResourceStorageModeShared];
    memset(res.contents, 0, 32 + 48);
    const uint32_t n = (uint32_t)nout;
    for (uint32_t v = 0; v < NVC_NVAR; v++) {
        id<MTLBuffer> scratch = [dev newBufferWithLength:(NSUInteger)nout * 4 options:MTLResourceStorageModePrivate];
        [e setBuffer:scratch offset:0 atIndex:nar - 1];
        nvmtl_nvconv_run(e, ours, og, v);
        NVMTLComputePipelineState *saved = e->_ps; NSMutableDictionary *savedTG = e->_tgLen;
        e->_ps = (NVMTLComputePipelineState *)g_nvc_ps[NVC_CMP]; e->_tgLen = nil; e->_nvcIn = YES;
        [e setBuffer:outBuf offset:outOff atIndex:5]; [e setBuffer:scratch offset:0 atIndex:6]; [e setBuffer:res offset:v * 4 atIndex:7];
        [e setBytes:&n length:4 atIndex:8]; [e setBuffer:res offset:32 atIndex:9];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        e->_nvcIn = NO; e->_ps = saved; e->_tgLen = savedTG;
    }
    [e setBuffer:outBuf offset:outOff atIndex:nar - 1];
    char shape[96]; snprintf(shape, sizeof shape, "%ux%ux%u -> %u k%ux%u s%u,%u form %u", sw, sh, cin, cout, kw, kh, cp[46], cp[47], nar);
    NSString *sh_ = @(shape);
    { static _Atomic unsigned long issued; const unsigned long k = ++issued; if (k <= 96) nvlog("nvconv: verifying %s (%lu issued)", shape, k); }
    [e->_cb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        const uint32_t *r = (const uint32_t *)res.contents; int pick = 0;
        for (int v = 0; v < NVC_NVAR && !pick; v++) if (r[v] == 0) pick = v + 1;
        pthread_mutex_lock(&g_nvc_lk); g_nvc_state[key] = @(pick ? pick : -1); pthread_mutex_unlock(&g_nvc_lk);
        if (pick) { const unsigned long k = ++g_nvc_verified; if (k <= 64 || !(k & (k - 1))) nvlog("nvconv: VERIFIED %s epilogue %d (%lu so far)", sh_.UTF8String, pick - 1, k); }
        else { const unsigned long k = ++g_nvc_refused; const float *sp = (const float *)(r + 8);
            if (k <= 64 || !(k & (k - 1))) nvlog("nvconv: REFUSED %s - mismatches %u/%u/%u/%u/%u of %u, MPS keeps it (%lu so far); MPS/ours(prelu) %g/%g %g/%g %g/%g %g/%g", sh_.UTF8String,
                                                  r[0], r[1], r[2], r[3], r[4], n, k, sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]); }
    }];
    return 1;
}

/* Item 323: strict AIR offline compute capture helpers. The encoder records
 * pipeline/bindings/dispatches into the pure-C capture and never touches the
 * Vulkan command buffer or native transport in strict mode. */
static void nvmtl_strict_enc_fail(NVMTLCommandBuffer *cb, NSString *msg)
{
    nvlog("strict AIR compute encoder refused: %s", msg.UTF8String ?: "?");
    if (!cb) return;
    NSError *e = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                     code:MTLCommandBufferErrorInternal
                                 userInfo:@{ NSLocalizedDescriptionKey: (msg ?: @"strict AIR compute encoder refused") }];
    [cb nvmtlRecordEncodingError:e];
}

@implementation NVMTLComputeCommandEncoder
- (unsigned long long)globalTraceObjectID { return nvmtl_global_trace_id(self); }
/* Stage 2D native recording helpers. Inert unless NVMTL_COMPUTE_BACKEND=native is active on an eligible process. */
- (nvmtl_drv_native_rec *)nvmtlNativeRec {
    if (!nvmtl_vk_native_optin_process() || !_cb) return NULL;
    /* A command buffer that already recorded a non-compute encoder (render/blit/accel) is radv for its whole
     * lifetime: a native record created now could never describe the earlier pass, and committing it would drop
     * that pass. */
    if (_cb->_nativeIneligible) return NULL;
    if (!_cb->_native) _cb->_native = nvmtl_vk_native_rec_new();
    return _cb->_native;
}
- (void)nvmtlNativeIneligible:(nvmtl_native_fallback)why {
    if (!nvmtl_vk_native_optin_process() || !_cb) return;
    /* Latch on the command buffer even when no record exists yet. A texture, sampler, indirect dispatch, SASS
     * kernel or dynamic threadgroup memory recorded BEFORE the first buffer would otherwise be forgotten when the
     * first buffer creates a fresh candidate record, and the commit would drop the binding. */
    _cb->_nativeIneligible = YES;
    if (_cb->_native) nvmtl_vk_native_rec_note_ineligible(_cb->_native, why);
}
- (void)nvmtlNativeRecordBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (!nvmtl_vk_native_optin_process()) return;
    nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
    if (!rec) return;
    if (!b || ![b isKindOfClass:[NVMTLBuffer class]]) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b;
    if (i >= NVMTL_DRV_NATIVE_MAX_BUFS || off >= nb->_b.size) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    const int is_priv = (nb->_storage == MTLStorageModePrivate) ? 1 : 0;
    const uint64_t base = nvmtl_vk_buffer_address(&nb->_b);
    void *nbf = nb->_nativeBuf;
    const void *nhost = NULL;
    uint64_t nva = 0;
    uint32_t nh = 0;
    if (nbf) {
        void *h = nvmtl_vk_native_buf_host(nbf);
        if (h) {
            nhost = (const uint8_t *)h + off;
            nva = nvmtl_vk_native_buf_va(nbf) + off;
            nh = nvmtl_vk_native_buf_handle(nbf);
        } else {
            nbf = NULL;
        }
    }
    if (is_priv) {
        const int p3_on = nvmtl_vk_native_p3_optin_process();
        nvmtl_native_p3_reject pre_rej = NVMTL_NATIVE_P3_REJECT_NONE;
        const int coh_ok = nbf ? nvmtl_vk_native_buf_is_coherent(nbf) : 0;
        if (!nvmtl_native_p3_check_private_buf(p3_on, (uint64_t)nb->_b.size, (uint64_t)off,
                                               nbf ? nvmtl_vk_native_buf_va(nbf) : 0ull,
                                               nh, nhost, coh_ok, &pre_rej)) {
            if (p3_on) nvmtl_native_p3_live_stats_note_reject(pre_rej);
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return;
        }
        const size_t size = (size_t)(nb->_b.size - off);
        nvmtl_vk_native_rec_note_buffer_p3(rec, (uint32_t)i, nhost, size, base ? base + off : 0,
                                           nbf, nhost, nva, nh, 1);
        return;
    }
    void *cpu = nvmtl_buf_cpu(nb);
    if (!cpu) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    const void *host = (const uint8_t *)cpu + off;
    const size_t size = (size_t)(nb->_b.size - off);
    nvmtl_vk_native_rec_note_buffer(rec, (uint32_t)i, host, size, base ? base + off : 0, nbf, nhost, nva, nh);
}
- (void)nvmtlNativeRecordHost:(const void *)host length:(NSUInteger)len atIndex:(NSUInteger)i vmid_a:(uint64_t)vmid_a {
    if (!nvmtl_vk_native_optin_process()) return;
    nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
    if (!rec) return;
    if (!host || !len || i >= NVMTL_DRV_NATIVE_MAX_BUFS) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    nvmtl_vk_native_rec_note_buffer(rec, (uint32_t)i, host, (size_t)len, vmid_a, NULL, NULL, 0, 0);
}
/* P2: map Metal sampler address mode (nvmtl_sampler_desc encoding 0..5) to GFX11 SQ_TEX_* wrap mode. */
static int nvmtl_native_sampler_wrap_from_mtl(uint32_t mode, uint32_t *out)
{
    switch (mode) {
    case 0u: *out = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;        return 1; /* ClampToEdge */
    case 1u: *out = NVMTL_GFX11_WRAP_MIRROR_CLAMP_TO_EDGE; return 1; /* MirrorClampToEdge */
    case 2u: *out = NVMTL_GFX11_WRAP_REPEAT;               return 1; /* Repeat */
    case 3u: *out = NVMTL_GFX11_WRAP_MIRRORED_REPEAT;      return 1; /* MirroredRepeat */
    case 4u: *out = NVMTL_GFX11_WRAP_CLAMP_TO_BORDER;      return 1; /* ClampToZero (transparent black) */
    case 5u: *out = NVMTL_GFX11_WRAP_CLAMP_TO_BORDER;      return 1; /* ClampToBorder */
    default: return 0;
    }
}
- (void)nvmtlNativeRecordTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (!nvmtl_vk_native_optin_process() || !_cb) return;
    nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
    if (!rec) return;
    if (!t || ![t isKindOfClass:[NVMTLTexture class]] || i >= NVMTL_DRV_NATIVE_MAX_TEX) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
        return;
    }
    NVMTLTexture *nt = (NVMTLTexture *)t;
    nvk_image *im = [nt nvi];
    const MTLStorageMode sm = [nt storageMode];
    /* Phase 12: plain 2D (1 layer) or, for the opt-in AIR compute 2D-array runtime path, a 2D-array texture with
     * 1..8192 layers. Everything else stays fail-closed: 1-mip, 1-sample, 1x1 blocks, non-IOSurface, non-view,
     * non-aliased, non-texture-buffer, non-swizzled, CPU-accessible (Shared/Managed) supported color texture. */
    const int p3_on = nvmtl_vk_native_p3_optin_process();
    const int is_priv = (sm == MTLStorageModePrivate) ? 1 : 0;
    const int plain_2d = im && im->mtl_type == (uint32_t)MTLTextureType2D && im->layers == 1u;
    const int array_2d = im && im->mtl_type == (uint32_t)MTLTextureType2DArray &&
                         im->layers >= 1u && im->layers <= NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS;
    const int sm_ok = (sm == MTLStorageModeShared || sm == MTLStorageModeManaged || (p3_on && is_priv));
    if (!im || !im->img || !nt->_q ||
        nt->_surf != NULL || nt->_parent != nil || nt->_viewParent != nil || nt->_tbView != NULL ||
        nt->_backBuf != nil || nt->_heap != nil || nt->_subHeap != nil || nt->_aliased ||
        nt->_hasSwz || nt->_sampledDepthView != NULL ||
        !sm_ok ||
        (!plain_2d && !array_2d) ||
        im->mips != 1u || (im->samples > 1u) ||
        im->bw > 1u || im->bh > 1u || !im->w || !im->h ||
        im->w > NVMTL_GFX11_TEX_MAX_DIM || im->h > NVMTL_GFX11_TEX_MAX_DIM ||
        nt->_fmt == MTLPixelFormatA8Unorm) {
        if (p3_on && is_priv && !sm_ok) nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_TEX_STORAGE_MODE);
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
        return;
    }
    const nvmtl_gfx11_tex_format fmt = nvmtl_gfx11_tex_format_from_vk(im->fmt);
    if (fmt == NVMTL_GFX11_TEX_FMT_INVALID) {
        if (p3_on) nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_UNSUPPORTED);
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
        return;
    }
    if (p3_on) {
        nvmtl_native_p3_reject trej = NVMTL_NATIVE_P3_REJECT_NONE;
        if (!nvmtl_native_p3_check_tex_record(p3_on, is_priv, array_2d, im->layers, fmt,
                                              im->w, im->h, im->mips, im->samples, &trej)) {
            nvmtl_native_p3_live_stats_note_reject(trej);
            [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
            return;
        }
    }
    const int writable = ((nt->_usage & MTLTextureUsageShaderWrite) != 0 && nt->_stex) ? 1 : 0;
    nvmtl_vk_native_rec_note_texture_p3(rec, (uint32_t)i, im, nt->_q, (__bridge void *)nt, fmt, im->w, im->h,
                                        writable, is_priv);
    if (!rec->candidate) _cb->_nativeIneligible = YES;
}
- (void)nvmtlNativeRecordSampler:(id<MTLSamplerState>)ss lodMin:(float)lo lodMax:(float)hi hasLodClamp:(BOOL)hasClamp atIndex:(NSUInteger)i {
    if (!nvmtl_vk_native_optin_process() || !_cb) return;
    nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
    if (!rec) return;
    if (!ss || ![ss isKindOfClass:[NVMTLSamplerState class]] || i >= NVMTL_DRV_NATIVE_MAX_SAMPS) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
        return;
    }
    NVMTLSamplerState *ns = (NVMTLSamplerState *)ss;
    if (ns->_pixelState != nil) {
        /* Unnormalized pixel-coordinate samplers specialize the shader variant in metal2vulkan; fail closed. */
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
        return;
    }
    nvmtl_gfx11_sampler_desc sd;
    memset(&sd, 0, sizeof sd);
    if (ns->_s.full_state) {
        const nvmtl_sampler_desc *d = &ns->_s.desc;
        if (d->compare_function != 0u || d->max_anisotropy > 1u || d->border_color > 2u ||
            d->min_filter > 1u || d->mag_filter > 1u || d->mip_filter > 2u) {
            [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
            return;
        }
        const int zero = (d->address_s == 4u || d->address_t == 4u || d->address_r == 4u);
        const int bord = (d->address_s == 5u || d->address_t == 5u || d->address_r == 5u);
        if (zero && bord && d->border_color != 0u) {
            [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
            return;
        }
        if (!nvmtl_native_sampler_wrap_from_mtl(d->address_s, &sd.address_u) ||
            !nvmtl_native_sampler_wrap_from_mtl(d->address_t, &sd.address_v) ||
            !nvmtl_native_sampler_wrap_from_mtl(d->address_r, &sd.address_w)) {
            [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_TEXTURE];
            return;
        }
        sd.min_filter = d->min_filter ? NVMTL_GFX11_FILTER_LINEAR : NVMTL_GFX11_FILTER_NEAREST;
        sd.mag_filter = d->mag_filter ? NVMTL_GFX11_FILTER_LINEAR : NVMTL_GFX11_FILTER_NEAREST;
        sd.mip_filter = d->mip_filter == 2u ? NVMTL_GFX11_MIP_LINEAR
                      : d->mip_filter == 1u ? NVMTL_GFX11_MIP_NEAREST : NVMTL_GFX11_MIP_NONE;
        sd.border_color = zero ? NVMTL_GFX11_BORDER_TRANS_BLACK : d->border_color;
        sd.unnormalized_coords = 0;
        sd.compare_enable = 0;
        sd.max_anisotropy = 1u;
        float mn = hasClamp ? lo : d->lod_min;
        float mx = hasClamp ? hi : d->lod_max;
        if (mn < 0.0f) mn = 0.0f;
        if (mx < mn) mx = mn;
        if (d->mip_filter == 0u) {
            mn = 0.0f;
            mx = (d->min_filter == d->mag_filter) ? 0.0f : 0.25f;
        }
        sd.min_lod = mn;
        sd.max_lod = mx;
    } else {
        const uint32_t wrap = ns->_s.repeat ? NVMTL_GFX11_WRAP_REPEAT : NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
        const uint32_t filt = ns->_s.linear ? NVMTL_GFX11_FILTER_LINEAR : NVMTL_GFX11_FILTER_NEAREST;
        sd.address_u = wrap;
        sd.address_v = wrap;
        sd.address_w = wrap;
        sd.mag_filter = filt;
        sd.min_filter = filt;
        sd.mip_filter = NVMTL_GFX11_MIP_NEAREST;
        sd.border_color = NVMTL_GFX11_BORDER_TRANS_BLACK;
        sd.unnormalized_coords = 0;
        sd.compare_enable = 0;
        sd.max_anisotropy = 1u;
        sd.min_lod = hasClamp ? (lo < 0.0f ? 0.0f : lo) : 0.0f;
        sd.max_lod = hasClamp ? (hi < sd.min_lod ? sd.min_lod : hi) : 15.0f;
    }
    nvmtl_vk_native_rec_note_sampler(rec, (uint32_t)i, &sd);
    if (!rec->candidate) _cb->_nativeIneligible = YES;
}
static void nvmtl_stride_dropped(NSUInteger st) { static BOOL said; if (!said && st) { said = YES;
    nvlog("compute: attributeStride %lu dropped (dynamic strides not implemented) - buffer bound", (unsigned long)st); } }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    nvmtl_stride_dropped(st); [self setBuffer:b offset:o atIndex:i]; }
- (void)setBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    nvmtl_stride_dropped(st); [self setBufferOffset:o atIndex:i]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])bs offsets:(const NSUInteger *)offs attributeStrides:(const NSUInteger *)sts withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setBuffer:bs ? bs[k] : nil offset:offs ? offs[k] : 0 attributeStride:sts ? sts[k] : 0 atIndex:r.location + k]; }
- (void)setBytes:(const void *)bytes length:(NSUInteger)len attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    nvmtl_stride_dropped(st); [self setBytes:bytes length:len atIndex:i]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])hs count:(NSUInteger)n { (void)hs; (void)n; }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++)
        [self setSamplerState:s ? s[k] : nil lodMinClamp:lo ? lo[k] : 0.0f lodMaxClamp:hi ? hi[k] : FLT_MAX atIndex:r.location + k]; }
- (MTLDispatchType)dispatchType { return _e78Concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial; }
- (NVMTLComputePipelineState *)nvmtlSamplerPipeline {
    if (!_ps) return nil;
    NVMTLComputePipelineState *selected = _ps;
    if ((_samplers.count || _tgLen.count) && _e78VarSel && _e78VarFor == _ps && nvmtl_enc78_on(NVMTL_E78_H5)) {
        selected = _e78VarSel; nvmtl_enc78_count(E78C_VARHIT, 1);
    } else if (_samplers.count || _tgLen.count) {
        if (!_e78Key || !nvmtl_enc78_on(NVMTL_E78_H5))
            _e78Key = [NSJSONSerialization dataWithJSONObject:@{@"s": _samplers ?: @{}, @"tg": _tgLen ?: @{}} options:NSJSONWritingSortedKeys error:NULL];
        NSData *key = _e78Key;
        nvmtl_enc78_count(E78C_VARMISS, 1);
        @synchronized (_ps) {
            if (!_ps->_samplerVariants) _ps->_samplerVariants = [NSMutableDictionary new];
            id cached = _ps->_samplerVariants[key];
            if (cached == [NSNull null]) return nil;
            selected = cached;
            if (!selected) {
                NSString *why = nil;
                NSData *spirv = nvmtl_translate_variant(_ps->_function, _samplers, _tgLen, &why);
                if (spirv) {
                    selected = [NVMTLComputePipelineState new];
                    if (nvmtl_vk_compute_pipeline_create(spirv.bytes, spirv.length, &selected->_p)) {
                        selected = nil; why = @"Vulkan compute pipeline creation failed";
                    }
                }
                if (!selected) {
                    nvlog("compute pixel sampler specialization REFUSED %s: %s", _ps->_function->_fname.UTF8String, why.UTF8String);
                    _ps->_samplerVariants[key] = [NSNull null];
                    return nil;
                }
                _ps->_samplerVariants[key] = selected;
                nvlog("compute pixel sampler variant built: %s", _ps->_function->_fname.UTF8String);
            }
        }
        _e78VarFor = _ps; _e78VarSel = selected;
    }
    nvmtl_retain_resource(_cb, selected);
    nvmtl_bind_embedded_dict(_cb, NVMTL_SET_VERTEX, _ps->_function, _bufAt);
    return selected;
}
static int nvmtl_zprobe_on(void);
- (void)setComputePipelineState:(id<MTLComputePipelineState>)ps {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        NVMTLComputePipelineState *sps = (NVMTLComputePipelineState *)ps;
        if (!ps || ![ps isKindOfClass:[NVMTLComputePipelineState class]] ||
            !sps->_strictOnly || !sps->_strictPipeline) {
            _ps = nil;
            nvmtl_strict_enc_fail(_cb, @"setComputePipelineState requires a strict native NVSC compute pipeline state (no legacy SPIR-V/Vulkan fallback)");
            return;
        }
        const int rc = nvmtl_air_compute_capture_set_pipeline(_cb->_strictCapture, sps->_strictPipeline);
        if (rc != NVMTL_AIR_COMPUTE_OK) {
            _ps = nil;
            nvmtl_strict_enc_fail(_cb, [NSString stringWithFormat:@"strict compute pipeline capture refused (%s)",
                                        nvmtl_air_compute_status_str(rc)]);
            return;
        }
        _ps = sps;
        nvmtl_retain_resource(_cb, ps);
        return;
    }
    _ps = (NVMTLComputePipelineState *)ps; nvmtl_retain_resource(_cb, ps);
    if (ps && nvmtl_zprobe_on())
        nvlog("ZENC setPipeline %s  tew=%lu maxT=%lu staticTG=%lu",
              _ps && _ps->_function ? _ps->_function->_fname.UTF8String : "?",
              (unsigned long)[ps threadExecutionWidth], (unsigned long)[ps maxTotalThreadsPerThreadgroup],
              (unsigned long)[ps staticThreadgroupMemoryLength]);
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (!b) {
            (void)nvmtl_air_compute_capture_unbind_buffer(_cb->_strictCapture, (uint32_t)i);
            return;
        }
        if (i >= NVMTL_AIR_COMPUTE_MAX_BINDINGS ||
            ![b isKindOfClass:[NVMTLBuffer class]]) {
            nvmtl_strict_enc_fail(_cb, @"strict compute setBuffer refused: out-of-range index or non-NVMTL buffer");
            return;
        }
        NVMTLBuffer *sb = (NVMTLBuffer *)b;
        if (!sb->_strictMem || !sb->_strictMemLen) {
            nvmtl_strict_enc_fail(_cb, @"strict compute setBuffer refused: buffer has no strict host backing");
            return;
        }
        const uint64_t rid = (uint64_t)(uintptr_t)sb;
        const uint64_t base = (uint64_t)(uintptr_t)sb->_strictMem;
        const uint64_t len = (uint64_t)sb->_strictMemLen;
        int rc = nvmtl_air_compute_capture_resource_add(_cb->_strictCapture, rid, base, len);
        if (rc == NVMTL_AIR_COMPUTE_OK)
            rc = nvmtl_air_compute_capture_bind_buffer(_cb->_strictCapture, (uint32_t)i, rid,
                                                       (uint64_t)off, len);
        if (rc != NVMTL_AIR_COMPUTE_OK) {
            nvmtl_strict_enc_fail(_cb, [NSString stringWithFormat:@"strict compute setBuffer[%lu] capture refused (%s)",
                                        (unsigned long)i, nvmtl_air_compute_status_str(rc)]);
            return;
        }
        if (!_bufAt) _bufAt = [NSMutableDictionary new];
        _bufAt[@(i)] = @[b, @(off)];
        nvmtl_retain_resource(_cb, b);
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)b;
    if (!nb) {
        [_bufAt removeObjectForKey:@(i)];   // the binding table must not keep the previous resource
        size_t zoff = 0;
        NVMTLBuffer *zb = nvmtl_bytes_ring(_cb, 16, &zoff);
        const BOOL zring = zb != nil;
        if (!zring) {
            zb = [NVMTLBuffer new];
            if (nvmtl_vk_buffer_create(16, 1, &zb->_b)) { nvlog("compute setBuffer: nil at %lu - zero buffer create FAILED", (unsigned long)i); return; }
        }
        if (zb->_b.map) memset((uint8_t *)zb->_b.map + zoff, 0, 16);
        if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &zb->_b, zoff)) nvlog("compute setBuffer: nil at %lu - bind FAILED", (unsigned long)i);
        if (!zring) {
            if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
            [_cb->_scratch addObject:zb];
        }
        if (nvmtl_zprobe_on()) nvlog("ZENC setBuffer  idx %-3lu len 0        off 0  (nil -> zero-filled)", (unsigned long)i);
        [self nvmtlNativeRecordBuffer:nil offset:0 atIndex:i];
        return;
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:nb];
    if (nb->_nativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, nb->_nativeBuf);
    if (!_bufAt) _bufAt = [NSMutableDictionary new];
    _bufAt[@(i)] = @[nb, @(off)];
    if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &nb->_b, off)) nvlog("compute setBuffer: bind FAILED");
    if (nvmtl_zprobe_on()) {
        static const char *ZH = "0123456789abcdef";
        char hx[96]; size_t hn = 0;
        size_t cap = nb->_b.size < 32 ? nb->_b.size : 32;
        if (nb->_b.map) for (size_t k = 0; k < cap; k++) {
            uint8_t byte = ((const uint8_t *)nb->_b.map)[k];
            hx[hn++] = ZH[byte >> 4]; hx[hn++] = ZH[byte & 15];
        }
        hx[hn] = 0;
        nvlog("ZENC setBuffer  idx %-3lu len %-8lu off %lu  %s%s", (unsigned long)i,
              (unsigned long)[(id<MTLBuffer>)b length], (unsigned long)off,
              nb->_b.map ? "bytes " : "NO HOST MAP (private - bytes unreadable from here)", hx);
    }
    [self nvmtlNativeRecordBuffer:b offset:off atIndex:i];
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (as) nvmtl_strict_enc_fail(_cb, @"strict AIR compute: acceleration structures are not supported by the guarded subset");
        return;
    }
    if (!_cb) return;
    [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING];
    NVMTLAccelerationStructure *a = (NVMTLAccelerationStructure *)as;
    if (!a) {
        nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, NULL);
        if (_bufAt) [_bufAt removeObjectForKey:@(i)];
        return;
    }
    if (![(id)a isKindOfClass:[NVMTLAccelerationStructure class]]) { nvlog("compute setAccelerationStructure: buffer index %lu is not an acceleration structure", (unsigned long)i); return; }
    nvmtl_retain_resource(_cb, a);
    if (!_bufAt) _bufAt = [NSMutableDictionary new];
    _bufAt[@(i)] = @[a, @0];
    if (nvmtl_vk_bind_as(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &a->_as)) nvlog("compute setAccelerationStructure: bind FAILED");
    if (a->_uid.buf) nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 31, &a->_uid, 0);
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (!bytes || !len) {
            (void)nvmtl_air_compute_capture_unset_bytes(_cb->_strictCapture, (uint32_t)i);
            return;
        }
        if (i >= NVMTL_AIR_COMPUTE_MAX_BINDINGS || len > 16u) {
            nvmtl_strict_enc_fail(_cb, @"strict compute setBytes refused: index out of range or length over 16 bytes");
            return;
        }
        const int rc = nvmtl_air_compute_capture_set_bytes(_cb->_strictCapture, (uint32_t)i,
                                                           bytes, (uint32_t)len);
        if (rc != NVMTL_AIR_COMPUTE_OK)
            nvmtl_strict_enc_fail(_cb, [NSString stringWithFormat:@"strict compute setBytes[%lu] capture refused (%s)",
                                        (unsigned long)i, nvmtl_air_compute_status_str(rc)]);
        return;
    }
    if (i == 23 && len <= sizeof _nvcKP && bytes) { memcpy(_nvcKP, bytes, len); _nvcKPLen = (uint32_t)len; }
    else if (i == 29 && len == sizeof _nvcCP && bytes) { memcpy(_nvcCP, bytes, len); _nvcCPLen = (uint32_t)len; }
    size_t roff = 0;
    const BOOL dupable = _cb && bytes && len && len <= NVMTL_G79_DUPMAX && i < NVMTL_G79_DUPIDX && nvmtl_g79_on(NVMTL_G79_DUP);
    if (dupable && _cb->_g79BRing[i] && _cb->_g79BLen[i] == len && !memcmp(_cb->_g79B[i], bytes, len)) {
        if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &_cb->_g79BRing[i]->_b, _cb->_g79BOff[i])) nvlog("compute setBytes: bind FAILED");
        // The binding table follows the binding: kernels run from compiled machine code read their buffer
        // addresses from it, and a stale entry hands the GPU an address that belongs to nothing.
        if (!_bufAt) _bufAt = [NSMutableDictionary new];
        _bufAt[@(i)] = @[_cb->_g79BRing[i], @(_cb->_g79BOff[i]), @(len), @(_cb->_g79BOff[i])];
        nvmtl_g79_count(G79C_BYTESDUP);
        {
            NVMTLBuffer *rb = _cb->_g79BRing[i];
            void *base = rb ? (rb->_b.map ? rb->_b.map : nvmtl_buf_cpu(rb)) : NULL;
            const uint64_t ra = rb ? nvmtl_vk_buffer_address(&rb->_b) : 0;
            const NSUInteger ro = _cb->_g79BOff[i];
            [self nvmtlNativeRecordHost:(base ? (const uint8_t *)base + ro : NULL) length:len atIndex:i
                                  vmid_a:(ra ? ra + ro : 0)];
        }
        return;
    }
    NVMTLBuffer *nb = nvmtl_bytes_ring(_cb, len, &roff);
    BOOL ring = nb != nil;
    if (!ring) {
        nb = [NVMTLBuffer new];
        if (nvmtl_vk_buffer_create(len < 16 ? 16 : len, 1, &nb->_b)) { nvlog("compute setBytes: create FAILED"); return; }
        nvmtl_enc78_count(E78C_BYTESOLD, 1);
    } else { nvmtl_enc78_count(E78C_RING, 1); nvmtl_enc78_count(E78C_RINGBYTES, len); }
    if (nb->_b.map) memcpy((uint8_t *)nb->_b.map + roff, bytes, len);
    if (dupable) {
        _cb->_g79BRing[i] = ring && nb->_b.map ? nb : nil; _cb->_g79BOff[i] = roff; _cb->_g79BLen[i] = (uint32_t)len;
        memcpy(_cb->_g79B[i], bytes, len);
    }
    if (!_bufAt) _bufAt = [NSMutableDictionary new];
    _bufAt[@(i)] = @[nb, @(roff), @(len), @(roff)];   // buffer, offset, inline length, base
    if (nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, &nb->_b, roff)) nvlog("compute setBytes: bind FAILED");
    if (nvmtl_zprobe_on()) {
        const uint32_t *zw = (const uint32_t *)bytes; char zb[220]; int zo = 0;
        for (NSUInteger k = 0; (k + 1) * 4 <= len && k < 13 && zo < 190; k++)
            zo += snprintf(zb + zo, sizeof zb - (size_t)zo, "%08x ", zw[k]);
        zb[zo] = 0;
        nvlog("ZENC setBytes   idx %-3lu len %-4lu map %s words: %s", (unsigned long)i,
              (unsigned long)len, nb->_b.map ? "yes" : "NO", zb);
    }
    {
        void *base = nb->_b.map ? (void *)nb->_b.map : nvmtl_buf_cpu(nb);
        const uint64_t ra = nvmtl_vk_buffer_address(&nb->_b);
        [self nvmtlNativeRecordHost:(base ? (const uint8_t *)base + roff : NULL) length:len atIndex:i
                              vmid_a:(ra ? ra + roff : 0)];
    }
    if (ring) return;
    if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
    [_cb->_scratch addObject:nb];
}

#define NVMTL_ZPROBE_MAX 64
#define NVMTL_ZDISP_MAX 400
static NSMutableArray *g_zprobe;
static int nvmtl_zprobe_on(void) {
    static int on = -1;
    if (on < 0) on = NVMTL_RELEASE ? 0 : ([[NSProcessInfo processInfo] environment][@"NVMTL_ZPROBE"] ? 1 : 0);
    return on;
}
static void nvmtl_zprobe_dispatch(const char *kernel, const uint32_t *t, const uint32_t *l) {
    if (!nvmtl_zprobe_on()) return;
    static unsigned seq = 0;
    if (seq >= NVMTL_ZDISP_MAX) return;
    seq++;
    nvlog("ZDISP #%u %s threads %ux%ux%u local %ux%ux%u", seq, kernel ? kernel : "(no pipeline set)",
          t[0], t[1], t[2], l[0], l[1], l[2]);
}
static void nvmtl_zprobe_record(NVMTLTexture *t, const char *kernel, unsigned idx, unsigned stex) {
    if (!nvmtl_zprobe_on() || !t) return;
    @synchronized ([NVMTLTexture class]) {
        if (!g_zprobe) g_zprobe = [NSMutableArray new];
        if (g_zprobe.count >= NVMTL_ZPROBE_MAX) return;
        [g_zprobe addObject:@[t, @(kernel ?: "(no pipeline set)"), @(idx), @(stex)]];
    }
}
static void nvmtl_zprobe_drain(void) {
    if (!nvmtl_zprobe_on()) return;
    NSArray *snap = nil;
    @synchronized ([NVMTLTexture class]) { snap = g_zprobe; g_zprobe = nil; }
    for (NSArray *e in snap) {
        NVMTLTexture *t = e[0];
        const char *kn = [e[1] UTF8String];
        unsigned idx = [e[2] unsignedIntValue], stex = [e[3] unsignedIntValue];
        nvk_image *im = [t nvi];
        if (!im || !im->w || !im->h || !im->bpp) { nvlog("ZPROBE %s tex(%u) stex=%u: %p has no image - SKIPPED (a fact about the probe, not about the pixels)", kn, idx, stex, (__bridge void *)t); continue; }
        uint32_t rw = im->w > 256 ? 256 : im->w, rh = im->h > 256 ? 256 : im->h;
        size_t row = (size_t)rw * im->bpp;
        NSMutableData *md = [NSMutableData dataWithLength:row * rh];
        if (!md) continue;
        [t getBytes:md.mutableBytes bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, rw, rh) mipmapLevel:0];
        unsigned nz = 0, nn = 0;
        nvmtl_nonzero(md.mutableBytes, row, row, rh, &nz, &nn);
        nvlog("ZPROBE %s tex(%u) stex=%u: %p %ux%u x%u slice(s) bpp %u storage %u -> NONZERO %u/%u bytes in %ux%u of slice 0",
              kn, idx, stex, (__bridge void *)t, im->w, im->h, im->layers, im->bpp, im->storage, nz, nn, rw, rh);
    }
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (t) nvmtl_strict_enc_fail(_cb, @"strict AIR compute: texture bindings are not supported by the guarded subset");
        return;
    }
    if (nvmtl_vk_native_optin_process()) [self nvmtlNativeRecordTexture:t atIndex:i];
    NVMTLTexture *nt = (NVMTLTexture *)t;
    if (nvmtl_sass_tables_wanted()) {
        if (!_sassTextures) _sassTextures = [NSMutableDictionary new];
        if (nt) _sassTextures[@(i)] = nt; else [_sassTextures removeObjectForKey:@(i)];
    }
    if (!nt) { nvlog("compute setTexture: nil at %lu", (unsigned long)i); return; }
    {
        /* Wave 18C W18C-NM3 (Item 273): classify compute texture bindings. A storage/write image
         * (storage view, ShaderWrite usage or a compute-function write binding) is a write; any other
         * sampled read is a positive read. */
        NVMTLTexture *rt = nt->_parent ? nt->_parent : nt;
        if (rt->_g2NativeBuf) {
            const int g2_tex_write = (nt->_stex || rt->_stex ||
                                      (rt->_usage & MTLTextureUsageShaderWrite) != 0u ||
                                      nvmtl_function_writes_texture(_ps ? _ps->_function : nil, i)) ? 1 : 0;
            if (g2_tex_write) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, rt->_g2NativeBuf);
            else nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_g2NativeBuf);
        }
    }
    if (nt->_parent && nt->_baseLevel) nt->_parent->_mipsWritten = YES;
    nvmtl_zprobe_record(nt, _ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, (unsigned)i, nt->_stex ? 1u : 0u);
    nvmtl_retain_resource(_cb, nt);
    nvmtl_surface_in_for_cb(_cb, nt); if (nt->_stex) nvmtl_surf_dirty(_cb, nt);
    if (nt->_surf) nvmtl_vk_cmd_note_surface(&_cb->_c, (uint32_t)IOSurfaceGetID(nt->_surf));
    if (nt->_tbView) nvmtl_vk_bind_texel_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, nt->_tbView, nt->_tbStorage);
    else {
    if (nvmtl_vk_cmd_prepare_sampled_image(&_cb->_c, [nt nvi], nt->_stex)) { nvlog("compute setTexture: image layout preparation refused"); return; }
    if (nvmtl_vk_bind_texture_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, [nt nvsampleview])) nvlog("compute setTexture: bind FAILED");
    nvmtl_vk_bind_storage_view(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, nvmtl_storage_view_for(_cb, nt, nt->_stex || nvmtl_function_writes_texture(_ps ? _ps->_function : nil, i)));
    }
}
- (void)nvmtlE78Barrier:(BOOL)indirect {
    int kind;
    if (indirect) kind = 0;
    else if (!_e78NDisp) {
        kind = _cb->_g79C2C && nvmtl_g79_on(NVMTL_G79_ENC) ? 1 : 0;
        nvmtl_g79_count(kind ? G79C_ENCNARROW : G79C_ENCFULL);
    }
    else if (_e78Concurrent && nvmtl_enc78_on(NVMTL_E78_H7)) {
        kind = _g79Bar ? 1 : 2;
        if (_g79Bar) nvmtl_g79_count(G79C_BARFOLD);
    }
    else if (nvmtl_enc78_on(NVMTL_E78_P1)) kind = 1;
    else kind = 0;
    _g79Bar = NO;
    _e78NDisp++;
    if (kind == 0) nvmtl_vk_cmd_barrier(&_cb->_c);
    else if (kind == 1) nvmtl_vk_cmd_barrier_c2c(&_cb->_c);
    if (kind) _e78Loose = YES;
    nvmtl_enc78_count(E78C_DISP, 1); nvmtl_enc78_count(E78C_FULL + kind, 1);
    if (_e78Concurrent) nvmtl_enc78_count(E78C_CONC, 1);
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (!_ps || !_ps->_strictOnly || !_ps->_strictPipeline) {
            nvmtl_strict_enc_fail(_cb, @"strict compute dispatch refused: no strict NVSC compute pipeline set");
            return;
        }
        uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
        uint32_t t[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
        char e[256]; e[0] = 0;
        const int rc = nvmtl_air_compute_capture_dispatch(_cb->_strictCapture, g, t, e, sizeof e);
        if (rc != NVMTL_AIR_COMPUTE_OK)
            nvmtl_strict_enc_fail(_cb, [NSString stringWithFormat:@"strict compute dispatch capture refused (%s): %s",
                                        nvmtl_air_compute_status_str(rc), e[0] ? e : "invalid dispatch"]);
        if (rc == NVMTL_AIR_COMPUTE_OK && _cb->_strictSubmitBuffer && _ps && _ps->_strictSubmitPipeline) {
            uint64_t vas[NVMTL_AIR_COMPUTE_MAX_BINDINGS]; uint64_t handles[NVMTL_AIR_COMPUTE_MAX_BINDINGS]; uint32_t n = 0u;
            for (NSNumber *key in _bufAt) {
                if (n >= NVMTL_AIR_COMPUTE_MAX_BINDINGS) break;
                NSArray *entry = _bufAt[key]; NVMTLBuffer *b = entry.count ? entry[0] : nil;
                NSUInteger off = entry.count > 1 ? [entry[1] unsignedIntegerValue] : 0u;
                if (!b || !b->_strictResource || off >= b->_strictMemLen) continue;
                nvmtl_native_resource_info bi;
                if (nvmtl_native_resource_get(b->_strictResource, &bi) != 0) continue;
                vas[n] = bi.gpu_va + off; handles[n++] = bi.handle;
            }
            nvmtl_submit_compute_dispatch_desc dd; memset(&dd, 0, sizeof dd);
            dd.grid[0] = (uint32_t)grid.width; dd.grid[1] = (uint32_t)grid.height; dd.grid[2] = (uint32_t)grid.depth;
            dd.threadgroup[0] = (uint32_t)tg.width; dd.threadgroup[1] = (uint32_t)tg.height; dd.threadgroup[2] = (uint32_t)tg.depth;
            dd.wave_size = 32u; dd.buffer_vas = vas; dd.buffer_bo_handles = handles; dd.buffer_count = n;
            if (nvmtl_submit_compute_dispatch(_cb->_strictSubmitBuffer, _ps->_strictSubmitPipeline, &dd) != (nvmtl_native_status)0)
                nvmtl_strict_enc_fail(_cb, @"strict native compute dispatch submission rejected");
        }
        return;
    }
    if (_ps && _ps->_sassKernel) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING];
        int ran = nvmtl_sass_dispatch(self, grid, tg, 0, !_ps->_sassOnly);
        if (ran) { if (ran > 0 && _cb->_stTwins.count) nvmtl_storage_twins_out(_cb); return; }
    }
    if (!_nvcIn && nvmtl_nvconv_try(self, grid, tg)) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING];
        return;
    }
    NVMTLComputePipelineState *selected = [self nvmtlSamplerPipeline];
    if (!selected) { nvlog("dispatch with no valid compute sampler pipeline"); return; }
    uint32_t l[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
    uint32_t t[3] = { (uint32_t)(grid.width * tg.width), (uint32_t)(grid.height * tg.height), (uint32_t)(grid.depth * tg.depth) };
    if (nvmtl_vk_tg_reject(l, t, _ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, selected->_p.lin)) return;
    nvmtl_zprobe_dispatch(_ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, t, l);
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_);
        nvtrace("DISPATCH %s | threads %ux%ux%u tg %ux%ux%u", (_ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL) ?: "-", t[0], t[1], t[2], l[0], l[1], l[2]);
        nvtrace("  BUFS%s", bufs_); }
    [self nvmtlE78Barrier:NO];
    if (nvmtl_vendor_dispatch_sass(selected, &_cb->_c, t, l) != 0) nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &selected->_p, t, l);
    if (_cb->_stTwins.count) nvmtl_storage_twins_out(_cb);
    if (nvmtl_vk_native_optin_process() && _cb) {
        nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
        if (rec) {
            uint32_t ng[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
            uint32_t nt[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
            (void)nvmtl_vk_native_rec_record_dispatch(rec, &selected->_p, ng, nt, _nativeBarrier);
            _nativeBarrier = NO;
        }
    }
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (!_ps || !_ps->_strictOnly || !_ps->_strictPipeline) {
            nvmtl_strict_enc_fail(_cb, @"strict compute dispatchThreads refused: no strict NVSC compute pipeline set");
            return;
        }
        uint32_t th[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
        uint32_t t[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
        char e[256]; e[0] = 0;
        const int rc = nvmtl_air_compute_capture_dispatch_threads(_cb->_strictCapture, th, t, e, sizeof e);
        if (rc != NVMTL_AIR_COMPUTE_OK)
            nvmtl_strict_enc_fail(_cb, [NSString stringWithFormat:@"strict compute dispatchThreads capture refused (%s): %s",
                                        nvmtl_air_compute_status_str(rc), e[0] ? e : "invalid dispatch"]);
        return;
    }
    if (_ps && _ps->_sassKernel) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING];
        int ran = nvmtl_sass_dispatch(self, threads, tg, 1, !_ps->_sassOnly);
        if (ran) { if (ran > 0 && _cb->_stTwins.count) nvmtl_storage_twins_out(_cb); return; }
    }
    NVMTLComputePipelineState *selected = [self nvmtlSamplerPipeline];
    if (!selected) { nvlog("dispatch with no valid compute sampler pipeline"); return; }
    uint32_t l[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
    uint32_t t[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
    if (nvmtl_vk_tg_reject(l, t, _ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, selected->_p.lin)) return;
    nvmtl_zprobe_dispatch(_ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, t, l);
    if (nvmtl_trace_on()) { char bufs_[600]; nvmtl_vk_trace_buffers(&_cb->_c, bufs_, sizeof bufs_);
        nvtrace("DISPATCH %s | threads %ux%ux%u tg %ux%ux%u", (_ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL) ?: "-", t[0], t[1], t[2], l[0], l[1], l[2]);
        nvtrace("  BUFS%s", bufs_); }
    [self nvmtlE78Barrier:NO];
    if (nvmtl_vendor_dispatch_sass(selected, &_cb->_c, t, l) != 0) nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &selected->_p, t, l);
    if (_cb->_stTwins.count) nvmtl_storage_twins_out(_cb);
    if (nvmtl_vk_native_optin_process() && _cb) {
        nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
        if (rec) {
            if (selected->_p.lin || !tg.width || !tg.height || !tg.depth ||
                (threads.width % tg.width) || (threads.height % tg.height) || (threads.depth % tg.depth)) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            } else {
                uint32_t ng[3] = { (uint32_t)(threads.width / tg.width), (uint32_t)(threads.height / tg.height),
                                   (uint32_t)(threads.depth / tg.depth) };
                uint32_t nt[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
                (void)nvmtl_vk_native_rec_record_dispatch(rec, &selected->_p, ng, nt, _nativeBarrier);
                _nativeBarrier = NO;
            }
        }
    }
}
- (void)setBufferOffset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        nvmtl_strict_enc_fail(_cb, @"strict AIR compute: setBufferOffset is not supported; call setBuffer:offset:atIndex:");
        return;
    }
    { NSArray *b = _bufAt[@(i)]; if (b) _bufAt[@(i)] = @[b[0], @(off)]; }
    if (nvmtl_vk_bind_buffer_offset(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, off))
        nvlog("compute setBufferOffset: nothing bound at index %lu", (unsigned long)i);
    NSArray *nb = _bufAt[@(i)];
    if (nb && nvmtl_vk_native_optin_process()) [self nvmtlNativeRecordBuffer:nb[0] offset:off atIndex:i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (len) nvmtl_strict_enc_fail(_cb, @"strict AIR compute: dynamic threadgroup memory is not supported");
        return;
    }
    if (nvmtl_vk_native_optin_process()) {
        if (nvmtl_vk_native_p2_optin_process() || nvmtl_vk_native_p3_optin_process()) {
            nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
            if (rec) nvmtl_vk_native_rec_note_tg_memory(rec, (uint32_t)i, (uint64_t)len);
        } else if (len) {
            [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING];
        }
    }
    if (!_tgLen) _tgLen = [NSMutableDictionary new];
    if (nvmtl_zprobe_on()) nvlog("ZENC tgMemory   idx %-3lu length %lu", (unsigned long)i, (unsigned long)len);
    NSUInteger was = [_tgLen[@(i).stringValue] unsignedIntegerValue];
    if (len) _tgLen[@(i).stringValue] = @(len);
    else     [_tgLen removeObjectForKey:@(i).stringValue];
    if (was != len) { _e78Key = nil; _e78VarSel = nil; }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        nvmtl_strict_enc_fail(_cb, @"strict AIR compute: indirect command buffers are not supported");
        return;
    }
    [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_INDIRECT];
    NVMTLIndirectCommandBuffer *b = (NVMTLIndirectCommandBuffer *)icb;
    if (!b) { nvlog("compute executeCommandsInBuffer: nil"); return; }
    NSUInteger n = 0;
    for (NSUInteger i = r.location; i < r.location + r.length && i < b->_cmds.count; i++) {
        NVMTLIndirectCommand *c = b->_cmds[i];
        if (!c->_armed || !c->_isCompute) continue;
        if (c->_cps) [self setComputePipelineState:c->_cps];
        for (NSArray *e in c->_kbufs) [self setBuffer:e[0] offset:[e[1] unsignedLongValue] atIndex:[e[2] unsignedLongValue]];
        [self dispatchThreadgroups:c->_grid threadsPerThreadgroup:c->_tg];
        n++;
    }
    nvlog("compute executeCommandsInBuffer: replayed %lu of %lu slot(s)", (unsigned long)n, (unsigned long)r.length);
}
- (void)setSamplerState:(id<MTLSamplerState>)ss atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (ss) nvmtl_strict_enc_fail(_cb, @"strict AIR compute: sampler bindings are not supported by the guarded subset");
        return;
    }
    if (nvmtl_vk_native_optin_process()) [self nvmtlNativeRecordSampler:ss lodMin:0.0f lodMax:0.0f hasLodClamp:NO atIndex:i];
    NVMTLSamplerState *ns = (NVMTLSamplerState *)ss;
    if (nvmtl_sass_tables_wanted()) {
        if (!_sassSamplers) _sassSamplers = [NSMutableDictionary new];
        if (ns) _sassSamplers[@(i)] = ns; else [_sassSamplers removeObjectForKey:@(i)];
    }
    if (!_samplers) _samplers = [NSMutableDictionary new];
    NSString *key = nvmtl_sampler_index_key(i);
    id was = _samplers[key], now = ns ? ns->_pixelState : nil;
    if (ns && ns->_pixelState) _samplers[key] = ns->_pixelState;
    else [_samplers removeObjectForKey:key];
    if (was != now && ![was isEqual:now]) { _e78Key = nil; _e78VarSel = nil; }
    nvmtl_retain_resource(_cb, ns);
    if (nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, ns ? &ns->_s : NULL)) nvlog("compute setSamplerState: bind FAILED");
}
- (void)setSamplerState:(id<MTLSamplerState>)ss lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        if (ss) nvmtl_strict_enc_fail(_cb, @"strict AIR compute: sampler bindings are not supported by the guarded subset");
        return;
    }
    [self setSamplerState:ss atIndex:i];
    if (nvmtl_vk_native_optin_process()) [self nvmtlNativeRecordSampler:ss lodMin:lo lodMax:hi hasLodClamp:YES atIndex:i];
    NVMTLSamplerState *ns = (NVMTLSamplerState *)ss;
    if (ns && i < 16) { const nvk_sampler *v = [ns nvmtlClampedLo:lo hi:hi]; if (v != &ns->_s) nvmtl_vk_bind_sampler(&_cb->_c, NVMTL_SET_VERTEX, (uint32_t)i, v); }
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) if (b[k]) [self setBuffer:b[k] offset:offs ? offs[k] : 0 atIndex:r.location + k];
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) if (t[k]) [self setTexture:t[k] atIndex:r.location + k];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])ss withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setSamplerState:ss[k] atIndex:r.location + k];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buf indirectBufferOffset:(NSUInteger)off
                         threadsPerThreadgroup:(MTLSize)tg {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) { nvmtl_strict_enc_fail(_cb, @"strict AIR compute encoder: operation after endEncoding is refused"); return; }
        nvmtl_strict_enc_fail(_cb, @"strict AIR compute: indirect dispatch is not supported");
        return;
    }
    NVMTLBuffer *nb = (NVMTLBuffer *)buf;
    if (!nb) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_INDIRECT];
        nvlog("dispatchThreadgroupsWithIndirectBuffer: nil");
        return;
    }
    nvmtl_retain_resource(_cb, nb);
    // a pipeline with only compiled machine code has no Vulkan pipeline to run an indirect dispatch on
    if (_ps && _ps->_sassOnly) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_INDIRECT];
        [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
            userInfo:@{ NSLocalizedDescriptionKey: @"Indirect dispatch is not available for this kernel" }]];
        return;
    }
    NVMTLComputePipelineState *selected = [self nvmtlSamplerPipeline];
    if (!selected) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_INDIRECT];
        nvlog("indirect dispatch with no valid compute sampler pipeline");
        return;
    }
    uint32_t l[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
    if (nvmtl_vk_tg_reject(l, NULL, _ps && _ps->_function ? _ps->_function->_fname.UTF8String : NULL, selected->_p.lin)) {
        [self nvmtlNativeIneligible:NVMTL_NATIVE_FALLBACK_INDIRECT];
        return;
    }
    [self nvmtlE78Barrier:YES];
    nvmtl_vk_cmd_dispatch_indirect_tg(&_cb->_c, &selected->_p, &nb->_b, off, l);
    if (_cb->_stTwins.count) nvmtl_storage_twins_out(_cb);
    if (nvmtl_vk_native_optin_process() && _cb) {
        /* P1 native indirect: the arguments buffer must be a P0 persistent VMID B zero-copy BO whose VMID B map
         * is live and whose 12-byte MTLDispatchThreadgroupsIndirectArguments fit at `off`. Anything else
         * (Private/Managed, non-plain, oversized, unmapped, unaligned, out of bounds) fails closed: the command
         * buffer latches reason INDIRECT and runs on RADV. The args are already coherent in VMID B because
         * -[MTLBuffer contents] writes that map (and nvmtl_vk_native_buf_acquire copies A->B at commit when a
         * RADV pass wrote last). */
        void *nbf = nb->_nativeBuf;
        const void *nhost = nbf ? nvmtl_vk_native_buf_host(nbf) : NULL;
        const uint64_t nva = nbf ? nvmtl_vk_native_buf_va(nbf) : 0;
        const uint32_t nh = nbf ? nvmtl_vk_native_buf_handle(nbf) : 0;
        const size_t nsize = nb->_b.size;
        const uint64_t base = nvmtl_vk_buffer_address(&nb->_b);
        const BOOL desc_ok = nbf && nhost && nva && nh && nsize &&
            off <= 0xFFFFFFFFull &&
            (off & (NVMTL_PM4_INDIRECT_ARGS_ALIGN - 1u)) == 0 &&
            off <= (NSUInteger)nsize &&
            (nsize - off) >= NVMTL_PM4_INDIRECT_ARGS_BYTES;
        nvmtl_drv_native_rec *rec = [self nvmtlNativeRec];
        if (rec) {
            if (!desc_ok) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
            } else {
                uint32_t nt[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
                (void)nvmtl_vk_native_rec_record_dispatch_indirect(rec, &selected->_p, nt, 1,
                        nbf, nhost, nva, (uint64_t)nsize, nh, base, (uint32_t)off);
            }
        }
        _nativeBarrier = NO;
    }
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { nvmtl_retain_resource(_cb, r); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i=0;i<n;i++) nvmtl_retain_resource(_cb,r[i]); }
- (void)useHeap:(id<MTLHeap>)h {}
- (void)sampleCountersInBuffer:(id)sb atSampleIndex:(NSUInteger)i withBarrier:(BOOL)b { nvmtl_sample_counter(_cb, sb, i, self, b); }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    if (_cb && _cb->_strictCapture) { _nativeBarrier = YES; return; }
    _nativeBarrier = YES;
    if (nvmtl_g79_on(NVMTL_G79_BAR)) { _g79Bar = YES; nvmtl_g79_count(G79C_BARLAZY); } else nvmtl_vk_cmd_barrier(&_cb->_c); }
- (void)updateFence:(id<MTLFence>)f {
    if (_cb && _cb->_strictCapture) return;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_fence_update((__bridge void *)_cb, (__bridge void *)f, 1, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT)
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
    }
}
- (void)waitForFence:(id<MTLFence>)f {
    if (_cb && _cb->_strictCapture) { _nativeBarrier = YES; return; }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_fence_wait((__bridge void *)_cb, (__bridge void *)f, 1, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
            return;
        }
    }
    _nativeBarrier = YES; nvmtl_vk_cmd_barrier(&_cb->_c);
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n {
    if (_cb && _cb->_strictCapture) { _nativeBarrier = YES; return; }
    _nativeBarrier = YES;
    if (nvmtl_g79_on(NVMTL_G79_BAR)) { _g79Bar = YES; nvmtl_g79_count(G79C_BARLAZY); } else nvmtl_vk_cmd_barrier(&_cb->_c); }
- (void)pushDebugGroup:(NSString *)g { nvtrace("GROUP %s", g.UTF8String ?: "?"); }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)sp {}
- (void)endEncoding {
    if (_cb && _cb->_strictCapture) {
        if (_strictEnded) return;
        _strictEnded = YES;
        _cb->_nEnd++;
        _bufAt = nil; _samplers = nil; _tgLen = nil; _e78Key = nil;
        return;
    }
    if (nvmtl_g79_on(NVMTL_G79_ENC)) {
        if (_e78NDisp) { _cb->_g79C2C = YES; if (_e78Loose || _g79Bar) _cb->_g79Owed = YES; }
        _e78Loose = NO; _g79Bar = NO;
    } else if (_e78Loose || _g79Bar) { nvmtl_vk_cmd_barrier(&_cb->_c); _e78Loose = NO; _g79Bar = NO; nvmtl_enc78_count(E78C_ENDFULL, 1); }
    nvmtl_g79_census();
    [_cb->_stTwins removeAllObjects];   // the next encoder copies each twin in again
    _cb->_nEnd++; nvmtl_enc78_census();
    // The command buffer holds every resource until the GPU is done; the encoder's own binding tables are dead after
    // this point, as in Apple's encoders. WAS: kept until dealloc, which MPS defers to the completion handler; by then
    // Espresso had recycled the objects they named and .cxx_destruct released freed memory (mediaanalysisd, issue #107).
    _bufAt = nil; _samplers = nil; _tgLen = nil; _e78Key = nil;
}
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { id<MTLDevice> d = _cb ? [_cb device] : nil; return d ? d : (id<MTLDevice>)gNVMTLMainDevice; }
@end

static NSUInteger nvmtl_texture_slice_count(NVMTLTexture *t) {
    MTLTextureType type = t.textureType;
    return type == MTLTextureTypeCube ? 6 : type == MTLTextureTypeCubeArray ? t.arrayLength * 6 : t.arrayLength;
}
typedef struct {
    NVMTLBuffer *back_buf;   /* _backBuf-backed texture (NULL for a _g2NativeBuf surface) */
    void        *native_buf; /* opaque VMID-B native_buf* for the blit record (may be NULL) */
    uint64_t     native_va;  /* base VMID-B VA of native_buf */
    uint64_t     buf_size;   /* backing buffer size in bytes */
    uint64_t     vmid_a;     /* RADV VMID A address (poison) or 0 for VMID-B-only G2 planes */
} nvmtl_blit_backing;

/* P3B + Wave 17 W17-NM1: fill a pure-C 2D linear texture blit descriptor for `NVMTLTexture`.
 * Accepts a direct linear buffer-backed texture (`_backBuf`) OR a plain linear 1x 2D G2 surface plane
 * (`_g2NativeBuf`, SW_LINEAR color attachment). Returns YES and fills `out_bk` when the texture is backed by a
 * linear VMID-B span; NO otherwise (populating `info` with exact fail-closed flags so the planner records the
 * exact fallback reason: !is_linear, non-2D, non-zero level/slice, or missing VA all fail closed). */
static BOOL nvmtl_blit_describe_tex2d(NVMTLTexture *t, nvmtl_blit_tex2d_info *info,
                                      uint32_t *out_vk_fmt, nvmtl_blit_backing *out_bk)
{
    if (out_bk) memset(out_bk, 0, sizeof *out_bk);
    memset(info, 0, sizeof *info);
    if (out_vk_fmt) *out_vk_fmt = 0u;
    if (!t || ![t isKindOfClass:[NVMTLTexture class]]) return NO;
    nvk_image *im = [t nvi];
    if (!im || !im->img) return NO;
    if (out_vk_fmt) *out_vk_fmt = im->fmt;
    info->width = im->w;
    info->height = im->h;
    info->bpp = im->bpp;
    info->mip_levels = im->mips ? im->mips : 1u;
    info->array_length = (uint32_t)nvmtl_texture_slice_count(t);
    info->sample_count = im->samples ? im->samples : 1u;
    info->is_2d = (t.textureType == MTLTextureType2D && im->mtl_type == (uint32_t)MTLTextureType2D &&
                   t->_tbView == NULL) ? 1 : 0;
    info->is_compressed = (im->bw > 1u || im->bh > 1u) ? 1 : 0;
    extern int nvmtl_depthfmt_public(MTLPixelFormat, uint32_t *, uint32_t *);
    uint32_t dv = 0u, da = 0u;
    info->is_depth_stencil = (t->_sampledDepthView != NULL || nvmtl_depthfmt_public(t->_fmt, &dv, &da) == 0) ? 1 : 0;
    info->format_supported = (!info->is_compressed && !info->is_depth_stencil && t->_fmt != MTLPixelFormatA8Unorm &&
                              nvmtl_gfx11_tex_format_from_vk(im->fmt) != NVMTL_GFX11_TEX_FMT_INVALID) ? 1 : 0;
    /* Direct linear buffer-backed texture (no IOSurface, no parent/view, no alias, no private bufCopy twin,
     * no swizzle, no sub-heap). Optimal-tiled device textures have `_backBuf == nil` and fail closed as TILED. */
    const BOOL plain_linear = (t->_surf == NULL && t->_parent == nil && t->_viewParent == nil &&
                               !t->_aliased && !t->_hasSwz && !t->_bufCopy &&
                               t->_heap == nil && t->_subHeap == nil &&
                               t->_baseLevel == 0u && t->_baseSlice == 0u);
    if (plain_linear && t->_backBuf != nil && t->_backBPR > 0u) {
        info->is_linear = 1;
        NVMTLBuffer *bb = t->_backBuf;
        info->base_offset = (uint64_t)t->_backOff;
        info->bytes_per_row = (uint32_t)t->_backBPR;
        info->buf_size = (uint64_t)bb->_b.size;
        if (bb->_nativeBuf && !bb->_shadow.map && !bb->_hostPtr) {
            info->gpu_va = nvmtl_vk_native_buf_va(bb->_nativeBuf);
        }
        if (out_bk) {
            out_bk->back_buf = bb;
            out_bk->native_buf = bb->_nativeBuf;
            out_bk->native_va = info->gpu_va;
            out_bk->buf_size = (uint64_t)bb->_b.size;
            out_bk->vmid_a = nvmtl_vk_buffer_address(&bb->_b);
        }
        return YES;
    }
    /* Wave 17 W17-NM1: plain linear 1x 2D _g2NativeBuf G2 surface plane (SW_LINEAR color attachment).
     * Fail closed for anything else (tiled/IOSurface/view/alias/swizzle/heap/mip/slice). */
    if (plain_linear && t->_backBuf == nil && t->_g2NativeBuf != NULL &&
        t->_g2NativeSize > 0ull && t->_g2NativePitch > 0u) {
        const uint64_t g2va = nvmtl_vk_native_buf_va(t->_g2NativeBuf);
        nvmtl_blit_tex2d_info gi;
        const nvmtl_blit_fallback_reason gr = nvmtl_blit_describe_g2_linear_tex2d(
            g2va, t->_g2NativeSize, t->_g2NativePitch,
            info->width, info->height, info->bpp,
            info->is_2d, 1, (uint32_t)t->_baseLevel, (uint32_t)t->_baseSlice,
            info->mip_levels, info->array_length, info->sample_count,
            info->is_compressed, info->is_depth_stencil, info->format_supported, &gi);
        *info = gi;
        if (gr != NVMTL_BLIT_FB_NONE) return NO;
        if (out_bk) {
            out_bk->native_buf = t->_g2NativeBuf;
            out_bk->native_va = g2va;
            out_bk->buf_size = t->_g2NativeSize;
            out_bk->vmid_a = 0ull; /* VMID-B-only plane: no RADV alias/poison */
        }
        return YES;
    }
    info->is_linear = 0;
    return NO;
}
static void nvmtl_blit_cb_mark_ineligible(NVMTLCommandBuffer *cb, nvmtl_blit_fallback_reason why)
{
    if (!cb || !nvmtl_vk_native_blit_optin_process()) return;
    if (!cb->_nativeBlitIneligible) {
        cb->_nativeBlitIneligible = YES;
        cb->_nativeBlitWhy = (why != NVMTL_BLIT_FB_NONE && why < NVMTL_BLIT_FB_REASON_COUNT)
            ? why : NVMTL_BLIT_FB_INELIGIBLE_OP;
    }
    /* Wave 14D (Item 257): an event-only blit record (created by encodeWaitForEvent:/encodeSignalEvent:
     * before a render/compute encoder) has no blit ops and can never submit; drop it so it does not
     * block the dedicated native render path or count a spurious blit fallback. */
    if (cb->_nativeBlit && cb->_nativeBlit->n_ops == 0u) {
        nvmtl_vk_native_blit_rec_free(cb->_nativeBlit);
        cb->_nativeBlit = NULL;
    } else if (cb->_nativeBlit) {
        nvmtl_vk_native_blit_rec_note_ineligible(cb->_nativeBlit, why);
    }
}
static void nvmtl_blit_cb_drop_event_only(NVMTLCommandBuffer *cb)
{
    /* Wave 17B (Item 269): render-first CB path. Drop a 0-op event-only blit record without latching the
     * blit record ineligible, so a later blit encoder on the same CB can still join the Wave 17 W17-NM1
     * mixed Render G2 -> MEC Blit chain (nvmtl_blit_cb_rec creates a fresh record). */
    if (!cb || !nvmtl_vk_native_blit_optin_process()) return;
    if (cb->_nativeBlit && nvmtl_blit_rec_event_only_drop(cb->_nativeBlit, 0)) {
        nvmtl_vk_native_blit_rec_free(cb->_nativeBlit);
        cb->_nativeBlit = NULL;
    }
}
static nvmtl_drv_blit_rec *nvmtl_blit_cb_rec(NVMTLCommandBuffer *cb)
{
    if (!cb || !nvmtl_vk_native_blit_optin_process()) return NULL;
    if (cb->_nativeBlitIneligible) return NULL;
    if (!cb->_nativeBlit) cb->_nativeBlit = nvmtl_vk_native_blit_rec_new();
    return cb->_nativeBlit;
}

/* ---- Wave 10 / W10-NM2: ObjC -> unified native bus Blit descriptor bridge ------------------------------- */

static int nvmtl_native_bus_blit_format_from_mtl(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatR8Unorm:            return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R8_UNORM;
    case MTLPixelFormatRG8Unorm:           return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RG8_UNORM;
    case MTLPixelFormatRGBA8Unorm:         return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA8_UNORM;
    case MTLPixelFormatRGBA8Unorm_sRGB:    return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA8_UNORM_SRGB;
    case MTLPixelFormatBGRA8Unorm:         return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BGRA8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB:    return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BGRA8_UNORM_SRGB;
    case MTLPixelFormatRGBA16Float:        return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA16_FLOAT;
    case MTLPixelFormatRGBA32Float:        return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA32_FLOAT;
    case MTLPixelFormatR32Uint:            return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R32_UINT;
    case MTLPixelFormatR32Float:           return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R32_FLOAT;
    case MTLPixelFormatDepth32Float:       return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_D32_FLOAT;
    case MTLPixelFormatBC1_RGBA:           return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC1_RGBA_UNORM;
    case MTLPixelFormatBC3_RGBA:           return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC3_RGBA_UNORM;
    case MTLPixelFormatBC7_RGBAUnorm:      return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC7_RGBA_UNORM;
    default:                               return NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_INVALID;
    }
}

static int nvmtl_native_bus_blit_tex_type_from_mtl(MTLTextureType type)
{
    switch (type) {
    case MTLTextureType2D:                 return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D;
    case MTLTextureType2DArray:            return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D_ARRAY;
    case MTLTextureTypeCube:
    case MTLTextureTypeCubeArray:          return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_CUBE;
    case MTLTextureType3D:                 return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_3D;
    case MTLTextureType2DMultisample:
    case MTLTextureType2DMultisampleArray: return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D_MS;
    default:                               return NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_INVALID;
    }
}

/* Conservative linear-level-slot byte requirement mirror (256B level alignment, same pitch for every level). */
static BOOL nvmtl_native_bus_tex_layout_fits(uint32_t bytes_per_row, uint32_t height,
                                             uint32_t mip_levels, uint32_t array_length,
                                             uint64_t size_bytes)
{
    if (!bytes_per_row || !height || !mip_levels || !array_length) return NO;
    uint64_t chain = 0;
    for (uint32_t k = 0; k < mip_levels; k++) {
        uint32_t h = height >> k;
        if (!h) h = 1;
        const uint64_t lsize = (uint64_t)bytes_per_row * (uint64_t)h;
        if (bytes_per_row && lsize / (uint64_t)bytes_per_row != (uint64_t)h) return NO;
        const uint64_t slot = (lsize + 255ull) & ~255ull;
        if (slot < lsize || chain > UINT64_MAX - slot) return NO;
        chain += slot;
    }
    if (array_length && chain > UINT64_MAX / (uint64_t)array_length) return NO;
    return chain * (uint64_t)array_length <= size_bytes;
}

static uint64_t nvmtl_native_bus_buffer_va(NVMTLBuffer *b, uint64_t *out_size)
{
    if (out_size) *out_size = 0ull;
    if (!b || !b->_nativeBuf || b->_shadow.map || b->_hostPtr) return 0ull;
    const uint64_t va = nvmtl_vk_native_buf_va(b->_nativeBuf);
    if (!va || b->_b.size == 0u) return 0ull;
    if (out_size) *out_size = (uint64_t)b->_b.size;
    return va;
}

/* Fill a plain-C native-bus blit texture descriptor when `t` is backed by a persistent VMID-B span:
 *   - a direct linear buffer-backed texture (root or identity alias), or
 *   - a host-backed linear IOSurface texture (CAMetalLayer drawable or IOSurface offscreen render target),
 *     resolved through the selector-23 VMID-B import cache and pinned on `cb` until completion.
 * Anything else (view/alias with its own view, swizzle, private copy, tiled image, no native BO,
 * insufficient linear span) returns NO so the caller can fail closed to RADV (or strict-reject). */
static BOOL nvmtl_native_bus_describe_texture(NVMTLCommandBuffer *cb, NVMTLTexture *t,
                                              nvmtl_native_bus_objc_blit_texture *out)
{
    if (!out) return NO;
    memset(out, 0, sizeof(*out));
    if (!t || ![t isKindOfClass:[NVMTLTexture class]]) return NO;
    if (t->_viewParent || t->_aliased || t->_hasSwz || t->_bufCopy || t->_tbView ||
        t->_heap || t->_subHeap || t->_baseLevel != 0u || t->_baseSlice != 0u) return NO;
    NVMTLTexture *root = t->_parent ? t->_parent : t;
    if (t != root && (t->_ownView || t->_ownStorageView)) return NO;
    nvk_image *im = [t nvi];
    if (!im || !im->img) return NO;
    const uint32_t w = (uint32_t)[t width], h = (uint32_t)[t height];
    const uint32_t depth = (uint32_t)(t.depth ? t.depth : 1u);
    uint32_t array = (uint32_t)nvmtl_texture_slice_count(t);
    if (!array) array = 1u;
    uint32_t mips = (uint32_t)t.mipmapLevelCount;
    if (!mips) mips = 1u;
    uint32_t samples = (uint32_t)t.sampleCount;
    if (!samples) samples = 1u;
    if (!w || !h) return NO;
    const int type = nvmtl_native_bus_blit_tex_type_from_mtl(t.textureType);
    if (type == NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_INVALID) return NO;
    const int fmt = nvmtl_native_bus_blit_format_from_mtl(t->_fmt);
    if (fmt == NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_INVALID) return NO;

    uint64_t gpu = 0ull, size = 0ull;
    uint32_t bpr = 0u;
    uint32_t tex_flags = 0u;
    uint32_t plane = 0u, surface_id = 0u;
    NVMTLBuffer *bb = root->_backBuf;
    if (bb && bb->_nativeBuf && !bb->_shadow.map && !bb->_hostPtr) {
        if (bb->_b.size <= root->_backOff || root->_backBPR == 0u) return NO;
        size = (uint64_t)(bb->_b.size - root->_backOff);
        bpr = (uint32_t)root->_backBPR;
        if (!nvmtl_native_bus_tex_layout_fits(bpr, h, mips, array, size)) return NO;
        gpu = nvmtl_vk_native_buf_va(bb->_nativeBuf) + (uint64_t)root->_backOff;
        if (!gpu) return NO;
        if (root->_surf) {
            tex_flags |= NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_IOSURFACE;
            plane = (uint32_t)root->_plane;
            surface_id = (uint32_t)IOSurfaceGetID(root->_surf);
        }
    } else if (root->_backBuf == nil && root->_g2NativeBuf && root->_g2NativeSize > 0ull &&
               root->_g2NativePitch > 0u) {
        /* Wave 17 W17-NM1: plain linear 1x 2D G2 surface plane (_g2NativeBuf SW_LINEAR color attachment).
         * Fail closed unless the plane is a linear 2D span that fits the requested layout. */
        if (t.textureType != MTLTextureType2D || mips != 1u || array != 1u || samples != 1u) return NO;
        if (root->_surf || root->_parent || root->_viewParent) return NO;
        bpr = root->_g2NativePitch;
        size = root->_g2NativeSize;
        if (!nvmtl_native_bus_tex_layout_fits(bpr, h, mips, array, size)) return NO;
        gpu = nvmtl_vk_native_buf_va(root->_g2NativeBuf);
        if (!gpu) return NO;
    } else if (root->_surf && root->_hostOn) {
        surface_id = (uint32_t)IOSurfaceGetID(root->_surf);
        if (!surface_id) return NO;
        gpu = nvmtl_bus_iosurf_vmidb_pin(cb, t);
        if (!gpu) return NO;
        bpr = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(root->_surf, root->_plane);
        if (bpr == 0u) bpr = (uint32_t)IOSurfaceGetBytesPerRow(root->_surf);
        size = (uint64_t)IOSurfaceGetAllocSize(root->_surf);
        if (!bpr || !size) return NO;
        if (!nvmtl_native_bus_tex_layout_fits(bpr, h, mips, array, size)) return NO;
        tex_flags |= NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_IOSURFACE;
        plane = (uint32_t)root->_plane;
    } else {
        return NO;
    }
    out->gpu_va = gpu;
    out->size_bytes = size;
    out->width = w;
    out->height = h;
    out->depth = depth;
    out->array_length = array;
    out->mip_levels = mips;
    out->sample_count = samples;
    out->sw_mode = NVMTL_NATIVE_BUS_OBJC_BLIT_SW_MODE_LINEAR;
    out->bytes_per_row = bpr;
    out->bytes_per_image = 0u;
    out->format = fmt;
    out->type = type;
    out->flags = tex_flags;
    out->plane = plane;
    out->surface_id = surface_id;
    return YES;
}

/* Gate + poison helper: a PASSTHROUGH from an encode means the same command buffer did RADV-only work, so a
 * later TAKEOVER commit must fall back to the untouched RADV recording. */
static void nvmtl_native_bus_note_gate(NVMTLCommandBuffer *cb, nvmtl_native_bus_objc_gate gate,
                                       nvmtl_native_bus_objc_entry entry, const char *op,
                                       const nvmtl_native_bus_objc_decision *dec)
{
    if (!cb || gate != NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH) return;
    nvmtl_native_bus_objc_mark_unsupported((__bridge void *)cb, op);
    (void)entry; (void)dec;
}

static void nvmtl_strict_blit_error(NVMTLCommandBuffer *cb, NSString *operation) {
    [cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
        code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey: operation}]];
}

typedef struct {
    nvmtl_native_blit_texture texture;
    uint64_t handle;
    uint32_t firstPlane;
} nvmtl_strict_blit_region;

static BOOL nvmtl_strict_blit_texture_region(id<MTLTexture> texture, NSUInteger slice, NSUInteger level,
        MTLOrigin origin, MTLSize size, nvmtl_strict_blit_region *out) {
    if (![(id)texture isKindOfClass:[NVMTLTexture class]] || level != 0 ||
        !size.width || !size.height || !size.depth) return NO;
    NVMTLTexture *t = (NVMTLTexture *)texture;
    nvmtl_native_resource_info ri;
    if (!t->_strictResource || !t->_strictPitch || t->_parent || t->_fbo ||
        t->_i.samples != 1u || t->_i.mips != 1u ||
        nvmtl_native_resource_get(t->_strictResource, &ri) != 0 || !ri.handle || !ri.gpu_va) return NO;
    const nvmtl_native_blit_format format = nvmtl_strict_blit_format(t->_fmt);
    const uint32_t w = t->_i.w, h = t->_i.h, layers = t->_i.layers;
    if (format == NVMTL_NBLIT_FMT_INVALID ||
        origin.x >= w || size.width > w - origin.x || origin.y >= h || size.height > h - origin.y) return NO;
    const BOOL volume = t->_i.mtl_type == MTLTextureType3D;
    if (volume ? (slice || origin.z >= layers || size.depth > layers - origin.z)
               : (slice >= layers || origin.z || size.depth != 1u)) return NO;

    /* A linear volume has the same plane layout as a linear array. */
    const uint64_t planeBytes = (uint64_t)t->_strictPitch * h;
    if (planeBytes > UINT32_MAX || planeBytes > ri.size / layers ||
        (t->_surf ? (t->_plane != 0u || layers != 1u) : t->_strictSlicePitch != planeBytes)) return NO;
    *out = (nvmtl_strict_blit_region){
        .texture = { .gpu_va = ri.gpu_va, .size_bytes = planeBytes * layers,
            .format = format, .width = w, .height = h, .depth = 1u, .array_length = layers,
            .mip_levels = 1u, .sample_count = 1u, .bytes_per_row = t->_strictPitch,
            .bytes_per_image = (uint32_t)planeBytes, .sw_mode = NVMTL_NBLIT_SW_MODE_LINEAR,
            .type = layers > 1u ? NVMTL_NBLIT_TEX_TYPE_2D_ARRAY : NVMTL_NBLIT_TEX_TYPE_2D,
            .flags = t->_surf ? NVMTL_BLIT_TEX_IOSURFACE : 0u,
            .surface_id = t->_surf ? IOSurfaceGetID(t->_surf) : 0u },
        .handle = ri.handle, .firstPlane = (uint32_t)(volume ? origin.z : slice)
    };
    return YES;
}

static uint32_t nvmtl_strict_blit_rows(uint32_t width, nvmtl_native_blit_format format) {
    const uint32_t bytes = width * nvmtl_nblit_format_info(format)->bytes_per_block;
    const uint32_t packets = 1u + (bytes - 1u) / NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES;
    return (NVMTL_SUBMIT_TEXTURE_BLIT_IB_DWORDS - 2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
           (packets * NVMTL_NBLIT_DMA_DATA_DWORDS);
}

static BOOL nvmtl_strict_blit_buffer_texture(nvmtl_submit_command_buffer *cb, id<MTLBuffer> buffer,
        NSUInteger offset, NSUInteger row, NSUInteger image, id<MTLTexture> texture,
        NSUInteger slice, NSUInteger level, MTLOrigin origin, MTLSize size, BOOL upload) {
    nvmtl_strict_blit_region t;
    if (![(id)buffer isKindOfClass:[NVMTLBuffer class]] ||
        !nvmtl_strict_blit_texture_region(texture, slice, level, origin, size, &t)) return NO;
    NVMTLBuffer *b = (NVMTLBuffer *)buffer;
    nvmtl_native_resource_info info;
    const uint64_t length = b.length;
    if (!b->_strictResource || nvmtl_native_resource_get(b->_strictResource, &info) != 0 ||
        !info.handle || !info.gpu_va || length > info.size || offset > length) return NO;
    const nvmtl_submit_resource buf = { .handle = info.handle, .gpu_va = info.gpu_va, .size = length };
    const uint32_t bpp = nvmtl_nblit_format_info(t.texture.format)->bytes_per_block;
    const uint64_t rowBytes = size.width * bpp;
    if (!row && (texture.textureType == MTLTextureType1D || texture.textureType == MTLTextureType1DArray))
        row = rowBytes;
    uint64_t span, lastPlane;
    if (row < rowBytes || row % bpp || offset % bpp ||
        __builtin_mul_overflow(row, size.height - 1u, &span) || __builtin_add_overflow(span, rowBytes, &span) ||
        (image && (image < span || image % bpp)) || (size.depth > 1u && !image) ||
        __builtin_mul_overflow(image, size.depth - 1u, &lastPlane) ||
        lastPlane > length - offset || span > length - offset - lastPlane) return NO;
    const uint32_t batch = nvmtl_strict_blit_rows((uint32_t)size.width, t.texture.format);
    for (uint32_t z = 0; z < size.depth; z++) {
        for (uint32_t y = 0; y < size.height; y += batch) {
            const uint32_t rows = (uint32_t)MIN(size.height - y, batch);
            const uint64_t at = offset + z * image + y * row;
            const uint32_t plane = t.firstPlane + z;
            const uint32_t ty = (uint32_t)(origin.y + y);
            const nvmtl_native_status status = upload
                ? nvmtl_submit_blit_copy_buffer_to_texture(cb, &buf, at, row, 0u, &t.texture, t.handle,
                    plane, 0u, (uint32_t)origin.x, ty, 0u, (uint32_t)size.width, rows, 1u)
                : nvmtl_submit_blit_copy_texture_to_buffer(cb, &t.texture, t.handle,
                    plane, 0u, (uint32_t)origin.x, ty, 0u, (uint32_t)size.width, rows, 1u, &buf, at, row, 0u);
            if (status) return NO;
        }
    }
    return YES;
}

@implementation NVMTLBlitCommandEncoder
- (unsigned long long)globalTraceObjectID { return nvmtl_global_trace_id(self); }
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst
     destinationOffset:(NSUInteger)dof size:(NSUInteger)size {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLBuffer *sb = (NVMTLBuffer *)src, *db = (NVMTLBuffer *)dst;
        const BOOL snative = sb && sb->_nativeBuf && !sb->_shadow.map && !sb->_hostPtr;
        const BOOL dnative = db && db->_nativeBuf && !db->_shadow.map && !db->_hostPtr;
        if (!snative || !dnative) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, sb != nil && db != nil, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.copy", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_copy((__bridge void *)_cb,
                nvmtl_vk_native_buf_va(sb->_nativeBuf), (uint64_t)sb->_b.size, (uint64_t)so,
                nvmtl_vk_native_buf_va(db->_nativeBuf), (uint64_t)db->_b.size, (uint64_t)dof,
                (uint64_t)size, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.copy", &dec);
        }
    }
    NVMTLBuffer *s = (NVMTLBuffer *)src, *d = (NVMTLBuffer *)dst;
    if (!s || !d) { nvlog("blit copyFromBuffer: nil"); return; }
    if (_cb->_strictSubmitBuffer && s->_strictResource && d->_strictResource) {
        nvmtl_retain_resource(_cb, s);
        nvmtl_retain_resource(_cb, d);
        nvmtl_native_resource_info si, di;
        if (nvmtl_native_resource_get(s->_strictResource, &si) == 0 && nvmtl_native_resource_get(d->_strictResource, &di) == 0) {
            nvmtl_native_status rs = nvmtl_submit_blit_copy(_cb->_strictSubmitBuffer,
                &(nvmtl_submit_resource){si.handle, si.gpu_va, si.size, si.cpu_ptr}, so,
                &(nvmtl_submit_resource){di.handle, di.gpu_va, di.size, di.cpu_ptr}, dof, size);
            if (rs != (nvmtl_native_status)0) [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native blit copy rejected"}]];
        }
        return;
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:s];
    [_cb->_resources addObject:d];
    /* Wave 18C W18C-NM3 (Item 273): blit copy reads src and writes dst. */
    if (s->_nativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, s->_nativeBuf);
    if (d->_nativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, d->_nativeBuf);
    if (nvmtl_vk_cmd_copy_buffer(&_cb->_c, &s->_b, so, &d->_b, dof, size)) nvlog("blit copyFromBuffer: FAILED");
    if (nvmtl_vk_native_blit_optin_process()) {
        nvmtl_drv_blit_rec *rec = nvmtl_blit_cb_rec(_cb);
        if (rec) {
            void *snb = (!s->_shadow.map && !s->_hostPtr) ? s->_nativeBuf : NULL;
            void *dnb = (!d->_shadow.map && !d->_hostPtr) ? d->_nativeBuf : NULL;
            const uint64_t sva = snb ? nvmtl_vk_native_buf_va(snb) : 0u;
            const uint64_t dva = dnb ? nvmtl_vk_native_buf_va(dnb) : 0u;
            (void)nvmtl_vk_native_blit_rec_add_copy_buf(
                rec, snb, sva, (uint64_t)s->_b.size, nvmtl_vk_buffer_address(&s->_b), (uint64_t)so,
                dnb, dva, (uint64_t)d->_b.size, nvmtl_vk_buffer_address(&d->_b), (uint64_t)dof, (uint64_t)size);
            if (!rec->candidate) nvmtl_blit_cb_mark_ineligible(_cb, rec->why);
        }
    }
}
- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)value {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLBuffer *fb = (NVMTLBuffer *)buf;
        const BOOL fnative = fb && fb->_nativeBuf && !fb->_shadow.map && !fb->_hostPtr;
        if (!fnative) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, fb != nil, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.fill", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_fill((__bridge void *)_cb,
                nvmtl_vk_native_buf_va(fb->_nativeBuf), (uint64_t)fb->_b.size,
                (uint64_t)range.location, (uint64_t)range.length, (uint8_t)value, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.fill", &dec);
        }
    }
    NVMTLBuffer *b = (NVMTLBuffer *)buf;
    if (!b) { nvlog("blit fillBuffer: nil buffer"); return; }
    if (_cb->_strictSubmitBuffer && b->_strictResource) {
        nvmtl_retain_resource(_cb, b);
        nvmtl_native_resource_info bi;
        if (nvmtl_native_resource_get(b->_strictResource, &bi) == 0) {
            nvmtl_native_status rs = nvmtl_submit_blit_fill(_cb->_strictSubmitBuffer,
                &(nvmtl_submit_resource){bi.handle, bi.gpu_va, bi.size, bi.cpu_ptr},
                (uint64_t)range.location, (uint64_t)range.length, value);
            if (rs != (nvmtl_native_status)0) [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native blit fill rejected"}]];
        }
        return;
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:b];
    /* Wave 18C W18C-NM3 (Item 273): fillBuffer writes the destination buffer plane. */
    if (b->_nativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, b->_nativeBuf);
    nvmtl_blit_fill_plan fplan;
    if (nvmtl_blit_plan_unaligned_fill((uint64_t)b->_b.size, (uint64_t)range.location, (uint64_t)range.length, &fplan) != 0) {
        nvlog("blit fillBuffer: out-of-bounds range (%lu, %lu) for size %zu",
              (unsigned long)range.location, (unsigned long)range.length, b->_b.size);
    } else if (!fplan.needs_staging) {
        if (fplan.mid_len > 0u &&
            nvmtl_vk_cmd_fill_buffer(&_cb->_c, &b->_b, (size_t)fplan.mid_off, (size_t)fplan.mid_len, value))
            nvlog("blit fillBuffer: FAILED");
    } else {
        /* Vulkan vkCmdFillBuffer requires 4-byte aligned dstOffset and size, whereas Metal
         * fillBuffer:range:value: permits arbitrary byte offsets and lengths. Decompose into:
         *   - staged vkCmdCopyBuffer for the unaligned head (<= 6 B) and/or tail (<= 3 B), plus
         *   - vkCmdFillBuffer for the 4-byte aligned middle interior.
         * Recording via GPU copy/fill commands preserves strict queue ordering and works identically
         * for Shared, Managed, and Private buffers without CPU/GPU coherency races. */
        const size_t st_len = (size_t)(fplan.head_len > fplan.tail_len ? fplan.head_len : fplan.tail_len);
        size_t roff = 0;
        NVMTLBuffer *sb = nvmtl_bytes_ring(_cb, st_len, &roff);
        const BOOL ring = (sb != nil);
        if (!ring) {
            sb = [NVMTLBuffer new];
            if (nvmtl_vk_buffer_create(st_len < 16u ? 16u : st_len, 1, &sb->_b) || !sb->_b.map) {
                nvlog("blit fillBuffer: unaligned staging buffer create FAILED");
                sb = nil;
            } else {
                if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
                [_cb->_scratch addObject:sb];
            }
        }
        if (sb && sb->_b.map) {
            memset((uint8_t *)sb->_b.map + roff, value, st_len);
            if (fplan.head_len > 0u &&
                nvmtl_vk_cmd_copy_buffer(&_cb->_c, &sb->_b, roff, &b->_b, (size_t)fplan.head_off, (size_t)fplan.head_len))
                nvlog("blit fillBuffer: unaligned head copy FAILED");
            if (fplan.mid_len > 0u &&
                nvmtl_vk_cmd_fill_buffer(&_cb->_c, &b->_b, (size_t)fplan.mid_off, (size_t)fplan.mid_len, value))
                nvlog("blit fillBuffer: aligned middle fill FAILED");
            if (fplan.tail_len > 0u &&
                nvmtl_vk_cmd_copy_buffer(&_cb->_c, &sb->_b, roff, &b->_b, (size_t)fplan.tail_off, (size_t)fplan.tail_len))
                nvlog("blit fillBuffer: unaligned tail copy FAILED");
        }
    }
    if (nvmtl_vk_native_blit_optin_process()) {
        nvmtl_drv_blit_rec *rec = nvmtl_blit_cb_rec(_cb);
        if (rec) {
            void *bnb = (!b->_shadow.map && !b->_hostPtr) ? b->_nativeBuf : NULL;
            const uint64_t bva = bnb ? nvmtl_vk_native_buf_va(bnb) : 0u;
            (void)nvmtl_vk_native_blit_rec_add_fill_buf(
                rec, bnb, bva, (uint64_t)b->_b.size, nvmtl_vk_buffer_address(&b->_b),
                (uint64_t)range.location, (uint64_t)range.length, value);
            if (!rec->candidate) nvmtl_blit_cb_mark_ineligible(_cb, rec->why);
        }
    }
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dof {
    if (_cb && _cb->_strictSubmitBuffer) {
        nvmtl_strict_blit_region s, d;
        if (!nvmtl_strict_blit_texture_region(src, ss, sl, so, size, &s) ||
            !nvmtl_strict_blit_texture_region(dst, ds, dl, dof, size, &d) ||
            s.texture.format != d.texture.format ||
            (s.texture.gpu_va == d.texture.gpu_va &&
             s.firstPlane < d.firstPlane + size.depth && d.firstPlane < s.firstPlane + size.depth &&
             so.x < dof.x + size.width && dof.x < so.x + size.width &&
             so.y < dof.y + size.height && dof.y < so.y + size.height)) {
            nvmtl_strict_blit_error(_cb, @"strict native texture blit rejected: invalid or overlapping regions");
            return;
        }
        const uint32_t batch = nvmtl_strict_blit_rows((uint32_t)size.width, s.texture.format);
        nvmtl_retain_resource(_cb, src);
        nvmtl_retain_resource(_cb, dst);
        for (uint32_t z = 0; z < size.depth; z++) {
            for (uint32_t y = 0; y < size.height; y += batch) {
                const uint32_t rows = (uint32_t)MIN(size.height - y, batch);
                if (nvmtl_submit_blit_copy_texture(_cb->_strictSubmitBuffer,
                    &s.texture, s.firstPlane + z, 0u, (uint32_t)so.x, (uint32_t)(so.y + y), 0u, s.handle,
                    &d.texture, d.firstPlane + z, 0u, (uint32_t)dof.x, (uint32_t)(dof.y + y), 0u,
                    (uint32_t)size.width, rows, 1u, d.handle)) {
                    nvmtl_strict_blit_error(_cb, @"strict native texture blit rejected by submission planner");
                    return;
                }
            }
        }
        return;
    }
    NVMTLTexture *s = (NVMTLTexture *)src, *d = (NVMTLTexture *)dst;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) && _cb) {
        nvmtl_native_bus_objc_decision dec;
        nvmtl_native_bus_objc_blit_texture st, dt;
        const BOOL sok = nvmtl_native_bus_describe_texture(_cb, s, &st);
        const BOOL dok = nvmtl_native_bus_describe_texture(_cb, d, &dt);
        if (!s || !d) {
            if (nvmtl_native_bus_objc_gate_blit(0, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, &dec) ==
                NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
        } else if (!sok || !dok) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.t2t", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_t2t((__bridge void *)_cb,
                &st, (uint32_t)(ss + s->_baseSlice), (uint32_t)(sl + s->_baseLevel),
                (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                &dt, (uint32_t)(ds + d->_baseSlice), (uint32_t)(dl + d->_baseLevel),
                (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)dof.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1), &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.t2t", &dec);
        }
    }
    if (d && dl + d->_baseLevel > 0) (d->_parent ?: d)->_mipsWritten = YES;
    if (!s || !d) { nvlog("blit copyFromTexture: nil"); return; }
    if (sl >= s.mipmapLevelCount || dl >= d.mipmapLevelCount || ss >= nvmtl_texture_slice_count(s) || ds >= nvmtl_texture_slice_count(d)) {
        nvlog("blit copyFromTexture: subresource outside view"); return;
    }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:s];
    [_cb->_resources addObject:d];
    /* Wave 18C W18C-NM3 (Item 273): blit source is read; destination (and resolve) is written. */
    {
        NVMTLTexture *sr = s->_parent ? s->_parent : s;
        NVMTLTexture *dr = d->_parent ? d->_parent : d;
        if (sr->_g2NativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, sr->_g2NativeBuf);
        if (sr->_g2StencilNativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, sr->_g2StencilNativeBuf);
        if (dr->_g2NativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, dr->_g2NativeBuf);
        if (dr->_g2StencilNativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, dr->_g2StencilNativeBuf);
    }
    { int was = nvtrace_scope([d nvi]->w, [d nvi]->h);
      nvtrace("BLIT tex %ux%u surf %u (%lu,%lu %lux%lu) -> tex %ux%u surf %u (%lu,%lu)", [s nvi]->w, [s nvi]->h, nvmtl_surf_id(s), (unsigned long)so.x,
          (unsigned long)so.y, (unsigned long)size.width, (unsigned long)size.height, [d nvi]->w, [d nvi]->h, nvmtl_surf_id(d), (unsigned long)dof.x, (unsigned long)dof.y);
      g_trace_mute = was; }
    nvmtl_surface_in_for_cb(_cb, s);
    const BOOL overwrite = [s nvi] != [d nvi] && (!s->_surf || !d->_surf || IOSurfaceGetID(s->_surf) != IOSurfaceGetID(d->_surf))
        && nvmtl_surface_full_overwrite(d, (MTLRegion){dof, size}, dl, ds);
    if (!overwrite) nvmtl_surface_in_for_cb(_cb, d);
    nvmtl_surf_dirty(_cb, d);
    if (nvmtl_vk_cmd_copy_image_sub3(&_cb->_c, [s nvi], (uint32_t)sl + s->_baseLevel, (uint32_t)ss + s->_baseSlice, (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                                [d nvi], (uint32_t)dl + d->_baseLevel, (uint32_t)ds + d->_baseSlice, (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)dof.z,
                                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1)))
        nvlog("blit copyFromTexture: FAILED");
    else if (overwrite) nvmtl_surface_overwrite_recorded(_cb, d);
    if (nvmtl_vk_native_blit_optin_process()) {
        nvmtl_drv_blit_rec *rec = nvmtl_blit_cb_rec(_cb);
        if (rec) {
            nvmtl_blit_tex2d_info si, di; uint32_t svk = 0u, dvk = 0u;
            nvmtl_blit_backing sbk, dbk;
            const BOOL sok = nvmtl_blit_describe_tex2d(s, &si, &svk, &sbk);
            const BOOL dok = nvmtl_blit_describe_tex2d(d, &di, &dvk, &dbk);
            nvmtl_blit_2d_span span;
            const nvmtl_blit_fallback_reason r = nvmtl_blit_plan_tex2d_to_tex2d(
                &si, (uint32_t)ss, (uint32_t)sl, (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1),
                &di, (uint32_t)ds, (uint32_t)dl, (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)dof.z,
                (svk == dvk && s->_fmt == d->_fmt) ? 1 : 0, &span);
            if (r != NVMTL_BLIT_FB_NONE || !sok || !dok || !sbk.native_buf || !dbk.native_buf) {
                nvmtl_blit_cb_mark_ineligible(_cb, r != NVMTL_BLIT_FB_NONE ? r : NVMTL_BLIT_FB_TILED);
            } else {
                (void)nvmtl_vk_native_blit_rec_add_span2d(
                    rec, NVMTL_DRV_BLIT_TEX_TO_TEX,
                    sbk.native_buf, sbk.buf_size, sbk.vmid_a,
                    dbk.native_buf, dbk.buf_size, dbk.vmid_a, &span);
                if (!rec->candidate) nvmtl_blit_cb_mark_ineligible(_cb, rec->why);
            }
        }
    }
}
- (void)sampleCountersInBuffer:(id)sb atSampleIndex:(NSUInteger)i withBarrier:(BOOL)b {
    nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_INELIGIBLE_OP);
    nvmtl_sample_counter(_cb, sb, i, self, b);
}
- (void)resolveCounters:(id)sb inRange:(NSRange)r destinationBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)off {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        NVMTLCounterSampleBuffer *sbp = [sb isKindOfClass:[NVMTLCounterSampleBuffer class]] ? (NVMTLCounterSampleBuffer *)sb : nil;
        const nvmtl_native_bus_objc_gate qg = nvmtl_native_bus_objc_encode_query_resolve(
            (__bridge void *)sb, sbp ? (uint64_t)sbp->_count : 0ull,
            (uint64_t)r.location, (uint64_t)r.length, &dec);
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: resolveCounters: fail-closed reject (entry query)");
            nvmtl_counter_recording_failed(_cb);
            return;
        }
        if (qg == NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH)
            nvmtl_native_bus_objc_mark_unsupported((__bridge void *)_cb, "query.resolve");
    }
    nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_INELIGIBLE_OP);
    NVMTLBuffer *b = (NVMTLBuffer *)dst;
    if (!b || !r.length) { nvlog("resolveCounters: no destination buffer or empty range"); nvmtl_counter_recording_failed(_cb); return; }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:b];
    NVMTLCounterSampleBuffer *s = [sb isKindOfClass:[NVMTLCounterSampleBuffer class]] ? sb : nil;
    if (!s || r.location > s->_count || r.length > s->_count - r.location) {
        nvlog("resolveCounters: %s, range %lu+%lu of %lu samples - not resolved", s ? "range outside the buffer" : "not a sample buffer this device made",
              (unsigned long)r.location, (unsigned long)r.length, s ? (unsigned long)s->_count : 0ul);
        nvmtl_counter_recording_failed(_cb); return;
    }
    [_cb->_resources addObject:s];
    if (nvmtl_vk_cmd_ts_resolve(&_cb->_c, s->_pool, (uint32_t)r.location, (uint32_t)r.length, &b->_b, off))
        nvmtl_counter_recording_failed(_cb);
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)tex {
    nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_INELIGIBLE_OP);
    NVMTLTexture *t = (NVMTLTexture *)tex;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) && _cb) {
        nvmtl_native_bus_objc_decision dec;
        nvmtl_native_bus_objc_blit_texture tt;
        const BOOL tok = nvmtl_native_bus_describe_texture(_cb, t, &tt);
        if (!t) {
            if (nvmtl_native_bus_objc_gate_blit(0, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, &dec) ==
                NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
        } else if (!tok) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.mipmap", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_gen_mipmaps(
                (__bridge void *)_cb, &tt, 0u, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.mipmap", &dec);
        }
    }
    if (!t) { nvlog("generateMipmapsForTexture: nil"); return; }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:t];
    /* Wave 18C W18C-NM3 (Item 273): mipmap generation writes the destination texture plane. */
    { NVMTLTexture *tr = t->_parent ? t->_parent : t;
      if (tr->_g2NativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, tr->_g2NativeBuf);
      if (tr->_g2StencilNativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, tr->_g2StencilNativeBuf); }
    { int was = nvtrace_scope([t nvi]->w, [t nvi]->h); nvtrace("MIPS tex %ux%u surf %u", [t nvi]->w, [t nvi]->h, nvmtl_surf_id(t)); g_trace_mute = was; }
    (t->_parent ?: t)->_mipsWritten = YES;
    nvmtl_surface_in_for_cb(_cb, t); nvmtl_surf_dirty(_cb, t);
    if (nvmtl_vk_cmd_image_gen_mipmaps(&_cb->_c, [t nvi])) nvlog("generateMipmapsForTexture: FAILED");
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)nslices levelCount:(NSUInteger)nlevels {
    if (_cb && _cb->_strictSubmitBuffer) {
        if (![(id)src isKindOfClass:[NVMTLTexture class]] || ![(id)dst isKindOfClass:[NVMTLTexture class]] ||
            sl != 0 || dl != 0 || nlevels != 1u || !nslices ||
            ss >= src.arrayLength || nslices > src.arrayLength - ss ||
            ds >= dst.arrayLength || nslices > dst.arrayLength - ds) {
            nvmtl_strict_blit_error(_cb, @"strict native texture blit rejected: invalid subresources");
            return;
        }
        if (src == dst && ss < ds + nslices && ds < ss + nslices) {
            nvmtl_strict_blit_error(_cb, @"strict native texture blit rejected: overlapping slices");
            return;
        }
        for (NSUInteger k = 0; k < nslices && !_cb.error; k++) {
            [self copyFromTexture:src sourceSlice:ss + k sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(src.width, src.height, src.depth) toTexture:dst
                destinationSlice:ds + k destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        return;
    }
    NVMTLTexture *s = (NVMTLTexture *)src, *d = (NVMTLTexture *)dst;
    if (!s || !d) { nvlog("blit copyFromTexture:sliceCount: nil"); return; }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:s]; [_cb->_resources addObject:d];
    for (NSUInteger k = 0; k < (nslices ? nslices : 1); k++)
        for (NSUInteger l = 0; l < (nlevels ? nlevels : 1); l++) {
            if (sl + l >= s.mipmapLevelCount || dl + l >= d.mipmapLevelCount) { nvlog("blit sliceCount: mip outside view"); return; }
            NSUInteger w = MAX((NSUInteger)1, s.width >> (sl + l)), h = MAX((NSUInteger)1, s.height >> (sl + l));
            NSUInteger dp = s.textureType == MTLTextureType3D ? MAX((NSUInteger)1, s.depth >> (sl + l)) : 1;
            [self copyFromTexture:s sourceSlice:ss + k sourceLevel:sl + l sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(w,h,dp) toTexture:d destinationSlice:ds + k destinationLevel:dl + l destinationOrigin:MTLOriginMake(0,0,0)];
        }
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)_cb, "blit.icb.reset");
    if ([(id)icb isKindOfClass:[NVMTLIndirectCommandBuffer class]]) [(NVMTLIndirectCommandBuffer *)icb resetWithRange:r];
    else nvlog("blit resetCommandsInBuffer: a %s is not our indirect command buffer — ignored", object_getClassName(icb));
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)src sourceRange:(NSRange)r destination:(id<MTLIndirectCommandBuffer>)dst destinationIndex:(NSUInteger)di {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)_cb, "blit.icb.copy");
    if (![(id)src isKindOfClass:[NVMTLIndirectCommandBuffer class]] || ![(id)dst isKindOfClass:[NVMTLIndirectCommandBuffer class]]) {
        nvlog("blit copyIndirectCommandBuffer: not our indirect command buffers — ignored"); return; }
    NVMTLIndirectCommandBuffer *s = (NVMTLIndirectCommandBuffer *)src, *d = (NVMTLIndirectCommandBuffer *)dst;
    if (r.location + r.length > s->_cmds.count || di + r.length > d->_cmds.count) {
        nvlog("blit copyIndirectCommandBuffer: range [%lu,+%lu) -> %lu is outside the buffers (%lu / %lu slots) — ignored", (unsigned long)r.location,
              (unsigned long)r.length, (unsigned long)di, (unsigned long)s->_cmds.count, (unsigned long)d->_cmds.count); return; }
    for (NSUInteger k = 0; k < r.length; k++) [d->_cmds[di + k] nvmtlCopyFrom:s->_cmds[r.location + k]];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (_cb && _cb->_strictSubmitBuffer) {
        if (![(id)src isKindOfClass:[NVMTLTexture class]] || ![(id)dst isKindOfClass:[NVMTLTexture class]] ||
            src.textureType != dst.textureType || src.width != dst.width || src.height != dst.height ||
            src.depth != dst.depth || src.arrayLength != dst.arrayLength) {
            nvmtl_strict_blit_error(_cb, @"strict native texture blit rejected: incompatible texture shapes");
            return;
        }
        [self copyFromTexture:src sourceSlice:0 sourceLevel:0 toTexture:dst destinationSlice:0 destinationLevel:0
            sliceCount:src.arrayLength levelCount:1];
        return;
    }
    NVMTLTexture *s = (NVMTLTexture *)src;
    if (!s) { nvlog("blit copyFromTexture:toTexture: nil"); return; }
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(s.width, s.height, s.textureType == MTLTextureType3D ? s.depth : 1) toTexture:dst
         destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row
   sourceBytesPerImage:(NSUInteger)img sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dof {
    if (_cb && _cb->_strictSubmitBuffer) {
        nvmtl_retain_resource(_cb, src);
        nvmtl_retain_resource(_cb, dst);
        if (!nvmtl_strict_blit_buffer_texture(_cb->_strictSubmitBuffer, src, so, row, img, dst, ds, dl, dof, size, YES))
            nvmtl_strict_blit_error(_cb, @"strict native buffer-to-texture blit rejected");
        return;
    }
    NVMTLBuffer *b = (NVMTLBuffer *)src; NVMTLTexture *t = (NVMTLTexture *)dst;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) && _cb) {
        nvmtl_native_bus_objc_decision dec;
        nvmtl_native_bus_objc_blit_texture dt;
        uint64_t src_size = 0ull;
        const uint64_t src_va = nvmtl_native_bus_buffer_va(b, &src_size);
        const BOOL tok = nvmtl_native_bus_describe_texture(_cb, t, &dt);
        if (!b || !t) {
            if (nvmtl_native_bus_objc_gate_blit(0, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, &dec) ==
                NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
        } else if (!src_va || !tok) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.b2t", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_b2t((__bridge void *)_cb,
                src_va, src_size, (uint64_t)so, (uint64_t)row, (uint64_t)img,
                &dt, (uint32_t)(ds + t->_baseSlice), (uint32_t)(dl + t->_baseLevel),
                (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)dof.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1), &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.b2t", &dec);
        }
    }
    if (!b || !t) { nvlog("blit copyFromBuffer:toTexture: nil"); return; }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:b];
    [_cb->_resources addObject:t];
    /* Wave 18C W18C-NM3 (Item 273): buffer->texture upload writes the destination texture plane. */
    { NVMTLTexture *tr = t->_parent ? t->_parent : t;
      if (tr->_g2NativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, tr->_g2NativeBuf);
      if (tr->_g2StencilNativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, tr->_g2StencilNativeBuf); }
    if (b->_nativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, b->_nativeBuf);
    { nvk_image *ti = [t nvi]; uint32_t tl = (uint32_t)nvmtl_texture_slice_count(t), tm = (uint32_t)t.mipmapLevelCount; BOOL vol = ti->mtl_type == 7;
      if (ds >= tl || dl >= tm || (vol ? (dof.z + size.depth > MAX((NSUInteger)1, t.depth >> dl)) : (size.depth != 1 || dof.z))) {
          nvlog("blit copyFromBuffer:toTexture: slice %lu/%u level %lu/%u depth %lu@z%lu — outside this texture", (unsigned long)ds, tl, (unsigned long)dl, tm, (unsigned long)size.depth, (unsigned long)dof.z); return; } }
    { int was = nvtrace_scope([t nvi]->w, [t nvi]->h);
      if (nvmtl_trace_on()) { unsigned nz = 0, nn = 0; size_t valid = (size_t)size.width * [t nvi]->bpp; if (row && valid > row) valid = row;
        if (b->_b.map && size.height && so + (size_t)(size.height - 1) * row + valid <= b->_b.size)
            nvmtl_nonzero((const char *)b->_b.map + so, row, valid, (uint32_t)size.height, &nz, &nn);
        nvtrace("BLIT buf len %lu off %lu row %lu (%lux%lu) -> tex %ux%u surf %u (%lu,%lu) | nonzero %u/%u sampled bytes", (unsigned long)b->_b.size, (unsigned long)so,
            (unsigned long)row, (unsigned long)size.width, (unsigned long)size.height, [t nvi]->w, [t nvi]->h, nvmtl_surf_id(t), (unsigned long)dof.x, (unsigned long)dof.y, nz, nn); }
      g_trace_mute = was; }
    const BOOL overwrite = nvmtl_surface_full_overwrite(t, (MTLRegion){dof, size}, dl, ds);
    if (!overwrite) nvmtl_surface_in_for_cb(_cb, t);
    nvmtl_surf_dirty(_cb, t);
    { BOOL vol = [t nvi]->mtl_type == 7; NSUInteger nz = vol ? (size.depth ? size.depth : 1) : 1; NSUInteger per = img ? img : row * size.height; int rc = 0;
      for (NSUInteger zi = 0; zi < nz && !rc; zi++)
          rc = nvmtl_vk_cmd_copy_buffer_to_image_level_layer(&_cb->_c, &b->_b, so + zi * per, (uint32_t)row, [t nvi],
                                      (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)size.width, (uint32_t)size.height, (uint32_t)dl + t->_baseLevel, (uint32_t)(vol ? dof.z + zi : ds + t->_baseSlice));
      if (rc) nvlog("blit copyFromBuffer:toTexture: FAILED (level %lu slice %lu)", (unsigned long)dl, (unsigned long)ds);
      else if (overwrite) nvmtl_surface_overwrite_recorded(_cb, t);
      { NVMTLTexture *r = t->_parent ?: t;
        if (dl + t->_baseLevel > 0) r->_mipsWritten = YES;
        else if (!rc && !vol && !t->_parent && !r->_mipsWritten && t.mipmapLevelCount > 1 && !dof.x && !dof.y && size.width == [t nvi]->w && size.height == [t nvi]->h && [t nvi]->bw <= 1
                 && nvmtl_vk_cmd_image_gen_mipmaps(&_cb->_c, [t nvi])) nvlog("blit copyFromBuffer:toTexture: mip generation FAILED"); } }
    if (nvmtl_vk_native_blit_optin_process()) {
        nvmtl_drv_blit_rec *rec = nvmtl_blit_cb_rec(_cb);
        if (rec) {
            nvmtl_blit_tex2d_info ti;
            nvmtl_blit_backing tbk;
            const BOOL tok = nvmtl_blit_describe_tex2d(t, &ti, NULL, &tbk);
            void *bnb = (!b->_shadow.map && !b->_hostPtr) ? b->_nativeBuf : NULL;
            const uint64_t bva = bnb ? nvmtl_vk_native_buf_va(bnb) : 0u;
            nvmtl_blit_2d_span span;
            const nvmtl_blit_fallback_reason r = nvmtl_blit_plan_buf_to_tex2d(
                bva, (uint64_t)b->_b.size, (uint64_t)so, (uint64_t)row, (uint64_t)img,
                &ti, (uint32_t)ds, (uint32_t)dl, (uint32_t)dof.x, (uint32_t)dof.y, (uint32_t)dof.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1), &span);
            if (r != NVMTL_BLIT_FB_NONE || !tok || !bnb || !tbk.native_buf) {
                nvmtl_blit_cb_mark_ineligible(_cb, r != NVMTL_BLIT_FB_NONE ? r : NVMTL_BLIT_FB_MISSING_GPUVA);
            } else {
                (void)nvmtl_vk_native_blit_rec_add_span2d(
                    rec, NVMTL_DRV_BLIT_BUF_TO_TEX,
                    bnb, (uint64_t)b->_b.size, nvmtl_vk_buffer_address(&b->_b),
                    tbk.native_buf, tbk.buf_size, tbk.vmid_a, &span);
                if (!rec->candidate) nvmtl_blit_cb_mark_ineligible(_cb, rec->why);
            }
        }
    }
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row
   sourceBytesPerImage:(NSUInteger)img sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dof
               options:(MTLBlitOption)opt {
    if (_cb && _cb->_strictSubmitBuffer) {
        if (opt != MTLBlitOptionNone)
            nvmtl_strict_blit_error(_cb, @"strict native buffer-to-texture blit options are unsupported");
        else
            [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:size
                toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dof];
        return;
    }
    if (opt != MTLBlitOptionNone) {
        nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_UNSUPPORTED_FMT);
        if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
            nvmtl_native_bus_objc_mark_unsupported((__bridge void *)_cb, "blit.b2t.options");
    }
    const uint32_t asp = (opt & MTLBlitOptionDepthFromDepthStencil) ? 2u : (opt & MTLBlitOptionStencilFromDepthStencil) ? 4u : 0u;
    if (opt & ~(MTLBlitOptionDepthFromDepthStencil | MTLBlitOptionStencilFromDepthStencil))
        nvlog("blit copyFromBuffer:toTexture:options:%lu — only the depth/stencil options are implemented", (unsigned long)opt);
    nvmtl_vk_copy_aspect_override(asp, asp == 2u ? 4u : asp == 4u ? 1u : 0u);
    [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:size
               toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dof];
    nvmtl_vk_copy_aspect_override(0, 0);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)row
destinationBytesPerImage:(NSUInteger)img {
    if (_cb && _cb->_strictSubmitBuffer) {
        nvmtl_retain_resource(_cb, src);
        nvmtl_retain_resource(_cb, dst);
        if (!nvmtl_strict_blit_buffer_texture(_cb->_strictSubmitBuffer, dst, dof, row, img, src, ss, sl, so, size, NO))
            nvmtl_strict_blit_error(_cb, @"strict native texture-to-buffer blit rejected");
        return;
    }
    NVMTLTexture *t = (NVMTLTexture *)src; NVMTLBuffer *b = (NVMTLBuffer *)dst;
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) && _cb) {
        nvmtl_native_bus_objc_decision dec;
        nvmtl_native_bus_objc_blit_texture st;
        uint64_t dst_size = 0ull;
        const uint64_t dst_va = nvmtl_native_bus_buffer_va(b, &dst_size);
        const BOOL sok = nvmtl_native_bus_describe_texture(_cb, t, &st);
        if (!t || !b) {
            if (nvmtl_native_bus_objc_gate_blit(0, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, &dec) ==
                NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
        } else if (!dst_va || !sok) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.t2b", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_t2b((__bridge void *)_cb,
                &st, (uint32_t)(ss + t->_baseSlice), (uint32_t)(sl + t->_baseLevel),
                (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1),
                dst_va, dst_size, (uint64_t)dof, (uint64_t)row, (uint64_t)img, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.t2b", &dec);
        }
    }
    if (!t || !b) { nvlog("blit copyFromTexture:toBuffer: nil"); return; }
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:t];
    [_cb->_resources addObject:b];
    /* Wave 18C W18C-NM3 (Item 273): texture->buffer readback reads the source texture plane and writes dst. */
    { NVMTLTexture *tr = t->_parent ? t->_parent : t;
      if (tr->_g2NativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, tr->_g2NativeBuf);
      if (tr->_g2StencilNativeBuf) nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, tr->_g2StencilNativeBuf); }
    if (b->_nativeBuf) nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, b->_nativeBuf);
    { nvk_image *ti = [t nvi]; uint32_t tl = (uint32_t)nvmtl_texture_slice_count(t), tm = (uint32_t)t.mipmapLevelCount; BOOL vol = ti->mtl_type == 7;
      if (ss >= tl || sl >= tm || (vol ? (so.z + size.depth > MAX((NSUInteger)1, t.depth >> sl)) : (size.depth != 1 || so.z))) {
          nvlog("blit copyFromTexture:toBuffer: slice %lu/%u level %lu/%u depth %lu@z%lu — outside this texture", (unsigned long)ss, tl, (unsigned long)sl, tm, (unsigned long)size.depth, (unsigned long)so.z); return; } }
    nvmtl_surface_in_for_cb(_cb, t);
    nvmtl_census("copy texture->buffer", [t nvi]->w, [t nvi]->h, t->_surf != NULL);
    { int was = nvtrace_scope([t nvi]->w, [t nvi]->h);
      nvtrace("BLIT tex %ux%u surf %u (%lu,%lu %lux%lu) -> buf len %lu off %lu row %lu", [t nvi]->w, [t nvi]->h, nvmtl_surf_id(t), (unsigned long)so.x, (unsigned long)so.y,
          (unsigned long)size.width, (unsigned long)size.height, (unsigned long)b->_b.size, (unsigned long)dof, (unsigned long)row);
      g_trace_mute = was; }
    { BOOL vol = [t nvi]->mtl_type == 7; NSUInteger nz = vol ? (size.depth ? size.depth : 1) : 1; NSUInteger per = img ? img : row * size.height; int rc = 0;
      for (NSUInteger zi = 0; zi < nz && !rc; zi++)
          rc = nvmtl_vk_cmd_copy_image_to_buffer_level_layer(&_cb->_c, [t nvi], (uint32_t)so.x, (uint32_t)so.y,
                                      (uint32_t)size.width, (uint32_t)size.height, &b->_b, dof + zi * per, (uint32_t)row, (uint32_t)sl + t->_baseLevel, (uint32_t)(vol ? so.z + zi : ss + t->_baseSlice));
      if (rc) nvlog("blit copyFromTexture:toBuffer: FAILED (level %lu slice %lu)", (unsigned long)sl, (unsigned long)ss); }
    if (nvmtl_vk_native_blit_optin_process()) {
        nvmtl_drv_blit_rec *rec = nvmtl_blit_cb_rec(_cb);
        if (rec) {
            nvmtl_blit_tex2d_info ti;
            nvmtl_blit_backing tbk;
            const BOOL tok = nvmtl_blit_describe_tex2d(t, &ti, NULL, &tbk);
            void *bnb = (!b->_shadow.map && !b->_hostPtr) ? b->_nativeBuf : NULL;
            const uint64_t bva = bnb ? nvmtl_vk_native_buf_va(bnb) : 0u;
            nvmtl_blit_2d_span span;
            const nvmtl_blit_fallback_reason r = nvmtl_blit_plan_tex2d_to_buf(
                &ti, (uint32_t)ss, (uint32_t)sl, (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                (uint32_t)size.width, (uint32_t)size.height, (uint32_t)(size.depth ? size.depth : 1),
                bva, (uint64_t)b->_b.size, (uint64_t)dof, (uint64_t)row, (uint64_t)img, &span);
            if (r != NVMTL_BLIT_FB_NONE || !tok || !bnb || !tbk.native_buf) {
                nvmtl_blit_cb_mark_ineligible(_cb, r != NVMTL_BLIT_FB_NONE ? r : NVMTL_BLIT_FB_MISSING_GPUVA);
            } else {
                (void)nvmtl_vk_native_blit_rec_add_span2d(
                    rec, NVMTL_DRV_BLIT_TEX_TO_BUF,
                    tbk.native_buf, tbk.buf_size, tbk.vmid_a,
                    bnb, (uint64_t)b->_b.size, nvmtl_vk_buffer_address(&b->_b), &span);
                if (!rec->candidate) nvmtl_blit_cb_mark_ineligible(_cb, rec->why);
            }
        }
    }
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)row
destinationBytesPerImage:(NSUInteger)img options:(MTLBlitOption)opt {
    if (_cb && _cb->_strictSubmitBuffer) {
        if (opt != MTLBlitOptionNone)
            nvmtl_strict_blit_error(_cb, @"strict native texture-to-buffer blit options are unsupported");
        else
            [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:size toBuffer:dst
                destinationOffset:dof destinationBytesPerRow:row destinationBytesPerImage:img];
        return;
    }
    if (opt != MTLBlitOptionNone) {
        nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_UNSUPPORTED_FMT);
        if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
            nvmtl_native_bus_objc_mark_unsupported((__bridge void *)_cb, "blit.t2b.options");
    }
    const uint32_t asp = (opt & MTLBlitOptionDepthFromDepthStencil) ? 2u : (opt & MTLBlitOptionStencilFromDepthStencil) ? 4u : 0u;
    if (opt & ~(MTLBlitOptionDepthFromDepthStencil | MTLBlitOptionStencilFromDepthStencil))
        nvlog("blit copyFromTexture:toBuffer:options:%lu — only the depth/stencil options are implemented", (unsigned long)opt);
    nvmtl_vk_copy_aspect_override(asp, asp == 2u ? 4u : asp == 4u ? 1u : 0u);
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:size toBuffer:dst
        destinationOffset:dof destinationBytesPerRow:row destinationBytesPerImage:img];
    nvmtl_vk_copy_aspect_override(0, 0);
}
- (void)updateFence:(id<MTLFence>)f {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_fence_update((__bridge void *)_cb, (__bridge void *)f, 1, &dec);
        if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT)
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
        else
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, "fence.update", &dec);
    }
}
- (void)waitForFence:(id<MTLFence>)f {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_fence_wait((__bridge void *)_cb, (__bridge void *)f, 1, &dec);
        if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, &dec);
            return;
        }
        nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE, "fence.wait", &dec);
    }
    nvmtl_vk_cmd_barrier(&_cb->_c);
}
- (void)pushDebugGroup:(NSString *)g { nvtrace("GROUP %s", g.UTF8String ?: "?"); }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s {}
- (void)synchronizeResource:(id<MTLResource>)r {
    if (nvmtl_air_native_only()) {
        if (!_cb) return;
        nvmtl_native_resource *resource = NULL;
        BOOL hostBacked = NO;
        if ([(id)r isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *t = (NVMTLTexture *)r;
            resource = t->_strictResource;
            hostBacked = t->_strictPitch && (t->_strictMem || t->_surf);
        } else if ([(id)r isKindOfClass:[NVMTLBuffer class]]) {
            NVMTLBuffer *b = (NVMTLBuffer *)r;
            resource = b->_strictResource;
            hostBacked = b->_strictMem != NULL;
        }
        if (!resource && (!hostBacked || _cb->_strictSubmitBuffer)) {
            nvmtl_strict_blit_error(_cb, @"strict synchronization: resource has no backing");
            return;
        }
        if (_cb->_strictSubmitBuffer) {
            nvmtl_native_resource_info info;
            if (nvmtl_native_resource_get(resource, &info) ||
                nvmtl_submit_blit_sync(_cb->_strictSubmitBuffer,
                    &(nvmtl_submit_resource){info.handle, info.gpu_va, info.size, info.cpu_ptr})) {
                nvmtl_strict_blit_error(_cb, @"strict synchronization: native cache barrier rejected");
                return;
            }
        }
        nvmtl_retain_resource(_cb, r);
        return;
    }
    nvmtl_blit_cb_mark_ineligible(_cb, NVMTL_BLIT_FB_INELIGIBLE_OP);
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) && _cb) {
        nvmtl_native_bus_objc_decision dec;
        uint64_t va = 0ull, size = 0ull;
        if ([(id)r isKindOfClass:[NVMTLBuffer class]]) {
            va = nvmtl_native_bus_buffer_va((NVMTLBuffer *)r, &size);
        } else if ([(id)r isKindOfClass:[NVMTLTexture class]]) {
            nvmtl_native_bus_objc_blit_texture tt;
            if (nvmtl_native_bus_describe_texture(_cb, (NVMTLTexture *)r, &tt)) {
                va = tt.gpu_va;
                size = tt.size_bytes;
            }
        }
        if (!r) {
            if (nvmtl_native_bus_objc_gate_blit(0, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, &dec) ==
                NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
        } else if (!va || !size) {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_gate_blit(
                0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.sync", &dec);
        } else {
            const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_blit_sync_resource(
                (__bridge void *)_cb, va, size, &dec);
            if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
                nvmtl_native_bus_objc_reject_command(_cb, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
                return;
            }
            nvmtl_native_bus_note_gate(_cb, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, "blit.sync", &dec);
        }
    }
    if (!r) return;
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    [_cb->_resources addObject:r];
    if ([(id)r isKindOfClass:[NVMTLBuffer class]] && ((NVMTLBuffer *)r)->_shadow.map) {
        NVMTLBuffer *b = (NVMTLBuffer *)r;
        __atomic_store_n(&b->_zshadow, 0, __ATOMIC_RELEASE);
        if (nvmtl_vk_cmd_copy_buffer(&_cb->_c, &b->_b, 0, &b->_shadow, 0, b->_b.size))
            [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot encode managed buffer synchronization"}]];
    }
    if ([(id)r isKindOfClass:[NVMTLTexture class]]) {
        NVMTLTexture *t = (NVMTLTexture *)r;
        NVMTLBuffer *bb = t->_backBuf ? t->_backBuf : (t->_parent ? t->_parent->_backBuf : nil);
        if (bb && bb->_shadow.map) {
            [_cb->_resources addObject:bb];
            __atomic_store_n(&bb->_zshadow, 0, __ATOMIC_RELEASE);
            if (nvmtl_vk_cmd_copy_buffer(&_cb->_c, &bb->_b, 0, &bb->_shadow, 0, bb->_b.size))
                [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                    userInfo:@{NSLocalizedDescriptionKey:@"Cannot encode managed buffer-texture synchronization"}]];
        }
    }
}
- (void)synchronizeTexture:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {
    if (nvmtl_air_native_only() && (![(id)t isKindOfClass:[NVMTLTexture class]] ||
        s >= (t.textureType == MTLTextureTypeCube ? 6u : t.arrayLength) || l >= t.mipmapLevelCount)) {
        nvmtl_strict_blit_error(_cb, @"strict synchronization: invalid texture slice or mip level");
        return;
    }
    [self synchronizeResource:t];
}
// The encoder lets go of its command buffer when encoding ends, as Metal's own encoders do. An app's autorelease pool
// can keep an ended encoder alive for a long time (a benchmark loop that never drains), and a strong reference here kept
// every such command buffer, and every buffer it used, alive with it: VRAM filled until allocations were refused.
- (void)endEncoding { if (_cb) { _cb->_nEnd++; _cb = nil; } }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { id<MTLDevice> d = _cb ? [_cb device] : nil; return d ? d : (id<MTLDevice>)gNVMTLMainDevice; }
@end

#pragma mark - command buffer / queue
@interface NVMTLCommandBuffer (NativeStage2D)
- (BOOL)nvmtlTryNativeCommit;
- (void)nvmtlFinishNative:(int)ok;
- (void)nvmtlFinishNativeStatus:(nvmtl_pm4_status)status;
@end
static void nvmtl_native_done_cb(void *user, uint64_t seqno, nvmtl_pm4_status status) {
    (void)seqno;
    NVMTLCommandBuffer *cb = (__bridge_transfer NVMTLCommandBuffer *)user;
    [cb nvmtlFinishNativeStatus:status];
}
#import "NVMTLEventSync.m"
@interface NVMTLBusTakeoverCtx : NSObject {
@public
    NVMTLCommandBuffer *cb;
    NSArray *signals;
    void **nativeBufs;
    uint32_t nNativeBufs;
}
@end
@implementation NVMTLBusTakeoverCtx
- (void)dealloc {
    free(nativeBufs);
    nativeBufs = NULL;
    nNativeBufs = 0u;
}
@end
/* ---- W12-NM1 / W13-NM2: headless vs window-attached drawable classification for native present ----
 *
 * A CAMetalDrawable can exist on a CAMetalLayer that was never attached to any window (headless
 * offscreen probe/CLI). Native present must never run for such a drawable: only a window-attached
 * layer is eligible for the native present/scanout handoff. The classification itself lives in
 * nvmtl_present_window_attach.h (shared with the offline AppKit unit test): superlayer chain /
 * delegate NSView window, AppKit NSView ownership via [NSApp windows] for the first frame before
 * the CA layer tree exists, and a non-AppKit CGWindowList fallback. */
static int nvmtl_present_env_exact_one(const char *name)
{
    const char *v = name ? getenv(name) : NULL;
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}
#include "nvmtl_present_window_attach.h"

/* Wave 14 W14-NM2: collect the command buffer's recorded cross-stage Metal event sync (wait/signal) for the
 * native G2 commit path. More than one wait or signal fails closed (the caller falls back to RADV, which
 * handles arbitrary event lists). */
static void nvmtl_cb_collect_g2_events(NVMTLCommandBuffer *cb, id *wait_ev, uint64_t *wait_val, int *wait_sat,
                                       id *sig_ev, uint64_t *sig_val, int *overflow)
{
    if (wait_ev) *wait_ev = nil;
    if (wait_val) *wait_val = 0ull;
    if (wait_sat) *wait_sat = 0;
    if (sig_ev) *sig_ev = nil;
    if (sig_val) *sig_val = 0ull;
    if (overflow) *overflow = 0;
    if (!cb) return;
    int nwait = 0, nsig = 0;
    id w = nil, s = nil;
    uint64_t wv = 0ull, sv = 0ull;
    for (id p in cb->_parts) {
        if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        NVMTLSubmissionPart *part = (NVMTLSubmissionPart *)p;
        if (part->waitEvent) {
            nwait++;
            if (nwait == 1) { w = part->waitEvent; wv = part->value; }
        }
        if (part->signalEvent) {
            nsig++;
            if (nsig == 1) { s = part->signalEvent; sv = part->value; }
        }
        for (NSArray *pair in part->signals) {
            if (![pair isKindOfClass:[NSArray class]] || pair.count < 2) continue;
            nsig++;
            if (nsig == 1) { s = pair[0]; sv = [pair[1] unsignedLongLongValue]; }
        }
    }
    for (NSArray *pair in cb->_g79Sig) {
        if (![pair isKindOfClass:[NSArray class]] || pair.count < 2) continue;
        nsig++;
        if (nsig == 1) { s = pair[0]; sv = [pair[1] unsignedLongLongValue]; }
    }
    if (nwait > 1 || nsig > 1) {
        if (overflow) *overflow = 1;
        return;
    }
    if (w && [w respondsToSelector:@selector(signaledValue)]) {
        const uint64_t cur = ((uint64_t(*)(id, SEL))objc_msgSend)(w, @selector(signaledValue));
        if (cur >= wv && wait_sat) *wait_sat = 1;
    }
    if (wait_ev) *wait_ev = w;
    if (wait_val) *wait_val = wv;
    if (sig_ev) *sig_ev = s;
    if (sig_val) *sig_val = sv;
}

/* Wave 18B (Item 272): map a multipass failure mask to the exact existing 13 G2 fallback buckets.
 * Keeps the frozen G2 bucket set (no 14th key). */
#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK
static uint64_t nvmtl_g2_fb_from_mp_mask(uint64_t mp_mask)
{
    uint64_t g2 = 0ull;
    if (!mp_mask) return 0ull;
    if ((mp_mask & NVMTL_MP_FB_GATE_OFF) != 0ull) g2 |= NVMTL_G2_FB_GATE_OFF;
    if ((mp_mask & NVMTL_MP_FB_EMPTY_OR_OVERFLOW) != 0ull) g2 |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((mp_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((mp_mask & NVMTL_MP_FB_PASS_INELIGIBLE) != 0ull) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((mp_mask & NVMTL_MP_FB_INVARIANT_REJECT) != 0ull) g2 |= NVMTL_G2_FB_INVARIANT_REJECT;
    if ((mp_mask & NVMTL_MP_FB_MIXED_UNSUPPORTED) != 0ull) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((mp_mask & NVMTL_MP_FB_IO_OR_SUBMIT) != 0ull) g2 |= NVMTL_G2_FB_IO_OR_SUBMIT;
    if ((mp_mask & NVMTL_MP_FB_NULL_OR_MALFORMED) != 0ull) g2 |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((mp_mask & NVMTL_MP_FB_COMMIT_BRIDGE_OFF) != 0ull) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    return g2;
}
#else
/* Standalone fallback (Track A's NVMTL_MP_HAS_LAST_FAIL_MASK not yet merged): best-effort text mapping of
 * nvmtl_mp_last_error() into the same frozen G2 buckets. */
static uint64_t nvmtl_g2_fb_from_mp_reason(const char *reason)
{
    if (!reason || !reason[0]) return 0ull;
    uint64_t g2 = 0ull;
    if (strstr(reason, "invariant") != NULL) g2 |= NVMTL_G2_FB_INVARIANT_REJECT;
    if (strstr(reason, "submit") != NULL || strstr(reason, "register") != NULL ||
        strstr(reason, "scratch") != NULL || strstr(reason, "Set-0") != NULL)
        g2 |= NVMTL_G2_FB_IO_OR_SUBMIT;
    if (strstr(reason, "gate") != NULL || strstr(reason, "opt-in") != NULL) g2 |= NVMTL_G2_FB_GATE_OFF;
    if (strstr(reason, "null") != NULL || strstr(reason, "malformed") != NULL ||
        strstr(reason, "empty") != NULL || strstr(reason, "overflow") != NULL)
        g2 |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    return g2;
}
#endif

@implementation NVMTLCommandBuffer
// Never a lock on the command buffer itself: apps may hold @synchronized(commandBuffer) around -waitUntilCompleted
// (Unity 6 does), and this runs on the execution queue that completes it. Vampire Survivors hung on its first frame
// (1.14.2-1.14.4, sample from a user: the execution queue in objc_sync_enter here, Unity's thread in waitUntilCompleted).
- (void)nvmtlReleaseCapacity {
    if (__atomic_exchange_n(&_capacityHeld, NO, __ATOMIC_ACQ_REL)) dispatch_semaphore_signal(_queue->_capacity);
}
- (void)nvmtlRecordEncodingError:(NSError *)error {
    if (!error) return;
    [_completionCondition lock];
    BOOL first = _cbError == nil;
    [_completionCondition unlock];
    if (!first) return;
    // A fault that loses this serialization point (another fault recorded first, or completion already
    // happened) must not publish its NSError over the retained cause.
    if (![self nvmtlNoteFault:NVMTL_CB_FAULT_ENCODING vkResult:0 detail:error.localizedDescription]) return;
    [_completionCondition lock];
    if (!_cbError) _cbError = error;
    [_completionCondition unlock];
}
- (BOOL)nvmtlNoteFault:(int)fault vkResult:(int)vk_result detail:(NSString *)detail {
    if (!nvmtl_cb_note_fault(&_fault, fault, vk_result, detail.UTF8String)) return NO;
    char cause[320];
    nvmtl_cb_cause(&_fault, cause, sizeof cause);
    nvlog("vk: command buffer %p%s first failure: %s", (__bridge void *)self,
          _label.length ? [NSString stringWithFormat:@" (%@)", _label].UTF8String : "", cause);
    return YES;
}
- (NSError *)nvmtlErrorFromFirstFault {
    char cause[320];
    nvmtl_cb_cause(&_fault, cause, sizeof cause);
    NSDictionary *info = @{ NSLocalizedDescriptionKey: [NSString stringWithUTF8String:cause],
                            NSLocalizedFailureReasonErrorKey: [NSString stringWithUTF8String:cause] };
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:nvmtl_cb_metal_code(&_fault) userInfo:info];
}
- (NSError *)nvmtlErrorForFault:(int)fault vkResult:(int)vk_result detail:(NSString *)detail {
    (void)[self nvmtlNoteFault:fault vkResult:vk_result detail:detail];
    return [self nvmtlErrorFromFirstFault];
}
- (void)setProtectionOptions:(unsigned long long)o { if (o) { static int said; if (!said++) nvlog("setProtectionOptions: 0x%llx asked - no protected-content path; protectionOptions stays 0 (said once)", o); } }
- (unsigned long long)globalTraceObjectID { return nvmtl_global_trace_id(self); }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }
- (id<MTLLogContainer>)logs { return nil; }
- (unsigned long long)protectionOptions { return 0; }
- (instancetype)init {
    if ((self = [super init])) {
        nvmtl_cb_state_init(&_fault);
        _completionCondition = [NSCondition new];
        // Made here, never lazily: two threads encoding into one command buffer could each find it nil and store
        // their own set, and the set that lost was freed with the resources only it held (and under the other
        // thread's addObject:).
        _resources = [NVMTLResSet new];
        _callbackGroup = dispatch_group_create(); _scheduledGroup = dispatch_group_create();
    }
    return self;
}
- (void)useResidencySet:(id<MTLResidencySet>)r {}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {}
- (NSMutableDictionary *)userDictionary {
    @synchronized ([NVMTLCommandBuffer class]) { if (!_userDictionary) _userDictionary = [NSMutableDictionary new]; return _userDictionary; }
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    if (_strictCapture) {
        nvmtl_strict_render_enc_fail(self, @"strict AIR mode: parallel render encoders are not supported (no legacy Vulkan/RADV fallback)");
        return nil;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)self, "encoder.parallel_render");
    nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_OTHER);
    if (_nativeRenderMP) nvmtl_mp_cb_capture_note_ineligible(_nativeRenderMP, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    nvmtl_cb_mark_native_ineligible(self, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_blit_cb_mark_ineligible(self, NVMTL_BLIT_FB_INELIGIBLE_OP);
    nvmtl_g79_flush(self);
    NVMTLParallelRenderCommandEncoder *p = [NVMTLParallelRenderCommandEncoder new];
    _nEnc++;
    p->_cb = self; p->_desc = [d copy]; p->_subs = [NSMutableArray new]; p->_lock = [NSLock new];
    MTLSamplePosition copiedSample[8]; NSUInteger copiedCount = [d getSamplePositions:NULL count:0];
    if (copiedCount && copiedCount <= 8) [d getSamplePositions:copiedSample count:copiedCount];
    if (copiedCount <= 8) [p->_desc setSamplePositions:copiedSample count:copiedCount];

    nvlog("parallelRenderCommandEncoderWithDescriptor: -> %p (sub-encoders record, endEncoding replays into one pass)", (__bridge void *)p);
    return p;
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    if (_strictCapture) {
        if (_committed || _nEnc > _nEnd) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render encoder: command buffer is committed or has an active encoder; endEncoding is required");
            return nil;
        }
        if (!d) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: nil descriptor");
            return nil;
        }
        if (d.depthAttachment.texture || d.stencilAttachment.texture) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: depth/stencil attachments are not supported");
            return nil;
        }
        if (d.renderTargetArrayLength > 1u) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: array render targets are not supported");
            return nil;
        }
        if (d.visibilityResultBuffer) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: visibility queries are not supported");
            return nil;
        }
        if ([d getSamplePositions:NULL count:0] != 0u) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: custom sample positions are not supported");
            return nil;
        }
        uint32_t targetMask = 0u, w = 0u, h = 0u, firstTarget = 0u;
        BOOL clearOnLoad = NO;
        NVMTLTexture *textures[NVMTL_AIR_RENDER_MAX_TARGETS] = {nil};
        nvmtl_air_render_target_t targets[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
        for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
            MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
            if (ca.resolveTexture) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: MSAA resolve textures are not supported");
                return nil;
            }
            id<MTLTexture> tx = ca.texture;
            if (!tx) continue;
            if (ca.level || ca.slice || ca.depthPlane) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: non-zero attachment level/slice/depthPlane is not supported");
                return nil;
            }
            if (![tx isKindOfClass:[NVMTLTexture class]]) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: color attachment is not an NVMTL strict texture");
                return nil;
            }
            NVMTLTexture *t = (NVMTLTexture *)tx;
            uint64_t targetBase = 0u;
            uint64_t targetLength = t->_strictMemLen;
            if (_strictSubmitBuffer) {
                nvmtl_native_resource_info info;
                if (!t->_strictResource || nvmtl_native_resource_get(t->_strictResource, &info) != 0) {
                    nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: color attachment has no native BO");
                    return nil;
                }
                targetBase = info.gpu_va;
                targetLength = info.size;
            } else {
                targetBase = (uint64_t)(uintptr_t)nvmtl_strict_texture_host_address(t);
            }
            if (!targetBase || !targetLength || !t->_strictPitch ||
                (!(t->_usage & MTLTextureUsageRenderTarget) && !(t->_surf && t->_usage == MTLTextureUsageUnknown))) {
                nvmtl_strict_render_enc_fail(self, _strictSubmitBuffer
                    ? @"strict AIR render pass refused: color attachment lacks renderable backing"
                    : @"strict AIR render pass refused: color attachment has no strict host backing");
                return nil;
            }
            if (t->_i.samples != 1u || t->_i.mtl_type != (uint32_t)MTLTextureType2D ||
                t->_i.mips != 1u || t->_i.layers != 1u) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: color attachment must be a single-sample 2D 1-mip texture");
                return nil;
            }
            const uint32_t tw = t->_i.w, th = t->_i.h;
            const uint32_t bpp = nvmtl_air_render_target_bpp(t->_fmt);
            if (!bpp || tw == 0u || th == 0u || t->_strictPitch % 256u ||
                t->_strictPitch < (uint64_t)tw * bpp || t->_strictPitch / bpp > 16384u ||
                targetLength < (uint64_t)t->_strictPitch * th) {
                nvmtl_strict_render_enc_fail(self, [NSString stringWithFormat:
                    @"strict AIR render pass refused: invalid color attachment geometry/pitch or pixelFormat=%lu",
                    (unsigned long)t->_fmt]);
                return nil;
            }
            uint32_t load = 0xFFFFFFFFu, store = 0xFFFFFFFFu;
            switch (ca.loadAction) {
            case MTLLoadActionDontCare: load = NVMTL_AIR_RENDER_LOAD_DONT_CARE; break;
            case MTLLoadActionLoad: load = NVMTL_AIR_RENDER_LOAD_LOAD; break;
            case MTLLoadActionClear: load = NVMTL_AIR_RENDER_LOAD_CLEAR; break;
            default: break;
            }
            switch (ca.storeAction) {
            case MTLStoreActionDontCare: store = NVMTL_AIR_RENDER_STORE_DONT_CARE; break;
            case MTLStoreActionStore: store = NVMTL_AIR_RENDER_STORE_STORE; break;
            default: break;
            }
            if (load == 0xFFFFFFFFu || store == 0xFFFFFFFFu) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: load/store action is outside the guarded single-sample subset");
                return nil;
            }
            MTLClearColor cc = ca.clearColor;
            if (!targetMask) { w = tw; h = th; firstTarget = i; }
            if (tw != w || th != h) {
                nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: color attachment dimensions differ");
                return nil;
            }
            targetMask |= 1u << i;
            clearOnLoad |= load == NVMTL_AIR_RENDER_LOAD_CLEAR;
            textures[i] = t;
            targets[i] = (nvmtl_air_render_target_t){
                .resource_id = (uint64_t)(uintptr_t)t, .base = targetBase, .length = targetLength,
                .pitch = t->_strictPitch, .format = (uint32_t)t->_fmt, .load_action = load, .store_action = store,
                .clear_color = { (float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha },
            };
        }
        if (!targetMask) {
            nvmtl_strict_render_enc_fail(self, @"strict AIR render pass refused: at least one color attachment is required");
            return nil;
        }
        nvmtl_air_render_capture_t *cap = _strictRenderCapture;
        char e[256]; e[0] = 0;
        int rc = cap ? NVMTL_AIR_RENDER_OK : nvmtl_air_render_capture_create(&cap, e, sizeof e);
        for (uint32_t i = 0u; rc == NVMTL_AIR_RENDER_OK && i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
            if (!(targetMask & (1u << i))) continue;
            const nvmtl_air_render_target_t *t = &targets[i];
            rc = nvmtl_air_render_capture_resource_add(cap, t->resource_id, t->base, t->length);
        }
        if (rc == NVMTL_AIR_RENDER_OK) {
            const nvmtl_air_render_target_t *t = &targets[0];
            rc = targetMask == 1u
                ? nvmtl_air_render_capture_begin_pass(cap, t->resource_id, w, h, t->pitch, t->format,
                    t->load_action, t->store_action, t->clear_color, e, sizeof e)
                : nvmtl_air_render_capture_begin_pass_targets(cap, targetMask, targets, w, h, e, sizeof e);
        }
        if (rc != NVMTL_AIR_RENDER_OK) {
            nvmtl_strict_render_enc_fail(self, [NSString stringWithFormat:
                @"strict AIR render pass refused (%s): %s",
                nvmtl_air_render_status_str(rc), e[0] ? e : "invalid render pass"]);
            if (cap != _strictRenderCapture) nvmtl_air_render_capture_destroy(cap);
            return nil;
        }
        _strictRenderCapture = cap;
        if (!_resources) _resources = [NVMTLResSet new];
        NVMTLRenderCommandEncoder *ren = [NVMTLRenderCommandEncoder new];
        _nEnc++;
        ren->_cb = self;
        for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
            if (!textures[i]) continue;
            [_resources addObject:textures[i]];
            ren->_strictTargets[i] = textures[i];
        }
        ren->_target = textures[firstTarget];
        ren->_passSamples = 1u;
        ren->_strictEnded = NO;
        ren->_strictPassFirstDraw = nvmtl_air_render_capture_draw_count(cap);
        ren->_strictClearOnLoad = clearOnLoad;
        nvlog("renderCommandEncoderWithDescriptor: -> %p (strict AIR capture, color attachments 0x%x)",
              (__bridge void *)ren, targetMask);
        return ren;
    }
    /* Item 282: after a fence stall / backend disable, WindowServer receives a synthetic
     * error-returning command buffer whose nvmtl_vk_cmd_begin() failed and left _c.cb == NULL.
     * The RADV encoder setup below starts with pvkCmdSetBlendConstants(_c.cb, ...), which crashed
     * in radv_CmdSetBlendConstants with a NULL VkCommandBuffer. Keep the error CB contract and
     * its recorded fault, but hand back an inert encoder that records nothing into RADV. */
    if (!NVMTL_CMD_CB_READY(&_c)) {
        nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_RENDER);
        NVMTLRenderCommandEncoder *e = [NVMTLRenderCommandEncoder new];
        _nEnc++;
        e->_cb = self;
        e->_refused = YES;
        nvlog("encoder: synthetic error command buffer has no RADV command buffer - render encoder refused");
        return e;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)self, "encoder.render");
    /* Wave 17 W17-NM1: a render encoder first in the CB may be followed by one native MEC blit encoder
     * (mixed Render G2 -> Blit split). Only a render encoder after a non-render encoder latches the blit
     * record ineligible; the commit-time encoder-sequence classifier fails every other pattern closed. */
    const int prior_non_render = nvmtl_cb_prior_has_non_render(self);
    nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_RENDER);
    if (prior_non_render) {
        nvmtl_blit_cb_mark_ineligible(self, NVMTL_BLIT_FB_INELIGIBLE_OP);
        if (_nativeRenderMP) nvmtl_mp_cb_capture_note_ineligible(_nativeRenderMP, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    } else {
        /* Wave 17B (Item 269): a render-first CB with an event-only 0-op blit record (encodeWaitForEvent:/
         * encodeSignalEvent:) drops it here (Wave 14D semantics) without latching blit ineligibility, so a
         * later real blit encoder can still form the mixed Render G2 -> MEC Blit chain. */
        nvmtl_blit_cb_drop_event_only(self);
    }
    nvmtl_cb_mark_native_ineligible(self, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_g79_flush(self);
    NVMTLRenderCommandEncoder *e = [NVMTLRenderCommandEncoder new];
    _nEnc++;
    e->_cb = self; e->_target = (NVMTLTexture *)d.colorAttachments[0].texture;
    if (!_resources) _resources = [NVMTLResSet new];
    if (e->_target) [_resources addObject:e->_target];
    if (d.depthAttachment.texture) [_resources addObject:d.depthAttachment.texture];
    { MTLStoreAction sa = d.colorAttachments[0].storeAction;
      if ((sa == MTLStoreActionMultisampleResolve || sa == MTLStoreActionStoreAndMultisampleResolve || sa == MTLStoreActionUnknown) && d.colorAttachments[0].resolveTexture) {
          e->_resolve = (NVMTLTexture *)d.colorAttachments[0].resolveTexture; [_resources addObject:e->_resolve]; } }
    if (d.visibilityResultBuffer) [_resources addObject:d.visibilityResultBuffer];
    if (e->_target) { NVMTLTexture *sr = e->_target->_parent ? e->_target->_parent : e->_target;
        nvmtl_census("render target", [sr nvi]->w, [sr nvi]->h, sr->_surf != NULL);
        (void)nvtrace_scope([sr nvi]->w, [sr nvi]->h);
        nvtrace("PASS target %ux%u surf %u view %d load %lu store %lu clear (%.3g %.3g %.3g %.3g) depth %d", [sr nvi]->w, [sr nvi]->h,
            sr->_surf ? (unsigned)IOSurfaceGetID(sr->_surf) : 0u, e->_target->_parent != nil, (unsigned long)d.colorAttachments[0].loadAction,
            (unsigned long)d.colorAttachments[0].storeAction, d.colorAttachments[0].clearColor.red, d.colorAttachments[0].clearColor.green,
            d.colorAttachments[0].clearColor.blue, d.colorAttachments[0].clearColor.alpha, d.depthAttachment.texture != nil);
        if (sr->_surf) {
            // A cleared attachment does not prove the whole root backing was overwritten.
            nvmtl_surface_in_for_cb(self, sr);
            nvmtl_surf_dirty(self, sr); }
        else if (sr->_bufCopy) { nvmtl_surface_in_for_cb(self, sr); nvmtl_surf_dirty(self, sr); } }
    const float defaultBlend[4] = { 0, 0, 0, 0 };
    nvmtl_vk_cmd_set_blend_color(&_c, defaultBlend);
    nvmtl_vk_cmd_set_line_width(&_c, 1.0f);
    (void)nvmtl_vk_cmd_set_polygon_mode(&_c, 0);
    // Metal encoder state starts fresh even when the command buffer also contains an earlier GL render pass.
    _c.restart_off = 0;
    nvmtl_vk_cmd_set_depth_bias(&_c, 0.0f, 0.0f, 0.0f);
    nvmtl_vk_cmd_set_provoking_last(&_c, 0);
    (void)nvmtl_vk_cmd_set_depth_clip(&_c, 1);
    e->_visBuf = (NVMTLBuffer *)d.visibilityResultBuffer;
    MTLClearColor cc = d.colorAttachments[0].clearColor;
    BOOL ca8 = d.colorAttachments[0].texture && d.colorAttachments[0].texture.pixelFormat == MTLPixelFormatA8Unorm;   // alpha lives in the red lane
    e->_clear[0] = ca8 ? (float)cc.alpha : (float)cc.red; e->_clear[1] = (float)cc.green; e->_clear[2] = (float)cc.blue; e->_clear[3] = (float)cc.alpha;
    if (![e nvmtlBuildPass:d]) e->_refused = YES;
    if (nvmtl_g1_shadow_enabled()) nvmtl_g1_shadow_capture_pass(e, d, _nEnc > 1);
    /* Wave 15 W15-NM1 (Item 262): under NVMTL_RENDER_G2=1 the same-CommandBuffer multi-pass bridge is
     * default-ON (unless NVMTL_RENDER_MULTIPASS=0). While it is armed, a second/third render encoder is a
     * native multi-pass sibling owned by the unified multi-pass coordinator, NOT a prior RADV encoder:
     * do not poison the earlier capture or this capture with the single-pass-only UNSUPPORTED latch.
     * When the bridge is OFF (default when G2 is unset/0), behavior is byte-for-byte unchanged. */
    const BOOL mp_on = (nvmtl_mp_bridge_enabled() != 0);
    const BOOL prior_radv_enc = (_nEnc > 1) && !mp_on;
    if (nvmtl_g2_runtime_enabled()) {
        if (prior_radv_enc && _nativeRenderG2)
            nvmtl_g2_runtime_capture_note_ineligible(_nativeRenderG2, NVMTL_G2_FB_UNSUPPORTED_STATE);
        nvmtl_g2_runtime_capture_pass(e, d, prior_radv_enc);
        if (prior_radv_enc && e->_g2Cap)
            nvmtl_g2_runtime_capture_note_ineligible(e->_g2Cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
    } else if (nvmtl_g1_runtime_enabled()) {
        if (prior_radv_enc && _nativeRender)
            nvmtl_g1_runtime_capture_note_ineligible(_nativeRender, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        nvmtl_g1_runtime_capture_pass(e, d, prior_radv_enc);
        if (prior_radv_enc && e->_g1Cap)
            nvmtl_g1_runtime_capture_note_ineligible(e->_g1Cap, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
    }
    return e;
}
- (void)nvmtlQueueDrawablePresentation:(dispatch_block_t)action {
    if (!_presentations) _presentations = [NSMutableArray new];
    [_presentations addObject:[action copy]];
    _nPresent++;
}
- (void)nvmtlRecordDrawable:(id<MTLDrawable>)drawable presentation:(dispatch_block_t)action {
    if (!drawable || _committed) return;
    if (_strictSubmitBuffer || nvmtl_air_native_only()) {
        if (_strictSubmitBuffer && [drawable respondsToSelector:@selector(texture)]) {
            id<MTLTexture> tx = [(id<CAMetalDrawable>)drawable texture];
            NVMTLTexture *texture = [tx isKindOfClass:[NVMTLTexture class]] ? (NVMTLTexture *)tx : nil;
            if (texture && texture->_strictResource) {
                nvmtl_native_resource_info info;
                static const uint32_t present_nop[] = { 0xC0001000u, 0u };
                if (nvmtl_native_resource_get(texture->_strictResource, &info) != 0 ||
                    nvmtl_submit_present_record(_strictSubmitBuffer, present_nop, 2u, info.handle) != 0) {
                    [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native present rejected"}]];
                    return;
                }
                nvmtl_retain_resource(self, texture);
            }
        }
        [self nvmtlQueueDrawablePresentation:action];
        return;
    }
    /* Wave 14D (Item 257): resolve the drawable backing ONCE for both the unified-bus present record and
     * the native-present descriptor. Host-backed CAMetalLayer drawables have no _backBuf; their VMID-B
     * VA comes from the selector-23 import cache (same path the proven native present uses), with the
     * lease pinned on this command buffer until completion. */
    const BOOL bus_on = nvmtl_native_bus_objc_is_enabled();
    const BOOL present_optin = nvmtl_vk_native_present_optin_process() != 0;
    NVMTLTexture *pt = nil, *root = nil;
    uint32_t sid = 0u, pbpr = 0u;
    uint64_t cookie = 0ull, native_va = 0ull, plen = 0ull;
    /* Default RADV presents skip the drawable query/backing resolution entirely. */
    if (bus_on || present_optin) {
        pt = [drawable respondsToSelector:@selector(texture)]
            ? (NVMTLTexture *)[(id<CAMetalDrawable>)drawable texture] : nil;
        root = (pt && pt->_parent) ? pt->_parent : pt;
        if (root && root->_surf) sid = (uint32_t)IOSurfaceGetID(root->_surf);
    }
    if (pt && root && (bus_on || root->_drawable)) {
        if (sid && root->_hostOn) {
            root->_ssWantShare = YES;
            nvmtl_surface_ensure_shared(root);
        }
        if (sid) (void)nvmtl_surf_share_cookie(sid, &cookie);
        if (root->_backBuf && root->_backBuf->_nativeBuf && root->_backBuf->_b.size > root->_backOff) {
            native_va = nvmtl_vk_native_buf_va(root->_backBuf->_nativeBuf) + (uint64_t)root->_backOff;
            plen = (uint64_t)(root->_backBuf->_b.size - root->_backOff);
        } else if (root->_surf && root->_hostOn) {
            native_va = nvmtl_bus_iosurf_vmidb_pin(self, pt);
        }
        pbpr = (uint32_t)root->_backBPR;
        if (pbpr == 0u && root->_surf)
            pbpr = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(root->_surf, root->_plane);
        if (pbpr == 0u && root->_surf) pbpr = (uint32_t)IOSurfaceGetBytesPerRow(root->_surf);
        if (plen == 0ull && root->_surf) plen = (uint64_t)IOSurfaceGetAllocSize(root->_surf);
    }
    if (bus_on) {
        nvmtl_native_bus_objc_decision dec;
        uint32_t w = root ? (uint32_t)[root width] : 0u;
        uint32_t h = root ? (uint32_t)[root height] : 0u;
        int pfmt = 0xE1;
        if (root) {
            switch (root->_fmt) {
                case MTLPixelFormatBGRA8Unorm: pfmt = 1; break;
                case MTLPixelFormatBGRA8Unorm_sRGB: pfmt = 2; break;
                case MTLPixelFormatRGBA16Float: pfmt = 3; break;
                case MTLPixelFormatBGR10A2Unorm: pfmt = 4; break;
                default: pfmt = 0xE1; break;
            }
        }
        const nvmtl_native_bus_objc_gate pg = (root && w > 0u && h > 0u)
            ? nvmtl_native_bus_objc_encode_present_record((__bridge void *)self, sid, native_va, plen,
                    w, h, pbpr, pfmt, 0, cookie, 0, &dec)
            : NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH;
        if (pg == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(self, NVMTL_NATIVE_BUS_OBJC_ENTRY_PRESENT, &dec);
            return;
        }
        nvmtl_native_bus_note_gate(self, pg, NVMTL_NATIVE_BUS_OBJC_ENTRY_PRESENT, "present.drawable", &dec);
    }
    {
        extern void nvmtl_vk_submit_wait_stats(uint64_t *total_ns, uint64_t *waits);
        static int off = -1;
        if (off < 0) { const char *e = getenv("NVMTL_NO_FPS"); off = NVMTL_RELEASE ? 1 : (e && *e && *e != '0') ? 1 : 0; }
        if (!off) {
            static _Atomic uint64_t frames, t0, lastn, lastwns, lastwaits;
            const uint64_t n = atomic_fetch_add(&frames, 1) + 1;
            const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            uint64_t t = atomic_load(&t0);
            if (!t) atomic_store(&t0, now);
            else if (now - t >= 2000000000ull) {
                uint64_t wns = 0, waits = 0;
                nvmtl_vk_submit_wait_stats(&wns, &waits);
                const uint64_t dn = n - atomic_load(&lastn);
                const uint64_t dwns = wns - atomic_load(&lastwns);
                const uint64_t dwaits = waits - atomic_load(&lastwaits);
                const double secs = (double)(now - t) / 1e9;
                nvlog("fps: %.2f over %.1f s (%llu frames, %llu total); CPU blocked on the GPU %.1f%% of wall "
                      "across %llu submits (%.2f ms each, %.1f submits per frame)",
                      (double)dn / secs, secs, (unsigned long long)dn, (unsigned long long)n,
                      100.0 * (double)dwns / (double)(now - t), (unsigned long long)dwaits,
                      dwaits ? (double)dwns / (double)dwaits / 1e6 : 0.0,
                      dn ? (double)dwaits / (double)dn : 0.0);
                {
                    static FILE *ff; static long fbytes;
                    if (!ff) { char fp[512]; const char *td = getenv("TMPDIR"); snprintf(fp, sizeof fp, "%s/nvmtl-fps-%d.log", td && *td ? td : "/tmp", (int)getpid()); ff = fopen(fp, "a"); }
                    if (ff && fbytes < (1 << 20)) {
                        time_t tt = time(NULL); struct tm lt; localtime_r(&tt, &lt);
                        fbytes += fprintf(ff, "%02d:%02d:%02d fps %.2f frames %llu gpuwait %.1f%% submits/frame %.1f\n", lt.tm_hour, lt.tm_min, lt.tm_sec,
                                          (double)dn / secs, (unsigned long long)dn, 100.0 * (double)dwns / (double)(now - t), dn ? (double)dwaits / (double)dn : 0.0);
                        fflush(ff);
                    }
                }
                atomic_store(&t0, now); atomic_store(&lastn, n);
                atomic_store(&lastwns, wns); atomic_store(&lastwaits, waits);
            }
        }
    }
    if ([drawable respondsToSelector:@selector(texture)]) {
        _present = (NVMTLTexture *)[(id<CAMetalDrawable>)drawable texture];
        nvmtl_surf_dirty(self, _present);
    }
    [self nvmtlQueueDrawablePresentation:action];
    if (nvmtl_g1_shadow_enabled()) nvmtl_g1_shadow_note_frame_boundary();

    /* Wave 7C / P10-3b: record the linear IOSurface present descriptor for the opt-in native
     * present fence-sync path (NVMTL_RENDER_PRESENT=1). Default OFF: descriptor stays absent and
     * every present keeps the untouched RADV completion path. */
    if (present_optin && _present) {
        NVMTLTexture *p_pt = _present;
        NVMTLTexture *p_root = p_pt->_parent ? p_pt->_parent : p_pt;
        if (p_root->_surf && p_root->_hostOn && p_root->_drawable) {
            const uint32_t p_sid = (p_root->_surf) ? (uint32_t)IOSurfaceGetID(p_root->_surf) : sid;
            if (p_sid != 0u && native_va != 0ull && (native_va & 255ull) == 0ull &&
                cookie != 0ull && pbpr != 0u && plen != 0ull) {
                _presentDesc.surface_id = p_sid;
                _presentDesc.plane = (uint32_t)p_root->_plane;
                _presentDesc.share_cookie = cookie;
                _presentDesc.gpu_va = native_va;
                _presentDesc.width = (uint32_t)[p_pt width];
                _presentDesc.height = (uint32_t)[p_pt height];
                _presentDesc.bytes_per_row = pbpr;
                _presentDesc.length = plen;
                switch (p_root->_fmt) {
                    case MTLPixelFormatBGRA8Unorm: _presentDesc.format = NVMTL_PRESENT_FMT_BGRA8_UNORM; break;
                    case MTLPixelFormatBGRA8Unorm_sRGB: _presentDesc.format = NVMTL_PRESENT_FMT_BGRA8_SRGB; break;
                    default: _presentDesc.format = NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8; break;
                }
                _presentDesc.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
                _presentDesc.fourcc = 0u;
                _presentDesc.share_format = 0u;
                _presentFenceVa = 0x000100A00000ull; /* fixed per-queue 64-bit EOP fence witness slot */
                /* Wave 14 W14-NM2: bounded drawable identity cache + monotonic per-frame fence
                 * sequence. A resize / reallocated IOSurface with the same id but different
                 * geometry, pitch, VA or cookie retires the stale slot and assigns a fresh fence
                 * sequence, so back-to-back frames never reuse a stale descriptor. */
                nvmtl_present_identity pid;
                uint64_t pfence = 0ull;
                if (nvmtl_present_identity_from_desc(&_presentDesc, &pid) &&
                    nvmtl_present_pool_acquire(nvmtl_present_pool_get(), &pid, &pfence, NULL) == 0) {
                    _presentFenceSeq = pfence;
                    /* W12-NM1 / W13-NM2: classify window attachment only on the opt-in native-present
                     * path (default RADV applications never pay for the layer/window query). */
                    _presentDrawableLayer = nvmtl_present_drawable_layer(drawable);
                    _presentWindowAttached = nvmtl_present_drawable_window_attached(drawable) ? YES : NO;
                    _hasPresentDesc = YES;
                } else {
                    static int said_pool;
                    if (!said_pool++) nvlog("native present: drawable pool refused identity; RADV present fallback");
                }
            } else {
                static int said_no_desc;
                if (!said_no_desc++) {
                    nvlog("native present: opt-in active but drawable descriptor unavailable "
                          "(sid=%u va=0x%llx pitch=%u len=%llu cookie=%llu); RADV present fallback",
                          p_sid, (unsigned long long)native_va, pbpr, (unsigned long long)plen,
                          (unsigned long long)cookie);
                }
            }
        } else {
            static int said_no_surface;
            if (!said_no_surface++) {
                nvlog("native present: opt-in active but drawable has no host-backed IOSurface "
                      "(surf=%d hostOn=%d drawable=%d); RADV present fallback",
                      p_root->_surf ? 1 : 0, p_root->_hostOn ? 1 : 0, p_root->_drawable ? 1 : 0);
            }
        }
    }
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self nvmtlRecordDrawable:drawable presentation:^{ [drawable present]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)t {
    [self nvmtlRecordDrawable:drawable presentation:^{ [drawable presentAtTime:t]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)d {
    [self nvmtlRecordDrawable:drawable presentation:^{ [drawable presentAfterMinimumDuration:d]; }];
}

- (void)pushDebugGroup:(NSString *)g { nvtrace("GROUP %s", g.UTF8String ?: "?"); }
- (void)popDebugGroup {}
- (void)encodeSignalEvent:(id<MTLEvent>)e value:(uint64_t)v {
    if (_strictSubmitBuffer && [e isKindOfClass:[NVMTLEvent class]]) {
        NVMTLEvent *event = (NVMTLEvent *)e;
        if (event->_strictSync && nvmtl_native_sync_signal(event->_strictSync, v) != 0)
            [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native event signal rejected"}]];
        return;
    }
    if (_strictSubmitBuffer && [e isKindOfClass:[NVMTLSharedEvent class]]) {
        NVMTLSharedEvent *event = (NVMTLSharedEvent *)e;
        if (event->_strictSync && nvmtl_native_sync_signal(event->_strictSync, v) != 0)
            [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native shared event signal rejected"}]];
        return;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_event_signal((__bridge void *)self, (__bridge void *)e, v, 1, &dec);
        if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(self, NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT, &dec);
            return;
        }
        nvmtl_native_bus_note_gate(self, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT, "event.signal", &dec);
    }
    [self nvmtlRecordSignal:e value:v];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)e value:(uint64_t)v {
    if (_strictSubmitBuffer && [e isKindOfClass:[NVMTLEvent class]]) {
        NVMTLEvent *event = (NVMTLEvent *)e;
        if (event->_strictSync && nvmtl_native_sync_wait(event->_strictSync, v, 1000000000ull) != 0)
            [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native event wait rejected"}]];
        return;
    }
    if (_strictSubmitBuffer && [e isKindOfClass:[NVMTLSharedEvent class]]) {
        NVMTLSharedEvent *event = (NVMTLSharedEvent *)e;
        if (event->_strictSync && nvmtl_native_sync_wait(event->_strictSync, v, 1000000000ull) != 0)
            [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"strict native shared event wait rejected"}]];
        return;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        const nvmtl_native_bus_objc_gate g = nvmtl_native_bus_objc_encode_event_wait((__bridge void *)self, (__bridge void *)e, v, 1, &dec);
        if (g == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvmtl_native_bus_objc_reject_command(self, NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT, &dec);
            return;
        }
        nvmtl_native_bus_note_gate(self, g, NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT, "event.wait", &dec);
    }
    [self nvmtlRecordWait:e value:v];
}
// Whether cb wrote an IOSurface (its parts' dirtied surfaces), which something outside this queue may read: the display
// pipe, a capture's CPU lock, another process.
static BOOL nvmtl_cb_writes_surfaces(NVMTLCommandBuffer *cb) {
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) return YES;
    }
    return NO;
}
// The display-pipe swap follows this call immediately in WindowServer. NVAccel
// cannot order that swap after an NVK fence, so wait for the pixels to finish
// before allowing the surface to become scanout. Other applications keep the
// normal submission-only contract.
- (BOOL)commitAndWaitUntilSubmitted {
    static int ws = -1, internalWait = -1;
    if (ws < 0) ws = (getprogname() && !strcmp(getprogname(), "WindowServer")) ? 1 : 0;
    if (internalWait < 0) {
        const char *e = getenv("NVMTL_WS_WAIT_INTERNAL");
        const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();
        const int profileInternal = profile ? profile->runtime.ws_wait_internal : NVMTL_RUNTIME_INHERIT;
        internalWait = nvmtl_runtime_flag_resolve(profileInternal, e && e[0] == '1');
    }
    [self commit];
    // nvmtl_ws_kernel_waits: the swap waits for this composite in NVAccel instead (nvmtl_ws_mark_pending at commit).
    // Without it WindowServer still waits here only for a command buffer that wrote an IOSurface. CoreAnimation's
    // offscreen passes (its set_surface flushes) draw into the plugin's own textures, which only later work on this
    // in-order queue reads; waiting for each of them serialised CPU and GPU, 1.8 ms a frame while a Phone window was
    // dragged (2026-10-21). NVMTL_WS_WAIT_INTERNAL=1 waits for those again.
    if (ws && !nvmtl_ws_kernel_waits() && (internalWait || nvmtl_cb_writes_surfaces(self))) [self waitUntilCompleted];
    else [self waitUntilScheduled];
    return self.status != MTLCommandBufferStatusError;
}
static void nvmtl_native_drain_prior_radv_on_queue(NVMTLCommandBuffer *self);

static void nvmtl_bus_takeover_collect_set(NSSet *set, void ***arr, uint32_t *count, uint32_t *cap)
{
    if (!set) return;
    for (id r in set) {
        void *nb = NULL;
        if ([r isKindOfClass:[NVMTLBuffer class]]) {
            nb = ((NVMTLBuffer *)r)->_nativeBuf;
        } else if ([r isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *t = (NVMTLTexture *)r;
            NVMTLTexture *root = t->_parent ? t->_parent : t;
            if (root->_backBuf) nb = root->_backBuf->_nativeBuf;
        }
        if (!nb) continue;
        int dup = 0;
        for (uint32_t i = 0u; i < *count; i++) {
            if ((*arr)[i] == nb) { dup = 1; break; }
        }
        if (dup) continue;
        if (*count >= *cap) {
            uint32_t ncap = (*cap) ? (*cap * 2u) : 16u;
            void **nptr = (void **)realloc(*arr, (size_t)ncap * sizeof(void *));
            if (!nptr) return;
            *arr = nptr;
            *cap = ncap;
        }
        (*arr)[(*count)++] = nb;
    }
}

static void nvmtl_native_bus_takeover_done(void *user, int queue_kind, uint64_t submit_seq, int status)
{
    (void)queue_kind;
    (void)submit_seq;
    NVMTLBusTakeoverCtx *ctx = (__bridge_transfer NVMTLBusTakeoverCtx *)user;
    const int ok = (status == NVMTL_NATIVE_BUS_OBJC_STATUS_OK) ? 1 : 0;
    for (uint32_t i = 0u; i < ctx->nNativeBufs; i++) {
        nvmtl_vk_native_buf_release(ctx->nativeBufs[i], ok);
    }
    free(ctx->nativeBufs);
    ctx->nativeBufs = NULL;
    ctx->nNativeBufs = 0u;
    if (ok && ctx->signals.count) {
        for (NSArray *s in ctx->signals) {
            id ev = s[0];
            uint64_t val = [s[1] unsignedLongLongValue];
            if ([ev respondsToSelector:@selector(setSignaledValue:)]) {
                ((void(*)(id,SEL,uint64_t))objc_msgSend)(ev, @selector(setSignaledValue:), val);
            }
        }
    }
    [ctx->cb nvmtlFinishNativeStatus:ok ? NVMTL_PM4_OK : NVMTL_PM4_ERR_TRANSPORT];
}
- (void)commit {
    /* W13-NM2: presentDrawable: may be recorded before the layer is attached/ordered (first frame
     * between orderFront and the runloop tick). Re-check once at commit on the caller's thread; the
     * helper only queries AppKit on the main thread and never initializes AppKit from a CLI process. */
    if (_hasPresentDesc && !_presentWindowAttached && _presentDrawableLayer)
        _presentWindowAttached = nvmtl_present_layer_window_attached(_presentDrawableLayer) ? YES : NO;
    if (_strictSubmitBuffer) {
        if (_committed) return;
        _committed = YES;
        if (_strictRenderCapture && _nEnc > _nEnd)
            nvmtl_strict_render_enc_fail(self, @"strict native render commit requires endEncoding");
        if (self.error) {
            nvmtl_submit_command_buffer_destroy(_strictSubmitBuffer);
            _strictSubmitBuffer = NULL;
            [self nvmtlFinishNativeStatus:NVMTL_PM4_ERR_ARG];
            return;
        }
        if (!_strictRenderCapture || !nvmtl_air_render_capture_draw_count(_strictRenderCapture)) {
            static const uint32_t nop[] = { 0xC0001000u, 0u };
            const nvmtl_submit_operation op = { .operation_kind = NVMTL_SUBMIT_SYNC, .kind = NVMTL_NATIVE_QUEUE_GFX,
                .pm4 = nop, .pm4_dwords = 2u };
            (void)nvmtl_submit_command_buffer_record(_strictSubmitBuffer, &op);
        }
        dispatch_async(_queue->_strictSubmitWork, ^{
            uint64_t sequence = 0u;
            const nvmtl_native_status submit = nvmtl_submit_command_buffer_commit(self->_strictSubmitBuffer, NULL, NULL, &sequence);
            self->_strictSubmitSequence = sequence;
            if (submit == 0) [self nvmtlMarkScheduled];
            const nvmtl_native_status wait = sequence ?
                nvmtl_submit_command_buffer_wait_completed(self->_strictSubmitBuffer, 0u) : submit;
            [self nvmtlFinishNativeStatus:submit == 0 && wait == 0 ? NVMTL_PM4_OK : NVMTL_PM4_ERR_ARG];
        });
        return;
    }
#if defined(NVMTL_NATIVE_FRONTEND) && NVMTL_NATIVE_FRONTEND
    if (nvmtl_native_frontend_objc_handle_commit((__bridge void *)self)) return;
#endif
    if (_strictRenderCapture) {
        /* Item 325: strict AIR renders are captured and validated offline only.
         * No Vulkan/native submission is performed; the constant VS output is a
         * degenerate triangle, so only pipeline preparation is validated and no
         * valid pixels are claimed. */
        char verr[256];
        verr[0] = 0;
        const uint32_t nd = nvmtl_air_render_capture_draw_count(_strictRenderCapture);
        const uint32_t nc = _strictCapture ? nvmtl_air_compute_capture_dispatch_count(_strictCapture) : 0u;
        NSString *msg;
        if (nc != 0u) {
            msg = @"strict AIR offline capture refused (mixed compute and render encoders are not supported): GPU submission disabled in strict mode";
        } else if (_nEnc > _nEnd) {
            msg = @"strict AIR offline capture refused (render encoder still open): endEncoding is required before commit; GPU submission disabled in strict mode";
        } else {
            const int vrc = nvmtl_air_render_capture_validate(_strictRenderCapture, verr, sizeof verr);
            if (vrc == NVMTL_AIR_RENDER_OK) {
                nvmtl_air_render_draw_record_t dr;
                memset(&dr, 0, sizeof dr);
                const int has_vbo = (nd > 0u &&
                    nvmtl_air_render_capture_draw_record(_strictRenderCapture, 0u, &dr) == NVMTL_AIR_RENDER_OK &&
                    dr.vertex_buffer_count != 0u);
                BOOL nativeLayout = YES;
                for (uint32_t i = 0; i < nd; i++) {
                    if (nvmtl_air_render_capture_draw_record(_strictRenderCapture, i, &dr) == NVMTL_AIR_RENDER_OK &&
                        !nvmtl_air_render_draw_has_native_layout(&dr)) {
                        nativeLayout = NO;
                        break;
                    }
                }
                (void)nvmtl_air_render_capture_draw_record(_strictRenderCapture, 0u, &dr);
                if (!nativeLayout) {
                    msg = [NSString stringWithFormat:@"strict AIR offline capture validated (%u render draw(s), including vertex layouts requiring shader ABI support); GPU submission disabled in strict mode", nd];
                } else if (has_vbo && dr.pipeline.vs.vs_param_exports == 1u) {
                    msg = [NSString stringWithFormat:@"strict AIR offline capture validated (%u render draw(s): ABI/ISA/stage-interface/interpolated varying slot/vertex-buffer bindings/lifetime/bounds/PM4 OK; interpolated vertex-color triangle geometry verified by CPU barycentric reference over decoded VS/PS semantics only, GPU pixels not claimed); GPU submission disabled in strict mode", nd];
                } else if (has_vbo) {
                    msg = [NSString stringWithFormat:@"strict AIR offline capture validated (%u render draw(s): ABI/ISA/stage-interface/vertex-buffer bindings/lifetime/bounds/PM4 OK; vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only, GPU pixels not claimed); GPU submission disabled in strict mode", nd];
                } else {
                    msg = [NSString stringWithFormat:@"strict AIR offline capture validated (%u render draw(s): ABI/ISA/stage-interface/bindings/lifetime/bounds/PM4 OK; constant VS pipeline preparation only, degenerate triangle, no valid pixels claimed); GPU submission disabled in strict mode", nd];
                }
            } else {
                msg = [NSString stringWithFormat:@"strict AIR offline capture refused (%s): %s; GPU submission disabled in strict mode",
                       nvmtl_air_render_status_str(vrc), verr[0] ? verr : "invalid capture"];
            }
        }
        NSError *serr = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                            code:MTLCommandBufferErrorInternal
                                        userInfo:@{ NSLocalizedDescriptionKey: msg }];
        [self nvmtlMarkScheduled];
        [self nvmtlRecordEncodingError:serr];
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_ERROR);
        _committed = YES;
        [_completionCondition lock];
        if (!_cbError) {
            _cbError = serr;
        } else if (![_cbError.localizedDescription containsString:@"GPU submission disabled in strict mode"]) {
            NSString *combined = [NSString stringWithFormat:@"%@; %@",
                                  _cbError.localizedDescription ?: @"strict AIR capture error", msg];
            _cbError = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                           code:MTLCommandBufferErrorInternal
                                       userInfo:@{ NSLocalizedDescriptionKey: combined }];
        }
        _cbstatus = MTLCommandBufferStatusError;
        _executionDone = YES;
        [_completionCondition broadcast];
        [_completionCondition unlock];
        [_parts removeAllObjects];
        [_scratch removeAllObjects];
        [(NVMTLResSet *)_resources removeAllObjects];
        nvmtl_bus_iosurf_leases_clear(self);
        [self nvmtlFinishCallbacks];
        return;
    }
    if (_strictCapture) {
        /* Item 323: strict AIR computes are captured and validated offline only.
         * No Vulkan/native submission is performed and completion is reported as
         * an error with the explicit capture-validated/refused reason rather than
         * faking a successful GPU execution. */
        char verr[256];
        verr[0] = 0;
        const int vrc = nvmtl_air_compute_capture_validate(_strictCapture, verr, sizeof verr);
        const uint32_t nd = nvmtl_air_compute_capture_dispatch_count(_strictCapture);
        NSString *msg;
        if (_nEnc > _nEnd) {
            msg = @"strict AIR offline capture refused (compute encoder still open): endEncoding is required before commit; GPU submission disabled in strict mode";
        } else if (vrc == NVMTL_AIR_COMPUTE_OK) {
            msg = [NSString stringWithFormat:@"strict AIR offline capture validated (%u dispatch(es): ABI/ISA/bindings/lifetime/bounds OK); GPU submission disabled in strict mode", nd];
        } else {
            msg = [NSString stringWithFormat:@"strict AIR offline capture refused (%s): %s; GPU submission disabled in strict mode",
                   nvmtl_air_compute_status_str(vrc), verr[0] ? verr : "invalid capture"];
        }
        NSError *serr = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                            code:MTLCommandBufferErrorInternal
                                        userInfo:@{ NSLocalizedDescriptionKey: msg }];
        /* Honor scheduled-handler contracts before the terminal error state. */
        [self nvmtlMarkScheduled];
        [self nvmtlRecordEncodingError:serr];
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_ERROR);
        _committed = YES;
        [_completionCondition lock];
        if (!_cbError) {
            _cbError = serr;
        } else if (![_cbError.localizedDescription containsString:@"GPU submission disabled in strict mode"]) {
            NSString *combined = [NSString stringWithFormat:@"%@; %@",
                                  _cbError.localizedDescription ?: @"strict AIR capture error", msg];
            _cbError = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                           code:MTLCommandBufferErrorInternal
                                       userInfo:@{ NSLocalizedDescriptionKey: combined }];
        }
        _cbstatus = MTLCommandBufferStatusError;
        _executionDone = YES;
        [_completionCondition broadcast];
        [_completionCondition unlock];
        [_parts removeAllObjects];
        [_scratch removeAllObjects];
        [(NVMTLResSet *)_resources removeAllObjects];
        nvmtl_bus_iosurf_leases_clear(self);
        [self nvmtlFinishCallbacks];
        return;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0) &&
        nvmtl_native_bus_objc_takeover_enabled()) {
        /* Preserve strict Metal FIFO order on this queue across RADV -> Bus TAKEOVER transitions. */
        nvmtl_native_drain_prior_radv_on_queue(self);
        BOOL blocked_by_enqueued = NO;
        @synchronized ([NVMTLCommandBuffer class]) {
            NSMutableArray *reservations = _queue ? _queue->_reservations : nil;
            for (NVMTLQueueReservation *r in reservations) {
                NVMTLCommandBuffer *other = r->buffer;
                if (!other) continue;
                if (other == self) break;
                if (!other->_committed && !other->_executionDone) {
                    blocked_by_enqueued = YES;
                    break;
                }
            }
        }
        if (!blocked_by_enqueued) {
            NVMTLBusTakeoverCtx *ctx = [NVMTLBusTakeoverCtx new];
            ctx->cb = self;
            uint32_t nbCap = 0u;
            nvmtl_bus_takeover_collect_set(_resources, &ctx->nativeBufs, &ctx->nNativeBufs, &nbCap);
            NSMutableArray *sigs = nil;
            for (id p in _parts) {
                if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
                NVMTLSubmissionPart *part = (NVMTLSubmissionPart *)p;
                nvmtl_bus_takeover_collect_set(part->resources, &ctx->nativeBufs, &ctx->nNativeBufs, &nbCap);
                if (part->signalEvent) {
                    if (!sigs) sigs = [NSMutableArray new];
                    [sigs addObject:@[part->signalEvent, @(part->value)]];
                }
                for (NSArray *s in part->signals) {
                    if (!sigs) sigs = [NSMutableArray new];
                    [sigs addObject:s];
                }
            }
            for (NSArray *s in _g79Sig) {
                if (!sigs) sigs = [NSMutableArray new];
                [sigs addObject:s];
            }
            ctx->signals = sigs;
            for (uint32_t i = 0u; i < ctx->nNativeBufs; i++) {
                nvmtl_vk_native_buf_acquire(ctx->nativeBufs[i]);
            }
            void *user = (__bridge_retained void *)ctx;
            const int tk = nvmtl_native_bus_objc_commit((__bridge void *)self,
                                                        nvmtl_native_bus_takeover_done, user);
            if (tk == 1) {
                /* The bus session owns the GPU work now. Throw away the unused RADV recording so nothing executes
                 * twice, publish Committed/Scheduled, and let the EOP-retirement callback finish the command buffer. */
                for (id p in _parts) {
                    if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
                    NVMTLSubmissionPart *part = (NVMTLSubmissionPart *)p;
                    if (part->commands.cb) nvmtl_vk_cmd_abandon(&part->commands);
                    memset(&part->commands, 0, sizeof part->commands);
                }
                [_parts removeAllObjects];
                [_g79Sig removeAllObjects];
                [_g79Promised removeAllObjects];
                if (_c.cb) nvmtl_vk_cmd_abandon(&_c);
                memset(&_c, 0, sizeof _c);
                _committed = YES;
                [_completionCondition lock];
                const BOOL done = _executionDone;
                if (!done) _cbstatus = MTLCommandBufferStatusCommitted;
                [_completionCondition unlock];
                if (!done) [self nvmtlMarkScheduled];
                return;
            }
            NVMTLBusTakeoverCtx *unused = (__bridge_transfer NVMTLBusTakeoverCtx *)user;
            for (uint32_t i = 0u; i < unused->nNativeBufs; i++) {
                nvmtl_vk_native_buf_release(unused->nativeBufs[i], 0);
            }
            free(unused->nativeBufs);
            unused->nativeBufs = NULL;
            unused->nNativeBufs = 0u;
            if (tk < 0) {
                nvmtl_native_bus_objc_decision dec;
                memset(&dec, 0, sizeof(dec));
                dec.verdict = NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID;
                dec.reason = NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED;
                dec.operation = "objc.takeover";
                nvmtl_native_bus_objc_reject_command(self, NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT, &dec);
            }
        }
    }
    nvmtl_native_bus_objc_session_finish((__bridge void *)self, 0);
    [self nvmtlSubmitWithEvents];
    // NVMTL_DEBUG_WAIT_EACH=1: every command buffer is waited for and its completion traced, so a GPU hang is pinned to
    // the command buffer (and the debug groups traced before it) that never finished. A diagnostic: it serialises the app.
    static int each = -1; if (each < 0) { const char *e = getenv("NVMTL_DEBUG_WAIT_EACH"); each = e && e[0] == '1'; }
    if (each) { static _Atomic unsigned long n; const unsigned long k = ++n; nvtrace("CB commit #%lu %s", k, _label.UTF8String ?: "");
        [self waitUntilCompleted]; nvtrace("CB done #%lu status %ld", k, (long)self.status); }
    if (!each) (void)nvmtl_surface_commit_wait(self);
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    if (_strictCapture) {
        NVMTLComputeCommandEncoder *e = [NVMTLComputeCommandEncoder new];
        e->_cb = self; _nEnc++;
        return e;
    }
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)self, "encoder.compute");
    nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_OTHER);
    if (_nativeRenderMP) nvmtl_mp_cb_capture_note_ineligible(_nativeRenderMP, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    nvmtl_blit_cb_mark_ineligible(self, NVMTL_BLIT_FB_INELIGIBLE_OP);
    NVMTLComputeCommandEncoder *e = [NVMTLComputeCommandEncoder new]; e->_cb = self; _nEnc++; return e;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)t {
    NVMTLComputeCommandEncoder *e = (NVMTLComputeCommandEncoder *)[self computeCommandEncoder];
    e->_e78Concurrent = t == MTLDispatchTypeConcurrent; return e; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d {
    return [self computeCommandEncoderWithDispatchType:d ? d.dispatchType : MTLDispatchTypeSerial]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d { return [self blitCommandEncoder]; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)d { return nil; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    if (_strictCapture && !_strictSubmitBuffer) {
        nvlog("strict AIR mode: blit encoder is not supported (no legacy Vulkan/RADV fallback)");
        [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
            userInfo:@{ NSLocalizedDescriptionKey: @"strict AIR mode: blit encoder is not supported (no legacy Vulkan/RADV fallback)" }]];
        return nil;
    }
    /* Wave 17 W17-NM1: one blit encoder after render encoder(s) may join the mixed Render G2 -> Blit chain;
     * any other interleaving (prior compute/other/blit encoder) still latches the multi-pass capture ineligible. */
    const int prior_non_render = nvmtl_cb_prior_has_non_render(self);
    nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_BLIT);
    if (_nativeRenderMP && prior_non_render)
        nvmtl_mp_cb_capture_note_ineligible(_nativeRenderMP, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    nvmtl_cb_mark_native_ineligible(self, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    if (nvmtl_vk_native_blit_optin_process()) _nativeBlitUsed = YES;
    nvmtl_g79_flush(self);
    NVMTLBlitCommandEncoder *e = [NVMTLBlitCommandEncoder new]; e->_cb = self; _nEnc++; return e;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0))
        nvmtl_native_bus_objc_mark_unsupported((__bridge void *)self, "encoder.acceleration_structure");
    nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_OTHER);
    if (_nativeRenderMP) nvmtl_mp_cb_capture_note_ineligible(_nativeRenderMP, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    nvmtl_cb_mark_native_ineligible(self, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_blit_cb_mark_ineligible(self, NVMTL_BLIT_FB_INELIGIBLE_OP);
    nvmtl_g79_flush(self);
    NVMTLAccelerationStructureCommandEncoder *e = [NVMTLAccelerationStructureCommandEncoder new]; e->_cb = self; _nEnc++; return e;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)d { return [self accelerationStructureCommandEncoder]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)h {
    if (!h) return;
    MTLCommandBufferHandler copy = [h copy];
    BOOL late;
    [_completionCondition lock];
    if (!_handlers) _handlers = [NSMutableArray new];
    late = nvmtl_cb_late_handler(&_fault, _completionReady) != 0;
    if (!late) [_handlers addObject:copy]; else _nHandlers++;
    [_completionCondition unlock];
    // Apple's contract: a handler added after completion is called anyway. It runs on the same ordered callback
    // queue as the handlers of the completion transition, so ordering within one command buffer is preserved.
    if (late) [self nvmtlDispatchHandlers:@[copy] scheduled:NO];
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)h {
    if (!h) return;
    MTLCommandBufferHandler copy = [h copy];
    BOOL late;
    [_completionCondition lock];
    if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray new];
    late = _wasScheduled;
    if (!late) [_scheduledHandlers addObject:copy];
    [_completionCondition unlock];
    if (late) [self nvmtlDispatchHandlers:@[copy] scheduled:YES];
}
- (void)enqueue {
    @synchronized ([NVMTLCommandBuffer class]) {
        _nEnqueue++; [self nvmtlReserveQueue];
        [_completionCondition lock];
        if (_cbstatus == MTLCommandBufferStatusNotEnqueued) _cbstatus = MTLCommandBufferStatusEnqueued;
        [_completionCondition unlock];
    }
}
- (void)dealloc {
    if (_strictSubmitBuffer) { nvmtl_submit_command_buffer_destroy(_strictSubmitBuffer); _strictSubmitBuffer = NULL; }
    nvmtl_native_bus_objc_session_finish((__bridge void *)self, 0);
    nvmtl_bus_iosurf_leases_clear(self);
    nvmtl_res2_cb_done(self);
    if (_native) { nvmtl_vk_native_rec_free(_native); _native = NULL; }
    if (_nativeBlit) { nvmtl_vk_native_blit_rec_free(_nativeBlit); _nativeBlit = NULL; }
    if (_nativeRender) { nvmtl_g1_runtime_capture_destroy(_nativeRender); _nativeRender = NULL; }
    if (_nativeRenderG2) { nvmtl_g2_runtime_capture_destroy(_nativeRenderG2); _nativeRenderG2 = NULL; }
    if (_nativeRenderMP) { nvmtl_mp_cb_capture_destroy(_nativeRenderMP); _nativeRenderMP = NULL; }
    if (_strictCapture) { nvmtl_air_compute_capture_destroy(_strictCapture); _strictCapture = NULL; }
    if (_strictRenderCapture) { nvmtl_air_render_capture_destroy(_strictRenderCapture); _strictRenderCapture = NULL; }
    if (!_committed && _c.cb) nvmtl_vk_cmd_abandon(&_c);
    [self nvmtlReleaseCapacity];
    @synchronized ([NVMTLCommandBuffer class]) {
        [self nvmtlReleaseReservation];
        nvmtl_pump_buffers();
    }
}
- (CFTimeInterval)GPUStartTime {
    [_completionCondition lock];
    CFTimeInterval value = _executionDone && !_cbError ? _gpuStart : 0;
    [_completionCondition unlock]; return value;
}
- (CFTimeInterval)GPUEndTime {
    [_completionCondition lock];
    CFTimeInterval value = _executionDone && !_cbError ? _gpuEnd : 0;
    [_completionCondition unlock]; return value;
}
- (CFTimeInterval)kernelStartTime { return _legacyKernelStart; }
- (CFTimeInterval)kernelEndTime { return _legacyKernelEnd; }
- (void)waitUntilCompleted {
    _nWait++; [_completionCondition lock];
    while (!_completionReady) [_completionCondition wait];
    [_completionCondition unlock];
    // Avoid self-deadlock on re-entrant waits inside callbacks, and bound callback group waits so an app
    // holding its engine lock (e.g. Dawn DeviceBase::mMutex) across waitUntilCompleted while its completedHandler
    // waits for that same lock cannot freeze the process forever.
    if (!dispatch_get_specific(&nvmtl_callback_queue_key)) {
        (void)dispatch_group_wait(_scheduledGroup, dispatch_time(DISPATCH_TIME_NOW, 50ull * NSEC_PER_MSEC));
        (void)dispatch_group_wait(_callbackGroup, dispatch_time(DISPATCH_TIME_NOW, 250ull * NSEC_PER_MSEC));
    }
}
- (void)waitUntilScheduled {
    _nWait++; [_completionCondition lock];
    while (!_wasScheduled && !_executionDone) [_completionCondition wait];
    [_completionCondition unlock];
    if (!dispatch_get_specific(&nvmtl_callback_queue_key))
        (void)dispatch_group_wait(_scheduledGroup, dispatch_time(DISPATCH_TIME_NOW, 50ull * NSEC_PER_MSEC));
}
- (MTLCommandBufferStatus)status { [_completionCondition lock]; MTLCommandBufferStatus s = _cbstatus; [_completionCondition unlock]; return s; }
- (NSError *)error { return _cbError; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (id<MTLDevice>)device { return _queue ? [_queue device] : nil; }
- (void)setLabel:(NSString *)l { _nLabel++; _label = [l copy]; }
- (NSString *)label { return _label; }
@end

@implementation NVMTLCommandQueue
- (NSUInteger)getGPUPriority { return 1; }
- (NSUInteger)getBackgroundGPUPriority { return 2; }
- (void)setSubmissionQueue:(id)q { static int said; if (!said++) nvlog("setSubmissionQueue: %s ignored - this backend has no submission queue (said once)", q ? "a queue" : "nil"); }
- (BOOL)setGPUPriority:(NSUInteger)priority {
    nvlog("queue: GPU priority hint %lu unavailable; retaining fixed backend priority", (unsigned long)priority);
    return NO;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    nvlog("queue: background GPU priority hint %lu unavailable; retaining fixed backend priority", (unsigned long)priority);
    return NO;
}
- (void)addResidencySet:(id<MTLResidencySet>)r {}
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {}
- (void)removeResidencySet:(id<MTLResidencySet>)r {}
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {}
- (void)dealloc { if (_strictSubmitQueue) { nvmtl_submit_queue_destroy(_strictSubmitQueue); _strictSubmitQueue = NULL; } nvmtl_vk_queue_destroy(&_q); }
- (id<MTLCommandBuffer>)commandBuffer {
    if (nvmtl_air_native_only() || _strict) {
        /* Item 323: strict AIR offline capture command buffer; no Vulkan/NVK
         * command pool or queue submission state is created. */
        NVMTLCommandBuffer *cb = [NVMTLCommandBuffer new];
        if (!cb) return nil;
        cb->_queue = self;
        cb->_capacityHeld = NO;
        cb->_resources = [NVMTLResSet new];
        if (_strictSubmitQueue && nvmtl_submit_command_buffer_create(_strictSubmitQueue, &cb->_strictSubmitBuffer) == (nvmtl_native_status)0) {
            if (nvmtl_submit_command_buffer_begin(cb->_strictSubmitBuffer) == (nvmtl_native_status)0)
                cb->_strictNativeSubmission = YES;
            else {
                nvmtl_submit_command_buffer_destroy(cb->_strictSubmitBuffer);
                cb->_strictSubmitBuffer = NULL;
            }
        }
        if (nvmtl_air_compute_capture_create(&cb->_strictCapture, NULL, 0) != NVMTL_AIR_COMPUTE_OK) {
            nvlog("queue: strict AIR capture allocation failed");
            return nil;
        }
        return cb;
    }
    dispatch_semaphore_t cap = nil;
    if (nvmtl_async_commit_on()) {
        @synchronized ([NVMTLCommandQueue class]) { if (!_capacity) _capacity = dispatch_semaphore_create(_capacityCount ? _capacityCount : 64); cap = _capacity; }
        dispatch_semaphore_wait(cap, DISPATCH_TIME_FOREVER);
    }
    NVMTLCommandBuffer *cb = [NVMTLCommandBuffer new];
    if (!cb) { if (cap) dispatch_semaphore_signal(cap); return nil; }
    cb->_queue = self; cb->_capacityHeld = cap != nil;
    // The resource set exists from the start. Every encoder used to create it on first use
    // (`if (!cb->_resources) cb->_resources = [NVMTLResSet new]`), and encoders of one command buffer run on several
    // threads (parallel render encoders, CoreAnimation's async render queue): two threads both saw nil, the second
    // store released the set the first was adding to, and the app died in -[NVMTLResSet addObject:] (__rehash on a freed
    // member) or in its -dealloc - about 14 Macs from 1.15 to 2.0.1 (NotificationCenter, Music, mediaanalysisd, games).
    // The set itself takes a lock for every operation; only its creation was unguarded. The first-use checks now never fire.
    cb->_resources = [NVMTLResSet new];
    if (nvmtl_vk_cmd_begin(&_q, &cb->_c)) {
        // Phase 2 compositor resilience: WindowServer aborts the desktop session if
        // -[MTLCommandQueue commandBuffer] returns nil ("Failed to get a MTLCommandBuffer").
        // Hand WindowServer a synthetic error-carrying command buffer that fails cleanly on commit
        // with MTLCommandBufferStatusError instead of returning nil.
        if (nvmtl_vk_use_synthetic_error_cb()) {
            int vk = 0;
            const char *stage = NULL;
            (void)nvmtl_vk_first_fault(&vk, &stage);
            (void)[cb nvmtlNoteFault:NVMTL_CB_FAULT_LOST vkResult:vk
                              detail:[NSString stringWithFormat:@"%s", stage ?: "compositor recovery fallback"]];
            nvlog("queue: command buffer begin FAILED in compositor %s - returning synthetic error CB instead of nil",
                  getprogname());
            return cb;
        }
        // Non-compositor apps retain the existing refusal contract (nil on backend down).
        nvlog("queue: command buffer begin FAILED in %s - the caller gets nil", getprogname());
        return nil;
    }
    return cb;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _dev; }
- (id)completionQueue { return _completionQueue; }
- (void)setCompletionQueue:(id)q { _completionQueue = q; }
- (NSUInteger)maxCommandBufferCount { return nvmtl_async_commit_on() && _capacityCount ? _capacityCount : 64; }
@end

#pragma mark - residency + events (2026-09-21, honest no-op objects)
@implementation NVMTLResidencySet
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (uint64_t)allocatedSize { uint64_t s = 0; for (id<MTLAllocation> a in _allocs) s += [a allocatedSize]; return s; }
- (void)requestResidency {}
- (void)endResidency {}
- (void)addAllocation:(id<MTLAllocation>)a { if (a) [_allocs addObject:a]; }
- (void)addAllocations:(const id<MTLAllocation> __unsafe_unretained [])a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) if (a[i]) [_allocs addObject:a[i]]; }
- (void)removeAllocation:(id<MTLAllocation>)a { if (a) [_allocs removeObject:a]; }
- (void)removeAllocations:(const id<MTLAllocation> __unsafe_unretained [])a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) if (a[i]) [_allocs removeObject:a[i]]; }
- (void)removeAllAllocations { [_allocs removeAllObjects]; }
- (BOOL)containsAllocation:(id<MTLAllocation>)a { return a && [_allocs containsObject:a]; }
- (NSArray<id<MTLAllocation>> *)allAllocations { return [_allocs copy]; }
- (NSUInteger)allocationCount { return _allocs.count; }
- (void)commit {}
@end
@implementation NVMTLEvent
- (void)dealloc { if (_strictSync) { nvmtl_native_sync_release(_strictSync); _strictSync = NULL; } }
- (instancetype)init { if ((self = [super init])) _condition = [NSCondition new]; return self; }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (uint64_t)signaledValue { return nvmtl_event_read(_condition, &_value); }
- (void)setSignaledValue:(uint64_t)v {
    if (_strictSync) { if (nvmtl_native_sync_host_signal(_strictSync, v) != 0) return; _value = v; return; }
    nvmtl_vk_native_event_host_signal((__bridge void *)self, v);
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_event_host_signal((__bridge void *)self, v, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: event setSignaledValue: fail-closed reject");
            return;
        }
    }
    nvmtl_event_signal(self, _condition, &_value, nil, v);
}
@end
@implementation NVMTLSharedEvent
- (void)dealloc { if (_strictSync) { nvmtl_native_sync_release(_strictSync); _strictSync = NULL; } }
- (instancetype)init { if ((self = [super init])) { _condition = [NSCondition new]; _notifications = [NSMutableArray new]; } return self; }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (uint64_t)signaledValue { return nvmtl_event_read(_condition, &_value); }
- (void)setSignaledValue:(uint64_t)v {
    if (_strictSync) { if (nvmtl_native_sync_host_signal(_strictSync, v) != 0) return; _value = v; return; }
    nvmtl_vk_native_event_host_signal((__bridge void *)self, v);
    if (__builtin_expect(nvmtl_native_bus_objc_is_enabled(), 0)) {
        nvmtl_native_bus_objc_decision dec;
        if (nvmtl_native_bus_objc_encode_event_host_signal((__bridge void *)self, v, &dec) == NVMTL_NATIVE_BUS_OBJC_GATE_REJECT) {
            nvlog("native bus: shared event setSignaledValue: fail-closed reject");
            return;
        }
    }
    nvmtl_event_signal(self, _condition, &_value, _notifications, v);
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    static int said; if (!said++) nvlog("newSharedEventHandle: -> nil (cross-process event sharing is not built; this event lives in pid %d only)", getpid());
    return nil; }
- (void)notifyListener:(MTLSharedEventListener *)l atValue:(uint64_t)v block:(MTLSharedEventNotificationBlock)b {
    nvmtl_event_notify(self, _condition, &_value, _notifications, l, v, b);
}
- (BOOL)waitUntilSignaledValue:(uint64_t)v timeoutMS:(uint64_t)ms {
    return nvmtl_event_wait(_condition, &_value, v, ms);
}
@end

typedef enum : uint8_t {
    NVP_INV = 0, NVP_PIPE, NVP_DS, NVP_VBUF, NVP_FBUF, NVP_VTEX, NVP_FTEX, NVP_VSAMP, NVP_FSAMP,
    NVP_CULL, NVP_WIND, NVP_FILL, NVP_SREF, NVP_SREF2, NVP_VIEWPORT, NVP_SCISSOR, NVP_DEPTHBIAS, NVP_BLENDCOL,
    NVP_DRAWIDX, NVP_DRAWIDX5, NVP_DRAW, NVP_DRAW3, NVP_USERES, NVP_USERES3, NVP_VBYTES, NVP_FBYTES,
    NVP_VOFF, NVP_FOFF, NVP_DEPTHCLIP
} nvp_kind;
typedef struct {
    nvp_kind kind;
    uint32_t i0, i1, i2;
    uint64_t u0, u1, u2, u3, u4, u5;
    double   f0, f1, f2, f3, f4, f5;
    void    *o0;
    const void *p0;
} nvp_cmd;
@interface NVMTLDeferredRenderCommandEncoder : NSProxy { @public __weak NVMTLParallelRenderCommandEncoder *_owner; NSMutableArray *_inv, *_keep; BOOL _ended; NSString *_label; nvp_cmd *_cmds; uint32_t _ncmd, _capcmd; }
@end
@implementation NVMTLDeferredRenderCommandEncoder
static int nvp_fast_off(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("NVMTL_NO_PARFAST"); off = (e && *e && *e != '0') ? 1 : 0; }
    return off;
}
- (nvp_cmd *)nvpPush:(nvp_kind)k {
    if (_ncmd == _capcmd) {
        uint32_t cap = _capcmd ? _capcmd * 2 : 256;
        nvp_cmd *p = (nvp_cmd *)realloc(_cmds, (size_t)cap * sizeof(nvp_cmd));
        if (!p) return NULL;
        _cmds = p; _capcmd = cap;
    }
    nvp_cmd *c = &_cmds[_ncmd++];
    memset(c, 0, sizeof *c);
    c->kind = k;
    return c;
}
- (void)nvpKeep:(id)o {
    if (!o) return;
    if (!_keep) _keep = [NSMutableArray new];
    [_keep addObject:o];
}
#define NVP_BEGIN(K) if (nvp_fast_off()) { [(id)self nvpForwardSlow:_cmd]; return; } \
                     @synchronized (self) { nvp_cmd *c = [self nvpPush:(K)]; if (!c) return;
#define NVP_END      }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p {
    if (nvp_fast_off()) { [self nvpSlowObj:@selector(setRenderPipelineState:) obj:p]; return; }
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_PIPE]; if (!c) return; [self nvpKeep:p]; c->o0 = (__bridge void *)p; }
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)d {
    if (nvp_fast_off()) { [self nvpSlowObj:@selector(setDepthStencilState:) obj:d]; return; }
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DS]; if (!c) return; [self nvpKeep:d]; c->o0 = (__bridge void *)d; }
}
- (void)nvpBind:(nvp_kind)k obj:(id)o u0:(uint64_t)u0 idx:(uint64_t)i {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:k]; if (!c) return; [self nvpKeep:o]; c->o0 = (__bridge void *)o; c->u0 = u0; c->u1 = i; }
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self nvpBind:NVP_VBUF obj:b u0:o idx:i]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self nvpBind:NVP_FBUF obj:b u0:o idx:i]; }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self nvpBind:NVP_VOFF obj:nil u0:o idx:i]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self nvpBind:NVP_FOFF obj:nil u0:o idx:i]; }
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self nvpBind:NVP_VTEX obj:t u0:0 idx:i]; }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self nvpBind:NVP_FTEX obj:t u0:0 idx:i]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self nvpBind:NVP_VSAMP obj:s u0:0 idx:i]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self nvpBind:NVP_FSAMP obj:s u0:0 idx:i]; }
- (void)nvpScalar:(nvp_kind)k u0:(uint64_t)a u1:(uint64_t)b {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:k]; if (!c) return; c->u0 = a; c->u1 = b; }
}
- (void)setCullMode:(MTLCullMode)m { [self nvpScalar:NVP_CULL u0:(uint64_t)m u1:0]; }
- (void)setFrontFacingWinding:(MTLWinding)w { [self nvpScalar:NVP_WIND u0:(uint64_t)w u1:0]; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)f { [self nvpScalar:NVP_FILL u0:(uint64_t)f u1:0]; }
- (void)setDepthClipMode:(MTLDepthClipMode)m { [self nvpScalar:NVP_DEPTHCLIP u0:(uint64_t)m u1:0]; }
- (void)setStencilReferenceValue:(uint32_t)r { [self nvpScalar:NVP_SREF u0:r u1:0]; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { [self nvpScalar:NVP_SREF2 u0:f u1:b]; }
- (void)setViewport:(MTLViewport)v {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_VIEWPORT]; if (!c) return;
        c->f0 = v.originX; c->f1 = v.originY; c->f2 = v.width; c->f3 = v.height; c->f4 = v.znear; c->f5 = v.zfar; }
}
- (void)setScissorRect:(MTLScissorRect)r {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_SCISSOR]; if (!c) return;
        c->u0 = r.x; c->u1 = r.y; c->u2 = r.width; c->u3 = r.height; }
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)cl {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DEPTHBIAS]; if (!c) return; c->f0 = b; c->f1 = s; c->f2 = cl; }
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_BLENDCOL]; if (!c) return; c->f0 = r; c->f1 = g; c->f2 = b; c->f3 = a; }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)ibo instanceCount:(NSUInteger)ic
                   baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DRAWIDX]; if (!c) return; [self nvpKeep:ib];
        c->i0 = (uint32_t)t; c->i1 = (uint32_t)it; c->o0 = (__bridge void *)ib;
        c->u0 = n; c->u1 = ibo; c->u2 = ic; c->u3 = (uint64_t)bv; c->u4 = bi; }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)ibo {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DRAWIDX5]; if (!c) return; [self nvpKeep:ib];
        c->i0 = (uint32_t)t; c->i1 = (uint32_t)it; c->o0 = (__bridge void *)ib; c->u0 = n; c->u1 = ibo; }
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n
         instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DRAW]; if (!c) return;
        c->i0 = (uint32_t)t; c->u0 = s; c->u1 = n; c->u2 = ic; c->u3 = bi; }
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_DRAW3]; if (!c) return; c->i0 = (uint32_t)t; c->u0 = s; c->u1 = n; }
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_USERES]; if (!c) return; [self nvpKeep:r]; c->o0 = (__bridge void *)r; c->u0 = u; }
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {
    @synchronized (self) { nvp_cmd *c = [self nvpPush:NVP_USERES3]; if (!c) return; [self nvpKeep:r]; c->o0 = (__bridge void *)r; c->u0 = u; c->u1 = st; }
}
- (void)nvmtlRecordBytes:(SEL)sel bytes:(const void *)b length:(NSUInteger)l index:(NSUInteger)i {
    NSData *d = [NSData dataWithBytes:b length:l];
    @synchronized (self) {
        [self nvpKeep:d];
        nvp_cmd *c = [self nvpPush:(sel == @selector(setVertexBytes:length:atIndex:)) ? NVP_VBYTES : NVP_FBYTES];
        if (!c) return;
        c->p0 = d.bytes; c->u0 = l; c->u1 = i;
    }
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self nvmtlRecordBytes:@selector(setVertexBytes:length:atIndex:) bytes:b length:l index:i]; }
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self nvmtlRecordBytes:@selector(setFragmentBytes:length:atIndex:) bytes:b length:l index:i]; }
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    SEL sel = @selector(setVertexBytes:length:attributeStride:atIndex:); NSData *d = [NSData dataWithBytes:b length:l];
    NSMethodSignature *m = [NVMTLRenderCommandEncoder instanceMethodSignatureForSelector:sel]; if (!m) return;
    NSInvocation *inv = [NSInvocation invocationWithMethodSignature:m]; inv.selector = sel;
    const void *p = d.bytes; [inv setArgument:&p atIndex:2]; [inv setArgument:&l atIndex:3]; [inv setArgument:&st atIndex:4]; [inv setArgument:&i atIndex:5];
    @synchronized (self) { if (!_keep) _keep = [NSMutableArray new]; [_keep addObject:d]; [_inv addObject:inv]; }
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)s {
    NSMethodSignature *m = [NVMTLRenderCommandEncoder instanceMethodSignatureForSelector:s];
    if (!m) { nvlog("parallel sub-encoder: %s is not a render-encoder selector — recorded as a no-op", sel_getName(s)); m = [NSMethodSignature signatureWithObjCTypes:"v@:"]; }
    return m;
}
- (void)forwardInvocation:(NSInvocation *)inv {
    if (![NVMTLRenderCommandEncoder instancesRespondToSelector:inv.selector]) return;
    [inv retainArguments];
    @synchronized (self) {
        [_inv addObject:inv];
        nvp_cmd *c = [self nvpPush:NVP_INV]; (void)c;
        if (inv.selector == @selector(endEncoding)) _ended = YES;
    }
    { static const char *seen[48]; static unsigned n; const char *s = sel_getName(inv.selector);
      unsigned k = 0; for (; k < n; k++) if (seen[k] == s) break;
      if (k == n && n < 48) { seen[n++] = s; nvlog("parallel sub-encoder: %s still goes through NSInvocation", s); } }
}
- (void)nvpSlowObj:(SEL)sel obj:(id)o {
    NSMethodSignature *m = [NVMTLRenderCommandEncoder instanceMethodSignatureForSelector:sel]; if (!m) return;
    NSInvocation *inv = [NSInvocation invocationWithMethodSignature:m]; inv.selector = sel;
    [inv setArgument:&o atIndex:2];
    [self forwardInvocation:inv];
}
- (void)dealloc { free(_cmds); _cmds = NULL; }
- (BOOL)respondsToSelector:(SEL)s { return [NVMTLRenderCommandEncoder instancesRespondToSelector:s]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [NVMTLRenderCommandEncoder conformsToProtocol:p]; }
- (id<MTLDevice>)device { return gNVMTLMainDevice; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger *)o withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) if (b[k]) [(id)self setVertexBuffer:b[k] offset:o ? o[k] : 0 atIndex:r.location + k]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger *)o attributeStrides:(const NSUInteger *)s withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) if (b[k]) [(id)self setVertexBuffer:b[k] offset:o ? o[k] : 0 attributeStride:s ? s[k] : MTLAttributeStrideStatic atIndex:r.location + k]; }
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger *)o withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) if (b[k]) [(id)self setFragmentBuffer:b[k] offset:o ? o[k] : 0 atIndex:r.location + k]; }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) if (t[k]) [(id)self setVertexTexture:t[k] atIndex:r.location + k]; }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) if (t[k]) [(id)self setFragmentTexture:t[k] atIndex:r.location + k]; }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [(id)self setVertexSamplerState:s[k] atIndex:r.location + k]; }
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [(id)self setFragmentSamplerState:s[k] atIndex:r.location + k]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i = 0; i < n; i++) [(id)self useResource:r[i] usage:u]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)st { for (NSUInteger i = 0; i < n; i++) [(id)self useResource:r[i] usage:u stages:st]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n {}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n stages:(MTLRenderStages)st {}
@end
@implementation NVMTLParallelRenderCommandEncoder
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    NVMTLDeferredRenderCommandEncoder *s = [NVMTLDeferredRenderCommandEncoder alloc];
    s->_owner = self; s->_inv = [NSMutableArray new];
    [_lock lock]; [_subs addObject:s]; [_lock unlock];
    return (id<MTLRenderCommandEncoder>)s;
}
- (void)endEncoding {
    if (_ended) { nvlog("parallel encoder: endEncoding twice"); return; }
    _ended = YES;
    [_lock lock]; NSArray *subs = [_subs copy]; [_subs removeAllObjects]; [_lock unlock];
    NVMTLRenderCommandEncoder *real = (NVMTLRenderCommandEncoder *)[_cb renderCommandEncoderWithDescriptor:_desc];
    NSUInteger n = 0, dropped = 0;
    for (NVMTLDeferredRenderCommandEncoder *s in subs) {
        if (!s->_ended) dropped++;
        @synchronized (s) {
            NSUInteger invi = 0;
            @autoreleasepool {
                for (uint32_t ci = 0; ci < s->_ncmd; ci++) {
                    const nvp_cmd *c = &s->_cmds[ci];
                    switch (c->kind) {
                    case NVP_INV: {
                        if (invi >= s->_inv.count) break;
                        NSInvocation *inv = s->_inv[invi++];
                        if (inv.selector == @selector(endEncoding)) break;
                        [inv invokeWithTarget:real]; inv.target = nil; n++;
                        break; }
                    case NVP_PIPE:   [real setRenderPipelineState:(__bridge id)c->o0]; n++; break;
                    case NVP_DS:     [real setDepthStencilState:(__bridge id)c->o0]; n++; break;
                    case NVP_VBUF:   [real setVertexBuffer:(__bridge id)c->o0 offset:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_FBUF:   [real setFragmentBuffer:(__bridge id)c->o0 offset:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_VOFF:   [real setVertexBufferOffset:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_FOFF:   [real setFragmentBufferOffset:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_VTEX:   [real setVertexTexture:(__bridge id)c->o0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_FTEX:   [real setFragmentTexture:(__bridge id)c->o0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_VSAMP:  [real setVertexSamplerState:(__bridge id)c->o0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_FSAMP:  [real setFragmentSamplerState:(__bridge id)c->o0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_CULL:   [real setCullMode:(MTLCullMode)c->u0]; n++; break;
                    case NVP_WIND:   [real setFrontFacingWinding:(MTLWinding)c->u0]; n++; break;
                    case NVP_FILL:   [real setTriangleFillMode:(MTLTriangleFillMode)c->u0]; n++; break;
                    case NVP_DEPTHCLIP: [real setDepthClipMode:(MTLDepthClipMode)c->u0]; n++; break;
                    case NVP_SREF:   [real setStencilReferenceValue:(uint32_t)c->u0]; n++; break;
                    case NVP_SREF2:  [real setStencilFrontReferenceValue:(uint32_t)c->u0 backReferenceValue:(uint32_t)c->u1]; n++; break;
                    case NVP_VIEWPORT: {
                        MTLViewport v = { c->f0, c->f1, c->f2, c->f3, c->f4, c->f5 };
                        [real setViewport:v]; n++; break; }
                    case NVP_SCISSOR: {
                        MTLScissorRect r = { (NSUInteger)c->u0, (NSUInteger)c->u1, (NSUInteger)c->u2, (NSUInteger)c->u3 };
                        [real setScissorRect:r]; n++; break; }
                    case NVP_DEPTHBIAS: [real setDepthBias:(float)c->f0 slopeScale:(float)c->f1 clamp:(float)c->f2]; n++; break;
                    case NVP_BLENDCOL:  [real setBlendColorRed:(float)c->f0 green:(float)c->f1 blue:(float)c->f2 alpha:(float)c->f3]; n++; break;
                    case NVP_DRAWIDX:
                        [real drawIndexedPrimitives:(MTLPrimitiveType)c->i0 indexCount:(NSUInteger)c->u0
                                          indexType:(MTLIndexType)c->i1 indexBuffer:(__bridge id)c->o0
                                  indexBufferOffset:(NSUInteger)c->u1 instanceCount:(NSUInteger)c->u2
                                         baseVertex:(NSInteger)c->u3 baseInstance:(NSUInteger)c->u4]; n++; break;
                    case NVP_DRAWIDX5:
                        [real drawIndexedPrimitives:(MTLPrimitiveType)c->i0 indexCount:(NSUInteger)c->u0
                                          indexType:(MTLIndexType)c->i1 indexBuffer:(__bridge id)c->o0
                                  indexBufferOffset:(NSUInteger)c->u1]; n++; break;
                    case NVP_DRAW:
                        [real drawPrimitives:(MTLPrimitiveType)c->i0 vertexStart:(NSUInteger)c->u0
                                 vertexCount:(NSUInteger)c->u1 instanceCount:(NSUInteger)c->u2
                                baseInstance:(NSUInteger)c->u3]; n++; break;
                    case NVP_DRAW3:
                        [real drawPrimitives:(MTLPrimitiveType)c->i0 vertexStart:(NSUInteger)c->u0
                                 vertexCount:(NSUInteger)c->u1]; n++; break;
                    case NVP_USERES:  [real useResource:(__bridge id)c->o0 usage:(MTLResourceUsage)c->u0]; n++; break;
                    case NVP_USERES3: [real useResource:(__bridge id)c->o0 usage:(MTLResourceUsage)c->u0 stages:(MTLRenderStages)c->u1]; n++; break;
                    case NVP_VBYTES:  [real setVertexBytes:c->p0 length:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    case NVP_FBYTES:  [real setFragmentBytes:c->p0 length:(NSUInteger)c->u0 atIndex:(NSUInteger)c->u1]; n++; break;
                    }
                    if ((ci & 0xff) == 0xff) {  }
                }
            }
            free(s->_cmds); s->_cmds = NULL; s->_ncmd = s->_capcmd = 0;
            [s->_inv removeAllObjects]; [s->_keep removeAllObjects]; s->_owner = nil;
        }
    }
    [real endEncoding];
    nvlog("parallel encoder %p: replayed %lu call(s) from %lu sub-encoder(s)%s", (__bridge void *)self, (unsigned long)n, (unsigned long)subs.count,
          dropped ? " (some sub-encoders were never ended)" : "");
}
- (id<MTLDevice>)device { return gNVMTLMainDevice; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { _desc.colorAttachments[i].storeAction = a; }
- (void)setDepthStoreAction:(MTLStoreAction)a { _desc.depthAttachment.storeAction = a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { _desc.stencilAttachment.storeAction = a; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i { _desc.colorAttachments[i].storeActionOptions = o; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o { _desc.depthAttachment.storeActionOptions = o; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o {
    if (o) [_cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
        code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey:@"stencil store options are illegal"}]];
    _desc.stencilAttachment.storeActionOptions = o;
}
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)g { nvtrace("GROUP %s", g.UTF8String ?: "?"); }
- (void)popDebugGroup {}
@end

uint32_t nvmtl_geoms_from_descriptor(id desc, nvmtl_geom *out, uint32_t max, int *instance, uint32_t *instance_count, NSMutableSet *track)
{
    *instance = 0; *instance_count = 0;
    if ([desc isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        *instance = 1; *instance_count = (uint32_t)((MTLInstanceAccelerationStructureDescriptor *)desc).instanceCount; return 0;
    }
    if (![desc isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        nvlog("acceleration structure: %s is not carried (primitive and instance descriptors are)", NSStringFromClass([desc class]).UTF8String); return 0;
    }
    NSArray *gs = ((MTLPrimitiveAccelerationStructureDescriptor *)desc).geometryDescriptors; uint32_t n = 0;
    for (MTLAccelerationStructureGeometryDescriptor *g in gs) {
        if (n >= max) { nvlog("acceleration structure: more than %u geometries — the rest are dropped", max); break; }
        nvmtl_geom *o = &out[n]; memset(o, 0, sizeof *o); o->opaque = g.opaque ? 1 : 0;
        if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
            MTLAccelerationStructureTriangleGeometryDescriptor *t = (MTLAccelerationStructureTriangleGeometryDescriptor *)g;
            NVMTLBuffer *vb = (NVMTLBuffer *)t.vertexBuffer;
            if (!vb) { nvlog("acceleration structure: triangle geometry without a vertex buffer — dropped"); continue; }
            if (track) [track addObject:vb];
            o->vertices = nvmtl_vk_buffer_address(&vb->_b) + t.vertexBufferOffset; o->stride = (uint32_t)(t.vertexStride ? t.vertexStride : 12);
            o->count = (uint32_t)t.triangleCount;
            MTLAttributeFormat f = [t respondsToSelector:@selector(vertexFormat)] ? t.vertexFormat : MTLAttributeFormatFloat3;
            switch (f) {
            case MTLAttributeFormatFloat3: o->vertex_format = 106; break;
            case MTLAttributeFormatHalf3:  o->vertex_format = 90; break;
            case MTLAttributeFormatFloat2: o->vertex_format = 103; break;
            case MTLAttributeFormatHalf2:  o->vertex_format = 83; break;
            default: nvlog("acceleration structure: vertex format %lu is not carried — read as float3", (unsigned long)f); o->vertex_format = 106; break;
            }
            NVMTLBuffer *ib = (NVMTLBuffer *)t.indexBuffer;
            if (ib) { if (track) [track addObject:ib]; o->indices = nvmtl_vk_buffer_address(&ib->_b) + t.indexBufferOffset;
                      o->index_type = t.indexType == MTLIndexTypeUInt16 ? 0 : 1; o->max_vertex = 0xFFFFFF; }
            else { o->index_type = 1000165000u ; o->max_vertex = o->count ? o->count * 3 - 1 : 0; }
        } else if ([g isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
            MTLAccelerationStructureBoundingBoxGeometryDescriptor *b = (MTLAccelerationStructureBoundingBoxGeometryDescriptor *)g;
            NVMTLBuffer *bb = (NVMTLBuffer *)b.boundingBoxBuffer;
            if (!bb) { nvlog("acceleration structure: box geometry without a buffer — dropped"); continue; }
            if (track) [track addObject:bb];
            o->is_boxes = 1; o->boxes = nvmtl_vk_buffer_address(&bb->_b) + b.boundingBoxBufferOffset;
            o->box_stride = (uint32_t)(b.boundingBoxStride ? b.boundingBoxStride : 24); o->count = (uint32_t)b.boundingBoxCount;
        } else {
            nvlog("acceleration structure: geometry %s is not carried (motion / curves) — dropped", NSStringFromClass([g class]).UTF8String); continue;
        }
        n++;
    }
    return n;
}

@implementation NVMTLAccelerationStructure
- (NSUInteger)size { return _b.size; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return MTLPurgeableStateNonVolatile; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _as.addr ? _as.addr : nvmtl_vk_buffer_address(&_b); return r; }
- (BOOL)nvmtlEnsureCreated:(int)instance {
    if (_as.as) {
        if (_as.instance != instance) { nvlog("acceleration structure: built as %s before, now as %s — REFUSED", _as.instance ? "instances" : "primitives", instance ? "instances" : "primitives"); return NO; }
        return YES;
    }
    if (nvmtl_vk_accel_create(&_b, _b.size, instance, &_as)) { nvlog("acceleration structure: create FAILED"); return NO; }
    nvlog("acceleration structure %p: %s, %zu bytes at %llx", (__bridge void *)self, instance ? "instances" : "primitives", _b.size, (unsigned long long)_as.addr);
    return YES;
}
- (void)dealloc {
    nvmtl_vk_accel_destroy(&_as);
    if (_uid.buf) nvmtl_vk_buffer_destroy(&_uid);
#if !__has_feature(objc_arc)
    [super dealloc];
#endif
}
@end

@implementation NVMTLAccelerationStructureCommandEncoder
- (id<MTLDevice>)device { return _cb->_queue->_dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (void)endEncoding { if (_cb) { _cb->_nEnd++; _cb = nil; } }   // lets go of the command buffer, as the blit encoder does
- (void)nvmtlTrack:(id)r { if (!r) return; if (!_cb->_resources) _cb->_resources = [NVMTLResSet new]; [_cb->_resources addObject:r]; }
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)as descriptor:(MTLAccelerationStructureDescriptor *)desc
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)soff {
    NVMTLAccelerationStructure *dst = (NVMTLAccelerationStructure *)as; NVMTLBuffer *sc = (NVMTLBuffer *)scratch;
    if (!dst || !sc) { nvlog("build acceleration structure: nil %s", dst ? "scratch" : "structure"); return; }
    [self nvmtlTrack:dst]; [self nvmtlTrack:sc];
    if (!_cb->_resources) _cb->_resources = [NVMTLResSet new];
    static nvmtl_geom geoms[NVMTL_MAX_GEOMS]; int instance = 0; uint32_t icount = 0;
    uint32_t n = nvmtl_geoms_from_descriptor(desc, geoms, NVMTL_MAX_GEOMS, &instance, &icount, _cb->_resources);
    uint64_t scratch_addr = (nvmtl_vk_buffer_address(&sc->_b) + soff + 255ull) & ~255ull;
    if (![dst nvmtlEnsureCreated:instance]) return;
    if (!instance && [desc isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        NSArray *gd = ((MTLPrimitiveAccelerationStructureDescriptor *)desc).geometryDescriptors; uint32_t add = 0;
        if (gd.count) {
            const NSUInteger o0 = [(MTLAccelerationStructureGeometryDescriptor *)gd[0] intersectionFunctionTableOffset]; BOOL same = YES, affine = YES;
            for (NSUInteger g = 0; g < gd.count; g++) {
                const NSUInteger o = [(MTLAccelerationStructureGeometryDescriptor *)gd[g] intersectionFunctionTableOffset];
                same = same && o == o0; affine = affine && o == o0 + g; }
            if (o0 > 0x7FFFFF || (!same && !affine))
                nvlog("build acceleration structure: geometry intersection function table offsets (first %lu, %lu geometries) are neither equal nor base + index - the slot reads the instance offset alone", (unsigned long)o0, (unsigned long)gd.count);
            else add = (uint32_t)o0 | (same ? 0u : 0x800000u);
        }
        dst->_iftAdd = add;
    }
    uint64_t inst_addr = 0;
    if (instance) {
        MTLInstanceAccelerationStructureDescriptor *idesc = (MTLInstanceAccelerationStructureDescriptor *)desc;
        NVMTLBuffer *ib = (NVMTLBuffer *)idesc.instanceDescriptorBuffer;
        if (!ib || !nvmtl_buf_cpu(ib)) { nvlog("build acceleration structure: instance descriptors %s", ib ? "not host-visible" : "nil"); return; }
        const MTLAccelerationStructureInstanceDescriptorType itype = idesc.instanceDescriptorType;
        if (itype != MTLAccelerationStructureInstanceDescriptorTypeDefault && itype != MTLAccelerationStructureInstanceDescriptorTypeUserID &&
            itype != MTLAccelerationStructureInstanceDescriptorTypeIndirect) {
            nvlog("build acceleration structure: instance descriptor type %lu is not carried (Default, UserID and Indirect are)", (unsigned long)itype); return; }
        const uint32_t natural = itype == MTLAccelerationStructureInstanceDescriptorTypeDefault ? 64 : itype == MTLAccelerationStructureInstanceDescriptorTypeUserID ? 68 : 72;
        NSArray *blases = idesc.instancedAccelerationStructures; static uint64_t addrs[4096]; uint32_t nas = 0;
        static uint32_t iftAdds[4096];
        for (NVMTLAccelerationStructure *b in blases) { if (nas < 4096) { iftAdds[nas] = b->_iftAdd; addrs[nas++] = b->_as.addr; } [self nvmtlTrack:b]; }
        NVMTLBuffer *vk = [NVMTLBuffer new];
        size_t bytes = (size_t)(icount ? icount : 1) * (64 + 4);
        if (nvmtl_vk_buffer_create(bytes, 1, &vk->_b) || !vk->_b.map) { nvlog("build acceleration structure: instance conversion buffer FAILED"); return; }
        uint32_t stride = (uint32_t)(idesc.instanceDescriptorStride ? idesc.instanceDescriptorStride : natural);
        if (stride < natural || idesc.instanceDescriptorBufferOffset + (size_t)(icount ? icount - 1 : 0) * stride + natural > ib->_b.size) {
            nvlog("build acceleration structure: %u instances of stride %u at %lu overrun the %zu-byte descriptor buffer - REFUSED", icount, stride,
                  (unsigned long)idesc.instanceDescriptorBufferOffset, ib->_b.size); return; }
        const size_t uidOff = (size_t)(icount ? icount : 1) * 64, uidBytes = (size_t)(icount ? icount : 1) * 4;
        memset((uint8_t *)vk->_b.map + uidOff, 0, uidBytes);
        nvmtl_vk_convert_instances((const uint8_t *)nvmtl_buf_cpu(ib) + idesc.instanceDescriptorBufferOffset, stride, icount, addrs, nas, vk->_b.map,
                                   itype == MTLAccelerationStructureInstanceDescriptorTypeIndirect ? 3u : (uint32_t)itype,
                                   (uint32_t *)((uint8_t *)vk->_b.map + uidOff), iftAdds);
        if (dst->_uid.size < uidBytes) {
            if (dst->_uid.buf) { NVMTLBuffer *old = [NVMTLBuffer new]; old->_b = dst->_uid; if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new]; [_cb->_scratch addObject:old]; }
            memset(&dst->_uid, 0, sizeof dst->_uid);
            if (nvmtl_vk_buffer_create(uidBytes, 0, &dst->_uid)) { nvlog("build acceleration structure: userID side table (%zu B) FAILED - user_instance_id reads 0", uidBytes); memset(&dst->_uid, 0, sizeof dst->_uid); }
        }
        if (dst->_uid.buf && nvmtl_vk_cmd_copy_buffer(&_cb->_c, &vk->_b, uidOff, &dst->_uid, 0, uidBytes))
            nvlog("build acceleration structure: userID side table copy FAILED");
        if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
        [_cb->_scratch addObject:vk];
        [self nvmtlTrack:ib]; inst_addr = nvmtl_vk_buffer_address(&vk->_b);
    }
    if (nvmtl_vk_cmd_build_accel(&_cb->_c, &dst->_as, geoms, n, inst_addr, icount, scratch_addr)) nvlog("build acceleration structure: FAILED");
    else nvlog("build acceleration structure %p: %s (%u %s)", (__bridge void *)dst, instance ? "instances" : "primitives", instance ? icount : n, instance ? "instances" : "geometries");
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)src descriptor:(MTLAccelerationStructureDescriptor *)d
                       destination:(id<MTLAccelerationStructure>)dst scratchBuffer:(id<MTLBuffer>)s scratchBufferOffset:(NSUInteger)o {
    [self buildAccelerationStructure:(dst ? dst : src) descriptor:d scratchBuffer:s scratchBufferOffset:o];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)src descriptor:(MTLAccelerationStructureDescriptor *)d
                       destination:(id<MTLAccelerationStructure>)dst scratchBuffer:(id<MTLBuffer>)s scratchBufferOffset:(NSUInteger)o
                           options:(MTLAccelerationStructureRefitOptions)opts {
    [self buildAccelerationStructure:(dst ? dst : src) descriptor:d scratchBuffer:s scratchBufferOffset:o];
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)src toAccelerationStructure:(id<MTLAccelerationStructure>)dst {
    NVMTLAccelerationStructure *s = (NVMTLAccelerationStructure *)src, *d = (NVMTLAccelerationStructure *)dst;
    if (!s || !d || !s->_as.as) { nvlog("copy acceleration structure: %s", s && d ? "source never built" : "nil"); return; }
    if (![d nvmtlEnsureCreated:s->_as.instance]) return;
    [self nvmtlTrack:s]; [self nvmtlTrack:d];
    if (nvmtl_vk_cmd_copy_accel(&_cb->_c, &s->_as, &d->_as)) nvlog("copy acceleration structure: FAILED");
    if (s->_uid.buf) {
        if (d->_uid.size < s->_uid.size) {
            if (d->_uid.buf) { NVMTLBuffer *old = [NVMTLBuffer new]; old->_b = d->_uid; if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new]; [_cb->_scratch addObject:old]; }
            memset(&d->_uid, 0, sizeof d->_uid);
            if (nvmtl_vk_buffer_create(s->_uid.size, 0, &d->_uid)) { nvlog("copy acceleration structure: side table FAILED"); memset(&d->_uid, 0, sizeof d->_uid); }
        }
        if (d->_uid.buf && nvmtl_vk_cmd_copy_buffer(&_cb->_c, &s->_uid, 0, &d->_uid, 0, s->_uid.size)) nvlog("copy acceleration structure: side table copy FAILED");
    }
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)src toAccelerationStructure:(id<MTLAccelerationStructure>)dst {
    [self copyAccelerationStructure:src toAccelerationStructure:dst];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)as toBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off {
    [self writeCompactedAccelerationStructureSize:as toBuffer:buf offset:off sizeDataType:MTLDataTypeUInt];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)as toBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off sizeDataType:(MTLDataType)t {
    NVMTLAccelerationStructure *a = (NVMTLAccelerationStructure *)as; NVMTLBuffer *b = (NVMTLBuffer *)buf;
    if (!a || !b) { nvlog("writeCompactedAccelerationStructureSize: nil"); return; }
    const uint64_t v = a->_b.size; const size_t n = t == MTLDataTypeULong ? 8 : 4;
    if (off > b->_b.size || b->_b.size - off < n) { nvlog("writeCompactedAccelerationStructureSize: %zu bytes at %lu is past the %zu-byte buffer - REFUSED", n, (unsigned long)off, b->_b.size); return; }
    if (off & 3) {
        if (!nvmtl_buf_cpu(b)) { nvlog("writeCompactedAccelerationStructureSize: offset %lu is not 4-aligned and the buffer is not host-visible - REFUSED", (unsigned long)off); return; }
        static int said; if (said++ < 2) nvlog("writeCompactedAccelerationStructureSize: offset %lu is not 4-aligned - written from the CPU at encode time (unordered)", (unsigned long)off);
        memcpy((uint8_t *)nvmtl_buf_cpu(b) + off, &v, n);
        if (b->_shadow.map) [b didModifyRange:NSMakeRange(off, n)];
        return;
    }
    [self nvmtlTrack:b];
    if (nvmtl_vk_cmd_write_word(&_cb->_c, &b->_b, off, (uint32_t)v) ||
        (n == 8 && nvmtl_vk_cmd_write_word(&_cb->_c, &b->_b, off + 4, (uint32_t)(v >> 32))))
        nvlog("writeCompactedAccelerationStructureSize: GPU write at %lu FAILED", (unsigned long)off);
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { [self nvmtlTrack:r]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i = 0; i < n; i++) [self nvmtlTrack:rs[i]]; }
- (void)useHeap:(id<MTLHeap>)h {}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])hs count:(NSUInteger)n {}
- (void)updateFence:(id<MTLFence>)f {}
- (void)waitForFence:(id<MTLFence>)f {}
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)b atSampleIndex:(NSUInteger)i withBarrier:(BOOL)w { nvmtl_sample_counter(_cb, b, i, self, w); }
@end

#include <mach/mach.h>
#include <mach/mach_vm.h>

static void nvmtl_buffer_sync_in(NVMTLBuffer *b)
{
    if (!b || !b->_hostPtr || !b->_b.map || !b->_hostLen) return;
    const uint64_t t0 = nvmtl_perf_now();
    if (b->_hostSyncPtr) {
        memcpy(b->_b.map, b->_hostSyncPtr, b->_hostLen);
    } else {
        /* Fail-closed kernel-validated copy when mach_vm_remap could not alias a split VM range:
         * never SIGSEGV if the caller unmapped _hostPtr after commit; _b.map keeps its prior snapshot. */
        mach_vm_size_t got = 0;
        (void)mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)b->_hostPtr,
                                     (mach_vm_size_t)b->_hostLen, (mach_vm_address_t)b->_b.map, &got);
    }
    nvmtl_perf_note(NVP_SYNCIN, t0, b->_hostLen);
}

static void nvmtl_buffer_sync_out(NVMTLBuffer *b)
{
    if (b && b->_shadow.map) {
        if (b->_syncOut) { b->_syncOut = 0; __atomic_store_n(&b->_zshadow, 0, __ATOMIC_RELEASE);
            if (nvmtl_vk_copy_buffer(nvmtl_device_queue(), &b->_b, 0, &b->_shadow, 0, b->_b.size)) nvlog("commit: managed sync-out of %zu bytes FAILED", b->_b.size); }
        return;
    }
    if (!b || !b->_hostPtr || !b->_b.map || !b->_hostLen) return;
    if (b->_hostSyncPtr) {
        if (!(b->_hostRemapProt & VM_PROT_WRITE)) return;
        const uint64_t t0 = nvmtl_perf_now();
        memcpy(b->_hostSyncPtr, b->_b.map, b->_hostLen);
        nvmtl_perf_note(NVP_SYNCOUT, t0, b->_hostLen);
        return;
    }
    mach_vm_address_t reg_addr = (mach_vm_address_t)b->_hostPtr;
    mach_vm_size_t reg_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj_name = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &reg_addr, &reg_size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &count, &obj_name) == KERN_SUCCESS) {
        if (obj_name != MACH_PORT_NULL) (void)mach_port_deallocate(mach_task_self(), obj_name);
        const uint64_t start = (uint64_t)(uintptr_t)b->_hostPtr;
        if (reg_addr <= start && b->_hostLen <= UINT64_MAX - start &&
            start + b->_hostLen <= reg_addr + reg_size && (info.protection & VM_PROT_WRITE)) {
            const uint64_t t0 = nvmtl_perf_now();
            memcpy(b->_hostPtr, b->_b.map, b->_hostLen);
            nvmtl_perf_note(NVP_SYNCOUT, t0, b->_hostLen);
        }
    }
}

#pragma mark - Stage 2D opt-in native completion

/* Drain earlier pending RADV command buffers on the same MTLCommandQueue before submitting a native
 * command buffer directly onto the VMID B MEC ring.
 *
 * Why this fence is required (Item 145):
 *   RADV command buffers execute asynchronously on the `nvmtl.execution` GCD worker ordered by
 *   `_queue->_reservations`. Native command buffers (both `NVMTL_BLIT_BACKEND=native` and
 *   `NVMTL_COMPUTE_BACKEND=native`) bypass `_queue->_reservations` and submit immediately on the
 *   calling thread to `nvmtl_native_async`.
 *   Consider `cb1` (native blit) -> `cb2` (RADV compute) -> `cb3` (native blit) committed back-to-back
 *   on one queue without waiting between commits:
 *     1. `cb1` submits to MEC (holds `in_flight_native_refs=1` on bufA).
 *     2. `cb2` enters `nvmtl_pending_buffers` and dispatches asynchronously to `nvmtl.execution`; on
 *        return from `[cb2 commit]`, `nvmtl_native_radv_before` has not yet run (or is blocked waiting
 *        for `cb1` on bufA), so `in_flight_radv_refs` on bufB is STILL 0!
 *     3. `cb3` calls `nvmtl_vk_native_buf_acquire(bufB)` -> sees `in_flight_radv_refs == 0` -> submits
 *        immediately to MEC and copies stale 0x00000000 from bufB to bufC BEFORE `cb2` ever executes!
 *   Draining any earlier pending RADV command buffer on the same queue (and releasing any reservation
 *   held by `self` once native submit succeeds) strictly preserves Metal FIFO queue order across
 *   RADV <-> Native transitions while adding ZERO waits to pure-native command buffer chains. */
static void nvmtl_native_drain_prior_radv_on_queue(NVMTLCommandBuffer *self)
{
    if (!self || !self->_queue) return;
    /* Never block if invoked from the RADV execution worker itself (would deadlock waiting on self). */
    if (dispatch_get_specific(&nvmtl_execution_queue_key)) return;
    for (;;) {
        NSMutableArray<NVMTLCommandBuffer *> *waitList = nil;
        nvmtl_blit_queue_order_state orderState = { 0u, 0, 0, 0 };
        @synchronized ([NVMTLCommandBuffer class]) {
            NSMutableArray *reservations = self->_queue->_reservations;
            if (reservations.count) {
                for (NVMTLQueueReservation *r in reservations) {
                    NVMTLCommandBuffer *other = r->buffer;
                    if (!other) continue;
                    if (other == self) break;
                    if (!other->_committed && !other->_executionDone) {
                        orderState.has_uncommitted_prior = 1;
                    } else if (!other->_executionDone) {
                        orderState.has_prior_reservation = 1;
                        orderState.pending_radv_cbs_on_queue++;
                        if (!waitList) waitList = [NSMutableArray new];
                        [waitList addObject:other];
                    }
                }
            }
            if (!waitList && nvmtl_pending_buffers.count) {
                for (NVMTLCommandBuffer *other in nvmtl_pending_buffers) {
                    if (other == self || other->_queue != self->_queue || other->_executionDone) continue;
                    orderState.pending_radv_cbs_on_queue++;
                    if (!waitList) waitList = [NSMutableArray new];
                    [waitList addObject:other];
                }
            }
        }
        if (nvmtl_blit_decide_queue_order(&orderState) != NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE ||
            !waitList.count) {
            break;
        }
        for (NVMTLCommandBuffer *other in waitList) {
            [other waitUntilCompleted];
        }
    }
}

static void nvmtl_shadow_diff_snapshot_tex(NVMTLTexture *tex,
                                           uint8_t **pixels_out,
                                           uint32_t *pitch_out,
                                           size_t *bytes_out,
                                           uint32_t *mtl_fmt_out)
{
    if (pixels_out) *pixels_out = NULL;
    if (pitch_out) *pitch_out = 0u;
    if (bytes_out) *bytes_out = 0u;
    if (mtl_fmt_out) *mtl_fmt_out = 0u;
    if (!tex) return;
    NVMTLTexture *root = tex->_parent ? tex->_parent : tex;
    const uint32_t w = (uint32_t)[tex width];
    const uint32_t h = (uint32_t)[tex height];
    const uint32_t fmt = (uint32_t)tex->_fmt;
    if (w == 0u || h == 0u) return;
    nvmtl_g1_shadow_diff_fmt dfmt = NVMTL_G1_DIFF_FMT_BGRA8;
    if (nvmtl_g1_shadow_diff_fmt_from_mtl(fmt, &dfmt) != 0) return;

    uint32_t pitch = 0u;
    size_t bytes = 0u;
    uint8_t *copy = NULL;

    if (root->_surf && root->_hostOn) {
        if (IOSurfaceLock(root->_surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
            const void *base = IOSurfaceGetBaseAddressOfPlane(root->_surf, root->_plane);
            if (!base) base = IOSurfaceGetBaseAddress(root->_surf);
            pitch = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(root->_surf, root->_plane);
            if (pitch == 0u) pitch = (uint32_t)IOSurfaceGetBytesPerRow(root->_surf);
            const size_t alloc = (size_t)IOSurfaceGetAllocSize(root->_surf);
            const size_t need = (size_t)pitch * (size_t)h;
            if (base && pitch >= w * 4u && need > 0u && alloc >= need) {
                copy = (uint8_t *)malloc(need);
                if (copy) {
                    memcpy(copy, base, need);
                    bytes = need;
                }
            }
            IOSurfaceUnlock(root->_surf, kIOSurfaceLockReadOnly, NULL);
        }
    } else if (root->_backBuf && root->_backBuf->_b.map && root->_backBPR >= w * 4u) {
        pitch = (uint32_t)root->_backBPR;
        const size_t need = (size_t)pitch * (size_t)h;
        if (root->_backBuf->_b.size >= root->_backOff + need && need > 0u) {
            copy = (uint8_t *)malloc(need);
            if (copy) {
                memcpy(copy, (const uint8_t *)root->_backBuf->_b.map + root->_backOff, need);
                bytes = need;
            }
        }
    } else {
        pitch = ((w * 4u) + 255u) & ~255u;
        const size_t need = (size_t)pitch * (size_t)h;
        if (need > 0u) {
            copy = (uint8_t *)malloc(need);
            if (copy) {
                [tex getBytes:copy bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
                bytes = need;
            }
        }
    }

    if (copy && bytes > 0u) {
        if (pixels_out) *pixels_out = copy;
        else free(copy);
        if (pitch_out) *pitch_out = pitch;
        if (bytes_out) *bytes_out = bytes;
        if (mtl_fmt_out) *mtl_fmt_out = fmt;
    } else {
        free(copy);
    }
}

static void nvmtl_shadow_diff_attach_completion(NVMTLCommandBuffer *cb,
                                                nvmtl_vk_shadow_diff_session *sess,
                                                NVMTLTexture *color0)
{
    if (!cb || !sess) return;
    __block nvmtl_vk_shadow_diff_session *bsess = sess;
    NVMTLTexture *btex = color0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        nvmtl_vk_shadow_diff_session *s = bsess;
        bsess = NULL;
        if (!s) return;
        if (!done || done.status != MTLCommandBufferStatusCompleted || !btex) {
            nvmtl_vk_shadow_diff_session_discard(s);
            nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL);
            return;
        }
        uint8_t *ref_px = NULL;
        uint32_t ref_pitch = 0u, ref_fmt = 0u;
        size_t ref_bytes = 0u;
        nvmtl_shadow_diff_snapshot_tex(btex, &ref_px, &ref_pitch, &ref_bytes, &ref_fmt);
        if (!ref_px || ref_bytes == 0u) {
            nvmtl_vk_shadow_diff_session_discard(s);
            nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL);
            return;
        }
        (void)nvmtl_vk_shadow_diff_session_finish(s, ref_px, ref_pitch, ref_bytes, ref_fmt);
        free(ref_px);
    }];
}

@implementation NVMTLCommandBuffer (NativeStage2D)
- (void)nvmtlFinishNative:(int)ok {
    [self nvmtlFinishNativeStatus:ok ? NVMTL_PM4_OK : NVMTL_PM4_ERR_TRANSPORT];
}
static int nvmtl_native_present_fence_retired(void *ctx, uint64_t fence_seq)
{
    (void)ctx; (void)fence_seq;
    return 0; /* the native completion callback IS the fence-retirement point */
}

- (void)nvmtlFinishNativeStatus:(nvmtl_pm4_status)status {
    const int ok = (status == NVMTL_PM4_OK) ? 1 : 0;
    if (!ok) {
        int fault = NVMTL_CB_FAULT_SUBMIT;
        NSString *detail = @"native compute submission failed";
        if (status == NVMTL_PM4_ERR_TRANSPORT) {
            fault = NVMTL_CB_FAULT_TIMEOUT;
            detail = @"native compute transport timeout";
            if (nvmtl_vk_note_native_transport_failure()) {
                nvlog("native: repeated transport failures; failing closed to RADV for subsequent command buffers");
            }
        }
        NSError *err = [self nvmtlErrorForFault:fault vkResult:0 detail:detail];
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_ERROR);
        [_completionCondition lock];
        if (!_cbError) _cbError = err;
        [_completionCondition unlock];
    } else {
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_COMPLETED);
    }
    [_completionCondition lock];
    _cbstatus = ok ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
    _executionDone = YES;
    [_completionCondition broadcast];
    [_completionCondition unlock];
    [_scratch removeAllObjects];
    [(NVMTLResSet *)_resources removeAllObjects];
    nvmtl_bus_iosurf_leases_clear(self);
    /* Wave 7C / P10-3b: native present closure. The native GPU fence has retired at this point
     * (this callback runs on the retirement thread), so recorded presentations run now — the Metal
     * contract the RADV path honours in nvmtlFinishExecution. When NVMTL_RENDER_PRESENT=1 and the
     * drawable is a linear native IOSurface, the present additionally passes through the validated
     * native Present flush-epilogue/fence-sync handoff (telemetry only; any refusal falls back to
     * the plain present action with zero state change). */
    if (ok && _presentations.count > 0) {
        if (nvmtl_present_native_gate_enabled() && _hasPresentDesc) {
            nvmtl_present_native_result pres;
            nvmtl_present_native_ops pops;
            pops.wait_native_fence = nvmtl_native_present_fence_retired;
            pops.present_drawable = NULL;
            pops.ctx = NULL;
            nvmtl_present_tracker pt;
            nvmtl_present_tracker_init(&pt);
            nvmtl_present_desc d = _presentDesc;
            const int window_attached = _presentWindowAttached ? 1 : 0;
            /* W12-NM1: route through the window-attached gate; headless drawables fail closed to
             * headless_radv_fallback (increments present_headless_rejects, zero wait/present side effects). */
            (void)nvmtl_present_native_execute_ex(&pt, &d, _presentFenceVa, _presentFenceSeq, 0, window_attached,
                                                  &pops, &pres);
            {
                nvmtl_present_native_stats pst;
                memset(&pst, 0, sizeof pst);
                nvmtl_present_native_stats_get(&pst);
                nvlog("native present: used=%d reject_mask=0x%x epilogue_dw=%u "
                      "(attempts=%llu ok=%llu radv_fallbacks=%llu gate_off=%llu invalid_desc=%llu "
                      "non_linear=%llu bad_fence=%llu fence_wait_failed=%llu state_errors=%llu "
                      "headless_rejects=%llu)",
                      pres.native_used, pres.reject_mask, pres.epilogue_dw,
                      (unsigned long long)pst.attempts, (unsigned long long)pst.native_presents,
                      (unsigned long long)pst.radv_fallbacks, (unsigned long long)pst.gate_off,
                      (unsigned long long)pst.invalid_desc, (unsigned long long)pst.non_linear,
                      (unsigned long long)pst.bad_fence, (unsigned long long)pst.fence_wait_failed,
                      (unsigned long long)pst.state_errors, (unsigned long long)pst.headless_rejects);
                static int said_success_desc;
                const int verbose_desc = nvmtl_present_env_exact_one("NVMTL_RENDER_G2_LOG") ||
                                         nvmtl_present_env_exact_one("NVMTL_PHX_SS_EVIDENCE");
                if (pres.native_used && (verbose_desc || !said_success_desc)) {
                    said_success_desc = 1;
                    nvlog("native present: success descriptor sid=%u va=0x%llx pitch=%u len=%llu "
                          "cookie=%llu width=%u height=%u window_attached=%d",
                          d.surface_id, (unsigned long long)d.gpu_va, d.bytes_per_row,
                          (unsigned long long)d.length, (unsigned long long)d.share_cookie,
                          d.width, d.height, window_attached);
                }
            }
        }
        for (dispatch_block_t action in _presentations) action();
    }
    [_presentations removeAllObjects];
    _present = nil;
    _hasPresentDesc = NO;
    _presentWindowAttached = NO;
    _presentDrawableLayer = nil;
    _presentFenceSeq = 0ull;
    [self nvmtlReleaseCapacity];
    @synchronized ([NVMTLCommandBuffer class]) {
        if (_reservation) {
            [self nvmtlReleaseReservation];
            nvmtl_pump_buffers();
        }
    }
    [self nvmtlFinishCallbacks];
}
- (BOOL)nvmtlTryNativeCommit {
    if (nvmtl_vk_native_fallback_forced()) {
        if (_nativeRender) {
            nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_GATE_DISABLED);
            nvmtl_g1_runtime_capture_destroy(_nativeRender);
            _nativeRender = NULL;
        }
        if (_nativeRenderG2) {
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_GATE_OFF);
            nvmtl_native_telemetry_note_g2_cb(0);
            nvmtl_native_telemetry_note_g2_passes(1ull, 0ull);
            nvmtl_g2_runtime_capture_destroy(_nativeRenderG2);
            _nativeRenderG2 = NULL;
        }
        if (_nativeRenderMP) {
            if (nvmtl_mp_cb_capture_has_g2_pass(_nativeRenderMP)) {
                nvmtl_native_telemetry_note_g2_cb(0);
                nvmtl_native_telemetry_note_g2_passes(
                    (uint64_t)nvmtl_mp_cb_capture_g2_pass_count(_nativeRenderMP), 0ull);
            }
            nvmtl_mp_note_refusal(NVMTL_MP_FB_GATE_OFF);
            nvmtl_mp_cb_capture_destroy(_nativeRenderMP);
            _nativeRenderMP = NULL;
        }
        _nativeRenderUsed = NO;
        _nativeRenderG2Used = NO;
        return NO;
    }
    const BOOL compute_on = nvmtl_vk_native_optin_process() != 0;
    const BOOL blit_on = nvmtl_vk_native_blit_optin_process() != 0;
    const BOOL render_on = nvmtl_vk_native_render_optin_process() != 0;
    const BOOL g2_on = nvmtl_vk_native_render_g2_optin_process() != 0;
    if (!compute_on && !blit_on && !render_on && !g2_on) return NO;
    /* Wave 16 integration (Item 266): clear the thread-local G2 refusal mask before evaluating this CB so
     * nvmtl_g2_runtime_last_fail_mask() can never report a stale refusal from an unrelated command buffer. */
    nvmtl_g2_runtime_reset_last_fail_mask();

    nvmtl_drv_native_rec *rec = _native;
    _native = NULL;
    nvmtl_drv_blit_rec *brec = _nativeBlit;
    _nativeBlit = NULL;
    /* Wave 17B (Item 269): an event-only 0-op blit record (e.g. encodeSignalEvent: after a render encoder)
     * with no blit encoder on this command buffer can never submit. Drop it before the composition snapshot
     * (Wave 14D semantics) so it neither blocks a single-encoder native G2 render commit nor counts a spurious
     * mixed-encoder fallback. Real blit ops / any blit encoder are never dropped. */
    if (nvmtl_blit_rec_event_only_drop(brec, _nativeBlitUsed ? 1 : 0)) {
        nvmtl_vk_native_blit_rec_free(brec);
        brec = NULL;
    }
    nvmtl_g1_runtime_capture *rcap = _nativeRender;
    _nativeRender = NULL;
    const BOOL render_used = _nativeRenderUsed ? YES : NO;
    _nativeRenderUsed = NO;
    nvmtl_g2_runtime_capture *g2cap = _nativeRenderG2;
    _nativeRenderG2 = NULL;
    const BOOL g2_used = _nativeRenderG2Used ? YES : NO;
    _nativeRenderG2Used = NO;
    nvmtl_mp_cb_capture *mpcap = _nativeRenderMP;
    _nativeRenderMP = NULL;
    NVMTLTexture *diffColor0 = _nativeRenderDiffColor0;
    _nativeRenderDiffColor0 = nil;
    const BOOL shadow_diff_on = nvmtl_g1_shadow_diff_enabled() != 0;
    /* Wave 16 W16-NM3 (Item 266): snapshot CB composition before blit/compute records are consumed so the
     * CB-level mixed-encoder / uncommitted-enqueue fallback telemetry is exact. */
    const BOOL cb_had_blit_rec = (brec != NULL);
    const BOOL cb_had_compute_rec = (rec != NULL);
    const uint32_t cb_mp_g2_passes = mpcap ? nvmtl_mp_cb_capture_g2_pass_count(mpcap) : 0u;
    const uint32_t cb_mp_g1_passes = mpcap ? nvmtl_mp_cb_capture_g1_pass_count(mpcap) : 0u;
    const BOOL cb_mp_has_g2 = (mpcap != NULL) && nvmtl_mp_cb_capture_has_g2_pass(mpcap) ? YES : NO;
    const BOOL cb_has_render_capture = (render_used || g2_used || mpcap != NULL) ? YES : NO;
    const BOOL mp_bridge_on = nvmtl_mp_bridge_enabled() != 0;
    const uint32_t mp_pass_count = mpcap ? nvmtl_mp_cb_capture_pass_count(mpcap) : 0u;

    /* Wave 17 W17-NM1: mixed-encoder (Render G2 -> native MEC blit) decision inputs. The pure-C classifier
     * fails every unsupported pattern closed; both segments must be individually eligible. */
    uint32_t seq_render_encoders = 0u;
    const uint32_t seq_n = (_encSeqN == 0xFFFFFFFFu) ? 0u : _encSeqN;
    const int seq_ok = nvmtl_mixed_cb_seq_render_then_blit(_encSeq, seq_n, &seq_render_encoders) ? 1 : 0;
    int n_other_enc = 0;
    if (_encSeqN == 0xFFFFFFFFu) n_other_enc = 1;
    else for (unsigned si = 0u; si < _encSeqN; si++)
        if (_encSeq[si] == NVMTL_MIXED_ENC_KIND_OTHER) n_other_enc++;
    const BOOL mixed_render_g2 = g2_on && blit_on && _nativeBlitUsed && _nEnc >= 2 && !rec &&
        ((g2cap != NULL && g2_used) ||
         (mpcap != NULL && cb_mp_has_g2 && mp_pass_count >= 2u &&
          cb_mp_g2_passes == mp_pass_count && cb_mp_g1_passes == 0u));
    id mixed_g2w = nil, mixed_g2s = nil;
    uint64_t mixed_g2wv = 0ull, mixed_g2sv = 0ull;
    int mixed_g2wsat = 0, mixed_g2ovf = 0;
    if (mixed_render_g2 && g2cap)
        nvmtl_cb_collect_g2_events(self, &mixed_g2w, &mixed_g2wv, &mixed_g2wsat, &mixed_g2s, &mixed_g2sv, &mixed_g2ovf);
    nvmtl_mixed_cb_inputs mixed_in;
    memset(&mixed_in, 0, sizeof mixed_in);
    if (mixed_render_g2) {
        mixed_in.g2_used = 1;
        mixed_in.render_kind = (g2cap != NULL) ? 1 : 2;
        mixed_in.n_enc = (int)_nEnc;
        mixed_in.render_encoders = (int)seq_render_encoders;
        mixed_in.blit_used = 1;
        mixed_in.blit_after_render = seq_ok ? 1 : 0;
        mixed_in.has_compute_rec = (rec != NULL || n_other_enc > 0) ? 1 : 0;
        mixed_in.has_other_encoder = (n_other_enc > 0) ? 1 : 0;
        mixed_in.blit_eligible = (brec && !_nativeBlitIneligible && nvmtl_mixed_cb_blit_rec_eligible(brec)) ? 1 : 0;
        mixed_in.event_overflow = mixed_g2ovf ? 1 : 0;
        if (g2cap) {
            const uint64_t cm = nvmtl_g2_runtime_capture_ineligible_mask(g2cap);
            mixed_in.render_eligible = (cm == NVMTL_G2_FB_NONE && seq_render_encoders == 1u) ? 1 : 0;
            mixed_in.prior_radv = (seq_render_encoders > 1u && (cm & NVMTL_G2_FB_UNSUPPORTED_STATE)) ? 1 : 0;
        } else if (mpcap) {
            const uint64_t mm = nvmtl_mp_cb_capture_ineligible_mask(mpcap);
            mixed_in.render_eligible = (mp_bridge_on && mp_pass_count >= 2u &&
                                        mp_pass_count == seq_render_encoders &&
                                        cb_mp_g2_passes == mp_pass_count && cb_mp_g1_passes == 0u &&
                                        mm == NVMTL_MP_FB_NONE) ? 1 : 0;
            mixed_in.prior_radv = (mm & NVMTL_MP_FB_MIXED_UNSUPPORTED) ? 1 : 0;
        }
    }
    const nvmtl_mixed_cb_decision mixed_pre_dec =
        mixed_render_g2 ? nvmtl_mixed_cb_decide(&mixed_in) : NVMTL_MIXED_CB_NONE;
    const BOOL mixed_possible = (mixed_pre_dec == NVMTL_MIXED_CB_RENDER_BLIT_CHAIN);

    /* Preserve strict Metal FIFO order on this MTLCommandQueue across RADV -> Native transitions:
     * if any earlier committed RADV command buffer on the same queue has not yet finished (and
     * written back its VMID A -> VMID B coherence copies), drain it before submitting natively.
     * Pure-native streams have zero pending RADV CBs and skip this immediately.
     *
     * Note on explicit -[MTLCommandBuffer enqueue]: if `self` was enqueued behind an uncommitted
     * earlier reservation on the same queue, draining only committed RADV CBs cannot complete an
     * uncommitted earlier CB; in that case fail closed to the RADV queue path so Metal's strict
     * enqueue order is preserved rather than executing out-of-order or spinning. */
    /* Wave 14D (Item 257): _nativeIneligible / _nativeBlitIneligible track eligibility of the COMPUTE and
     * BLIT native records only. A render encoder sets both when NVMTL_COMPUTE_BACKEND=native or
     * NVMTL_BLIT_BACKEND=native is also active; that must not block the dedicated native render paths
     * (G1/G2/multipass) that own the render encoder. A compute record on the same command buffer is
     * already excluded by !rec (and compute-after-render cannot create one because nvmtlNativeRec refuses
     * while _nativeIneligible); a blit encoder is excluded by !_nativeBlitUsed / _nEnc == 1. */
    const BOOL render_candidate = render_on && !g2_on && render_used && rcap && _nEnc == 1 &&
                                  !_nativeBlitUsed && !brec && !rec;
    const BOOL g2_candidate = g2_on && g2_used && g2cap && _nEnc == 1 && !_nativeBlitUsed &&
                              !brec && !rec;
    const BOOL will_try_blit = !cb_has_render_capture && blit_on && _nativeBlitUsed && brec &&
                               !_nativeBlitIneligible && brec->candidate && brec->n_ops > 0u;
    const BOOL will_try_compute = !will_try_blit && !cb_has_render_capture && compute_on && rec &&
                                  !_nativeIneligible && rec->candidate && rec->n_disp > 0u;
    /* Wave 7C / P10-3b + Wave 15 W15-NM1: a captured multi-pass command buffer (>=2 render passes) takes
     * priority over the single-pass G1/G2 candidates when the multi-pass bridge is armed (default-ON under
     * NVMTL_RENDER_G2=1, kill switch NVMTL_RENDER_MULTIPASS=0). Every encoder in the CB must be one of the
     * captured native render passes (`_nEnc == pass_count`) so an interleaved blit/compute/parallel encoder
     * can never be silently dropped from the abandoned RADV recording. */
    const BOOL mp_candidate = mp_bridge_on && mpcap && mp_pass_count >= 2u &&
                              (uint32_t)_nEnc == mp_pass_count &&
                              nvmtl_mp_cb_capture_ineligible_mask(mpcap) == NVMTL_MP_FB_NONE &&
                              _nEnc >= 1 && !_nativeBlitUsed && !brec && !rec;
    const BOOL will_try_render_g2 = !will_try_blit && !will_try_compute && !mp_candidate && g2_candidate;
    const BOOL will_try_render = !will_try_blit && !will_try_compute && !mp_candidate && !will_try_render_g2 && render_candidate;
    const BOOL will_try_multipass = !will_try_blit && !will_try_compute && !will_try_render_g2 && !will_try_render && mp_candidate;
    BOOL blocked_by_uncommitted_enqueued = NO;
    if (will_try_blit || will_try_compute || will_try_render || will_try_render_g2 ||
        will_try_multipass || mixed_possible) {
        nvmtl_native_drain_prior_radv_on_queue(self);
        @synchronized ([NVMTLCommandBuffer class]) {
            NSMutableArray *reservations = _queue ? _queue->_reservations : nil;
            for (NVMTLQueueReservation *r in reservations) {
                NVMTLCommandBuffer *other = r->buffer;
                if (!other) continue;
                if (other == self) break;
                if (!other->_committed && !other->_executionDone) {
                    blocked_by_uncommitted_enqueued = YES;
                    break;
                }
            }
        }
    }

    mixed_in.uncommitted = blocked_by_uncommitted_enqueued ? 1 : 0;
    const nvmtl_mixed_cb_decision mixed_dec =
        mixed_render_g2 ? nvmtl_mixed_cb_decide(&mixed_in) : NVMTL_MIXED_CB_NONE;
    const BOOL mixed_try = (mixed_dec == NVMTL_MIXED_CB_RENDER_BLIT_CHAIN) ? YES : NO;
    BOOL submitted_native = NO;
    BOOL mixed_attempted = NO;
    BOOL mixed_submitted = NO;
    BOOL render_g2_submitted = NO;

    /* Wave 17 W17-NM1: whole-CB mixed-encoder chain commit (Render G2 IP_GFX -> native MEC blit IP_COMPUTE).
     * Both segments are validated/encoded and all resources acquired before either is submitted; the blit is
     * ordered strictly after render retirement by an internal native event. Any refusal leaves the RADV
     * recording untouched with zero native submission and all refs released. */
    if (mixed_try) {
        mixed_attempted = YES;
        void *muser = (__bridge_retained void *)self;
        int mrc = -1;
        if (g2cap) {
            mrc = nvmtl_vk_native_render_g2_blit_chain_commit(
                g2cap, (__bridge void *)mixed_g2w, mixed_g2wv, mixed_g2wsat,
                (__bridge void *)mixed_g2s, mixed_g2sv,
                _g2Planes, _g2PlaneCount, brec, nvmtl_native_done_cb, muser);
        } else if (mpcap) {
            mrc = nvmtl_vk_native_render_multipass_blit_chain_commit(
                mpcap, _g2Planes, _g2PlaneCount, brec, nvmtl_native_done_cb, muser);
        }
        if (mrc == 0) {
            submitted_native = YES;
            mixed_submitted = YES;
            render_g2_submitted = YES;
            nvmtl_native_telemetry_note_g2_cb(1);
            if (mpcap)
                nvmtl_native_telemetry_note_g2_passes((uint64_t)cb_mp_g2_passes, (uint64_t)cb_mp_g2_passes);
            else
                nvmtl_native_telemetry_note_g2_passes(1ull, 1ull);
        } else {
            id tmp = (__bridge_transfer id)muser;
            (void)tmp;
            if (mpcap) {
                const uint64_t g2_cm = nvmtl_mp_cb_capture_g2_ineligible_mask(mpcap);
                nvmtl_g2_runtime_note_attempt_refusal(g2_cm ? g2_cm : NVMTL_G2_FB_UNSUPPORTED_STATE);
            }
        }
    }

    /* P3B: try standalone native blit CB when NVMTL_BLIT_BACKEND=native and a blit encoder ran with no
     * compute/render/accel/ineligible op on this command buffer. */
    if (blit_on && _nativeBlitUsed) {
        if (mixed_submitted) {
            /* The blit segment already executed natively as the final link of the mixed chain. */
        } else if (cb_has_render_capture || mixed_attempted) {
            /* Mixed/unsupported render+blit CB stays wholly on RADV. A chain attempt already counted its blit
             * fallback reason; pre-decision refusals count exactly one fallback here without submitting. */
            if (!mixed_attempted) {
                if (brec && !brec->candidate) nvmtl_vk_native_blit_count_fallback(brec->why);
                else if (!brec) nvmtl_vk_native_blit_count_fallback(_nativeBlitWhy);
                else nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_INELIGIBLE_OP);
            }
        } else {
            if (blocked_by_uncommitted_enqueued && brec && brec->candidate)
                nvmtl_vk_native_blit_rec_note_ineligible(brec, NVMTL_BLIT_FB_INELIGIBLE_OP);
            if (brec && _nativeBlitIneligible && brec->candidate)
                nvmtl_vk_native_blit_rec_note_ineligible(brec, _nativeBlitWhy);
            if (brec && brec->candidate && brec->n_ops > 0u) {
                void *user = (__bridge_retained void *)self;
                const int rc = nvmtl_vk_native_blit_commit(brec, nvmtl_native_done_cb, user);
                if (rc == 0) {
                    submitted_native = YES;
                } else {
                    id tmp = (__bridge_transfer id)user;
                    (void)tmp;
                }
            } else if (brec) {
                (void)nvmtl_vk_native_blit_commit(brec, NULL, NULL);
            } else {
                nvmtl_vk_native_blit_count_fallback(_nativeBlitWhy);
            }
        }
    }
    if (brec) nvmtl_vk_native_blit_rec_free(brec);

    if (!submitted_native) {
        if (compute_on && (rec || _nativeIneligible)) {
            if (rec) {
                if (blocked_by_uncommitted_enqueued && rec->candidate)
                    nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
                if (_nativeIneligible && rec->candidate)
                    nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
                if (!rec->candidate || rec->n_disp == 0) {
                    /* Counts the exact reason the record latched; submits nothing. */
                    (void)nvmtl_vk_native_commit(rec, NULL, NULL);
                    nvmtl_vk_native_rec_free(rec);
                    rec = NULL;
                } else {
                    void *user = (__bridge_retained void *)self;
                    const int rc = nvmtl_vk_native_commit(rec, nvmtl_native_done_cb, user);
                    nvmtl_vk_native_rec_free(rec);
                    rec = NULL;
                    if (rc != 0) {
                        id tmp = (__bridge_transfer id)user;
                        (void)tmp;
                    } else {
                        submitted_native = YES;
                    }
                }
            }
            /* !rec with _nativeIneligible: the encoder already counted the reason; no compute submit. */
        } else if (rec) {
            nvmtl_vk_native_rec_free(rec);
            rec = NULL;
        }
    } else if (rec) {
        nvmtl_vk_native_rec_free(rec);
        rec = NULL;
    }

    BOOL render_submitted = NO;
    if (!submitted_native && render_on && render_used && !mp_candidate) {
        if (will_try_render && !blocked_by_uncommitted_enqueued && rcap) {
            if (shadow_diff_on) {
                /* Opt-in live shadow-diff mode: run Native G1 onto an isolated shadow BO while
                 * keeping RADV authoritative for the user's render target, then pixel-diff on RADV
                 * completion. */
                uint8_t *seed_px = NULL;
                size_t seed_bytes = 0u;
                nvmtl_g1_load_action load_act = NVMTL_G1_LOAD_DONT_CARE;
                if (diffColor0 &&
                    nvmtl_g1_runtime_capture_color0_info(rcap, NULL, NULL, NULL, NULL, NULL, &load_act, NULL) == 0 &&
                    load_act == NVMTL_G1_LOAD_LOAD) {
                    nvmtl_shadow_diff_snapshot_tex(diffColor0, &seed_px, NULL, &seed_bytes, NULL);
                }
                nvmtl_vk_shadow_diff_session *sd =
                    nvmtl_vk_native_render_g1_shadow_diff_start(rcap, seed_px, seed_bytes);
                free(seed_px);
                if (sd) {
                    nvmtl_shadow_diff_attach_completion(self, sd, diffColor0);
                    render_submitted = YES;
                }
            } else {
                void *user = (__bridge_retained void *)self;
                const int rc = nvmtl_vk_native_render_commit(rcap, nvmtl_native_done_cb, user);
                if (rc == 0) {
                    submitted_native = YES;
                    render_submitted = YES;
                } else {
                    id tmp = (__bridge_transfer id)user;
                    (void)tmp;
                }
            }
        } else {
            /* Refused before commit: count one attempt + exact fallback reason. */
            const uint64_t why = (!rcap) ? NVMTL_G1_FB_NULL_OR_MALFORMED : NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            nvmtl_g1_runtime_note_attempt_refusal(why);
        }
    } else if (render_on && render_used && !render_submitted && !mp_candidate) {
        /* Another native path submitted or the CB fell back to RADV: count render refusal once. */
        nvmtl_g1_runtime_note_attempt_refusal(rcap ? NVMTL_G1_FB_UNSUPPORTED_LAYOUT : NVMTL_G1_FB_NULL_OR_MALFORMED);
    }
    if (!submitted_native && g2_on && g2_used && !mp_candidate) {
        if (will_try_render_g2 && !blocked_by_uncommitted_enqueued && g2cap) {
            if (shadow_diff_on) {
                uint8_t *seed_px = NULL;
                size_t seed_bytes = 0u;
                uint32_t load_act = 0u;
                if (diffColor0 &&
                    nvmtl_g2_runtime_capture_color0_info(g2cap, NULL, NULL, NULL, NULL, &load_act, NULL, NULL) == 0 &&
                    load_act == NVMTL_G2_MTL_LOAD_LOAD) {
                    nvmtl_shadow_diff_snapshot_tex(diffColor0, &seed_px, NULL, &seed_bytes, NULL);
                }
                nvmtl_vk_shadow_diff_session *sd =
                    nvmtl_vk_native_render_g2_shadow_diff_start(g2cap, seed_px, seed_bytes);
                free(seed_px);
                if (sd) {
                    nvmtl_shadow_diff_attach_completion(self, sd, diffColor0);
                    render_g2_submitted = YES;
                }
            } else {
                id g2w = nil, g2s = nil;
                uint64_t g2wv = 0ull, g2sv = 0ull;
                int g2wsat = 0, g2ovf = 0;
                nvmtl_cb_collect_g2_events(self, &g2w, &g2wv, &g2wsat, &g2s, &g2sv, &g2ovf);
                if (g2ovf) {
                    /* Wave 16 W16-NM3 + integration: distinct CB-level event-overflow counter; preserve the
                     * capture's exact refusal mask (W16-NM2 I-3 encode-time last_fail_mask | capture mask) in
                     * the 13-bucket histogram instead of a generic state collapse. */
                    const uint64_t g2_cm = nvmtl_g2_runtime_capture_ineligible_mask(g2cap) |
                                           (uint64_t)nvmtl_g2_runtime_last_fail_mask(g2cap);
                    nvmtl_native_telemetry_note_g2_cb_fallback(NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW);
                    nvmtl_g2_runtime_note_attempt_refusal(g2_cm ? g2_cm : NVMTL_G2_FB_UNSUPPORTED_STATE);
                } else {
                    void *user = (__bridge_retained void *)self;
                    const int rc = nvmtl_vk_native_render_g2_commit_ex2(g2cap, (__bridge void *)g2w, g2wv, g2wsat,
                                                                        (__bridge void *)g2s, g2sv,
                                                                        _g2Planes, _g2PlaneCount,
                                                                        nvmtl_native_done_cb, user);
                    if (rc == 0) {
                        submitted_native = YES;
                        render_g2_submitted = YES;
                    } else {
                        id tmp = (__bridge_transfer id)user;
                        (void)tmp;
                    }
                }
            }
        } else {
            /* Wave 16 W16-NM3: propagate the capture's exact refusal mask (encode-time or capture-level) and
             * record the distinct CB-level mixed-encoder / uncommitted-enqueue reason. */
            const uint64_t g2_cm = g2cap ? (nvmtl_g2_runtime_capture_ineligible_mask(g2cap) |
                                             (uint64_t)nvmtl_g2_runtime_last_fail_mask(g2cap))
                                          : NVMTL_G2_FB_NONE;
            const uint32_t g2_cbr = nvmtl_native_g2_cb_fallback_reasons(
                1, (int)_nEnc, _nativeBlitUsed ? 1 : 0, cb_had_blit_rec ? 1 : 0,
                cb_had_compute_rec ? 1 : 0, blocked_by_uncommitted_enqueued ? 1 : 0, 0);
            if (g2_cbr) nvmtl_native_telemetry_note_g2_cb_fallback(g2_cbr);
            const uint64_t why = (!g2cap) ? NVMTL_G2_FB_NULL_OR_MALFORMED
                                          : (g2_cm ? g2_cm : NVMTL_G2_FB_UNSUPPORTED_STATE);
            nvmtl_g2_runtime_note_attempt_refusal(why);
        }
        nvmtl_native_telemetry_note_g2_cb(render_g2_submitted ? 1 : 0);
        nvmtl_native_telemetry_note_g2_passes(1ull, render_g2_submitted ? 1ull : 0ull);
    } else if (g2_on && g2_used && !render_g2_submitted && !mp_candidate) {
        nvmtl_native_telemetry_note_g2_cb(0);
        nvmtl_native_telemetry_note_g2_passes(1ull, 0ull);
        nvmtl_g2_runtime_note_attempt_refusal(g2cap ? NVMTL_G2_FB_UNSUPPORTED_STATE : NVMTL_G2_FB_NULL_OR_MALFORMED);
    }
    BOOL mp_submitted = NO;
    BOOL mp_attempted = NO;
    if (mpcap) {
        /* Wave 7C / P10-3b + Wave 15 W15-NM1: real same-CB multi-pass commit bridge. Under NVMTL_RENDER_G2=1
         * it is default-ON (kill switch NVMTL_RENDER_MULTIPASS=0). Any ineligible pass, invalid transition,
         * missing VMID-B backing, or validation failure fails the WHOLE command buffer closed to the untouched
         * RADV recording with explicit telemetry and zero partial submission. */
        if (mixed_submitted) {
            /* Mixed Render G2 -> Blit chain already submitted the multi-pass render segment natively. */
        } else if (submitted_native || render_submitted || render_g2_submitted) {
            /* A single-pass native path already submitted; the multi-pass capture is redundant. */
            nvmtl_mp_note_refusal(NVMTL_MP_FB_COMMIT_BRIDGE_OFF);
        } else if (will_try_multipass && !blocked_by_uncommitted_enqueued) {
            mp_attempted = YES;
            if (shadow_diff_on) {
                uint8_t *seed_px = NULL;
                size_t seed_bytes = 0u;
                uint32_t mp_fmt = 0u, mp_load = 0u;
                if (diffColor0 &&
                    nvmtl_mp_cb_capture_last_color0_info(mpcap, NULL, NULL, NULL, NULL, &mp_fmt,
                                                         &mp_load, NULL) == 0 &&
                    mp_load == NVMTL_G2_MTL_LOAD_LOAD) {
                    nvmtl_shadow_diff_snapshot_tex(diffColor0, &seed_px, NULL, &seed_bytes, NULL);
                }
                nvmtl_vk_shadow_diff_session *sd =
                    nvmtl_vk_native_render_multipass_shadow_diff_start(mpcap, seed_px, seed_bytes);
                free(seed_px);
                if (sd) {
                    nvmtl_shadow_diff_attach_completion(self, sd, diffColor0);
                    mp_submitted = YES;
                }
            } else {
                void *user = (__bridge_retained void *)self;
                const int rc = nvmtl_vk_native_render_multipass_commit_ex(mpcap, _g2Planes, _g2PlaneCount,
                                                                          nvmtl_native_done_cb, user);
                if (rc == 0) {
                    submitted_native = YES;
                    mp_submitted = YES;
                } else {
                    id tmp = (__bridge_transfer id)user;
                    (void)tmp;
                }
            }
        } else {
            nvmtl_mp_note_refusal(!mp_bridge_on ? NVMTL_MP_FB_COMMIT_BRIDGE_OFF
                                                : (mixed_render_g2 ? NVMTL_MP_FB_MIXED_UNSUPPORTED
                                                                   : NVMTL_MP_FB_NULL_OR_MALFORMED));
        }
        /* Whole-CB fail-closed telemetry: a refused multi-pass sequence counts exactly one G2 (and/or G1)
         * RADV fallback so g2_radv_fallbacks reflects the refusal without per-pass double counting.
         * Wave 16 W16-NM3: propagate the exact captured G2 refusal mask (OR across captured G2 passes) and
         * count CB-level mixed-encoder refusals instead of collapsing everything to 0x10. */
        if (mp_attempted && !mp_submitted && !submitted_native) {
            if (nvmtl_mp_cb_capture_has_g2_pass(mpcap)) {
                uint64_t g2_cm = nvmtl_mp_cb_capture_g2_ineligible_mask(mpcap);
                /* Wave 18B (Item 272): attribute multipass failures to the exact frozen 13 G2 bucket set
                 * instead of collapsing g2_cm == 0 to UNSUPPORTED_STATE. Track A exposes the exact
                 * multipass fail mask; standalone builds fall back to nvmtl_mp_last_error() text. */
#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK
                const uint64_t mp_fm = nvmtl_mp_last_fail_mask();
                if (g2_cm == 0ull) g2_cm = nvmtl_g2_fb_from_mp_mask(mp_fm);
                if (nvmtl_g2_runtime_log_enabled()) {
                    char mp_line[640];
                    (void)snprintf(mp_line, sizeof mp_line,
                                   "nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s",
                                   (unsigned long long)mp_fm, (unsigned long long)g2_cm,
                                   nvmtl_mp_last_error());
                    mp_line[sizeof mp_line - 1u] = '\0';
                    nvmtl_g2_runtime_log_line(mp_line);
                }
#else
                if (g2_cm == 0ull) g2_cm = nvmtl_g2_fb_from_mp_reason(nvmtl_mp_last_error());
#endif
                nvmtl_g2_runtime_note_attempt_refusal(g2_cm ? g2_cm : NVMTL_G2_FB_UNSUPPORTED_STATE);
            }
            if (nvmtl_mp_cb_capture_has_g1_pass(mpcap))
                nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        }
        if (cb_mp_has_g2) {
            if (mixed_submitted) {
                /* Mixed chain already recorded g2_cb_native + all passes as native. */
            } else if (mp_candidate) {
                nvmtl_native_telemetry_note_g2_cb(mp_submitted ? 1 : 0);
                nvmtl_native_telemetry_note_g2_passes((uint64_t)cb_mp_g2_passes,
                                                     mp_submitted ? (uint64_t)cb_mp_g2_passes : 0ull);
            } else {
                const uint32_t g2_cbr = nvmtl_native_g2_cb_fallback_reasons(
                    1, (int)_nEnc, _nativeBlitUsed ? 1 : 0, cb_had_blit_rec ? 1 : 0,
                    cb_had_compute_rec ? 1 : 0, blocked_by_uncommitted_enqueued ? 1 : 0, 0);
                if (g2_cbr) nvmtl_native_telemetry_note_g2_cb_fallback(g2_cbr);
                nvmtl_native_telemetry_note_g2_cb(0);
                nvmtl_native_telemetry_note_g2_passes((uint64_t)cb_mp_g2_passes, 0ull);
            }
        }
        nvmtl_mp_cb_capture_destroy(mpcap);
    }
    if (g2cap) nvmtl_g2_runtime_capture_destroy(g2cap);
    if (rcap) nvmtl_g1_runtime_capture_destroy(rcap);
    if (!submitted_native) return NO;
    /* Native submission is in flight. Throw away the RADV fallback recording; the existing path is untouched. */
    for (id p in _parts) {
        if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        NVMTLSubmissionPart *part = (NVMTLSubmissionPart *)p;
        if (part->commands.cb) nvmtl_vk_cmd_abandon(&part->commands);
        memset(&part->commands, 0, sizeof part->commands);
    }
    [_parts removeAllObjects];
    if (_c.cb) nvmtl_vk_cmd_abandon(&_c);
    memset(&_c, 0, sizeof _c);
    /* _scratch is deliberately NOT cleared here. A deferred command buffer (one waiting on an event) re-stages its
     * setBytes host pointers on the retirement thread at submit time, and those pointers live in _scratch. The
     * retirement callback (nvmtlFinishNative:) clears it after the last read. */
    _committed = YES;
    /* The retirement thread may already have completed this command buffer (an empty/fast native submission), so
     * never overwrite a terminal status with Committed. */
    [_completionCondition lock];
    const BOOL done = _executionDone;
    if (!done) _cbstatus = MTLCommandBufferStatusCommitted;
    [_completionCondition unlock];
    if (!done) [self nvmtlMarkScheduled];
    return YES;
}
@end

/* ============================================================================================
 * Item 191 (P9-1): Unified Opt-In Native Metal Execution Bus — surgical ObjC hook layer
 *
 * Default path (NVMTL_BACKEND unset/radv): nvmtl_native_bus_objc_device_init() parses the env
 * once at device creation and leaves the bridge disabled. Every entry hook checks the bridge's
 * lock-free `nvmtl_native_bus_objc_is_enabled()` fast path (default 0) and returns immediately
 * without allocating, initializing a bus, or changing existing RADV / native-compute /
 * native-render behavior. Only NVMTL_BACKEND=native (or 1) opts in. No live GPU or IOKit
 * transport is opened here: an explicit `nvmtl_native_bus_objc_configure_transport_raw()` call
 * with a complete 8-callback vtable is required before a bus handle is created. Unsupported or
 * unconfigured operations fail closed (REJECT) under NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED, or
 * fall back cleanly (PASSTHROUGH) to the untouched existing path otherwise.
 * ============================================================================================ */

static BOOL nvmtl_native_bus_objc_reject_command(NVMTLCommandBuffer *cb,
                                                 nvmtl_native_bus_objc_entry entry,
                                                 const nvmtl_native_bus_objc_decision *dec)
{
    const char *name = nvmtl_native_bus_objc_entry_name(entry);
    const int reason = dec ? (int)dec->reason : (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP;
    const int detail = dec ? (int)dec->detail : 0;
    nvlog("native bus: fail-closed reject at %s (reason %d, detail %d)", name, reason, detail);
    if (!cb) return NO;
    NSString *msg = [NSString stringWithFormat:@"Native Metal bus fail-closed reject at %s (reason %d, detail %d)",
                                               name, reason, detail];
    [cb nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain
                                                    code:MTLCommandBufferErrorInternal
                                                userInfo:@{NSLocalizedDescriptionKey: msg}]];
    return YES;
}

static NSError *nvmtl_native_bus_objc_make_error(nvmtl_native_bus_objc_entry entry,
                                                 const nvmtl_native_bus_objc_decision *dec)
{
    const char *name = nvmtl_native_bus_objc_entry_name(entry);
    const int reason = dec ? (int)dec->reason : (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP;
    const int detail = dec ? (int)dec->detail : 0;
    nvlog("native bus: fail-closed reject at %s (reason %d, detail %d)", name, reason, detail);
    return [NSError errorWithDomain:@"NVMTL" code:5
                           userInfo:@{NSLocalizedDescriptionKey:
                                          [NSString stringWithFormat:@"Native Metal bus fail-closed reject at %s (reason %d, detail %d)",
                                                                     name, reason, detail]}];
}
