/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>   // the decode service finds the GPU in the I/O registry (#175)
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <stdint.h>
#include "nvmtl_vk_abi_consts.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include "nvmtl_sample_positions.h"
#include "nvmtl_capability_contract.h"
#include "nvmtl_video_decode_gate.h"
#include "nvmtl_wave_size.h"
#include "nvmtl_surface_keep.h"   /* pure bounded grace/cap policy + root-sharing compatibility for the WS backing pin */
#include "nvmtl_app_profile.h"    /* Wave 14 W14-NM2: per-app native opt-in + profile cache namespace */
#include "nvmtl_native_optin.h"   /* Wave 14 W14-NM2: default-OFF per-app native opt-in guard */
static char nvmtl_surface_cache_key, nvmtl_surface_keep_key, nvmtl_surface_epoch_key, nvmtl_surface_roots_key;
#include "nvmtl_surface_key.h"    /* compact per-(surfaceID, plane) key for the shared root map */
#include "nvmtl_ws_hotpath.h"     /* Wave 7A / P12-1: bounded WindowServer hot-path caches, elision & pools */
#include "nvmtl_compute_backend.h"   /* Stage 0 compute routing: default radv, zero behaviour change (docs/NATIVE-COMPUTE-BACKEND.md) */
#include "nvmtl_pm4_compute.h"       /* Stage 2: the gfx1103 compute PM4 encoder and the batch engine (offline) */
#include "nvmtl_pm4_gfx11_tex.h"     /* Stage 2 P2: GFX11 T#/S# descriptors and RADV 2-pass Set-0 mixed table layout */
#include "nvmtl_pm4_gfx11_blit.h"    /* Stage 2 P3/P3B: GFX11 MEC CP-DMA blit PM4 engine, gate & 2D span planner */
#include "nvmtl_radv_binary.h"       /* Stage 2: the in-process radv_shader_binary_legacy decoder (offline) */
#include "nvmtl_native_compute.h"    /* Stage 2: per-command-buffer native eligibility and the batched submit */
#include "nvmtl_native_render_g2_runtime.h" /* Wave 11 W11-NM3: opt-in G2 depth/MSAA VMID-B backing planner */
#include "nvmtl_native_abi.h"        /* Stage 2B: the compute argument-ABI classifier (push-constant BDA vs metal2vulkan) */
#include "nvmtl_native_vmid.h"       /* Stage 2B: the VMID A / VMID B isolation contract */
#include "nvmtl_native_async.h"      /* Stage 2D: the async multi-CB ring, events and completion callbacks */
#include "nvmtl_native_compute_p3.h" /* P3 / Item 197: Private buffer, 2D-Array UAV & live P3 routing */
#include "nvmtl_pm4_phxn_c.h"        /* Stage 2D: the pure-C PhxNativeABI transport */
#include "nvmtl_native_driver.h"     /* Stage 2D: the opt-in NVMTLDriver native compute commit surface */
#include "nvmtl_native_objc_bridge.h" /* WP-A: strict standalone device/context/capability boundary */
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
#include "nvmtl_native_objc_bridge.c"
#include "nvmtl_native_submit_bridge.c"
#endif
#include "nvmtl_air_nir_loader.h"    /* Wave 17 integration: opt-in GFX_TEX_EXT gate for linear 2D-array backing */
#include "nvmtl_log_failure.h"
#include "nvmtl_file_safety.h"   /* O_NOFOLLOW + fstat(S_ISREG, nlink==1, owner) for every log/config file */
#include "nvmtl_surf_share.h"   /* selector 23: bind/arm only, opt-in, never a pixel path */
#include "../uapi/phx_surf_span.h"   /* ONE export/import span rule, shared with the Phase 1 probe */
#include <sys/sysctl.h>
#ifndef NVMTL_RELEASE
#define NVMTL_RELEASE 0
#endif
#if NVMTL_RELEASE
static inline int nvmtl_rel_devpath(const char *p) {
    return p && (!strncmp(p, "/tmp/nvmtl-", 11) || !strncmp(p, "/private/tmp/nvmtl-", 19));
}
static inline int nvmtl_rel_access(const char *p, int m) { return nvmtl_rel_devpath(p) ? -1 : access(p, m); }
static inline FILE *nvmtl_rel_fopen(const char *p, const char *m) { return nvmtl_rel_devpath(p) ? NULL : fopen(p, m); }
// Function-like on purpose: an object-like `#define access` also renamed every Objective-C `-access` method in this
// one-TU plugin, so release builds answered -[MTLBinding access] with nothing (selector nvmtl_rel_access in the
// shipped binary). Apple's OpenCL then read every image as read-only and refused write-only images (-38).
#define access(p, m) nvmtl_rel_access(p, m)
#define fopen(p, m) nvmtl_rel_fopen(p, m)
#endif
int nvmtl_vk_init(void);
int nvmtl_vk_capability_snapshot(nvmtl_capability_snapshot *out);
void nvmtl_gl_caps_enable(void);
uint16_t nvmtl_vk_set_accelerator(mach_port_t accelerator);
uint16_t nvmtl_vk_vendor(void);
const char *nvmtl_vk_device_name(void);
void nvmtl_vk_counts(uint64_t *bm, uint64_t *bg, uint64_t *im, uint64_t *ig, size_t *bytes);
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned);
int nvmtl_vk_is_integrated_gpu(void);
uint64_t nvmtl_vk_bpark_trim(uint64_t max_keep_bytes, int host_only, uint32_t *out_count);
uint64_t nvmtl_vk_pool_trim_empty(uint32_t keep_empty, size_t max_keep_block_size, uint32_t *out_count);
int nvmtl_vk_has_trimmable_sysmem(uint64_t max_bpark_host_bytes, uint32_t keep_empty_blocks, size_t max_keep_block_size);
extern void (*nvmtl_mem_idle_arm_hook)(void);
void nvmtl_mem_idle_arm_global(void);
void nvmtl_res2_reap_now(void);
static void nvmtl_mem_elasticity_start(id dev);
static void nvmtl_mem_elasticity_stop(id dev);

static int nvmtl_sample_payload_abi(id value) {
    if (![value isKindOfClass:[NSDictionary class]]) return 0;
    const unsigned long long expected[] = {NVMTL_SAMPLE_POSITION_OFFSET, NVMTL_SAMPLE_POSITION_BYTES, NVMTL_MAX_SAMPLE_POSITIONS, sizeof(nvmtl_sample_position)};
    NSArray *keys = @[@"offset", @"size", @"positions", @"stride"];
    for (NSUInteger i = 0; i < keys.count; ++i) {
        id number = value[keys[i]];
        if (![number isKindOfClass:[NSNumber class]]) return 0;
        const char *type = [number objCType];
        if (!type || !type[0] || type[1] || !strchr("cCsSiIlLqQ", type[0])) return 0;
        if ([number longLongValue] < 0 || [number unsignedLongLongValue] != expected[i]) return 0;
    }
    return 1;
}

#define NVLOG_SITES    256
#define NVLOG_VERBATIM 8
#define NVLOG_EVERY    4096
#include "nvmtl_nvlog_safe.h"   /* Item 210 / Issue #57: <=512 B nvlog stack fast path */
static struct { const char *fmt; uint64_t n; } g_nvlog_sites[NVLOG_SITES];
static pthread_mutex_t g_nvlog_lock = PTHREAD_MUTEX_INITIALIZER;
static int nvlog_dropped(const char *fmt, uint64_t *rep) {
    *rep = 0;
    pthread_mutex_lock(&g_nvlog_lock);
    int i = 0;
    for (; i < NVLOG_SITES; i++) {
        if (g_nvlog_sites[i].fmt == fmt) break;
        if (!g_nvlog_sites[i].fmt) { g_nvlog_sites[i].fmt = fmt; break; }
    }
    if (i == NVLOG_SITES) { pthread_mutex_unlock(&g_nvlog_lock); return 0; }
    uint64_t n = ++g_nvlog_sites[i].n;
    pthread_mutex_unlock(&g_nvlog_lock);
    if (n <= NVLOG_VERBATIM) return 0;
    if (n % NVLOG_EVERY == 0) { *rep = n; return 0; }
    return 1;
}
const char *nvmtl_log_path(void) {
#if NVMTL_RELEASE
    return "/private/tmp/nvmtl-off.log";
#endif
    // A diagnostic probe needs its own file even when the system log is writable.
    // Otherwise the per-run fault watcher reads an empty file and misses GPU faults.
    const char *requested = getenv("NVMTL_LOG_PATH");
    if (requested && *requested) return requested;
    static char path[1024]; static int decided;
    if (!decided) {
        decided = 1;
        FILE *f = nvmtl_safe_fopen("/tmp/nvmtl.log", "a");
        if (f) { fclose(f); snprintf(path, sizeof path, "/tmp/nvmtl.log"); }
        else { const char *t = getenv("TMPDIR"); snprintf(path, sizeof path, "%s/nvmtl.log", (t && *t) ? t : "/private/tmp"); }
    }
    return path;
}
void nvlog(const char *fmt, ...) {
    uint64_t rep; if (nvlog_dropped(fmt, &rep)) return;
    NVMTL_NVLOG_BODY;
}

#define NVMTL_OOM_STREAK      32
#define NVMTL_OOM_COOLDOWN_NS (250ull * 1000ull * 1000ull)
static _Atomic uint64_t g_oom_streak, g_oom_until;
static int nvmtl_alloc_blocked(void) {
    if (atomic_load(&g_oom_streak) < NVMTL_OOM_STREAK) return 0;
    if (clock_gettime_nsec_np(CLOCK_MONOTONIC) >= atomic_load(&g_oom_until)) {
        atomic_store(&g_oom_streak, NVMTL_OOM_STREAK - 1);
        return 0;
    }
    return 1;
}
static void nvmtl_alloc_ok(void) { atomic_store(&g_oom_streak, 0); }
static void nvmtl_alloc_failed(const char *what) {
    uint64_t n = atomic_fetch_add(&g_oom_streak, 1) + 1;
    atomic_store(&g_oom_until, clock_gettime_nsec_np(CLOCK_MONOTONIC) + NVMTL_OOM_COOLDOWN_NS);
    if (n < NVMTL_OOM_STREAK) return;
    uint64_t bm = 0, bg = 0, im = 0, ig = 0; size_t bytes = 0;
    nvmtl_vk_counts(&bm, &bg, &im, &ig, &bytes);
    uint64_t cb = 0, cs = 0, ca = 0; nvmtl_vk_cmd_counts(&cb, &cs, &ca);
    nvlog("ALLOCATION FAILING (%s) - throttling %llu ms. buffers made %llu freed %llu LIVE %llu | "
          "images made %llu freed %llu LIVE %llu | holding %llu MB of VkDeviceMemory | cmdbufs begun %llu submitted %llu abandoned %llu",
          what, (unsigned long long)(NVMTL_OOM_COOLDOWN_NS / 1000000ull),
          (unsigned long long)bm, (unsigned long long)bg, (unsigned long long)(bm - bg),
          (unsigned long long)im, (unsigned long long)ig, (unsigned long long)(im - ig),
          (unsigned long long)(bytes >> 20), (unsigned long long)cb, (unsigned long long)cs, (unsigned long long)ca);
}
@interface MTLIOAccelDevice : NSObject
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
                               error:(NSError **)error;
@end
@protocol MTLDeviceSPI <NSObject> @end
@interface NVMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI> {
    BOOL _nvmtlLegacyDeviceReady;
    nvmtl_strict_device_ctx_t *_strictNativeCtx;
    nvmtl_strict_device_caps_t _strictNativeCaps;
}
@end
#import "NVMTLObjects.h"
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
#include "nvmtl_native_resource_bridge.c"
#endif
/* Item 318: defined in NVMTLLibraryLoad.m (same umbrella translation unit);
 * declared here so the pipeline-state entries below can fail closed on the
 * strict opt-in before GL rewrite, linker or Vulkan bootstrap. */
static int nvmtl_air_native_only(void);
void nvmtl_vendor_compile_airs(NSDictionary<NSString *, NSString *> *airs,
                               NSDictionary<NSString *, NSString *> *stages);
void nvmtl_vendor_attach_sass(id device, id pipelineState, id function);
int  nvmtl_vendor_dispatch_sass(id pipelineState, nvk_cmdbuf *c,
                                const uint32_t threads[3], const uint32_t tg[3]);
id   nvmtl_vendor_apple_pipeline(id device, id function);
id   nvmtl_sass_kernel_for_function(id function);
id   nvmtl_sass_kernel_for_linked(id function, NSDictionary *mods, NSDictionary *fc);
BOOL nvmtl_sass_tables_wanted(void);
int  nvmtl_sass_dispatch(id encoder, MTLSize grid, MTLSize group, uint32_t kind, BOOL hasFallback);
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib(NSData *lib, NSDictionary **stages, NSDictionary **airs);
void nvmtl_vendor_compile_airs(NSDictionary<NSString *, NSString *> *airs,
                               NSDictionary<NSString *, NSString *> *stages);
#include <sys/stat.h>
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib_k(NSData *lib, NSData *knownKey, NSDictionary **stages, NSDictionary **airs);
NSData *nvmtl_lib_sha256(NSData *lib);
NSData *nvmtl_libkey_for_file(NSString *path, NSData *lib, const struct stat *before);
int nvmtl_stat_same(const struct stat *a, const struct stat *b);
static char gNVMTLLibKeyAssoc, gNVMTLLibFileAssoc;
NSArray<NSString *> *nvmtl_externs_of_airs(NSDictionary<NSString *, NSString *> *airs);
NSSet<NSString *> *nvmtl_mtlb_extern_names(NSData *raw);
@interface NSObject (NVMTLExternSPI)
- (id)newExternFunctionWithName:(NSString *)name;
- (id)nvmtlAppleTwinOf:(id)lib;
@end
static nvk_queue *nvmtl_device_queue(void) {
    static nvk_queue q; static int made = 0;
    if (!made) { if (nvmtl_vk_queue_create(&q)) { nvlog("device queue FAILED"); return NULL; } made = 1; }
    return &q;
}
static bool nvmtl_accel_armed(void)
{
    int v = 0; size_t n = sizeof v;
    if (sysctlbyname("debug.nvaccelfb", &v, &n, NULL, 0) != 0) return false;
    return v != 0;
}
#include <dlfcn.h>
#include <libgen.h>
// The video libraries tile and untile frames in the Blackwell (GB20x) layout. Earlier GPUs' NVDEC/NVENC use the classic
// one: on an RTX 3070 Laptop (issue #65, measured against Apple's software codecs) H.264 decode showed shifted macroblock
// rows and a green stripe, and both encoders produced torn pictures. The decoder's only difference is its untiling mode
// (1 = Blackwell, 0 = classic), so earlier GPUs load libnvdec_h264_t2d.dylib, the same library with mode 0 (51 dB on
// GA104). The encoders are not registered on them, so apps use Apple's encoder until they are fixed for those GPUs.
// Set from the I/O registry where no Metal device (and so no Vulkan device name) exists: -1 = unknown, use the name.
static int g_video_blackwell = -1;
// One string from the per-generation profile NVRM publishes on the GPU's PCI device ("nvrm-gpu-profile": chip,
// generation, engine classes, scan-out model, video layout). False when the driver is older than the profile or the key
// is missing; callers then keep their previous rule.
static bool nvmtl_gpu_profile_string(CFStringRef key, char *out, size_t n)
{
    bool ok = false;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &it) != KERN_SUCCESS) return false;
    for (io_object_t o; !ok && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFTypeRef d = IORegistryEntryCreateCFProperty(o, CFSTR("nvrm-gpu-profile"), kCFAllocatorDefault, 0);
        if (!d) continue;
        if (CFGetTypeID(d) == CFDictionaryGetTypeID()) {
            CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, key);
            if (v && CFGetTypeID(v) == CFStringGetTypeID()) ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)n, kCFStringEncodingUTF8);
        }
        CFRelease(d);
    }
    IOObjectRelease(it);
    return ok;
}
static bool nvmtl_video_is_blackwell(void)
{
    if (g_video_blackwell >= 0) return g_video_blackwell == 1;
    char layout[32];
    if (nvmtl_gpu_profile_string(CFSTR("video-layout"), layout, sizeof layout)) {
        g_video_blackwell = !strcmp(layout, "blackwell");
        return g_video_blackwell == 1;
    }
    return strstr(nvmtl_vk_device_name(), "NVK GB") != NULL;
}
// The H.264 encoder library built for this card's generation, or NULL when we ship none for it (then the app keeps
// Apple's encoder, which is what every non-Blackwell card got before these libraries existed).
// The setup a card's NVENC expects differs per generation: Turing and Ampere write the same picture setup apart from
// the class byte, and Blackwell differs in the plane offsets, the input layout and the padding. Each library is
// checked byte-for-byte against NVIDIA's own output on that generation before it ships.
// The HEVC encoder library for this card's generation. Turing and Ampere write the same HEVC setup apart from the
// class byte, checked byte-for-byte against NVIDIA's own output on each; Blackwell differs in the layout as it does
// for H.264.
static const char *nvmtl_nvenc_hevc_library_for_this_gpu(void)
{
    char gen[32];
    if (!nvmtl_gpu_profile_string(CFSTR("generation"), gen, sizeof gen))
        return nvmtl_video_is_blackwell() ? "libnvenc_hevc.dylib" : NULL;
    if (!strcmp(gen, "Blackwell")) return "libnvenc_hevc.dylib";
    if (!strcmp(gen, "Ampere")) return "libnvenc_hevc_ga10x.dylib";
    if (!strcmp(gen, "Turing")) return "libnvenc_hevc_tu10x.dylib";
    return NULL;
}
static const char *nvmtl_nvenc_library_for_this_gpu(void)
{
    char gen[32];
    if (!nvmtl_gpu_profile_string(CFSTR("generation"), gen, sizeof gen)) {
        // No profile: fall back to the name test, which only recognises Blackwell.
        return nvmtl_video_is_blackwell() ? "libnvenc_h264.dylib" : NULL;
    }
    if (!strcmp(gen, "Blackwell")) return "libnvenc_h264.dylib";
    if (!strcmp(gen, "Ampere")) return "libnvenc_h264_ga10x.dylib";
    if (!strcmp(gen, "Turing")) return "libnvenc_h264_tu10x.dylib";
    return NULL;
}
static void nvmtl_nvdec_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC")) { nvlog("nvdec: NVMTL_NO_NVDEC set - not registering in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        if (!reg) { nvlog("nvdec: VideoToolbox is not loaded in %s - not registering", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvdec_register, &di) || !di.dli_fname) { nvlog("nvdec: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), nvmtl_video_is_blackwell() ? "libnvdec_h264.dylib" : "libnvdec_h264_t2d.dylib");
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvdec: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVDecH264_CreateInstance");
        if (!fac) { nvlog("nvdec: %s has no NVDecH264_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.avc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: H.264 decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
static void nvmtl_nvenc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVENC")) { nvlog("nvenc: NVMTL_NO_NVENC set - not registering in %s", me); return; }
        const char *lib = nvmtl_nvenc_library_for_this_gpu();
        if (!lib) { nvlog("nvenc: no encoder library for %s - H.264 encode stays on Apple's encoder", nvmtl_vk_device_name()); return; }
        if (!strcmp(me, "WindowServer")) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!reg) { nvlog("nvenc: VideoToolbox is not loaded in %s - not registering", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvenc_register, &di) || !di.dli_fname) { nvlog("nvenc: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), lib);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvenc: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVEncH264_CreateInstance");
        if (!fac) { nvlog("nvenc: %s has no NVEncH264_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videoencoder.avc.nvenc",
                                @"CMClassImplementationName": @"NVIDIA NVENC H.264",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: H.264 encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// An encoder built outside this driver can register itself beside ours and let VTRating decide which
// one an app gets, so both can be installed and compared. The one this was written for reports H.264
// at about 5 ms where the library we ship takes about 12, and it runs on Turing, Ampere and Ada,
// which nvmtl_nvenc_register above turns away for not being Blackwell.
// Off unless NVMTL_NVENCVT names this process (or is 1), from nvrm610.conf or the environment.
// This loads code into every app that encodes, so the library and the directory holding it must be
// ours and nobody else's. The firmware taught this: it used to sit in /Users/Shared, which is mode
// 1777, and the only permission step was a chmod that adds read bits and never takes write away, so
// a directory left there by any user was adopted as-is. A path anyone can write is not a path you can
// trust. lstat, not stat: a symlink must not be followed into something else.
static bool nvmtl_loadable_root_only(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) return false;
    char dir[1024]; strlcpy(dir, path, sizeof dir);
    char *d = dirname(dir);
    struct stat ds;                                  // a writable directory lets the file be swapped
    if (!d || lstat(d, &ds) != 0 || !S_ISDIR(ds.st_mode)) return false;
    return ds.st_uid == 0 && !(ds.st_mode & (S_IWGRP | S_IWOTH));
}
static void nvmtl_nvencvt_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        const char *sel = getenv("NVMTL_NVENCVT");
        if (!sel || !*sel || !strcmp(sel, "0")) return;
        if (strcmp(sel, "1")) {                      // a process list, so one app can be moved over at a time
            char list[512]; strlcpy(list, sel, sizeof list);
            bool named = false;
            for (char *t = strtok(list, ", :"); t && !named; t = strtok(NULL, ", :")) named = !strcmp(t, me);
            if (!named) return;
        }
        if (!strcmp(me, "WindowServer")) return;     // the codec registrars all stay out of it
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvencvt_register, &di) || !di.dli_fname) { nvlog("nvencvt: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnvencvt.dylib", dirname(dir));
        if (!nvmtl_loadable_root_only(path)) {
            nvlog("nvencvt: %s is absent, or is not a root-owned file inside a root-owned directory - REFUSED", path);
            return;
        }
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvencvt: dlopen %s FAILED: %s", path, dlerror()); return; }
        typedef int32_t (*RegFn)(int);
        RegFn r = (RegFn)dlsym(h, "NVEncVT_Register");
        if (!r) { nvlog("nvencvt: %s has no NVEncVT_Register", path); return; }
        int rating = 1100;                           // above our own 1000, so the opt-in one wins where it is asked for
        const char *rv = getenv("NVMTL_NVENCVT_RATING");
        if (rv) { int v = atoi(rv); if (v > 0) rating = v; }
        int32_t st = r(rating);
        nvlog("nvencvt: external encoder %s in %s (NVEncVT_Register -> %d, rating %d, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, rating, path);
    });
}
static uint16_t nvmtl_amd_gpu_vendor_readonly(void)
{
    /* Pure read-only I/O Registry probe (zero IOKit user-client opens, safe in every sandbox):
     * first check NMXAccel's PCI parent (matching nvmtl_vk_vendor()), then fall back to scanning
     * IOPCIDevice display-controller nodes (class-code 0x03xxxx) for AMD vendor 0x1002. */
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    if (accel) {
        io_registry_entry_t pci = IO_OBJECT_NULL;
        uint16_t vendor = 0;
        if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) == KERN_SUCCESS && pci) {
            CFTypeRef v = IORegistryEntryCreateCFProperty(pci, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
            if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) >= 2) {
                const UInt8 *b = CFDataGetBytePtr((CFDataRef)v);
                vendor = (uint16_t)(b[0] | (b[1] << 8));
            }
            if (v) CFRelease(v);
            IOObjectRelease(pci);
        }
        IOObjectRelease(accel);
        if (vendor == 0x1002) return 0x1002;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &it) != KERN_SUCCESS)
        return 0;
    uint16_t found = 0;
    for (io_object_t o; !found && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFTypeRef v = IORegistryEntryCreateCFProperty(o, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
        CFTypeRef c = IORegistryEntryCreateCFProperty(o, CFSTR("class-code"), kCFAllocatorDefault, 0);
        uint32_t vv = 0, cc = 0;
        if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) >= 4)
            CFDataGetBytes((CFDataRef)v, CFRangeMake(0, 4), (UInt8 *)&vv);
        if (c && CFGetTypeID(c) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)c) >= 4)
            CFDataGetBytes((CFDataRef)c, CFRangeMake(0, 4), (UInt8 *)&cc);
        if ((vv & 0xffffu) == 0x1002u && (cc >> 16) == 0x03u) found = 0x1002;
        if (v) CFRelease(v);
        if (c) CFRelease(c);
    }
    IOObjectRelease(it);
    return found;
}
static bool nvmtl_is_vt_decode_service(const char *me)
{
    return me && (!strcmp(me, "VTDecoderXPCService") || !strcmp(me, "VTDecoderXPCServiceZonto"));
}
static dispatch_once_t g_nmxvt_register_once;
static void nvmtl_nmxvt_register(void)
{
    const char *me = getprogname();
    // One canonical gate shared with the production VCN UserClient transport: NVMTL_VCNVT=1,
    // with NVMTL_VCN_VT=1, NMXVT=1 and PHXVCNVT_REAL=1 kept as legacy spellings. The first
    // non-empty value decides; an explicit "0" disables its lower-priority spellings. Unset is off.
    const char *enable = nvmtl_vcnvt_enabled(getenv("NVMTL_VCNVT"), getenv("NVMTL_VCN_VT"),
                                             getenv("NMXVT"), getenv("PHXVCNVT_REAL"));
    uint16_t vendor = nvmtl_vk_vendor();
    if (!vendor) vendor = nvmtl_amd_gpu_vendor_readonly();
    if (!nvmtl_nmxvt_registration_allowed(vendor, me, enable)) return;
    dispatch_once(&g_nmxvt_register_once, ^{
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nmxvt_register, &di) || !di.dli_fname) {
            nvlog("nmxvt: dladdr failed - not registering");
            return;
        }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnmxvt.dylib", dirname(dir));
        if (!nvmtl_loadable_root_only(path)) {
            nvlog("nmxvt: %s is absent, or is not a root-owned file inside a root-owned directory - REFUSED", path);
            return;
        }
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            nvlog("nmxvt: dlopen %s FAILED: %s", path, dlerror());
            return;
        }
        typedef int32_t (*RegFn)(int);
        RegFn reg = (RegFn)dlsym(h, "NMXVT_Register");
        if (!reg) {
            nvlog("nmxvt: %s has no NMXVT_Register", path);
            return;
        }
        int32_t st = reg(1100);
        nvlog("nmxvt: AMD video provider %s in %s (NMXVT_Register -> %d)",
              st ? "NOT registered" : "REGISTERED", me, (int)st);
    });
}
static void nvmtl_nvdec_hevc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC_HEVC")) { nvlog("nvdec: NVMTL_NO_NVDEC_HEVC set - not registering HEVC in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        if (!reg) { nvlog("nvdec: VideoToolbox is not loaded in %s - not registering HEVC", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvdec_hevc_register, &di) || !di.dli_fname) { nvlog("nvdec: dladdr failed - not registering HEVC"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnvdec_hevc.dylib", dirname(dir));
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvdec: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVDecHEVC_CreateInstance");
        if (!fac) { nvlog("nvdec: %s has no NVDecHEVC_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.hevc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: HEVC decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// GH #175: with Chrome's GPU sandbox on, decoding runs in VTDecoderXPCService. Metal maps this bundle there (the
// process holds the bundle's mappings but never creates a Metal device), but the decoders were registered only when a Metal
// device came up, so that process never had them and H.264 fell to AppleH264SW. The decoder libraries open NVRM
// themselves (IOKit; nothing from the Vulkan device), as NVIDIA's own decoder is a per-process capability needing no
// render device. So in that one process register them at load, telling Blackwell apart by the GPU's PCI device id
// instead of the Vulkan device name.
static void nvmtl_nvdec_hevc_register(void);
__attribute__((constructor)) static void nvmtl_nvdec_in_decode_service(void)
{
    const char *me = getprogname();
    if (!me || strcmp(me, "VTDecoderXPCService") || getenv("NVMTL_NO_NVDEC")) return;
    // off the loader's thread: the registration dlopens the decoder library
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        uint32_t dev = 0;
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &it) == KERN_SUCCESS) {
            for (io_object_t o; !dev && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
                CFDataRef v = IORegistryEntryCreateCFProperty(o, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
                CFDataRef c = IORegistryEntryCreateCFProperty(o, CFSTR("class-code"), kCFAllocatorDefault, 0);
                CFDataRef d = IORegistryEntryCreateCFProperty(o, CFSTR("device-id"), kCFAllocatorDefault, 0);
                uint32_t vv = 0, cc = 0, dd = 0;
                if (v && CFDataGetLength(v) >= 4) CFDataGetBytes(v, CFRangeMake(0, 4), (UInt8 *)&vv);
                if (c && CFDataGetLength(c) >= 4) CFDataGetBytes(c, CFRangeMake(0, 4), (UInt8 *)&cc);
                if (d && CFDataGetLength(d) >= 4) CFDataGetBytes(d, CFRangeMake(0, 4), (UInt8 *)&dd);
                if ((vv & 0xffff) == 0x10de && (cc >> 16) == 0x03) dev = dd & 0xffff;
                if (v) CFRelease(v); if (c) CFRelease(c); if (d) CFRelease(d);
            }
            IOObjectRelease(it);
        }
        if (!dev) { nvlog("nvdec: no NVIDIA GPU in the I/O registry - not registering in %s", me); return; }
        char layout[32];
        if (nvmtl_gpu_profile_string(CFSTR("video-layout"), layout, sizeof layout)) g_video_blackwell = !strcmp(layout, "blackwell");
        else g_video_blackwell = dev >= 0x2b00 && dev < 0x3000;   // no profile (older NVRM): the GB20x device-id block
        nvlog("nvdec: decode service, GPU 10de:%04x (%s): registering the decoders at load", dev,
              g_video_blackwell ? "Blackwell" : "before Blackwell");
        nvmtl_nvdec_register();
        nvmtl_nvdec_hevc_register();
    });
}
static void nvmtl_nvenc_hevc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVENC_HEVC")) { nvlog("nvenc: NVMTL_NO_NVENC_HEVC set - not registering HEVC in %s", me); return; }
        const char *lib = nvmtl_nvenc_hevc_library_for_this_gpu();
        if (!lib) { nvlog("nvenc: no HEVC encoder library for %s - HEVC encode stays on Apple's encoder", nvmtl_vk_device_name()); return; }
        if (!strcmp(me, "WindowServer")) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!reg) { nvlog("nvenc: VideoToolbox is not loaded in %s - not registering HEVC", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvenc_hevc_register, &di) || !di.dli_fname) { nvlog("nvenc: dladdr failed - not registering HEVC"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), lib);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvenc: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVEncHEVC_CreateInstance");
        if (!fac) { nvlog("nvenc: %s has no NVEncHEVC_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videoencoder.hevc.nvenc",
                                @"CMClassImplementationName": @"NVIDIA NVENC HEVC",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: HEVC encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// ANGLE refuses Metal on NVIDIA (disableMetalOnNvidia), and Chromium on macOS has no other GL backend, so without this
// the GPU process exits at start-up and the app draws everything on the CPU. Chrome and Chromium get it by default:
// without it their GPU process cannot start. Electron stays opt-in (NVMTL_ANGLE_METAL=1) because it showed artifacts,
// stutter and lost transparency on several cards. NVMTL_ANGLE_METAL=0 turns the rule off in every process. An existing
// ANGLE override is kept; no sandbox setting is changed.
static bool nvmtl_angle_chrome_family(void)
{
    const char *me = getprogname();
    if (!me) return false;
    return strncmp(me, "Google Chrome", 13) == 0 || strncmp(me, "Chromium", 8) == 0;
}
__attribute__((constructor)) static void nvmtl_angle_allow_nvidia(void)
{
    const char *opt = getenv("NVMTL_ANGLE_METAL");
    if (opt && !strcmp(opt, "0")) return;
    const char *me = getprogname();
    if (!(opt && !strcmp(opt, "1")) && !nvmtl_angle_chrome_family()) return;
    const char *key = "ANGLE_FEATURE_OVERRIDES_DISABLED", *rule = "disableMetalOnNvidia";
    const char *cur = getenv(key);
    if (cur && strstr(cur, rule)) return;
    // One line per process, outside nvlog's release failure filter: a field report must show whether the rule was
    // active in this process.
    syslog(LOG_NOTICE, "NullMoth: angle: Metal allowed in %s (%s; NVMTL_ANGLE_METAL=0 disables)", me ? me : "?",
           (opt && !strcmp(opt, "1")) ? "NVMTL_ANGLE_METAL=1" : "Chrome family");
    char v[1024];
    if (cur && *cur) snprintf(v, sizeof v, "%s:%s", cur, rule); else snprintf(v, sizeof v, "%s", rule);
    setenv(key, v, 1);
}
static bool nvmtl_process_is_allowed(void)
{
    const char *me = getprogname();
    if (!me) return false;
    // A headless NVIDIA GPU (the display is on the Intel or AMD GPU) is a Metal device for apps only: WindowServer stays
    // on the GPU that owns the display, as on Apple's two-GPU Macs. The list below cannot express this: "*" matches
    // WindowServer before its "!WindowServer" line is reached.
    { int hv = 0; size_t hn = sizeof hv;
      // PhxAccel: an AMD accelerator that drives its own panel (debug.nmxaccel_headless reads 0) composites WindowServer
      int ahv = 1; size_t ahn = sizeof ahv;
      const bool amdPanel = nvmtl_vk_vendor() == 0x1002 && sysctlbyname("debug.nmxaccel_headless", &ahv, &ahn, NULL, 0) == 0 && !ahv;
      if (!strcmp(me, "WindowServer") && !amdPanel && (nvmtl_vk_vendor() != 0x10de ||
                                          (sysctlbyname("debug.nvaccel_headless", &hv, &hn, NULL, 0) == 0 && hv))) {
          nvlog("  headless GPU: no device for WindowServer (it composites on the GPU that owns the display)"); return false; } }
    if (getenv("NVMTL_ENABLE")) return true;
    if (!strcmp(me, "mtlprobe") || !strcmp(me, "nvmtltest") || !strcmp(me, "nvmtlrender")) return true;
    FILE *f = nvmtl_safe_fopen("/Library/GPUBundles/nvmtl-allow.txt", "r");
    if (!f) f = nvmtl_safe_fopen("/Library/Extensions/nvmtl-allow.txt", "r");
    if (!f) { nvlog("  no allow-list readable from this process: no device for %s (cannot read nvmtl-allow.txt)", me); return false; }
    char line[256]; bool ok = false;
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        char *p = line; while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (*p == '-') { p++; while (*p == ' ' || *p == '\t') p++; if (!strcmp(p, me)) { nvlog("  denied by list: no device for %s", me); fclose(f); return false; } continue; }
        bool armedOnly = false;
        if (*p == '!') { armedOnly = true; p++; while (*p == ' ' || *p == '\t') p++; }
        if (strcmp(p, "*") && strcmp(p, me)) continue;
        if (armedOnly && !nvmtl_accel_armed()) {
            nvlog("  '%s' is armed-only and debug.nvaccelfb reads 0 -- no device (arm it with sysctl -w debug.nvaccelfb=1)", me);
            break;
        }
        ok = true; break;
    }
    fclose(f);
    if (ok) nvlog("  allow-listed: %s", me);
    return ok;
}

/* Wave 7A / P12-1: bounded weak-slot IOSurface & strong-slot sampler hot-path cache holders. */
@interface NVMTLWsSurfCacheHolder : NSObject {
  @public nvmtl_ws_surf_cache _cache;
  __weak NVMTLTexture *_slots[NVMTL_WS_SURF_CACHE_CAP];
} @end
@implementation NVMTLWsSurfCacheHolder
- (instancetype)init {
    if ((self = [super init])) nvmtl_ws_surf_cache_init(&_cache);
    return self;
}
- (void)dealloc { nvmtl_ws_surf_cache_destroy(&_cache); }
@end

@interface NVMTLWsSamplerCacheHolder : NSObject {
  @public nvmtl_ws_sampler_cache _cache;
  os_unfair_lock _slotLock;
  uint64_t _slotGen[NVMTL_WS_SAMPLER_CACHE_CAP];
  NVMTLSamplerState *_slots[NVMTL_WS_SAMPLER_CACHE_CAP];
} @end
@implementation NVMTLWsSamplerCacheHolder
- (instancetype)init {
    if ((self = [super init])) { nvmtl_ws_sampler_cache_init(&_cache); _slotLock = OS_UNFAIR_LOCK_INIT; }
    return self;
}
- (void)dealloc { nvmtl_ws_sampler_cache_destroy(&_cache); }
@end

@implementation NVMTLDevice
+ (void)load {
    char me[1200], ts[40] = "?"; time_t now = time(NULL); struct tm tm;
    if (localtime_r(&now, &tm)) strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S%z", &tm);
    nvlog("NVMTLDevice +load in pid %d (static class, image-owned) image %s at %s", getpid(),
          nvmtl_image_ident((const void *)nvmtl_image_ident, me, sizeof me), ts);
}
static void nvmtl_fill_pool_args(uint8_t *a, int second)
{
    memset(a, 0, 2440);
    a[0x005] = 0x04; a[0x008] = 0x01; a[0x00a] = 0x01; a[0x00c] = 0x01; a[0x01a] = 0x01;
    a[0x020] = 0x01; a[0x021] = 0x01; a[0x023] = 0x01; a[0x024] = 0x40; a[0x05a] = 0x01;
    a[0x105] = 0x10;
    if (second) { a[0x000] = 0x40; a[0x012] = 0x01; a[0x052] = 0x01; a[0x06a] = 0x04; }
}
static void nvmtl_install_hw_resource_pools(id dev)
{
    if (!getenv("NVMTL_HWPOOL")) { nvlog("  hw resource pools: NVMTL_HWPOOL unset, leaving slot 2 NULL"); return; }
    Class POOL = objc_getClass("MTLIOAccelResourcePool");
    Class RES  = objc_getClass("MTLIOAccelPooledResource");
    if (!POOL || !RES) { nvlog("  hw resource pools: MTLIOAccelResourcePool/PooledResource missing"); return; }
    SEL init = NSSelectorFromString(@"initWithDevice:resourceClass:resourceArgs:resourceArgsSize:options:");
    id (*mk)(id, SEL, id, Class, const void *, unsigned long, unsigned long) = (void *)objc_msgSend;
    static uint8_t args[3][2440];
    __unsafe_unretained id pools[3] = {0};
    for (int i = 0; i < 3; i++) {
        nvmtl_fill_pool_args(args[i], i == 1);
        pools[i] = mk([POOL alloc], init, dev, RES, args[i], 2440, 0);
        nvlog("  pool %d -> %p", i, (__bridge void *)pools[i]);
        if (!pools[i]) { nvlog("  hw resource pools: pool %d came back nil, NOT installing", i); return; }
    }
    void (*set)(id, SEL, __unsafe_unretained id *, int) = (void *)objc_msgSend;
    set(dev, NSSelectorFromString(@"setHwResourcePool:count:"), pools, 3);
    nvlog("  hw resource pools: installed 3 (slot 2 + count)");
}
- (void)dealloc {
    if (_strictNativeCtx) {
        nvmtl_strict_device_ctx_destroy(_strictNativeCtx);
        _strictNativeCtx = NULL;
    }
    /* Item 497: only tear down the present pool / native-bus device reference
     * when legacy device bring-up actually completed. A refused or failed init
     * must not decrement another live device's bus reference or run teardown. */
    if (_nvmtlLegacyDeviceReady) {
        nvmtl_mem_elasticity_stop(self);
        nvmtl_present_pool_device_teardown();
        nvmtl_native_bus_objc_device_dealloc();
    }
    /* Wave 14 W14-NM2: drop the cached drawable/root backings before the device
     * goes away so retired/resized IOSurfaces release their SurfaceShare export
     * slots and live_end returns to 0 on device teardown. */
    {
        NSMutableDictionary *keep = objc_getAssociatedObject(self, &nvmtl_surface_keep_key);
        if (keep) [keep removeAllObjects];
        NSMutableDictionary *roots = objc_getAssociatedObject(self, &nvmtl_surface_roots_key);
        if (roots) [roots removeAllObjects];
        NSMapTable *cache = objc_getAssociatedObject(self, &nvmtl_surface_cache_key);
        if (cache) [cache removeAllObjects];
    }
    if (gNVMTLMainDevice == self) gNVMTLMainDevice = nil;
}
- (instancetype)initWithAcceleratorPort:(mach_port_t)port {
    nvlog("-[NVMTLDevice initWithAcceleratorPort:%u] in %s", port, getprogname());
    self = [super initWithAcceleratorPort:port];
    if (!self) { nvlog("  super initWithAcceleratorPort: returned nil"); return nil; }
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    if (!port || nvmtl_strict_device_ctx_create(port, NULL, &_strictNativeCtx) != 0) {
        const nvmtl_strict_bootstrap_diag_t *diag = nvmtl_strict_device_last_bootstrap_diag();
        nvlog("strict native bootstrap failed port=%u stage=%u status=%d kr=%d open=%u abi=%u.%u build=%u maxIB=%u vmid=%u",
              port, diag ? diag->stage : 0u, diag ? diag->status : -1,
              diag ? diag->kern_return : 0, diag ? diag->open_path : 0u,
              diag ? diag->observed_abi_version : 0u, diag ? diag->observed_abi_minor : 0u,
              diag ? diag->observed_kext_build : 0u, diag ? diag->observed_max_ibs : 0u,
              diag ? diag->observed_vmid : 0u);
        if (_strictNativeCtx) {
            nvmtl_strict_device_ctx_destroy(_strictNativeCtx);
            _strictNativeCtx = NULL;
        }
        return nil;
    }
    if (nvmtl_strict_device_ctx_get_caps(_strictNativeCtx, &_strictNativeCaps) != 0 ||
        !_strictNativeCaps.wave32_interlock_active || setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1) != 0) {
        nvmtl_strict_device_ctx_destroy(_strictNativeCtx);
        _strictNativeCtx = NULL;
        return nil;
    }
    gNVMTLMainDevice = self;
    nvlog("strict native device ready: CU %u VRAM %llu MiB Wave32=%u", _strictNativeCaps.cu_count,
          (unsigned long long)(_strictNativeCaps.vram_bytes >> 20), _strictNativeCaps.wave32_interlock_active);
    return self;
#else
    /* Item 497: strict AIR mode (compile-time strict standalone target or the
     * runtime exact-"1" NVMTL_AIR_STRICT gate) has no native Metal device
     * bring-up wired in this tree. Refuse before the Metal superclass device
     * init, the per-app profile, vendor/IOKit discovery or any legacy Vulkan/
     * RADV initialization, so strict mode never enters the old path and never
     * leaves a half-initialized device behind. */
    if (nvmtl_air_native_only()) {
        nvlog("  strict AIR mode: native Metal device bring-up unavailable - legacy device initialization refused for %s", getprogname());
        return nil;
    }
    /* Wave 14 W14-NM2: resolve the per-app profile + native opt-in once per
     * process BEFORE any native gate caches its decision. Default-OFF: an
     * unprofiled, non-allowlisted process gets the exact unchanged path. */
    (void)nvmtl_app_profile_this_process();
    {   /* one GPU per process: the plugin runs a single Vulkan device, so a second Metal device on another vendor's
           accelerator (a PC with an NVIDIA card and an AMD or Intel GPU) is refused rather than given the wrong GPU */
        uint16_t mine = nvmtl_vk_set_accelerator(port), live = nvmtl_vk_vendor();
        if (!mine || mine != live) { nvlog("  accelerator vendor %04x, but this process runs Metal on %04x: no second device", mine, live); return nil; }
        nvlog("  GPU vendor %04x (%s)", live, live == 0x1002 ? "AMD, RADV" : live == 0x8086 ? "Intel, ANV" : "NVIDIA, NVK");
    }
    if (!nvmtl_process_is_allowed()) { nvlog("  not allow-listed: no device for %s", getprogname()); return nil; }
    nvlog("MTLIOAccelDevice's initWithAcceleratorPort: -> %p", (__bridge void *)self);
    gNVMTLMainDevice = self;
    nvmtl_install_hw_resource_pools(self);
    [self nvmtlProbeGPUPass];
    if (nvmtl_vk_init()) {
        nvlog("  NVK did not come up in this process - refusing to be the Metal device for %s", getprogname());
        /* Do not leave the strong main-device reference pointing at a
         * half-initialized device on this failure path. */
        if (gNVMTLMainDevice == self) gNVMTLMainDevice = nil;
        return nil;
    }
    nvmtl_gl_caps_enable();
    nvmtl_mem_elasticity_start(self);
    nvmtl_nmxvt_register();
    if (nvmtl_vk_vendor() == 0x10de) {   /* NVDEC/NVENC are NVIDIA engines reached through NVRM */
        nvmtl_nvdec_register();
        nvmtl_nvenc_register();
        nvmtl_nvdec_hevc_register();
        nvmtl_nvenc_hevc_register();
        nvmtl_nvencvt_register();   // last, so an opt-in external encoder registers above ours
    }
    SEL il = sel_registerName("initLimits");
    if ([self respondsToSelector:il]) {
        ((void (*)(id, SEL))objc_msgSend)(self, il);
        #define NVMTL_U(n) ((unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(self, sel_registerName(n)))
        nvlog("limits: -initLimits (featureProfile %lu) -> maxTextureWidth2D %lu, maxComputeTextures %lu, maxComputeBuffers %lu",
              NVMTL_U("featureProfile"), NVMTL_U("maxTextureWidth2D"), NVMTL_U("maxComputeTextures"), NVMTL_U("maxComputeBuffers"));
        #undef NVMTL_U
    } else nvlog("limits: -initLimits not found - every table-served limit stays 0 (CoreImage will refuse renders)");
    /* Wave 8A / W8-N1: allow_system_iokit=1 only takes effect once NVMTL_BACKEND=native opted the
     * bridge in; production borrows RADV's adopted N48N connection when present, otherwise opens an
     * owned transport and tears it down cleanly. Default RADV processes perform zero IOKit calls. */
    nvmtl_native_bus_objc_device_init_with_phx(
        NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED, 0ull, 1, 0ull, NULL, 0);
    /* device_init_with_phx() has taken the bus device reference; dealloc may
     * release it and tear down the present pool from here on. */
    _nvmtlLegacyDeviceReady = YES;
    if (nvmtl_native_bus_objc_is_enabled()) {
        nvmtl_native_bus_objc_diag busdiag;
        nvmtl_native_bus_objc_get_diag(&busdiag);
        nvlog("native bus: NVMTL_BACKEND=native (transport_source=%d bus_created=%d takeover=%d failures=%llu)",
              busdiag.transport_source, busdiag.bus_created, busdiag.takeover_enabled,
              (unsigned long long)busdiag.transport_failures);
    }
    return self;
#endif
}

- (void)nvmtlProbeGPUPass {
    if (access("/Library/GPUBundles/nvmtl-gpupass-probe", F_OK) != 0) return;
    static int done = 0; if (done) return; done = 1;
    if (nvmtl_vk_init()) { nvlog("gpupass probe: Vulkan is down in this process — cannot answer"); return; }
    NSString *p = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
    NSData *d = [NSData dataWithContentsOfFile:p];
    if (!d) { nvlog("gpupass probe: cannot read CoreDisplay's metallib"); return; }
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib(d, NULL, NULL);
    nvlog("gpupass probe: %lu functions translated from CoreDisplay's metallib", (unsigned long)fns.count);
    NSData *v = fns[@"ViewportToNDC"];
    if (!v) { nvlog("gpupass probe: NO ViewportToNDC — the vertex half is missing"); return; }
    for (NSString *fname in @[@"GPUPass", @"ColorFill", @"TextureCopy"]) {
        NSData *f = fns[fname];
        if (!f) { nvlog("gpupass probe: no %s in the translated set", fname.UTF8String); continue; }
        nvk_pipeline pipe; memset(&pipe, 0, sizeof pipe);
        int rc = nvmtl_vk_pipeline_create_depth(v.bytes, v.length, f.bytes, f.length, 1, 0, &pipe);
        nvlog("gpupass probe: ViewportToNDC + %s -> %s   (%lu + %lu bytes of SPIR-V)",
              fname.UTF8String, rc ? "*** vkCreateGraphicsPipelines FAILED ***" : "*** PIPELINE BUILT ***",
              (unsigned long)v.length, (unsigned long)f.length);
    }
}
- (NSString *)vendorName {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return @"AMD";
#else
    static NSMutableSet *seen; static dispatch_once_t once; dispatch_once(&once, ^{ seen = [NSMutableSet new]; });
    Dl_info i = {0}; const char *who = dladdr(__builtin_return_address(0), &i) && i.dli_fname ? i.dli_fname : "?";
    NSString *v = nvmtl_vk_vendor() == 0x1002 ? @"AMD" : nvmtl_vk_vendor() == 0x8086 ? @"Intel" : @"NVIDIA";
    @synchronized(seen) { NSString *k = @(who); if (![seen containsObject:k]) { [seen addObject:k]; nvlog("vendorName -> %s (asked by %s)", v.UTF8String, who); } }
    return v;
#endif
}
- (NSString *)name {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return [NSString stringWithFormat:@"AMD Radeon (NullArc native GFX%u%u%u)",
            _strictNativeCaps.cu_count ? 11u : 11u, 0u, 3u];
#else
    static int vk = 0; if (!vk) { vk = 1; nvmtl_vk_init(); }
    const char *vkname = nvmtl_vk_device_name();
    NSString *full = [NSString stringWithUTF8String:(vkname ? vkname : "NVIDIA GPU")];
    NSRange cut = [full rangeOfString:@" (NVK "];
    NSString *marketing = (cut.location != NSNotFound) ? [full substringToIndex:cut.location] : full;
    return [NSString stringWithFormat:@"%@ (NVMTL over %@)", marketing, full];
#endif
}
- (id<MTLCommandQueue>)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n {
    if (nvmtl_air_native_only()) {
        /* Item 323: strict AIR compute captures offline; no Vulkan/NVK queue
         * is created or touched. Command buffers in this queue carry the
         * pure-C strict capture and commit never submits to a device. */
        NVMTLCommandQueue *q = [NVMTLCommandQueue new];
        q->_capacityCount = n ? n : 64;
        q->_dev = self;
        q->_strict = YES;
        if (_strictNativeCtx) {
            nvmtl_native_cmdsched_config cfg;
            memset(&cfg, 0, sizeof cfg);
            cfg.ring_slot_count = 8u;
            cfg.max_ib_dwords = 4096u;
            cfg.max_pinned_bos = NVMTL_NATIVE_SCHED_MAX_PINNED_BOS;
            cfg.retire_depth = 8u;
            cfg.hang_timeout_threshold = 2u;
            cfg.default_timeout_ns = 1000000000ull;
            (void)nvmtl_submit_queue_create(_strictNativeCtx, &cfg, &q->_strictSubmitQueue);
            if (q->_strictSubmitQueue)
                q->_strictSubmitWork = dispatch_queue_create("dev.nullarc.strict-submit", DISPATCH_QUEUE_SERIAL);
        }
        nvlog("newCommandQueue -> %p (strict AIR offline capture queue, no Vulkan)", (__bridge void *)q);
        return q;
    }
    if (nvmtl_vk_init()) { nvlog("newCommandQueue: Vulkan/NVK is down — no queue"); return nil; }
    NVMTLCommandQueue *q = [NVMTLCommandQueue new];
    q->_capacityCount = n ? n : 64;
    q->_dev = self;
    if (nvmtl_vk_queue_create(&q->_q)) { nvlog("newCommandQueue: command pool FAILED"); return nil; }
    nvlog("newCommandQueue -> %p (NVK command pool)", (__bridge void *)q); return q; }

static void nvmtl_zero_new_buffer(NVMTLBuffer *b, NSUInteger len);
static __thread int gZeroSkip;
static __thread int gNoNativeBuf;   /* P0 zero-copy: set for Private/heap/bytesNoCopy paths that must stay staged */
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    if (nvmtl_air_native_only()) {
        /* Item 323: strict mode host-backed buffer; no Vulkan allocation or
         * device path is entered. Any zero length is refused fail-closed. */
        if (len == 0u || nvmtl_alloc_blocked()) return nil;
        NVMTLBuffer *b = [NVMTLBuffer new];
        b->_storage = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
        b->_ropt = opt & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
        int rs = 0; uint32_t flags = (b->_storage == MTLStorageModePrivate) ? NVMTL_NATIVE_BO_VRAM : NVMTL_NATIVE_BO_CPU_MAPPED;
        b->_strictResource = nvmtl_native_resource_buffer_create(_strictNativeCtx, len, flags, &rs);
        if (b->_strictResource) {
            nvmtl_native_resource_info ri; nvmtl_native_resource_get(b->_strictResource, &ri);
            b->_strictMem = ri.cpu_ptr; b->_strictMemLen = (size_t)ri.size; b->_strictMemOwned = NO;
        } else {
            void *mem = NULL;
            if (posix_memalign(&mem, 256u, len) != 0 || !mem) { nvmtl_alloc_failed("newBufferWithLength(strict)"); return nil; }
            memset(mem, 0, len); b->_strictMem = mem; b->_strictMemLen = len; b->_strictMemOwned = YES;
        }
        b->_b.size = (size_t)len;
        nvmtl_alloc_ok();
        nvlog("newBufferWithLength:%lu strict host buffer -> %p (no Vulkan)", (unsigned long)len, (__bridge void *)b);
        return b;
    }
    if (nvmtl_vk_init()) return nil;
    if (nvmtl_alloc_blocked()) return nil;
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
    b->_ropt = opt & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
    const int p3_priv_optin = !gNoNativeBuf && b->_storage == MTLStorageModePrivate &&
                              nvmtl_vk_native_p3_optin_process() &&
                              nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, (uint64_t)len);
    /* Item 275 (G2-PB1): a separate, default-OFF Private mirror path for G2 native render. It is
     * independent of compute/P3; when P3 also opts this buffer into its compute path, P3 keeps
     * ownership of the backing and G2 refuses the Private binding (no private mirror). */
    const int g2_priv_optin = !gNoNativeBuf && !p3_priv_optin &&
                              b->_storage == MTLStorageModePrivate &&
                              nvmtl_g2_pmirror_eligible(nvmtl_vk_native_render_g2_private_buf_optin_process(),
                                                        1, 1, (uint64_t)len);
    int hv = (b->_storage == MTLStorageModeShared) ||
             (b->_storage == MTLStorageModeManaged && getenv("NVMTL_MANAGED_SYSMEM")) ||
             p3_priv_optin || g2_priv_optin;
    if (nvmtl_vk_buffer_create(len, (hv && b->_storage == MTLStorageModeShared) ? 2 : hv, &b->_b)) {
        if (hv) { nvmtl_alloc_failed("newBufferWithLength"); nvlog("newBufferWithLength: FAILED"); return nil; }
        nvlog("newBufferWithLength:%lu private: VRAM refused - placing it in system memory", (unsigned long)len);
        if (nvmtl_vk_buffer_create(len, 1, &b->_b)) { nvmtl_alloc_failed("newBufferWithLength"); nvlog("newBufferWithLength: FAILED"); return nil; }
    }
    nvmtl_alloc_ok();
    if (b->_storage == MTLStorageModeManaged && !b->_b.map && nvmtl_vk_buffer_create(len, 1, &b->_shadow)) {
        nvlog("newBufferWithLength:%lu managed: shadow refused - placing it in system memory", (unsigned long)len);
        memset(&b->_shadow, 0, sizeof b->_shadow); nvmtl_vk_buffer_destroy(&b->_b);
        if (nvmtl_vk_buffer_create(len, 1, &b->_b)) { nvmtl_alloc_failed("newBufferWithLength"); return nil; }
    }
    if (!gZeroSkip) nvmtl_zero_new_buffer(b, len);
    /* P0 zero-copy: in an opt-in native process a plain, CPU-mapped Shared buffer up to 64 MiB gets a persistent
     * VMID B BO whose CPU map becomes -[MTLBuffer contents]. The RADV buffer above stays as the VMID A fallback
     * and its address remains the poison registered at native commit. Default (radv/unset) never reaches here
     * with optin=1, so no BO is created and no behaviour changes.
     * P3 opt-in (Item 197): bounded plain Private buffers (<= 64 MiB) also get a persistent VMID B BO + RADV
     * coherency backing ONLY when NVMTL_COMPUTE_P3=1 + NVMTL_COMPUTE_BACKEND=native + Wave32 interlock is active. */
    if (!gNoNativeBuf && !b->_hostPtr && !b->_shadow.map && !b->_heap && !b->_subHeap && !b->_b.imported) {
        if (b->_storage == MTLStorageModeShared && b->_b.map && nvmtl_vk_native_any_optin_process())
            b->_nativeBuf = nvmtl_vk_native_buf_create(NULL, b->_b.map, len);
        else if (g2_priv_optin && b->_b.map)
            b->_nativeBuf = nvmtl_vk_native_buf_create_g2_private(NULL, b->_b.map, len);
        else if (p3_priv_optin && b->_b.map)
            b->_nativeBuf = nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len);
    }
    /* Item 287: a plain Managed buffer gets a read-only VMID-B snapshot mirror only behind the
     * default-OFF exact-"1" NVMTL_RENDER_G2_MANAGED_BUF gate (plus G2 opt-in). The RADV VMID-A
     * Managed shadow remains authoritative for RADV and is never replaced or exposed as B. The
     * settled shadow seeds B once at creation; later refresh is an ordered commit-time snapshot. */
    if (!gNoNativeBuf && !b->_hostPtr && !b->_heap && !b->_subHeap && !b->_b.imported &&
        b->_storage == MTLStorageModeManaged && b->_shadow.map && b->_b.buf &&
        nvmtl_vk_native_render_g2_managed_buf_optin_process()) {
        nvmtl_buf_settle(b);
        b->_nativeBuf = nvmtl_vk_native_buf_create_g2_managed(NULL, b->_shadow.map, len);
    }
    nvlog("newBufferWithLength:%lu storage %d -> %p%s%s", (unsigned long)len, (int)b->_storage, (__bridge void *)b,
          b->_b.map ? "" : " VRAM",
          b->_nativeBuf ? (nvmtl_vk_native_buf_is_g2_private(b->_nativeBuf)
                               ? " native-backed (G2 private A->B mirror)"
                               : (nvmtl_vk_native_buf_is_g2_managed(b->_nativeBuf)
                                      ? " native-backed (G2 managed shadow snapshot mirror)"
                                      : " native-backed (VMID B zero-copy)"))
                       : ""); return b; }

- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)len options:(MTLResourceOptions)opt {
    int priv = (((opt >> MTLResourceStorageModeShift) & 0xF) == MTLStorageModePrivate);
    MTLResourceOptions o2 = priv ? ((opt & ~(MTLResourceOptions)(0xF << MTLResourceStorageModeShift)) | MTLResourceStorageModeShared) : opt;
    gZeroSkip = bytes != NULL;
    const int prevNoNative = gNoNativeBuf;
    /* Item 283: Private buffers created from bytes are never native-backed. The upload below runs
     * through -contents after creation, which cannot seed a G2 A-authoritative A->B mirror (its
     * contents is NULL) and must not select a Shared/P3 VMID-B backing while the storage is
     * temporarily Shared. Suppress every native backing unconditionally for Private (independent
     * of compute P3); the buffer stays staged in RADV memory and G2 refuses the Private binding
     * fail-closed, with RADV fallback intact. */
    if (priv) gNoNativeBuf = 1;
    id<MTLBuffer> b = [self newBufferWithLength:len options:o2];
    gNoNativeBuf = prevNoNative;
    gZeroSkip = 0;
    if (b && b.contents && bytes) memcpy(b.contents, bytes, len);
    if (b && priv) ((NVMTLBuffer *)b)->_storage = MTLStorageModePrivate;
    if (b && bytes && ((NVMTLBuffer *)b)->_shadow.map) [b didModifyRange:NSMakeRange(0, len)];
    return b; }

static int nvmtl_depthfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect)
{
    switch (f) {
    case MTLPixelFormatDepth16Unorm: *vk = VK_FORMAT_D16_UNORM; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 0;
    case MTLPixelFormatDepth32Float: *vk = VK_FORMAT_D32_SFLOAT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 0;
    case MTLPixelFormatStencil8: *vk = VK_FORMAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatDepth24Unorm_Stencil8: *vk = VK_FORMAT_D24_UNORM_S8_UINT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatDepth32Float_Stencil8: *vk = VK_FORMAT_D32_SFLOAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatX32_Stencil8: *vk = VK_FORMAT_D32_SFLOAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatX24_Stencil8: *vk = VK_FORMAT_D24_UNORM_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    default: return -1;
    }
}
static int nvmtl_pixfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8)
{
    *a8 = 0;
    switch (f) {
    case MTLPixelFormatA8Unorm:          *vk = 9  ;               *bpp = 1;  *a8 = 1; return 0;
    case MTLPixelFormatR8Unorm:          *vk = 9  ;               *bpp = 1;  return 0;
    case MTLPixelFormatR8Unorm_sRGB:     *vk = 15 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR8Snorm:          *vk = 10 ;               *bpp = 1;  return 0;
    case MTLPixelFormatR8Uint:           *vk = 13 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR8Sint:           *vk = 14 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR16Unorm:         *vk = 70 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR16Snorm:         *vk = 71 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR16Uint:          *vk = 74 ;               *bpp = 2;  return 0;
    case MTLPixelFormatR16Sint:          *vk = 75 ;               *bpp = 2;  return 0;
    case MTLPixelFormatR16Float:         *vk = 76 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Unorm:         *vk = 16 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Unorm_sRGB:    *vk = 16 ;  *bpp = 2;  return 0;
    case MTLPixelFormatRG8Snorm:         *vk = 17 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Uint:          *vk = 20 ;              *bpp = 2;  return 0;
    case MTLPixelFormatRG8Sint:          *vk = 21 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR32Uint:          *vk = 98 ;               *bpp = 4;  return 0;
    case MTLPixelFormatR32Sint:          *vk = 99 ;               *bpp = 4;  return 0;
    case MTLPixelFormatR32Float:         *vk = 100 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Unorm:        *vk = 77 ;           *bpp = 4;  return 0;
    case MTLPixelFormatRG16Snorm:        *vk = 78 ;           *bpp = 4;  return 0;
    case MTLPixelFormatRG16Uint:         *vk = 81 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Sint:         *vk = 82 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Float:        *vk = 83 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Unorm:       *vk = 37 ;         *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Unorm_sRGB:  *vk = 43 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Snorm:       *vk = 38 ;         *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Uint:        *vk = 41 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Sint:        *vk = 42 ;          *bpp = 4;  return 0;
    case MTLPixelFormatBGRA8Unorm:       *vk = 44 ;         *bpp = 4;  return 0;
    case MTLPixelFormatBGRA8Unorm_sRGB:  *vk = 50 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGB10A2Unorm:     *vk = 64 ; *bpp = 4; return 0;
    case MTLPixelFormatRGB10A2Uint:      *vk = 68 ; *bpp = 4; return 0;
    case MTLPixelFormatBGR10A2Unorm:     *vk = 58 ; *bpp = 4; return 0;
    case MTLPixelFormatRG11B10Float:     *vk = 122 ; *bpp = 4; return 0;
    case MTLPixelFormatRGB9E5Float:      *vk = 123 ;  *bpp = 4; return 0;
    case MTLPixelFormatRG32Uint:         *vk = 101 ;           *bpp = 8;  return 0;
    case MTLPixelFormatRG32Sint:         *vk = 102 ;           *bpp = 8;  return 0;
    case MTLPixelFormatRG32Float:        *vk = 103 ;         *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Unorm:      *vk = 91 ;     *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Snorm:      *vk = 92 ;     *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Uint:       *vk = 95 ;      *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Sint:       *vk = 96 ;      *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Float:      *vk = 97 ;    *bpp = 8;  return 0;
    case MTLPixelFormatRGBA32Uint:       *vk = 107 ;     *bpp = 16; return 0;
    case MTLPixelFormatRGBA32Sint:       *vk = 108 ;     *bpp = 16; return 0;
    case MTLPixelFormatRGBA32Float:      *vk = 109 ;   *bpp = 16; return 0;
    case MTLPixelFormatBC1_RGBA:         *vk = 133 ;   *bpp = 8;  return 0;
    case MTLPixelFormatBC1_RGBA_sRGB:    *vk = 134 ;    *bpp = 8;  return 0;
    case MTLPixelFormatBC2_RGBA:         *vk = 135 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC2_RGBA_sRGB:    *vk = 136 ;         *bpp = 16; return 0;
    case MTLPixelFormatBC3_RGBA:         *vk = 137 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC3_RGBA_sRGB:    *vk = 138 ;         *bpp = 16; return 0;
    case MTLPixelFormatBC4_RUnorm:       *vk = 139 ;        *bpp = 8;  return 0;
    case MTLPixelFormatBC4_RSnorm:       *vk = 140 ;        *bpp = 8;  return 0;
    case MTLPixelFormatBC5_RGUnorm:      *vk = 141 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC5_RGSnorm:      *vk = 142 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC6H_RGBUfloat:   *vk = 143 ;      *bpp = 16; return 0;
    case MTLPixelFormatBC6H_RGBFloat:    *vk = 144 ;      *bpp = 16; return 0;
    case MTLPixelFormatBC7_RGBAUnorm:    *vk = 145 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB: *vk = 146 ;       *bpp = 16; return 0;
    case MTLPixelFormatInvalid:          *vk = 37 ;         *bpp = 4;  return 0;
    default: break;
    }
    static MTLPixelFormat seen[32]; static int nseen;
    int dup = 0; for (int i = 0; i < nseen; i++) if (seen[i] == f) dup = 1;
    if (!dup) { if (nseen < 32) seen[nseen++] = f; nvlog("pixel format %lu is NOT carried by this driver yet (compressed / depth-stencil / packed YUV) — nil", (unsigned long)f); }
    return -1;
}
int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8) { return nvmtl_pixfmt(f, vk, bpp, a8); }
int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect) { return nvmtl_depthfmt(f, vk, aspect); }

static NSString *nvmtl_varying_key(id v) {
    if (![v isKindOfClass:[NSDictionary class]]) return nil;
    id s = ((NSDictionary *)v)[@"user_semantic"]; if ([s isKindOfClass:[NSString class]]) return s;
    id n = ((NSDictionary *)v)[@"name"]; return [n isKindOfClass:[NSString class]] ? n : nil;
}
static int nvmtl_varying_one_location(id v) {
    id t = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"type_name"] : nil;
    return ![t isKindOfClass:[NSString class]] || ([(NSString *)t rangeOfString:@"x"].location == NSNotFound && [(NSString *)t rangeOfString:@"["].location == NSNotFound);
}
static NSData *nvmtl_varying_link(NVMTLFunction *vf, NVMTLFunction *ff) {
    NSDictionary *vr = nvmtl_function_reflection(vf), *fr = nvmtl_function_reflection(ff);
    NSArray *vv = [vr isKindOfClass:[NSDictionary class]] ? vr[@"varyings"] : nil, *fv = [fr isKindOfClass:[NSDictionary class]] ? fr[@"varyings"] : nil;
    if (![fv isKindOfClass:[NSArray class]] || !fv.count) return nil;
    if (![vv isKindOfClass:[NSArray class]]) { static int said; if (!said++) nvlog("varylink: %s has no reflected varyings - %s keeps its own Locations", vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?"); return nil; }
    enum { NL = 128 };
    uint8_t used[NL] = { 0 }, have[NL] = { 0 }; uint32_t remap[NL]; for (uint32_t i = 0; i < NL; i++) remap[i] = i;
    NSMutableDictionary<NSString *, NSNumber *> *out = [NSMutableDictionary new];
    for (id v in vv) {
        NSNumber *l = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"location"] : nil;
        if (![l isKindOfClass:[NSNumber class]] || l.unsignedIntValue >= NL || !nvmtl_varying_one_location(v)) { static int said; if (!said++) nvlog("varylink: a vertex varying of %s is not one Location in 0..127 - pipeline keeps its Locations", vf->_fname.UTF8String ?: "?"); return nil; }
        used[l.unsignedIntValue] = 1; NSString *k = nvmtl_varying_key(v); if (k) out[k] = l;
    }
    uint32_t next = 0; int change = 0, unmatched = 0;
    for (id f in fv) {
        NSNumber *l = [f isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)f)[@"location"] : nil;
        if (![l isKindOfClass:[NSNumber class]] || l.unsignedIntValue >= NL || !nvmtl_varying_one_location(f)) { static int said; if (!said++) nvlog("varylink: a fragment varying of %s is not one Location in 0..127 - pipeline keeps its Locations", ff->_fname.UTF8String ?: "?"); return nil; }
        uint32_t L = l.unsignedIntValue, T; NSString *k = nvmtl_varying_key(f); NSNumber *to = k ? out[k] : nil;
        if (to) T = to.unsignedIntValue;
        else { while (next < NL && used[next]) next++; if (next >= NL) return nil; T = next; used[next] = 1; unmatched++; }
        if (have[L]) return nil;
        have[L] = 1; remap[L] = T; if (T != L) change = 1;
    }
    if (!change) return nil;
    const uint32_t *w = (const uint32_t *)ff->_spirv.bytes; size_t n = ff->_spirv.length / 4;
    if (n < 5 || w[0] != 0x07230203u) return nil;
    NSMutableData *md = [ff->_spirv mutableCopy]; uint32_t *m = (uint32_t *)md.mutableBytes;
    NSMutableIndexSet *inputs = [NSMutableIndexSet indexSet]; int memberLoc = 0;
    for (size_t i = 5; i < n; ) { uint32_t op = m[i] & 0xffffu, wc = m[i] >> 16; if (!wc || i + wc > n) return nil;
        if (op == 59  && wc >= 4 && m[i + 3] == 1 ) [inputs addIndex:m[i + 2]];
        if (op == 72  && wc >= 5 && m[i + 3] == 30 ) memberLoc = 1;
        i += wc; }
    if (memberLoc) { static int said; if (!said++) nvlog("varylink: %s decorates Locations on block members - not linked (said once)", ff->_fname.UTF8String ?: "?"); return nil; }
    int moved = 0;
    for (size_t i = 5; i < n; ) { uint32_t op = m[i] & 0xffffu, wc = m[i] >> 16;
        if (op == 71  && wc >= 4 && m[i + 2] == 30  && [inputs containsIndex:m[i + 1]]) {
            uint32_t L = m[i + 3];
            if (L >= NL || !have[L]) { static int said; if (!said++) nvlog("varylink: %s reads Input Location %u that its reflection does not name - not linked", ff->_fname.UTF8String ?: "?", L); return nil; }
            if (remap[L] != L) { m[i + 3] = remap[L]; moved++; } }
        i += wc; }
    static unsigned told; if (told++ < 8 || told % 4096 == 0)
        nvlog("varylink: %s -> %s: %d fragment input(s) moved onto the vertex output of the same name, %d written by no vertex output (#%u)",
              vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?", moved, unmatched, told);
    return md;
}
static BOOL nvmtl_desc_fbo(MTLTextureDescriptor *d) {
    SEL s = sel_registerName("framebufferOnly");
    return d && [d respondsToSelector:s] && ((BOOL (*)(id, SEL))objc_msgSend)(d, s);
}
// CAMetalLayer's allocate_drawable_texture sets the descriptor's private isDrawable before it wraps a drawable's surface.
// Without it on the texture, CoreImage rendered Photo Booth's preview into the drawable bottom row first: upside down.
static BOOL nvmtl_desc_drawable(MTLTextureDescriptor *d) {
    SEL s = sel_registerName("isDrawable");
    BOOL r = d && [d respondsToSelector:s] && ((BOOL (*)(id, SEL))objc_msgSend)(d, s);
    static int said; if (r && !said++) nvlog("drawable texture: the descriptor says isDrawable, the texture answers YES (CoreImage flips for it)");
    return r;
}
static void nvmtl_g2_maybe_attach_surface_backing(NVMTLTexture *t, MTLTextureDescriptor *d) {
    if (!t || !d || !nvmtl_vk_native_render_g2_optin_process()) return;
    nvmtl_g2_surface_backing_plan plan;
    const uint32_t sc = (d.textureType == MTLTextureType2DMultisample || d.textureType == MTLTextureType2DMultisampleArray)
                            ? (uint32_t)d.sampleCount : 1u;
    const uint32_t layers = (uint32_t)(d.arrayLength ? d.arrayLength : 1u);
    /* Wave 17 integration (Item 269): linear 2D-array VMID-B backing is strictly opt-in (GFX_TEX_EXT / TEX=1).
     * Without the token no array plane is allocated; arrayed sampled textures stay fail-closed in NVMTLObjects.m. */
    if (layers > 1u && !nvmtl_air_nir_gfx_tex_ext_enabled()) return;
    if (!nvmtl_g2_runtime_plan_surface_backing((uint32_t)d.textureType,
                                               (uint32_t)d.pixelFormat,
                                               (uint32_t)d.width,
                                               (uint32_t)d.height,
                                               sc,
                                               layers,
                                               (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1u),
                                               (uint32_t)(d.depth ? d.depth : 1u),
                                               &plan) || !plan.eligible)
        return;
    /* Wave 16 W16-NM3 (I-2): the planner now also returns 1x non-multisample color plans (is_depth == 0,
     * SW_LINEAR, 256B-aligned pitch, primary_bytes = pitch*height). Depth plans keep their SW_64KB_Z_X plane
     * (pitch 0). Any attachment failure returns without backing: the texture stays fully usable on RADV and
     * native G2 capture fails closed. */
    if (!plan.is_depth && (plan.pitch_bytes == 0u || plan.primary_bytes == 0ull ||
                           (uint64_t)plan.pitch_bytes * (uint64_t)d.height > plan.primary_bytes))
        return;
    /* Wave 17 integration: validate the linear 2D-array geometry (slice_stride = pitch * height, 256B aligned)
     * before allocating; any mismatch fails closed without backing. */
    if (!plan.is_depth && layers > 1u) {
        const uint64_t slice = (uint64_t)plan.pitch_bytes * (uint64_t)d.height;
        if (plan.array_length != layers || slice == 0ull || (slice & 255ull) != 0ull ||
            plan.slice_stride_bytes != (uint32_t)slice ||
            slice > plan.primary_bytes || (uint64_t)layers > plan.primary_bytes / slice)
            return;
    }
    void *primary = nvmtl_vk_native_buf_create_g2_surface((size_t)plan.primary_bytes, plan.align_bytes);
    if (!primary) return;
    if (plan.has_stencil && plan.secondary_bytes > 0ull) {
        void *secondary = nvmtl_vk_native_buf_create_g2_surface((size_t)plan.secondary_bytes, plan.align_bytes);
        if (!secondary) {
            nvmtl_vk_native_buf_owner_released(primary);
            return;
        }
        t->_g2StencilNativeBuf = secondary;
        t->_g2StencilNativeSize = plan.secondary_bytes;
    }
    t->_g2NativeBuf = primary;
    t->_g2NativeSize = plan.primary_bytes;
    t->_g2NativePitch = plan.pitch_bytes;
    t->_g2NativeSliceStride = (layers > 1u) ? plan.slice_stride_bytes : 0u;
}

static nvmtl_native_blit_format nvmtl_strict_blit_format(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatR8Unorm: return NVMTL_NBLIT_FMT_R8_UNORM;
    case MTLPixelFormatRG8Unorm: return NVMTL_NBLIT_FMT_RG8_UNORM;
    case MTLPixelFormatRGBA8Unorm: return NVMTL_NBLIT_FMT_RGBA8_UNORM;
    case MTLPixelFormatRGBA8Unorm_sRGB: return NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB;
    case MTLPixelFormatBGRA8Unorm: return NVMTL_NBLIT_FMT_BGRA8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB: return NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB;
    case MTLPixelFormatRGBA16Float: return NVMTL_NBLIT_FMT_RGBA16_FLOAT;
    case MTLPixelFormatRGBA32Float: return NVMTL_NBLIT_FMT_RGBA32_FLOAT;
    case MTLPixelFormatR32Uint: return NVMTL_NBLIT_FMT_R32_UINT;
    case MTLPixelFormatR32Float: return NVMTL_NBLIT_FMT_R32_FLOAT;
    default: return NVMTL_NBLIT_FMT_INVALID;
    }
}

NVMTLTexture *nvmtl_strict_texture_layout(MTLTextureDescriptor *d) {
    if (!d) { nvlog("newTextureWithDescriptor(strict): nil descriptor"); return nil; }
    const BOOL type1d = d.textureType == MTLTextureType1D;
    const BOOL type1da = d.textureType == MTLTextureType1DArray;
    const BOOL type2d = d.textureType == MTLTextureType2D;
    const BOOL type2da = d.textureType == MTLTextureType2DArray;
    const BOOL type3d = d.textureType == MTLTextureType3D;
    const BOOL cube = d.textureType == MTLTextureTypeCube;
    if (!(type1d || type1da || type2d || type2da || type3d || cube)) {
        nvlog("newTextureWithDescriptor(strict): textureType %lu is unsupported", (unsigned long)d.textureType);
        return nil;
    }
    const NSUInteger height = (type1d || type1da) ? 1u : d.height;
    const NSUInteger depth = type3d ? d.depth : 1u;
    const NSUInteger layers = (type1da || type2da) ? d.arrayLength : cube ? 6u : 1u;
    if (!d.width || !height || !depth || !layers || d.width > 16384u || height > 16384u || depth > 2048u || layers > 2048u) {
        nvlog("newTextureWithDescriptor(strict): invalid dimensions %lux%lux%lu layers %lu", (unsigned long)d.width, (unsigned long)height, (unsigned long)depth, (unsigned long)layers);
        return nil;
    }
    if (d.sampleCount != 1u || d.mipmapLevelCount != 1u || (cube && d.width != height) ||
        ((type1d || type1da) && d.height != 1u) || (!type3d && d.depth != 1u) ||
        (!(type1da || type2da) && d.arrayLength != 1u)) {
        nvlog("newTextureWithDescriptor(strict): malformed dimensions or unsupported sample/mip count");
        return nil;
    }
    uint32_t vkf = 0u, bpp = 0u; int a8 = 0;
    const BOOL isPrivate = d.storageMode == MTLStorageModePrivate;
    const BOOL isManaged = d.storageMode == MTLStorageModeManaged;
    if (!isPrivate && !isManaged && d.storageMode != MTLStorageModeShared) {
        nvlog("newTextureWithDescriptor(strict): unsupported storage mode %lu", (unsigned long)d.storageMode);
        return nil;
    }
    const uint32_t renderBpp = type2d ? nvmtl_air_render_target_bpp(d.pixelFormat) : 0u;
    if (d.pixelFormat == MTLPixelFormatInvalid ||
        (d.pixelFormat >= MTLPixelFormatBC1_RGBA && d.pixelFormat <= MTLPixelFormatBC7_RGBAUnorm_sRGB) ||
        (isPrivate && !renderBpp && nvmtl_strict_blit_format(d.pixelFormat) == NVMTL_NBLIT_FMT_INVALID) ||
        nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8) || !bpp || a8 || bpp > 16u ||
        (type2d && ((!isPrivate && !isManaged) || (d.usage & MTLTextureUsageRenderTarget)) &&
         renderBpp != bpp)) {
        nvlog("newTextureWithDescriptor(strict): unsupported pixelFormat=%lu", (unsigned long)d.pixelFormat);
        return nil;
    }
    if ((!isPrivate && !d.usage) ||
        (d.usage & ~(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView)) != 0u ||
        (!isPrivate && type2d && (!(d.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)) ||
                                   (d.usage & MTLTextureUsageShaderWrite)))) {
        nvlog("newTextureWithDescriptor(strict): unsupported usage 0x%lx", (unsigned long)d.usage);
        return nil;
    }
    const uint64_t pitch64 = ((uint64_t)d.width * bpp + 255u) & ~255ull;
    const uint64_t slice64 = pitch64 * height;
    const uint64_t layers64 = type3d ? depth : layers;
    const uint64_t len64 = slice64 * layers64;
    if (!pitch64 || slice64 / height != pitch64 || len64 / layers64 != slice64 || len64 > SIZE_MAX || pitch64 > UINT32_MAX || slice64 > UINT32_MAX) {
        nvlog("newTextureWithDescriptor(strict): texture storage size overflow"); return nil;
    }
    NVMTLTexture *t = [NVMTLTexture new];
    t->_strictMemLen = (size_t)len64;
    t->_strictPitch = (uint32_t)pitch64;
    t->_strictSlicePitch = (uint32_t)slice64;
    t->_i.w = (uint32_t)d.width;
    t->_i.h = (uint32_t)d.height;
    t->_i.bpp = bpp;
    t->_i.mtl_type = (uint32_t)d.textureType;
    t->_i.mips = 1u;
    t->_i.layers = (uint32_t)layers64;
    t->_i.samples = 1u;
    t->_fmt = d.pixelFormat;
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode |
               ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift) |
               ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fbo = nvmtl_desc_fbo(d);
    t->_drawable = nvmtl_desc_drawable(d);
    t->_usage = d.usage;
    return t;
}

static id<MTLTexture> nvmtl_strict_new_texture(NVMTLDevice *device, MTLTextureDescriptor *d) {
    NVMTLTexture *t = nvmtl_strict_texture_layout(d);
    if (!t) return nil;
    const BOOL isPrivate = d.storageMode == MTLStorageModePrivate;
    const BOOL isManaged = d.storageMode == MTLStorageModeManaged;
    const uint32_t pitch = t->_strictPitch;
    const size_t len = t->_strictMemLen;
    const uint32_t flags = isPrivate ? NVMTL_NATIVE_BO_VRAM : NVMTL_NATIVE_BO_CPU_MAPPED;
    nvmtl_native_texture_desc td = { t->_i.w, t->_i.h, t->_i.bpp, pitch, len, flags };
    int rs = 0;
    t->_strictResource = nvmtl_native_resource_texture_create(device->_strictNativeCtx, &td, &rs);
    if (t->_strictResource) {
        nvmtl_native_resource_info ri;
        if (nvmtl_native_resource_get(t->_strictResource, &ri) != 0 ||
            !ri.gpu_va || ri.size < len || (!isPrivate && !ri.cpu_ptr)) return nil;
        if (!isPrivate) {
            t->_strictMem = ri.cpu_ptr;
            t->_strictMemLen = len;
        }
    } else if (isPrivate || device->_strictNativeCtx) {
        nvlog("newTextureWithDescriptor(strict): native BO allocation failed (%d)", rs);
        return nil;
    } else {
        void *mem = NULL;
        if (len == 0u || posix_memalign(&mem, 256u, len) != 0 || !mem) {
            nvlog("newTextureWithDescriptor(strict): native and host backing allocation failed"); return nil;
        }
        memset(mem, 0, len);
        t->_strictMem = mem; t->_strictMemLen = len; t->_strictMemOwned = YES;
        nvlog("newTextureWithDescriptor(strict): native context unavailable, using host backing");
    }
    nvlog("newTextureWithDescriptor:%lux%lu fmt %lu strict %s texture pitch %u -> %p (no Vulkan)",
          (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat,
          isPrivate ? "private" : isManaged ? "managed" : "shared", pitch, (__bridge void *)t);
    return t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
    if (nvmtl_air_native_only()) return nvmtl_strict_new_texture(self, d);
    if (nvmtl_vk_init()) return nil;
    if (d.textureType == MTLTextureTypeTextureBuffer) {
        extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
        uint32_t vkf = 0, bpp = 0; int a8 = 0;
        if (!nvmtl_vk_texel_on() || !d.width || nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8) || !bpp) {
            nvlog("newTextureWithDescriptor: texture buffer %lu x fmt %lu not carried -> nil", (unsigned long)d.width, (unsigned long)d.pixelFormat); return nil; }
        id<MTLBuffer> b = [self newBufferWithLength:(NSUInteger)d.width * bpp options:d.resourceOptions];
        return b ? [b newTextureWithDescriptor:d offset:0 bytesPerRow:(NSUInteger)d.width * bpp] : nil;
    }
    if (nvmtl_alloc_blocked()) return nil;
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift)
             | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fbo = nvmtl_desc_fbo(d);
    t->_drawable = nvmtl_desc_drawable(d);
    t->_fmt = d.pixelFormat;
    uint32_t dvk = 0, dasp = 0;
    if (nvmtl_depthfmt(d.pixelFormat, &dvk, &dasp) == 0) {
        t->_q = nvmtl_device_queue();
        const uint32_t dtt = (uint32_t)d.textureType, dms = (d.textureType == MTLTextureType2DMultisample || dtt == 8) ? (uint32_t)d.sampleCount : 1u;
        if (nvmtl_vk_depth_create_full((uint32_t)d.width, (uint32_t)d.height, dvk, dasp, dms, dtt,
                                       nvmtl_vk_layers_for_desc(dtt, (uint32_t)d.arrayLength, 1u), (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1), &t->_i)) { nvlog("depth texture FAILED (format %lu)", (unsigned long)d.pixelFormat); return nil; }
        t->_usage = d.usage;
        nvmtl_g2_maybe_attach_surface_backing(t, d);
        nvlog("newTextureWithDescriptor: %lux%lu DEPTH32F type %lu layers %u mips %u -> %p", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.textureType, t->_i.layers, t->_i.mips, (__bridge void *)t);
        return t;
    }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    if (d.textureType == MTLTextureType2DMultisample || d.textureType == MTLTextureType2DMultisampleArray) {
        if (d.mipmapLevelCount != 1 || d.depth != 1) { nvlog("newTextureWithDescriptor: invalid multisample color descriptor"); return nil; }
        if (wantStex) { static _Atomic unsigned long msw; const unsigned long k = atomic_fetch_add(&msw, 1) + 1;
            if (!(k & (k - 1))) nvlog("newTextureWithDescriptor: %lu multisample texture(s) asked for ShaderWrite - created like Apple (M1/D300 create them); no storage view", k); }
        if (nvmtl_vk_image_create_ms_full((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, (uint32_t)d.sampleCount, (uint32_t)d.textureType, (uint32_t)d.arrayLength, &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED (multisample)"); return nil; }
        nvmtl_g2_maybe_attach_surface_backing(t, d);
    } else
    if (nvmtl_vk_image_create_typed((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, a8, (uint32_t)d.mipmapLevelCount, wantStex, (uint32_t)d.textureType, nvmtl_vk_layers_for_desc((uint32_t)d.textureType, (uint32_t)d.arrayLength, (uint32_t)d.depth), &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED"); return nil; }
    nvmtl_alloc_ok();
    t->_q = nvmtl_device_queue();
    t->_stex = t->_i.storage != 0;
    t->_usage = d.usage;
    /* Wave 16 W16-NM3 (I-2): wire the color surface backing planner for plain 1x color textures (never MSAA;
     * that branch already ran above). Inert until W16-NM2's planner returns eligible=1, is_depth=0; a NULL BO
     * from the transport leaves _g2NativeBuf unset and native G2 capture fails closed to RADV. */
    if (d.textureType != MTLTextureType2DMultisample && d.textureType != MTLTextureType2DMultisampleArray)
        nvmtl_g2_maybe_attach_surface_backing(t, d);
    if (wantStex && !t->_stex) { static unsigned long lost; lost++;
        if (!(lost & (lost - 1))) nvlog("newTextureWithDescriptor: pixel format %lu asked for ShaderWrite and NVK cannot make it a storage image — shader writes to it will be LOST (%lu texture(s) so far in this process)", (unsigned long)d.pixelFormat, lost); }
    nvmtl_texture_desc_swizzle(t, d);
    nvlog("newTextureWithDescriptor: %lux%lu%s -> %p", (unsigned long)d.width, (unsigned long)d.height, t->_stex ? " +storage" : "", (__bridge void *)t); return t; }

typedef struct { uint32_t magic, seed, gen; } nvmtl_vram_tag;
#define NVMTL_VRAM_MAGIC 0x564d5634u
static unsigned long long g_surf_vram, g_surf_private, g_surfin_skip, g_surfin_copy;
static CFStringRef nvmtl_vram_tag_key(NSUInteger plane) { return CFStringCreateWithFormat(NULL, NULL, CFSTR("NVMTLVramAt:p%lu"), (unsigned long)plane); }
static int nvmtl_vram_tag_current(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    CFStringRef k = nvmtl_vram_tag_key(plane); CFTypeRef v = IOSurfaceCopyValue(surf, k); CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    int ok = v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t;
    if (ok) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return ok && t.magic == NVMTL_VRAM_MAGIC && t.seed == seed;
}
static uint32_t nvmtl_vram_gen(IOSurfaceRef surf, NSUInteger plane)
{
    CFStringRef k = nvmtl_vram_tag_key(plane); CFTypeRef v = IOSurfaceCopyValue(surf, k); CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return t.magic == NVMTL_VRAM_MAGIC ? t.gen : 0;
}
static void nvmtl_vram_tag_write(IOSurfaceRef surf, NSUInteger plane, uint32_t seed, uint32_t gen)
{
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, gen };
    CFDataRef dd = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, dd); CFRelease(k); CFRelease(dd);
}
static uint32_t nvmtl_vram_tag_bump(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    const uint32_t g = nvmtl_vram_gen(surf, plane) + 1; nvmtl_vram_tag_write(surf, plane, seed, g); return g;
}
static void nvmtl_vram_tag_set(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, nvmtl_vram_gen(surf, plane) };
    CFDataRef d = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, d); CFRelease(k); CFRelease(d);
}
/* Opt-in selector 23: publish this plane's canonical backing once, with the surface's OWN geometry (the kernel
 * checks it against the IOSurface and refuses a mismatch). The format is the surface's pixel fourcc, not the
 * requested view's, because the registry keys one entry per surface. Failure is silent by design: every branch that
 * calls this has already carried the pixels on the old path. */
static void nvmtl_surf_share_bind_surface(IOSurfaceRef surf, NVMTLTexture *t)
{
    if (!surf) return;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
    /* The canonical Bo must cover the exact host range RADV imports and GemVa-maps (the page-aligned span), not
     * merely the visible rows: RADV maps the imported buffer at its real render VA, and the kernel refuses a map
     * that runs past the Bo. `span` is the same value the host import uses below. */
    const uint64_t row = IOSurfaceGetBytesPerRow(surf);
    const size_t al = nvmtl_vk_host_import_align();
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    uint64_t len = 0;
    if (phx_surface_export_span(row * IOSurfaceGetHeight(surf), alloc, al, &len) == 0 &&
        nvmtl_surf_share_bind(sid, 0, nvmtl_surf_share_fourcc(IOSurfaceGetPixelFormat(surf)),
                              (uint32_t)IOSurfaceGetWidth(surf), (uint32_t)IOSurfaceGetHeight(surf),
                              (uint32_t)row, len) == 0) {
        // The registry generation is not exposed to userspace in v1 (the cookie is an opaque token); the
        // IOSurface's NVMTL VRAM tag increments on every committed write and is the producer's generation
        // witness. It is never authority: the kernel still re-checks the ticket's writable BO binding and
        // the backing generation when ARM/COMPOSITE run.
        if (t && !t->_ssGeneration) t->_ssGeneration = nvmtl_vram_tag_bump(surf, 0, IOSurfaceGetSeed(surf));
        // Record the epoch whose live binding this backing now holds. A wrapper created directly in the capable
        // epoch must not be re-imported by the lazy ensure path merely because it never ran an upgrade.
        if (t) t->_ssBindEpoch = nvmtl_ss_epoch();
    }
}
static int nvmtl_host_import_cb(void *ctx, const void *base, uint64_t span)
{
    return nvmtl_vk_buffer_import_host((void *)base, (size_t)span, (nvk_buffer *)ctx);
}
static int nvmtl_surface_image_create(NVMTLTexture *t, IOSurfaceRef surf, NSUInteger plane, uint32_t w, uint32_t h,
                                      uint32_t vkf, uint32_t bpp, int a8, int stex)
{
    // AMD APU (Radeon 780M): the GPU renders and samples the IOSurface's own pages, a linear image over the surface's
    // allocation imported as host memory (VK_EXT_external_memory_host), so nothing is copied in or out. Without it
    // WindowServer read each composited 2560x1600 frame back with memmove: ~12 ms and ~1.3 GB/s of its CPU, and the
    // panel then copied the write-combined result again (2026-10-20). NVMTL_NO_SURFACE_HOST=1 keeps the copies.
    static int hostOn = -1;
    if (hostOn < 0) hostOn = nvmtl_vk_vendor() == 0x1002 && !getenv("NVMTL_NO_SURFACE_HOST");
    nvk_buffer copyBuf = { 0 }; size_t copyRow = 0;   // the imported pages, kept for a private image's GPU copies
    if (hostOn && surf && plane == 0 && IOSurfaceGetPlaneCount(surf) <= 1) {
        void *base = IOSurfaceGetBaseAddress(surf);
        const size_t row = IOSurfaceGetBytesPerRow(surf), sh = IOSurfaceGetHeight(surf), al = nvmtl_vk_host_import_align();
        // the surface is mapped in whole pages: its allocation rounded up to the import alignment is still its own
        const size_t alloc = IOSurfaceGetAllocSize(surf);
        uint64_t span64 = 0;
        const int spanOk = phx_surface_export_span(row * sh, alloc, al, &span64);
        const size_t span = spanOk == 0 ? (size_t)span64 : 0;
        if (base && al && !((uintptr_t)base & (al - 1)) && alloc && span && (size_t)w * (bpp ? bpp : 4) <= row
            && h <= sh && row % 32 == 0 && row * (h - 1) + (size_t)w * (bpp ? bpp : 4) <= alloc) {
            /* Export FIRST so the canonical Shared Bo exists, then run the host import through the nomination
             * sequence: RADV wraps that Bo only when this exact import consumed the nomination, and the grant is
             * attached to the buffer ONLY when that wrap is reported. A missing symbol, a superseded nomination, a
             * duplicate view or an ordinary fallback leaves the buffer a Host Bo over the same pages, and the
             * cached binding is released if still unowned (refs == 0) so unclaimed exports never leak slots.
             * Wave 11 (W11-NM1): explicit read-only sampled surfaces skip selector-23 export and take the direct
             * zero-copy Host BO path until promoted on demand (nvmtl_surf_dirty, G1/G2/present, writable alias). */
            const uint32_t ssid = (uint32_t)IOSurfaceGetID(surf);
            const int wantShare = nvmtl_surf_share_usage_eligible((uint32_t)t->_usage, t->_fbo ? 1 : 0,
                                                                  t->_drawable ? 1 : 0, t->_ssWantShare ? 1 : 0);
            nvk_buffer hb;
            nvmtl_ss_grant grant;
            memset(&grant, 0, sizeof grant);
            int owns = 0;
            int imported = -1;
            if (wantShare) {
                nvmtl_surf_share_bind_surface(surf, t);
                const int didBind = t->_ssGeneration != 0;
                imported = nvmtl_surf_share_import_host(ssid, base, span, nvmtl_host_import_cb, &hb, &grant, &owns);
                if (didBind && (imported != 0 || !owns)) {
                    (void)nvmtl_surf_share_release_if_unowned(ssid);
                    t->_ssGeneration = 0;
                    t->_ssBindEpoch = 0;
                }
            } else {
                imported = nvmtl_host_import_cb(&hb, base, span);
            }
            if (!imported) {
                if (owns) hb.sharedGrant = grant;   /* the successful import really wrapped THIS grant */
                if (!nvmtl_vk_image_create_buffer_alias(w, h, vkf, bpp, a8, stex, 1, &hb, 0, row, &t->_i)) {
                    t->_hostBuf = hb; t->_hostOn = YES;
                    t->_surfSeed = IOSurfaceGetSeed(surf); t->_surfSynced = YES;
                    static unsigned long long nh; static unsigned said;
                    if (said++ < 8 || ++nh % 2000 == 0)
                        nvlog("surface %u %ux%u pitch %zu -> its own pages (host import, no copies)", (unsigned)IOSurfaceGetID(surf), w, h, row);
                    return 0;
                }
                copyBuf = hb; copyRow = row;   // no linear image at this pitch (RADV wants 256-byte rows)
            }
        }
    }
    if (surf && plane == 0 && IOSurfaceGetPlaneCount(surf) <= 1 && nvmtl_vk_surface_share_on()) {
        size_t row = IOSurfaceGetBytesPerRow(surf), sh = IOSurfaceGetHeight(surf);
        if ((size_t)w * (bpp ? bpp : 4) <= row && h <= sh && row % 32 == 0) {
            nvk_buffer vb;
            if (!nvmtl_vk_surface_vram(IOSurfaceGetID(surf), 0, row * h, &vb)) {
                if (!nvmtl_vk_image_create_buffer_alias(w, h, vkf, bpp, a8, stex, 1, &vb, 0, row, &t->_i)) {
                    if (copyBuf.buf) nvmtl_vk_buffer_destroy(&copyBuf);
                    t->_vramBuf = vb; t->_vramOn = YES; g_surf_vram++;
                    if (nvmtl_surf_share_usage_eligible((uint32_t)t->_usage, t->_fbo ? 1 : 0,
                                                        t->_drawable ? 1 : 0, t->_ssWantShare ? 1 : 0)) {
                        nvmtl_surf_share_bind_surface(surf, t);
                        if (t->_ssGeneration != 0) {
                            const uint32_t ssid = (uint32_t)IOSurfaceGetID(surf);
                            if (nvmtl_surf_share_acquire_direct_grant(ssid, &t->_vramBuf.sharedGrant) != 0) {
                                (void)nvmtl_surf_share_release_if_unowned(ssid);
                                t->_ssGeneration = 0;
                                t->_ssBindEpoch = 0;
                            }
                        }
                    }
                    uint32_t seed = IOSurfaceGetSeed(surf);
                    int current = nvmtl_vram_tag_current(surf, 0, seed);
                    if (current) { t->_surfSeed = seed; t->_surfSynced = YES; }
                    static unsigned n; if (n++ < 8 || n % 2000 == 0)
                        nvlog("item 7: surface %u %ux%u pitch %zu -> the family's VRAM%s (vram %llu, private %llu)", (unsigned)IOSurfaceGetID(surf),
                              w, h, row, current ? ", already current (no upload)" : "", g_surf_vram, g_surf_private);
                    return 0;
                }
                nvmtl_vk_buffer_destroy(&vb);
            }
        }
    }
    g_surf_private++;
    // A private image stands for the whole surface: wrappers that read it and wrappers that write it must share ONE image
    // (nvmtlNewSurfaceTexture caches it), or what one writes the other never sees. So it is made writable whenever the
    // format can be, whatever the first wrapper asked for.
    if (!stex && nvmtl_vk_format_is_storage(vkf)) stex = 1;
    if (surf) {
        const size_t prow = IOSurfaceGetBytesPerRow(surf), pplanes = IOSurfaceGetPlaneCount(surf);
        nvlog("item 7: surface %u %ux%u plane %lu -> a private image, copied in and out %s (%s; row %zu bytes, %zu plane(s))",
              (unsigned)IOSurfaceGetID(surf), w, h, (unsigned long)plane, copyBuf.buf ? "by the GPU over the surface's imported pages" : "through the CPU",
              (plane != 0 || pplanes > 1) ? "more than one plane" : ((size_t)w * (bpp ? bpp : 4) > prow || h > IOSurfaceGetHeight(surf)) ? "image larger than the surface"
              : (prow % 32) ? "the row is not a multiple of 32 bytes" : copyBuf.buf ? "no linear image at this row pitch" : "the family VRAM could not be used", prow, pplanes);
    }
    const int rc = nvmtl_vk_image_create_typed(w, h, vkf, bpp, a8, 1, stex, 2u, 1u, &t->_i);
    if (copyBuf.buf) {
        if (rc) nvmtl_vk_buffer_destroy(&copyBuf);
        else { t->_hostBuf = copyBuf; t->_hostCopy = YES; t->_hostRow = copyRow; }
    }
    return rc;
}

// A surface's backing (a private image, or the surface's own pages imported for the GPU) lives as long as the application
// keeps the surface, not just as long as one of its wrappers: CoreImage makes a new MTLTexture for every pass over a
// pooled IOSurface and lets the previous one go first, and with only the weak cache entry the next pass would get a fresh
// image uploaded from the surface's memory rather than the image the previous pass wrote. CoreAnimation's flatten cache
// does the same every frame, and each new wrapper imported 0.5-4 MB again (wired, GPU-mapped, unmapped, freed: ~2.5 per
// frame, a sixth of WindowServer's frame time, 2026-10-21). The backing holds the surface, so its ID cannot be reused
// while the entry stands; entries whose surface only the backing still holds are dropped at the next insert.
// Called under @synchronized(device).
// Cached backings belong to one registration epoch. A surface imported while the share gate was still off has no
// selector-23 binding and keeps _ssGeneration == 0, and nvmtl_surface_image_create never runs for it again while
// its cache entry stands, so the first capable epoch would go on reusing a backing that can never publish. Retire
// every cached entry once per nvmtl_ss_epoch() change: the next wrapper re-imports and re-binds the surface in the
// new lifetime, seeding _ssGeneration. Called under @synchronized(device).
static void nvmtl_surface_cache_epoch_sync(id dev, NSMapTable *cache) {
    NSNumber *seen = objc_getAssociatedObject(dev, &nvmtl_surface_epoch_key);
    const uint64_t epoch = nvmtl_ss_epoch();
    if (seen && seen.unsignedLongLongValue == epoch) return;
    if (seen) {
        NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
        [keep removeAllObjects];                       // wrappers still alive keep their own references
        NSMutableDictionary *roots = objc_getAssociatedObject(dev, &nvmtl_surface_roots_key);
        [roots removeAllObjects];                      // shared roots belong to one registration epoch as well
        NSArray *keys = [[cache keyEnumerator] allObjects];
        for (id k in keys) [cache removeObjectForKey:k];
        nvlog("surface backing cache: registration epoch %llu -> %llu, retired %lu backing(s)",
              (unsigned long long)seen.unsignedLongLongValue, (unsigned long long)epoch, (unsigned long)keys.count);
    }
    objc_setAssociatedObject(dev, &nvmtl_surface_epoch_key, @(epoch), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static uint64_t nvmtl_surface_keep_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint64_t nvmtl_surface_keep_grace(void) {
    static uint64_t grace;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ grace = nvmtl_surface_keep_grace_ns(getenv("NVMTL_SURF_KEEP_GRACE_MS")); });
    return grace;
}
// Wave 8B RC2 + Wave 8C (Item 229): the caps are configurable (NVMTL_SURF_KEEP_MAX_ENTRIES / _MAX_BYTES) and
// clamped by the pure header policy, so a typo cannot disable retention or pin the whole GPUVM. Parsed once per
// process. Defaults are process-scoped: WindowServer keeps the larger desktop swapchain bound (128 / 512 MiB),
// every other process keeps the historical 64 / 256 MiB because all of them share the kernel's wired budget.
typedef struct nvmtl_surface_keep_limits { uint64_t max_entries; uint64_t max_bytes; } nvmtl_surface_keep_limits;
static nvmtl_surface_keep_limits nvmtl_surface_keep_caps(void) {
    static nvmtl_surface_keep_limits caps;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *pn = getprogname();
        const int isWS = pn && !strcmp(pn, "WindowServer");
        caps.max_entries = nvmtl_surface_keep_max_entries_proc(getenv("NVMTL_SURF_KEEP_MAX_ENTRIES"), isWS);
        caps.max_bytes = nvmtl_surface_keep_max_bytes_proc(getenv("NVMTL_SURF_KEEP_MAX_BYTES"), isWS);
        nvlog("surface keep: caps entries=%llu bytes=%llu grace=%llu ms (proc=%s, ws=%d)",
              (unsigned long long)caps.max_entries, (unsigned long long)caps.max_bytes,
              (unsigned long long)(nvmtl_surface_keep_grace() / 1000000ull), pn ? pn : "?", isWS);
    });
    return caps;
}
// Total entries evicted by grace or by the strict caps, for the opt-in telemetry line.
static _Atomic uint64_t g_surface_keep_evictions;
static unsigned nvmtl_surface_keep_stats_ms(void) {
    static unsigned ms = UINT_MAX;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        ms = nvmtl_ws_hotpath_stats_interval_ms(getenv("NVMTL_WS_HOTPATH_STATS_MS"));
        if (ms) nvlog("ws-hotpath stats: every %u ms", ms);
    });
    return ms;
}
// Bytes of GPUVM the keep table pins: the plain sum of every root backing's size (each keep entry owns its own
// Host Bo / image; descriptor variants are separate roots, not shared spans).
static uint64_t nvmtl_surface_keep_total_bytes(NSDictionary *keep) {
    uint64_t bytes = 0;
    for (NVMTLTexture *b in keep.allValues) bytes += b->_surfKeepBytes;
    return bytes;
}
// Rate-limited, opt-in (NVMTL_WS_HOTPATH_STATS_MS, default 0 = off) surface-cache telemetry: the hot-path
// counters plus keep entry/byte/eviction totals, so a live Phase A A/B can measure miss and eviction
// drops instead of inferring them from `sample`. Zero overhead when off (one cached branch per insert).
static void nvmtl_surface_keep_maybe_log(NSDictionary *keep) {
    const unsigned ms = nvmtl_surface_keep_stats_ms();
    if (!ms) return;
    static _Atomic uint64_t next_ns;
    const uint64_t now = nvmtl_surface_keep_now();
    uint64_t next = atomic_load(&next_ns);
    if (now < next) return;
    if (!atomic_compare_exchange_strong(&next_ns, &next, now + (uint64_t)ms * 1000000ull)) return;
    nvmtl_ws_hotpath_stats st;
    nvmtl_ws_hotpath_stats_snapshot(&st);
    char line[512];
    if (nvmtl_ws_hotpath_stats_format(&st, (uint64_t)keep.count,
                                      nvmtl_surface_keep_total_bytes(keep),
                                      atomic_load(&g_surface_keep_evictions), line, sizeof line))
        nvlog("%s", line);
}
// Bytes of GPUVM this backing pins. The shared host import's span is the mapped range; the allocation can be larger.
// Wave 9A: a root that has been upgraded in place keeps its replaced Host Bos/images in _retiredBackings until it
// dies. Those retirements pin wired memory too (one Host Bo per upgrade), so sum them into the keep byte budget;
// omitting them silently undercounts and lets the cap over-pin the kernel's host-import budget (PR #176 follow-up).
static uint64_t nvmtl_surface_keep_size(NVMTLTexture *t) {
    if (!t) return 0;
    const uint64_t surf = t->_surf ? (uint64_t)IOSurfaceGetAllocSize(t->_surf) : 0ull;
    const uint64_t retired = __atomic_load_n(&t->_retiredBytes, __ATOMIC_RELAXED);
    return nvmtl_surface_keep_root_bytes(surf, (uint64_t)t->_hostBuf.size, (uint64_t)t->_vramBuf.size, retired);
}
static CFIndex nvmtl_surface_keep_internal_refs(NSDictionary *keep, IOSurfaceRef surf) {
    if (!keep || !surf) return 0;
    CFIndex n = 0;
    for (NSString *k in keep) {
        NVMTLTexture *b = keep[k];
        if (b && b->_surf == surf && b->_surfOwned) n++;
    }
    return n;
}
static BOOL nvmtl_surface_keep_is_external(NSDictionary *keep, NVMTLTexture *b) {
    if (!b || !b->_surf) return NO;
    const CFIndex rc = CFGetRetainCount(b->_surf);
    if (rc <= 1) return NO;
    const CFIndex internal = nvmtl_surface_keep_internal_refs(keep, b->_surf);
    return nvmtl_surface_keep_has_external_owner((long)rc, (long)internal) != 0;
}
static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t) {
    NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
    if (!keep) { keep = [NSMutableDictionary new]; objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
    const uint64_t now = nvmtl_surface_keep_now(), grace = nvmtl_surface_keep_grace();
    // A fresh insert is not in grace yet; keep[key] = t also releases any same-key predecessor (the old immediate
    // path, rare: a cache miss on an existing key).
    t->_surfKeepStamp = 0; t->_surfKeepUsed = now; t->_surfKeepBytes = nvmtl_surface_keep_size(t);
    keep[key] = t;
    NSMutableArray *evict = nil;
    for (NSString *k in keep.allKeys) {
        if ([k isEqualToString:key]) continue;   // grace sweep never evicts the fresh insert in this call
        NVMTLTexture *b = keep[k];
        if (!b->_surf) { if (!evict) evict = [NSMutableArray new]; [evict addObject:k]; continue; }
        // Multi-planar video surfaces (e.g. NV12 / P010 plane 0 + plane 1) or multi-descriptor variants hold one
        // CFRetain(_surf) per keep entry; compare CFGetRetainCount against internal keep references so biplanar
        // surfaces do not self-pin at retain count 2 after external playback finishes.
        const BOOL external = nvmtl_surface_keep_is_external(keep, b);
        if (nvmtl_surface_keep_observe(now, grace, &b->_surfKeepStamp, external) == NVMTL_SURF_KEEP_EVICT) {
            if (!evict) evict = [NSMutableArray new]; [evict addObject:k];
        } else if (external) {
            b->_surfKeepUsed = now;
        }
    }
    if (evict.count) atomic_fetch_add(&g_surface_keep_evictions, (uint64_t)evict.count);
    for (NSString *k in evict) [keep removeObjectForKey:k];
    // Strict bounds, independent of grace: retain at most the configured entries / bytes, evicting the least
    // recently used first. Byte accounting sums every root backing: each keep entry owns its own Host Bo or
    // private image (descriptor variants are separate roots), so deduplicating by (IOSurfaceID, plane) would let
    // one process pin up to the entry cap while the budget reported a single span (Item 229).
    const nvmtl_surface_keep_limits caps = nvmtl_surface_keep_caps();
    uint64_t bytes = nvmtl_surface_keep_total_bytes(keep);
    uint64_t evicted_by_cap = 0;
    while (keep.count && nvmtl_surface_keep_over_cap((uint64_t)keep.count, bytes, caps.max_entries, caps.max_bytes)) {
        uint64_t used[NVMTL_SURF_KEEP_PICK_CAP];
        __unsafe_unretained NSString *keys[NVMTL_SURF_KEEP_PICK_CAP];
        NSUInteger m = 0;
        for (NSString *k in keep) {
            if (m >= (NSUInteger)NVMTL_SURF_KEEP_PICK_CAP) break;
            NVMTLTexture *b = keep[k];
            keys[m] = k; used[m] = b->_surfKeepUsed; m++;
        }
        const uint32_t pick = nvmtl_surface_keep_lru_pick(used, (uint32_t)m);
        if (pick >= m) break;
        NSString *oldestKey = keys[pick];
        NVMTLTexture *b = keep[oldestKey];
        bytes = nvmtl_surface_keep_sub_bytes(bytes, b->_surfKeepBytes);
        [keep removeObjectForKey:oldestKey];
        evicted_by_cap++;
    }
    if (evicted_by_cap) atomic_fetch_add(&g_surface_keep_evictions, evicted_by_cap);
    nvmtl_surface_keep_maybe_log(keep);
    nvmtl_mem_idle_arm_global();
}

/* ---- XNU memory-pressure integration + self-quiescing idle IOSurface/GTT reaper ----
 * Fixes two structural wired-memory leaks on integrated UMA APUs:
 *   1. Dead IOSurface Host BOs (CFGetRetainCount(_surf) <= 1) previously stayed wired forever after a
 *      process stopped creating new IOSurface textures, because grace eviction only ran inside
 *      nvmtl_surface_keep() on the next cold insert.
 *   2. macOS DISPATCH_SOURCE_TYPE_MEMORYPRESSURE (WARN / CRITICAL) immediately purges unreferenced
 *      SURF_KEEP Host BOs (0 ms grace), parked dead MTLBuffers, and empty GTT pool blocks before XNU
 *      has to stall or over-compress user pages.
 * Active surfaces with external owners (CFGetRetainCount(_surf) > 1) are NEVER touched, and recently-hit
 * WindowServer swapchain surfaces are shielded across VSync cycles. */
static os_unfair_lock g_nvmtl_mem_el_lock = OS_UNFAIR_LOCK_INIT;
static __weak id g_nvmtl_mem_el_dev;
static dispatch_queue_t g_nvmtl_mem_el_q;
static dispatch_source_t g_nvmtl_mem_el_timer;
static dispatch_source_t g_nvmtl_mem_el_press;
static _Atomic int g_nvmtl_mem_el_armed;
static uint64_t g_nvmtl_mem_el_last_cmd;
static uint32_t g_nvmtl_mem_el_idle_ticks;

static int nvmtl_mem_elasticity_disabled(void) {
    static int dis = -1;
    if (dis < 0) {
        const char *e = getenv("NVMTL_NO_MEM_ELASTICITY");
        dis = (e && e[0] == '1') ? 1 : 0;
    }
    return dis;
}

static void nvmtl_surface_keep_sweep_device(id dev, BOOL immediate_unref, uint64_t min_idle_ns,
                                            uint32_t *out_evicted, uint64_t *out_freed_bytes,
                                            uint32_t *out_remaining, uint32_t *out_unref_remaining) {
    if (out_evicted) *out_evicted = 0u;
    if (out_freed_bytes) *out_freed_bytes = 0ull;
    if (out_remaining) *out_remaining = 0u;
    if (out_unref_remaining) *out_unref_remaining = 0u;
    if (!dev) return;
    uint32_t evicted_cnt = 0u, rem_cnt = 0u, unref_rem = 0u;
    uint64_t freed_b = 0ull;
    const uint64_t now = nvmtl_surface_keep_now();
    const uint64_t grace = immediate_unref ? 0ull : nvmtl_surface_keep_grace();
    @autoreleasepool {
        NSMutableArray *dropped = nil;
        @synchronized (dev) {
            NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
            if (keep.count) {
                NSMutableArray *evictKeys = nil;
                for (NSString *k in keep.allKeys) {
                    NVMTLTexture *b = keep[k];
                    if (!b || !b->_surf) {
                        if (!evictKeys) evictKeys = [NSMutableArray new];
                        if (b) {
                            if (!dropped) dropped = [NSMutableArray new];
                            [dropped addObject:b];
                            freed_b += b->_surfKeepBytes;
                        }
                        [evictKeys addObject:k];
                        continue;
                    }
                    const BOOL external = nvmtl_surface_keep_is_external(keep, b);
                    /* WindowServer drops its transient IOSurfaceRef between 120 Hz frames while keeping
                     * _surfKeepUsed fresh on every cache hit. Under memory pressure (immediate_unref),
                     * shield recently-hit surfaces (now - _surfKeepUsed < min_idle_ns) so active on-screen
                     * swapchains never cold-reimport mid-animation. */
                    const BOOL hot_recent = (!external && min_idle_ns > 0ull &&
                                             b->_surfKeepUsed != 0ull && now >= b->_surfKeepUsed &&
                                             (now - b->_surfKeepUsed) < min_idle_ns);
                    if (!hot_recent &&
                        nvmtl_surface_keep_observe(now, grace, &b->_surfKeepStamp, external) == NVMTL_SURF_KEEP_EVICT) {
                        if (!evictKeys) evictKeys = [NSMutableArray new];
                        if (!dropped) dropped = [NSMutableArray new];
                        [evictKeys addObject:k];
                        [dropped addObject:b];
                        freed_b += b->_surfKeepBytes;
                    } else if (!external) {
                        unref_rem++;
                    }
                }
                if (evictKeys.count) {
                    evicted_cnt = (uint32_t)evictKeys.count;
                    atomic_fetch_add(&g_surface_keep_evictions, (uint64_t)evicted_cnt);
                    for (NSString *k in evictKeys) [keep removeObjectForKey:k];
                }
                rem_cnt = (uint32_t)keep.count;
            }
        }
        /* Release strong refs outside @synchronized(dev) so -dealloc -> BOFREE runs lock-free. */
        [dropped removeAllObjects];
        dropped = nil;
    }
    if (out_evicted) *out_evicted = evicted_cnt;
    if (out_freed_bytes) *out_freed_bytes = freed_b;
    if (out_remaining) *out_remaining = rem_cnt;
    if (out_unref_remaining) *out_unref_remaining = unref_rem;
}

void nvmtl_mem_idle_arm_global(void) {
    if (nvmtl_mem_elasticity_disabled()) return;
    /* Only wake from quiesced state (0); if already armed (1 = 1.5s, 2 = 4s watch), avoid
     * calling dispatch_source_set_timer on every buffer dealloc or cold surface insert. */
    if (atomic_load_explicit(&g_nvmtl_mem_el_armed, memory_order_relaxed) != 0) return;
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    if (g_nvmtl_mem_el_timer && atomic_load_explicit(&g_nvmtl_mem_el_armed, memory_order_relaxed) == 0) {
        atomic_store_explicit(&g_nvmtl_mem_el_armed, 1, memory_order_relaxed);
        dispatch_source_set_timer(g_nvmtl_mem_el_timer,
                                  dispatch_time(DISPATCH_TIME_NOW, 1500ull * NSEC_PER_MSEC),
                                  1500ull * NSEC_PER_MSEC,
                                  500ull * NSEC_PER_MSEC);
    }
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
}

static void nvmtl_mem_elasticity_handle_pressure(unsigned long flags) {
    id dev = nil;
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    dev = g_nvmtl_mem_el_dev;
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
    const BOOL critical = (flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0;
    const char *pn = getprogname();
    const int isWS = (pn && !strcmp(pn, "WindowServer")) ? 1 : 0;
    const uint64_t hot_shield_ns = critical ? (100ull * NSEC_PER_MSEC)
                                            : ((isWS ? 500ull : 200ull) * NSEC_PER_MSEC);
    uint32_t surf_cnt = 0u, bpark_cnt = 0u, pool_cnt = 0u;
    uint64_t surf_b = 0ull;
    if (dev) nvmtl_surface_keep_sweep_device(dev, YES, hot_shield_ns, &surf_cnt, &surf_b, NULL, NULL);
    const uint64_t bpark_b = nvmtl_vk_bpark_trim(0ull, critical ? 0 : 1, &bpark_cnt);
    const uint64_t pool_b  = nvmtl_vk_pool_trim_empty(0u, 0u, &pool_cnt);
    nvmtl_res2_reap_now();
    if (surf_cnt || bpark_cnt || pool_cnt) {
        nvlog("memory pressure (%s): reclaimed %u idle IOSurfaces (%llu MiB), %u parked buffers (%llu MiB), %u empty GTT pools (%llu MiB)",
              critical ? "CRITICAL" : "WARN", surf_cnt, (unsigned long long)(surf_b >> 20),
              bpark_cnt, (unsigned long long)(bpark_b >> 20),
              pool_cnt, (unsigned long long)(pool_b >> 20));
    }
}

static void nvmtl_mem_elasticity_handle_tick(void) {
    id dev = nil;
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    dev = g_nvmtl_mem_el_dev;
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
    if (!dev) return;

    const char *pn = getprogname();
    const int isWS = (pn && !strcmp(pn, "WindowServer")) ? 1 : 0;
    uint32_t surf_ev = 0u, rem_keep = 0u, unref_rem = 0u;
    uint64_t surf_b = 0ull;
    nvmtl_surface_keep_sweep_device(dev, NO, 0ull, &surf_ev, &surf_b, &rem_keep, &unref_rem);

    uint64_t begun = 0ull, sub = 0ull;
    nvmtl_vk_cmd_counts(&begun, &sub, NULL);
    const uint64_t act = begun + sub;
    if (act != g_nvmtl_mem_el_last_cmd) {
        g_nvmtl_mem_el_last_cmd = act;
        g_nvmtl_mem_el_idle_ticks = 0u;
    } else {
        g_nvmtl_mem_el_idle_ticks++;
    }

    const uint64_t max_bpark_host = isWS ? (16ull << 20) : 0ull;
    const uint32_t keep_empty_pool = (!isWS && g_nvmtl_mem_el_idle_ticks >= 6u) ? 0u : 1u;
    const size_t max_keep_pool_sz = isWS ? (8ull << 20) : (4ull << 20);

    if (g_nvmtl_mem_el_idle_ticks >= 2u) {
        uint32_t bp_cnt = 0u, pl_cnt = 0u;
        (void)nvmtl_vk_bpark_trim(max_bpark_host, 1, &bp_cnt);
        (void)nvmtl_vk_pool_trim_empty(keep_empty_pool, max_keep_pool_sz, &pl_cnt);
        nvmtl_res2_reap_now();
    }

    const int more_sys = nvmtl_vk_has_trimmable_sysmem(max_bpark_host,
                                                       isWS ? 1u : 0u,
                                                       max_keep_pool_sz);
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    if (g_nvmtl_mem_el_timer) {
        if (rem_keep == 0u && !more_sys) {
            /* Nothing left to reap: quiesce completely to 0 wakeups until the next insert/retire. */
            atomic_store_explicit(&g_nvmtl_mem_el_armed, 0, memory_order_relaxed);
            dispatch_source_set_timer(g_nvmtl_mem_el_timer, DISPATCH_TIME_FOREVER,
                                      DISPATCH_TIME_FOREVER, 1000ull * NSEC_PER_MSEC);
        } else if (unref_rem == 0u && !more_sys) {
            /* All kept surfaces are currently owned externally: relax to a coalesced 4s watch. */
            atomic_store_explicit(&g_nvmtl_mem_el_armed, 2, memory_order_relaxed);
            dispatch_source_set_timer(g_nvmtl_mem_el_timer,
                                      dispatch_time(DISPATCH_TIME_NOW, 4000ull * NSEC_PER_MSEC),
                                      4000ull * NSEC_PER_MSEC,
                                      2000ull * NSEC_PER_MSEC);
        } else if (atomic_load_explicit(&g_nvmtl_mem_el_armed, memory_order_relaxed) != 1) {
            atomic_store_explicit(&g_nvmtl_mem_el_armed, 1, memory_order_relaxed);
            dispatch_source_set_timer(g_nvmtl_mem_el_timer,
                                      dispatch_time(DISPATCH_TIME_NOW, 1500ull * NSEC_PER_MSEC),
                                      1500ull * NSEC_PER_MSEC,
                                      500ull * NSEC_PER_MSEC);
        }
    }
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
}

static void nvmtl_mem_elasticity_start(id dev) {
    if (!dev || nvmtl_mem_elasticity_disabled()) return;
    nvmtl_mem_idle_arm_hook = nvmtl_mem_idle_arm_global;
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    g_nvmtl_mem_el_dev = dev;
    if (!g_nvmtl_mem_el_q) {
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                             QOS_CLASS_UTILITY, 0);
        g_nvmtl_mem_el_q = dispatch_queue_create("com.nvmtl.mem-elasticity", attr);
    }
    if (!g_nvmtl_mem_el_timer && g_nvmtl_mem_el_q) {
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_nvmtl_mem_el_q);
        if (t) {
            dispatch_source_set_timer(t, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 1000ull * NSEC_PER_MSEC);
            dispatch_source_set_event_handler(t, ^{ @autoreleasepool { nvmtl_mem_elasticity_handle_tick(); } });
            g_nvmtl_mem_el_timer = t;
            atomic_store_explicit(&g_nvmtl_mem_el_armed, 0, memory_order_relaxed);
            dispatch_resume(t);
        }
    }
    if (!g_nvmtl_mem_el_press && g_nvmtl_mem_el_q) {
        dispatch_source_t p = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                     DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                                     g_nvmtl_mem_el_q);
        if (p) {
            __weak dispatch_source_t weakP = p;
            dispatch_source_set_event_handler(p, ^{
                @autoreleasepool {
                    dispatch_source_t strongP = weakP;
                    const unsigned long fl = strongP ? dispatch_source_get_data(strongP) : DISPATCH_MEMORYPRESSURE_WARN;
                    nvmtl_mem_elasticity_handle_pressure(fl);
                }
            });
            g_nvmtl_mem_el_press = p;
            dispatch_resume(p);
        }
    }
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
    nvlog("memory elasticity: ON (XNU memory-pressure WARN/CRITICAL + self-quiescing idle reaper, proc=%s)",
          getprogname() ?: "?");
}

static void nvmtl_mem_elasticity_stop(id dev) {
    dispatch_source_t t = nil, p = nil;
    os_unfair_lock_lock(&g_nvmtl_mem_el_lock);
    if (!g_nvmtl_mem_el_dev || g_nvmtl_mem_el_dev == dev) {
        g_nvmtl_mem_el_dev = nil;
        t = g_nvmtl_mem_el_timer; g_nvmtl_mem_el_timer = nil;
        p = g_nvmtl_mem_el_press; g_nvmtl_mem_el_press = nil;
        atomic_store_explicit(&g_nvmtl_mem_el_armed, 0, memory_order_relaxed);
    }
    os_unfair_lock_unlock(&g_nvmtl_mem_el_lock);
    if (t) dispatch_source_cancel(t);
    if (p) dispatch_source_cancel(p);
}

/* Wave 11 (W11-NM1) + Wave 14 (W14-NM2): evict dead (CFGetRetainCount <= 1) shared-grant entries from the keep
 * table on demand and let their textures deallocate OUTSIDE @synchronized(dev) so PHXN_SS_OP_RELEASE frees
 * SurfaceShare slots promptly. This runs on every drawable cold miss, so a CAMetalLayer resize or retired drawable
 * pool returns its old export slots before the next bind runs (live stays bounded by the drawable pool size, well
 * below the 64-entry kernel table) instead of waiting for the 500 ms grace or the 48-slot ceiling. Active surfaces
 * with external owners (CFGetRetainCount > 1) are never touched. */
static void nvmtl_surface_keep_reclaim_dead_shared(id dev) {
    if (!dev || nvmtl_surf_share_live_count() == 0u) return;
    @autoreleasepool {
        NSMutableArray *dropped = nil;
        @synchronized (dev) {
            NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
            if (keep.count) {
                NSMutableArray *evictKeys = nil;
                for (NSString *k in keep.allKeys) {
                    NVMTLTexture *b = keep[k];
                    if (!b || (!b->_hostBuf.sharedGrant.bo && !b->_vramBuf.sharedGrant.bo)) continue;
                    if (!nvmtl_surface_keep_is_external(keep, b)) {
                        if (!evictKeys) evictKeys = [NSMutableArray new];
                        if (!dropped) dropped = [NSMutableArray new];
                        [evictKeys addObject:k];
                        [dropped addObject:b];
                    }
                }
                if (evictKeys.count) {
                    atomic_fetch_add(&g_surface_keep_evictions, (uint64_t)evictKeys.count);
                    for (NSString *k in evictKeys) [keep removeObjectForKey:k];
                }
            }
        }
        /* Release strong refs outside @synchronized(dev) and drain this autorelease pool immediately so
         * -dealloc -> nvmtl_vk_buffer_destroy -> phx_ss_release frees kernel slots before the next bind. */
        [dropped removeAllObjects];
        dropped = nil;
    }
}

/* ---- lazy epoch-change backing upgrade (long-lived wrappers) ----
 * WindowServer's display swapchain surfaces are imported at boot, before debug.phx_surfshare opens, and
 * WindowServer keeps strong references to those NVMTLTexture wrappers forever: nvmtlNewSurfaceTexture never runs
 * for them again, so the epoch cache retirement alone never re-binds them and they stay pre-grant
 * (_ssGeneration == 0) permanently — every part then reports no-share-target. Instead of waiting for a new
 * wrapper, the root backing is upgraded IN PLACE, once per registration epoch, on the first use of the old
 * wrapper: nvmtl_surface_image_create's host-import path re-run against the same IOSurface, with the previous
 * image kept alive in _retiredBackings until the root dies so in-flight command buffers that retained the
 * wrapper keep valid handles. Views rebuild against the new image the same way, through their _viewGen marker. */
static int nvmtl_host_import_cb(void *ctx, const void *base, uint64_t span);
// Rebuild one view's cached handles against the root's CURRENT image (called under @synchronized(view), with the
// root's generation already read). `gen` is the root's _iGen the new handles must be tagged with. Retires the old
// handles; the root's own identity view is image-owned and is not rebuilt. The view's descriptor fields
// (_fmt/_baseLevel/_mips/_baseSlice/_viewSlices/_viewType/_swz) carry everything nvmtlViewWithFormat created the
// handles from.
static void nvmtl_surface_view_resync_locked(NVMTLTexture *t, nvk_image *img, uint64_t gen) {
    // Roots own their image; only views and descriptor-variant aliases rebuild handles. An identity alias has no
    // _ownView (nvview falls through to image->view), so it only rebuilds a swizzle/storage view if it has one.
    if (!t || (!t->_parent && !t->_viewParent)) return;
    void *ownView = NULL, *swzView = NULL;
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(t->_fmt, &vkf, &bpp, &a8)) return;
    if (t->_ownView &&
        nvmtl_vk_image_view_create_range(img, vkf, a8, t->_baseLevel, t->_mips, t->_baseSlice, t->_viewSlices,
                                         t->_viewType, &ownView)) {
        nvlog("surface backing upgrade: view rebuild FAILED (ownView) — the view keeps its old handles");
        return;
    }
    if (t->_hasSwz && t->_swzView) {
        const uint8_t s4[4] = { (uint8_t)t->_swz.red, (uint8_t)t->_swz.green, (uint8_t)t->_swz.blue, (uint8_t)t->_swz.alpha };
        if (nvmtl_vk_image_view_create_range_swz(img, vkf, a8, t->_baseLevel, t->_mips, t->_baseSlice,
                                                 t->_viewSlices, t->_viewType, s4, &swzView)) {
            swzView = NULL;   // sampling keeps the identity mapping, as nvmtl_texture_desc_swizzle does
        }
    }
    NVMTLRetiredBacking *old = [NVMTLRetiredBacking new];
    old->_view = t->_ownView; old->_swzView = t->_swzView;
    if (t->_ownStorageView) {
        uint32_t stTwin = nvmtl_srgb_linear_twin(vkf);
        void *ownStorageView = NULL;
        if (stTwin && img->storage &&
            nvmtl_vk_image_view_create_range(img, stTwin, 0, t->_baseLevel, t->_mips, t->_baseSlice, t->_viewSlices,
                                             t->_viewType, &ownStorageView) == 0) {
            old->_storageView = t->_ownStorageView;
            t->_ownStorageView = ownStorageView;
        } else {
            old->_storageView = t->_ownStorageView;
            t->_ownStorageView = NULL;
            t->_stex = NO;
        }
    }
    if (!t->_retiredBackings) t->_retiredBackings = [NSMutableArray new];
    [t->_retiredBackings addObject:old];
    t->_ownView = ownView;
    t->_swzView = swzView;
    // Item 265 P2: publish the rebuilt handles (and the retired old ones into _retiredBackings above) BEFORE the
    // generation marker becomes visible: a concurrent reader that sees _viewGen == root->_iGen has then observed
    // the new handles. The old handles stay alive in _retiredBackings until the root dies, so a reader still holding
    // them cannot hit a freed VkImageView/VkImage.
    __atomic_store_n(&t->_viewGen, gen, __ATOMIC_RELEASE);
}
static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r) {
    IOSurfaceRef surf = r->_surf;
    const uint32_t vkf = r->_i.fmt, bpp = r->_i.bpp;
    const int a8 = 0;   // an A8 surface never takes the host-import path (nvmtl_surface_image_create guards bpp)
    const uint32_t w = r->_i.w, h = r->_i.h;
    const void *base = IOSurfaceGetBaseAddress(surf);
    const size_t row = IOSurfaceGetBytesPerRow(surf), sh = IOSurfaceGetHeight(surf), al = nvmtl_vk_host_import_align();
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    uint64_t span64 = 0;
    const int spanOk = phx_surface_export_span(row * sh, alloc, al, &span64);
    const size_t span = spanOk == 0 ? (size_t)span64 : 0;
    if (!base || !al || ((uintptr_t)base & (al - 1)) || !alloc || !span
        || (size_t)w * (bpp ? bpp : 4) > row || h > sh || row % 32 || row * (h - 1) + (size_t)w * (bpp ? bpp : 4) > alloc)
        return;   // the same guards nvmtl_surface_image_create applies; the old backing keeps carrying the pixels
    nvmtl_surf_share_bind_surface(surf, r);
    if (r->_ssGeneration == 0) return;   // the bind never landed (gate moved again, refusal, wrong format): stop cleanly
    const uint32_t ssid = (uint32_t)IOSurfaceGetID(surf);
    nvk_buffer hb;
    nvmtl_ss_grant grant;
    int owns = 0;
    const int imported = nvmtl_surf_share_import_host(ssid, base, span, nvmtl_host_import_cb, &hb, &grant, &owns);
    nvk_image newImg;
    int aliasOk = 0;
    // ONLY a grant-carrying import (the successful import really wrapped THIS grant) may become the backing: a
    // plain Host Bo wrapped nothing and would break the one-canonical-grant contract.
    if (imported == 0 && owns) {
        hb.sharedGrant = grant;
        aliasOk = nvmtl_vk_image_create_buffer_alias(w, h, vkf, bpp, a8, r->_stex, 1, &hb, 0, row, &newImg) == 0;
    } else if (imported == 0) {
        if (hb.buf) nvmtl_vk_buffer_destroy(&hb);   // destroy the unowned plain Host Bo (never leak it)
        (void)nvmtl_surf_share_release_if_unowned(ssid);
    } else {
        memset(&hb, 0, sizeof hb);   // a failed import owns nothing: never destroy a buffer it did not fill
        (void)nvmtl_surf_share_release_if_unowned(ssid);
    }
    if (imported == 0 && owns && aliasOk) {
        NVMTLRetiredBacking *old = [NVMTLRetiredBacking new];
        old->_img = r->_i; old->_buf = r->_hostBuf;
        const uint64_t retiredBytes = nvmtl_surface_keep_retired_bytes((uint64_t)old->_buf.size, (uint64_t)old->_img.alloc);
        // The image/buffer swap and the retired-backing bookkeeping run under the device monitor so a concurrent
        // root lookup/keep accounting never reads a half-swapped _i, and the keep byte budget is refreshed with the
        // newly retired Host Bo in the same critical section (PR #176 follow-up: never silently undercount).
        id dev = r->_surfCacheDev; NSMapTable *cache = r->_surfCache;
        void (^commit)(void) = ^{
            if (!r->_retiredBackings) r->_retiredBackings = [NSMutableArray new];
            [r->_retiredBackings addObject:old];   // freed only when the root itself dies: zero UAF for in-flight CBs
            __atomic_fetch_add(&r->_retiredBytes, retiredBytes, __ATOMIC_RELAXED);
            // Item 265 P2: swap image + host buffer, then RELEASE-publish the bumped image generation LAST, so a
            // reader that samples the new _iGen with acquire semantics also sees the new _i/_hostBuf pair (the old
            // pair was captured into `old` and is appended to _retiredBackings above: never freed mid-upgrade, so
            // an in-flight command buffer holding its handles stays valid).
            r->_i = newImg; r->_hostBuf = hb; r->_hostOn = YES;
            __atomic_store_n(&r->_iGen, r->_iGen + 1, __ATOMIC_RELEASE);
            r->_ssGrantGen = 0;   // the new import's grant is verified lazily by nvmtl_surface_grant_live
            r->_surfSeed = IOSurfaceGetSeed(surf); r->_surfSynced = YES;
            // Views built against the old image resync lazily through their _viewGen marker (nvview/nvsampleview);
            // no child list is kept, so nothing here can race a concurrent view creation.
            // Re-register the upgraded root in the device caches, so the next newTextureWithDescriptor hits it
            // instead of creating a competing wrapper that would fight for the same sharedGrant.
            if (dev && cache && r->_surfKey) {
                if ([cache objectForKey:r->_surfKey]) [cache setObject:r forKey:r->_surfKey];
                NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
                if (keep && keep[r->_surfKey]) {
                    keep[r->_surfKey] = r;
                    r->_surfKeepBytes = nvmtl_surface_keep_size(r);
                }
            }
        };
        if (dev) @synchronized (dev) { commit(); } else { commit(); }
        // Item 265 P2: rapid-upgrade churn telemetry (diagnostic). The 13:02 surface 61 upgraded three times in
        // 71 ms (gen 56 -> 58 -> 60) with compositor command buffers in flight; each retired backing stays pinned
        // in _retiredBackings until the root dies, which is the zero-UAF contract — count the churn so the log
        // names it when it happens.
        {
            const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            if (r->_lastUpgradeNs && now_ns > r->_lastUpgradeNs && now_ns - r->_lastUpgradeNs < 1000000000ull)
                r->_rapidUpgrades++;
            else
                r->_rapidUpgrades = 0;
            r->_lastUpgradeNs = now_ns;
        }
        static unsigned long long nu; static unsigned said;
        if (said++ < 8 || ++nu % 500 == 0 || r->_rapidUpgrades >= 2)
            nvlog("surface backing upgrade: surface %u (%ux%u) epoch %llu -> gen=%u rapid=%u (retired backing kept until the wrapper dies)",
                  (unsigned)ssid, w, h, (unsigned long long)r->_ssBindEpoch, r->_ssGeneration,
                  (unsigned)r->_rapidUpgrades);
        return;
    }
    // No upgrade: keep the original backing exactly as it was. A buffer the import DID create (the alias failed)
    // goes away; the grant is retired with it (nvmtl_vk_buffer_destroy), so a later attempt can re-export cleanly.
    if (imported != 0 || !owns) {
        memset(&hb, 0, sizeof hb);   // a failed or unowned import owns nothing to destroy
    }
    if (!aliasOk) {
        if (hb.buf) nvmtl_vk_buffer_destroy(&hb);
        r->_ssGeneration = 0;   // the bind's tag promised an upgrade that never happened: roll it back
    }
}
/* 1 only when this root's host buffer still holds the LIVE selector-23 grant of the current registration.
 * nvmtl_surf_share_grant() already requires the current connection and epoch; requiring the exact bo/connection/
 * epoch the buffer wrapped as well means a binding retired and re-exported under a new handle is not mistaken for
 * this backing's grant. A plain Host Bo (no shared grant) is never "live" and must be allowed to upgrade. */
static int nvmtl_surface_grant_live(NVMTLTexture *r) {
    if (!r || !r->_surf || !r->_hostBuf.sharedGrant.bo) return 0;
    /* Hot-path lock elision (Wave 9A): nvview/nvsampleview probe this on every use. When no binding-table entry
     * changed since the last successful verification, the cached verdict holds without taking g_ss_lock. */
    const uint64_t gen = nvmtl_surf_share_bindings_gen();
    if (__atomic_load_n(&r->_ssGrantGen, __ATOMIC_RELAXED) == gen && gen != 0)
        return 1;
    nvmtl_ss_grant live;
    if (nvmtl_surf_share_grant((uint32_t)IOSurfaceGetID(r->_surf), &live) != 0) return 0;
    if (live.bo == r->_hostBuf.sharedGrant.bo &&
        live.connection == r->_hostBuf.sharedGrant.connection &&
        live.epoch == r->_hostBuf.sharedGrant.epoch) {
        __atomic_store_n(&r->_ssGrantGen, gen, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}
void nvmtl_surface_ensure_shared(NVMTLTexture *t) {
    if (!t) return;
    /* A descriptor-variant alias has _parent = root and _viewParent = nil; a real view has _parent = root and
     * _viewParent = its immediate parent; a root has neither. Resolve to the root so lazy epoch upgrades and
     * _iGen->_viewGen resync work for aliases and views, not just bare roots (Wave 9A root sharing). */
    NVMTLTexture *r = t->_parent ?: (t->_viewParent ?: t);
    const uint64_t curEpoch = nvmtl_ss_epoch();
    if (curEpoch == 0 || !r->_surf || !r->_hostOn || r->_plane != 0) return;
    /* Wave 11 (W11-NM1): a writable/drawable/Unknown descriptor-variant alias promotes a read-only shared root
     * on demand, while pure read-only sampled surfaces stay zero-copy Host BO without consuming a SurfaceShare
     * slot. Normal newTextureViewWithPixelFormat views (_ownDesc == NO, _usage == 0) inherit the root's usage
     * and must not spuriously promote a read-only root. */
    if (t != r && !r->_ssWantShare) {
        const int tExplicitWrite = ((uint32_t)t->_usage & (2u | 4u)) != 0u || t->_fbo || t->_drawable || t->_ssWantShare;
        const int tUnknownOwnDesc = (t->_ownDesc && t->_usage == 0);
        if (tExplicitWrite || tUnknownOwnDesc) r->_ssWantShare = YES;
    }
    if (!nvmtl_surf_share_usage_eligible((uint32_t)r->_usage, r->_fbo ? 1 : 0, r->_drawable ? 1 : 0,
                                         r->_ssWantShare ? 1 : 0)) {
        return;
    }
    /* Fast path: upgraded in THIS epoch AND the grant it wrapped is still the live binding. Only a view whose
     * handles predate the root's current image needs work. A generation from an earlier epoch, or one whose
     * binding was retired underneath a long-lived wrapper, must NOT short-circuit the upgrade: publishing it asks
     * the kernel to ARM a backing this registration no longer holds (publish-refused with op=arm=op=export=0
     * forever). */
    if (r->_ssGeneration && r->_ssBindEpoch == curEpoch && nvmtl_surface_grant_live(r)) {
        if (t != r && __atomic_load_n(&r->_iGen, __ATOMIC_ACQUIRE) != t->_viewGen) {
            @synchronized (r) {   // root monitor serializes with the in-place swap; view monitor protects its handles
                if (r->_iGen != t->_viewGen) {
                    @synchronized (t) {
                        if (r->_iGen != t->_viewGen) nvmtl_surface_view_resync_locked(t, &r->_i, r->_iGen);
                    }
                }
            }
        }
        return;
    }
    /* A failed attempt already consumed this epoch's one retry: never spin re-importing a refused backing. */
    if (r->_ssAttemptEpoch == curEpoch) return;
    @synchronized (r) {   // double-check under the monitor: the upgrade and a concurrent use cannot interleave
        const uint64_t ep = nvmtl_ss_epoch();
        if (ep == 0 || r->_ssAttemptEpoch == ep) return;
        if (r->_ssGeneration && r->_ssBindEpoch == ep && nvmtl_surface_grant_live(r)) return;
        /* A shut gate or an unmapped surface is not a failed upgrade: leave this epoch's attempt open so a later
         * call (once the gate opens) can still bind. */
        if (!nvmtl_surf_share_on()) return;
        if (!IOSurfaceGetBaseAddress(r->_surf)) return;
        const uint64_t prevEpoch = r->_ssBindEpoch;
        r->_ssAttemptEpoch = ep;   // one attempt per epoch, recorded before it runs
        nvmtl_surface_upgrade_root_locked(r);
        if (r->_ssGeneration && nvmtl_surface_grant_live(r)) {
            r->_ssBindEpoch = ep;    // this epoch now owns the live binding (the upgrade also bumped _iGen)
            r->_ssAttemptEpoch = 0;  // success: no failure stands for this epoch
            /* The upgrade swapped the root image: a view/alias whose handles predate it (including the caller
             * that triggered this lazy upgrade) must be rebuilt before its handles are read. */
            if (t != r && __atomic_load_n(&r->_iGen, __ATOMIC_ACQUIRE) != t->_viewGen) {
                @synchronized (t) {
                    if (r->_iGen != t->_viewGen) nvmtl_surface_view_resync_locked(t, &r->_i, r->_iGen);
                }
            }
        } else {
            /* bind/import/alias failed: clear the stale generation so NVMTLEventSync reports no-share-target
             * instead of handing a target this registration cannot ARM to the publisher. The old backing is kept
             * exactly as it was. */
            r->_ssGeneration = 0;
            r->_ssBindEpoch = prevEpoch;   // last SUCCESSFUL bind epoch stays distinct from the failed attempt
        }
    }
}
static char nvmtl_ws_surf_fast_key;

/* ---- Wave 9A: shared root backing per (IOSurfaceID, plane) -----------------------------------------------
 * The canonical root map is weak: the keep table (or the live wrapper/alias that holds _parent) owns the root's
 * lifetime, and the epoch gate clears the map exactly like the descriptor-variant cache. All accesses happen under
 * @synchronized(device), so the NSMutableDictionary / NSHashTable are never touched concurrently. */
static int nvmtl_surface_root_share_on(void) {
    static int logged;
    const int hot = nvmtl_ws_hotpath_enabled();
    const char *env = getenv(NVMTL_SURF_ROOT_SHARE_ENV);
    const int on = nvmtl_surface_root_share_enabled(hot, env);
    if (!logged) { logged = 1; nvlog("surface root sharing: %s (hotpath=%d, %s=%s)",
                                     on ? "ON" : "OFF", hot, NVMTL_SURF_ROOT_SHARE_ENV, env ?: "unset"); }
    return on;
}
static void nvmtl_surface_root_info_desc(nvmtl_surface_root_info *out, uint32_t sid, NSUInteger plane,
                                         size_t w, size_t h, uint32_t surfPixFmt, size_t surfBpr, uint64_t surfAlloc,
                                         MTLPixelFormat reqFmt, uint32_t vkf, uint32_t bpp, int a8, NSUInteger usage) {
    memset(out, 0, sizeof *out);
    out->surface_id = sid;
    out->plane = (uint32_t)plane;
    out->width = (uint32_t)w;
    out->height = (uint32_t)h;
    out->surface_pixel_format = surfPixFmt;
    out->bytes_per_row = (uint64_t)surfBpr;
    out->alloc_size = surfAlloc;
    out->mtl_format = (uint32_t)reqFmt;
    out->vk_format = vkf;
    out->bpp = bpp;
    out->a8 = a8 ? 1u : 0u;
    out->mtl_type = 2u;
    out->mips = 1u;
    out->layers = 1u;
    out->usage = (uint32_t)usage;
    out->has_image = 1u;
    out->storage = ((usage & MTLTextureUsageShaderWrite) != 0) ? 1u : 0u;
}
static int nvmtl_surface_root_info_texture(NVMTLTexture *r, nvmtl_surface_root_info *out) {
    if (!r || !out || !r->_surf || r->_parent || r->_viewParent) return -1;
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt_public(r->_fmt, &vkf, &bpp, &a8)) return -1;
    memset(out, 0, sizeof *out);
    out->surface_id = (uint32_t)IOSurfaceGetID(r->_surf);
    out->plane = (uint32_t)r->_plane;
    out->width = r->_i.w;
    out->height = r->_i.h;
    out->surface_pixel_format = (uint32_t)IOSurfaceGetPixelFormat(r->_surf);
    out->bytes_per_row = (uint64_t)(r->_plane ? IOSurfaceGetBytesPerRowOfPlane(r->_surf, (uint32_t)r->_plane)
                                              : IOSurfaceGetBytesPerRow(r->_surf));
    out->alloc_size = (uint64_t)IOSurfaceGetAllocSize(r->_surf);
    out->mtl_format = (uint32_t)r->_fmt;
    out->vk_format = r->_i.fmt ? r->_i.fmt : vkf;
    out->bpp = r->_i.bpp ? r->_i.bpp : bpp;
    out->a8 = a8 ? 1u : 0u;
    out->mtl_type = r->_i.mtl_type;
    out->mips = r->_i.mips ? r->_i.mips : 1u;
    out->layers = r->_i.layers ? r->_i.layers : 1u;
    out->usage = (uint32_t)r->_usage;
    out->has_image = r->_i.img != NULL ? 1u : 0u;
    out->storage = (r->_i.storage != 0 || r->_stex) ? 1u : 0u;
    out->host_backed = r->_hostOn ? 1u : 0u;
    out->vram_backed = r->_vramOn ? 1u : 0u;
    return 0;
}
static NVMTLTexture *nvmtl_surface_root_find(id dev, const nvmtl_surface_root_info *req) {
    if (!dev || !req) return nil;
    NSMutableDictionary *roots = objc_getAssociatedObject(dev, &nvmtl_surface_roots_key);
    if (!roots) return nil;
    id sk = nvmtl_surface_key(req->surface_id, req->plane);
    NSHashTable *set = roots[sk];
    if (!set) return nil;
    NVMTLTexture *match = nil;
    for (NVMTLTexture *r in set) {
        nvmtl_surface_root_info ri;
        if (nvmtl_surface_root_info_texture(r, &ri) == 0 && nvmtl_surface_root_compatible(&ri, req)) { match = r; break; }
    }
    if (!match && set.count == 0) [roots removeObjectForKey:sk];
    return match;
}
static void nvmtl_surface_root_register(id dev, NVMTLTexture *root) {
    if (!dev || !root || !root->_surf || root->_parent || root->_viewParent) return;
    NSMutableDictionary *roots = objc_getAssociatedObject(dev, &nvmtl_surface_roots_key);
    if (!roots) {
        roots = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_roots_key, roots, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    id sk = nvmtl_surface_key((uint32_t)IOSurfaceGetID(root->_surf), root->_plane);
    NSHashTable *set = roots[sk];
    if (!set) { set = [NSHashTable weakObjectsHashTable]; roots[sk] = set; }
    [set addObject:root];
}

static inline NVMTLTexture *nvmtl_ws_make_surface_alias(NVMTLTexture *backing,
                                                        MTLTextureDescriptor *d,
                                                        MTLPixelFormat reqFmt,
                                                        MTLResourceOptions ropt,
                                                        BOOL fbo,
                                                        BOOL drawable,
                                                        id cacheDev,
                                                        NSMapTable *cache,
                                                        NSString *key) {
    NVMTLTexture *alias = nil;
    if (nvmtl_ws_surf_alias_eligible((uint32_t)backing->_fmt, (uint32_t)reqFmt,
                                     backing->_parent != nil, backing->_i.view != NULL,
                                     backing->_i.mtl_type, backing->_i.mips, backing->_i.layers,
                                     backing->_vramOn ? 1 : 0)) {
        alias = [NVMTLTexture new];
        __atomic_fetch_add(&backing->_nviews, 1, __ATOMIC_ACQ_REL);
        alias->_parent = backing;
        alias->_q = backing->_q;
        alias->_fmt = backing->_fmt;
        alias->_surf = backing->_surf;
        alias->_plane = backing->_plane;
        alias->_mips = backing->_i.mips ? backing->_i.mips : 1u;
        alias->_viewType = 2u;
        alias->_viewSlices = 1u;
        alias->_baseLevel = 0u;
        alias->_baseSlice = 0u;
        alias->_stex = backing->_stex;
        nvmtl_ws_hotpath_note_identity_alias();
    } else {
        alias = (NVMTLTexture *)[backing newTextureViewWithPixelFormat:reqFmt];
    }
    if (!alias) return nil;
    alias->_viewParent = nil;
    alias->_usage = d.usage;
    alias->_ropt = ropt;
    alias->_fbo = fbo;
    alias->_drawable = drawable;
    nvmtl_texture_desc_swizzle(alias, d);
    alias->_viewGen = backing->_iGen;
    alias->_surfCacheDev = cacheDev;
    alias->_surfCache = cache;
    alias->_surfKey = key ?: backing->_surfKey;
    alias->_ownDesc = YES;               // a descriptor-variant alias reports its OWN ropt/fbo/usage/drawable
    alias->_vramOn = backing->_vramOn;   // keep the shared-VRAM early-release eligibility for vram roots
    nvmtl_surface_ensure_shared(alias);
    return alias;
}

/* Build a descriptor-variant alias of an existing root OUTSIDE the device monitor, under the root monitor so it
 * cannot interleave with an in-place image swap. hotOpt uses the identity-alias fast path (no VkImageView when the
 * formats match); otherwise a normal texture view. Both report the descriptor's own ropt/fbo/usage/drawable. */
static NVMTLTexture *nvmtl_surface_make_alias(NVMTLTexture *backing, MTLTextureDescriptor *d, MTLPixelFormat reqFmt,
                                              MTLResourceOptions ropt, BOOL fbo, BOOL drawable, int hotOpt,
                                              id dev, NSMapTable *cache, NSString *key) {
    if (!backing) return nil;
    NVMTLTexture *alias = nil;
    @synchronized (backing) {
        alias = hotOpt ? nvmtl_ws_make_surface_alias(backing, d, reqFmt, ropt, fbo, drawable, dev, cache, key)
                       : (NVMTLTexture *)[backing newTextureViewWithPixelFormat:reqFmt];
        if (!alias) return nil;
        if (!hotOpt) {
            alias->_viewParent = nil; alias->_usage = d.usage; alias->_ropt = ropt; alias->_fbo = fbo; alias->_drawable = drawable;
            nvmtl_texture_desc_swizzle(alias, d);
            alias->_viewGen = backing->_iGen;
            alias->_surfCacheDev = dev; alias->_surfCache = cache; alias->_surfKey = key ?: backing->_surfKey;
            alias->_ownDesc = YES; alias->_vramOn = backing->_vramOn;
            nvmtl_surface_ensure_shared(alias);
        }
    }
    return alias;
}

/* Create one dedicated root under the device monitor (cold path). */
static NVMTLTexture *nvmtl_surface_make_root(id dev, MTLTextureDescriptor *d, IOSurfaceRef surf, NSUInteger plane,
                                             size_t w, size_t h, MTLPixelFormat reqFmt, MTLResourceOptions ropt,
                                             BOOL fbo, BOOL drawable, uint32_t vkf, uint32_t bpp, int a8, int wantStex,
                                             NSMapTable *cache, NSString *key, NVMTLWsSurfCacheHolder *fastHolder,
                                             const nvmtl_ws_surf_key *fastKey, int rootShare) {
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = ropt;
    t->_fbo = fbo;
    t->_drawable = drawable;
    t->_usage = d.usage;
    if (nvmtl_surface_image_create(t, surf, plane, (uint32_t)w, (uint32_t)h, vkf, bpp, a8, wantStex)) {
        nvlog("newTextureWithDescriptor:iosurface:plane: image create FAILED (%zux%zu)", w, h); return nil; }
    t->_q = nvmtl_device_queue();
    t->_surf = surf; if (surf) { CFRetain(surf); t->_surfOwned = YES; }
    t->_plane = plane;
    t->_fmt = reqFmt;
    t->_stex = t->_i.storage != 0;
    nvmtl_texture_desc_swizzle(t, d);
    // Remember where this wrapper is cached, so nvmtl_surface_ensure_shared can re-register an upgraded root
    // (weak references: the cache and the device keep their own lifetime; _surfKey is the wrapper's own copy).
    t->_surfCacheDev = dev; t->_surfCache = cache; t->_surfKey = key;
    // Wave 9A: cache vram roots too (weakly). They are still not inserted into the keep table, so the strong pin
    // still covers only host/private roots; a live wrapper/alias keeps the vram root (and its one family-VRAM
    // import) alive across descriptor variants instead of re-importing per wrapper.
    if (key && (!t->_vramOn || rootShare)) [cache setObject:t forKey:key];
    if (key && !t->_vramOn) nvmtl_surface_keep(dev, key, t);
    if (fastHolder && (!t->_vramOn || rootShare)) {
        uint32_t slot = 0u;
        if (nvmtl_ws_surf_cache_insert(&fastHolder->_cache, fastKey, 0ull, &slot, NULL, NULL, NULL))
            fastHolder->_slots[slot] = t;
    }
    if (surf && key && rootShare) nvmtl_surface_root_register(dev, t);
    nvlog("newTextureWithDescriptor:iosurface:%p plane:%lu -> %p (%zux%zu fmt %lu)",
          (void *)surf, (unsigned long)plane, (__bridge void *)t, w, h, (unsigned long)reqFmt);
    return t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surf plane:(NSUInteger)plane {
    if (nvmtl_air_native_only()) {
        if (!d || !surf || d.textureType != MTLTextureType2D ||
            d.sampleCount != 1u || d.mipmapLevelCount != 1u ||
            d.arrayLength != 1u || d.depth != 1u ||
            !d.width || !d.height || d.width > 16384u || d.height > 16384u ||
            (d.storageMode != MTLStorageModeManaged &&
             d.storageMode != MTLStorageModeShared &&
             d.storageMode != MTLStorageModePrivate) ||
            (d.usage & ~(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)))
            return nil;
        uint32_t bpp = 0u;
        switch (d.pixelFormat) {
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
            bpp = 4u;
            break;
        case MTLPixelFormatRGBA16Float:
            bpp = 8u;
            break;
        default:
            return nil;
        }
        const NSUInteger planeCount = IOSurfaceGetPlaneCount(surf);
        if (plane != 0u || planeCount > 1u) return nil;
        const size_t w = planeCount ? IOSurfaceGetWidthOfPlane(surf, (uint32_t)plane) : IOSurfaceGetWidth(surf);
        const size_t h = planeCount ? IOSurfaceGetHeightOfPlane(surf, (uint32_t)plane) : IOSurfaceGetHeight(surf);
        const size_t pitch = planeCount ? IOSurfaceGetBytesPerRowOfPlane(surf, (uint32_t)plane) : IOSurfaceGetBytesPerRow(surf);
        const size_t surfaceBpp = planeCount ? IOSurfaceGetBytesPerElementOfPlane(surf, (uint32_t)plane) : IOSurfaceGetBytesPerElement(surf);
        const size_t bytes = IOSurfaceGetAllocSize(surf);
        const uint32_t surfaceFormat = IOSurfaceGetPixelFormat(surf);
        const uint32_t bgraFormat = (uint32_t)'BGRA';
        const uint32_t rgbaFormat = (uint32_t)'RGBA';
        const uint32_t rgbaHalfFormat = (uint32_t)'RGhA';
        const uint32_t rgb10Format = (uint32_t)'RG10';
        const uint32_t bgr10Format = (uint32_t)'BG10';
        const BOOL formatMatches =
            ((d.pixelFormat == MTLPixelFormatBGRA8Unorm || d.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) &&
             surfaceFormat == bgraFormat) ||
            ((d.pixelFormat == MTLPixelFormatRGBA8Unorm || d.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB) &&
             surfaceFormat == rgbaFormat) ||
            (d.pixelFormat == MTLPixelFormatRGBA16Float && surfaceFormat == rgbaHalfFormat) ||
            (d.pixelFormat == MTLPixelFormatRGB10A2Unorm && surfaceFormat == rgb10Format) ||
            (d.pixelFormat == MTLPixelFormatBGR10A2Unorm && (surfaceFormat == bgr10Format || surfaceFormat == (uint32_t)'l10r'));
        if (!w || !h || !pitch || !bytes || w < d.width || h < d.height ||
            !formatMatches || surfaceBpp != bpp || w > UINT32_MAX || w > SIZE_MAX / bpp ||
            pitch < w * bpp || pitch > UINT32_MAX || h > UINT32_MAX / pitch || h > bytes / pitch)
            return nil;
        NVMTLTexture *t = [NVMTLTexture new];
        if (_strictNativeCtx) {
            uint64_t span = 0;
            const nvmtl_native_iosurface_layout layout = {
                (uint32_t)w, (uint32_t)h, (uint32_t)pitch, nvmtl_surf_share_fourcc(surfaceFormat)
            };
            // Selector 23 exports the whole IOSurface at offset zero.
            if (!layout.format ||
                w != IOSurfaceGetWidth(surf) || h != IOSurfaceGetHeight(surf) ||
                pitch != IOSurfaceGetBytesPerRow(surf) ||
                phx_surface_export_span(pitch * h, bytes, NVMTL_NATIVE_PAGE_SIZE, &span) != 0) {
                nvlog("newTextureWithDescriptor(strict IOSurface): unsupported surface layout");
                return nil;
            }
            int status = 0;
            t->_strictResource = nvmtl_native_resource_iosurface_share(
                _strictNativeCtx, (uint32_t)IOSurfaceGetID(surf), span, &layout, &status);
            nvmtl_native_resource_info info;
            if (!t->_strictResource || nvmtl_native_resource_get(t->_strictResource, &info) ||
                !info.gpu_va || info.size < span) {
                nvlog("newTextureWithDescriptor(strict IOSurface): native BO export failed (%d)", status);
                return nil;
            }
        }
        t->_strictMemLen = pitch * h;
        t->_strictPitch = (uint32_t)pitch;
        t->_strictSlicePitch = (uint32_t)(pitch * h);
        t->_surf = (IOSurfaceRef)CFRetain(surf);
        t->_surfOwned = YES;
        t->_plane = plane;
        t->_fmt = d.pixelFormat;
        t->_i.w = (uint32_t)d.width;
        t->_i.h = (uint32_t)d.height;
        t->_i.bpp = bpp;
        t->_i.mtl_type = (uint32_t)d.textureType;
        t->_i.mips = 1u;
        t->_i.layers = 1u;
        t->_i.samples = 1u;
        t->_ropt = (MTLResourceOptions)d.cpuCacheMode |
                   ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift) |
                   ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
        t->_fbo = nvmtl_desc_fbo(d);
        t->_drawable = nvmtl_desc_drawable(d);
        t->_usage = d.usage;
        return t;
    }
    NSMapTable *cache = nil;
    @synchronized(self) {
        static NSMapTable *s_mainSurfCache;
        cache = (self == gNVMTLMainDevice && s_mainSurfCache)
              ? s_mainSurfCache
              : objc_getAssociatedObject(self, &nvmtl_surface_cache_key);
        if (!cache) {
            cache = [NSMapTable strongToWeakObjectsMapTable];
            objc_setAssociatedObject(self, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (self == gNVMTLMainDevice) s_mainSurfCache = cache;
        }
    }
    // Do not hold the device monitor across root/alias creation: nvmtlNewSurfaceTexture takes it only for the
    // cache/keep/root-map critical sections and builds VkImageViews/imports outside it (Wave 9A hot-path lock scope).
    return [self nvmtlNewSurfaceTexture:d surface:surf plane:plane cache:cache];
}
- (id<MTLTexture>)nvmtlNewSurfaceTexture:(MTLTextureDescriptor *)d surface:(IOSurfaceRef)surf plane:(NSUInteger)plane cache:(NSMapTable *)cache {
    if (nvmtl_vk_init()) return nil;
    size_t w = d.width, h = d.height;
    if (!w || !h || w > UINT32_MAX || h > UINT32_MAX) return nil;
    const size_t planeCount = surf ? MAX((size_t)1, IOSurfaceGetPlaneCount(surf)) : 1;
    if (surf && plane >= planeCount) return nil;
    const MTLResourceOptions ropt = (MTLResourceOptions)d.cpuCacheMode
                                  | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift)
                                  | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    const BOOL fbo = nvmtl_desc_fbo(d);
    const BOOL drawable = nvmtl_desc_drawable(d);
    const MTLPixelFormat reqFmt = d.pixelFormat;
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(reqFmt, &vkf, &bpp, &a8)) return nil;
    // MTLTextureUsageUnknown means "every use": Apple's drivers hand such a texture back with usage Unknown and any
    // caller may render to it or write it from a shader. Here it was created read/render-only and -usage answered
    // ShaderRead, so CoreImage refused it as a destination ("-[CIRenderDestination initWithMTLTexture:commandBuffer:]
    // texture usage must include MTLTextureUsageShaderWrite", then "The destination is nil" on every frame): Photo
    // Booth's preview, an Unknown-usage BGRA8 surface from AppleMetalOpenGLRenderer, stayed black. An app's
    // Unknown-usage surface texture is now created for every use its format allows and says so.
    // WindowServer keeps its descriptors as they are. NVMTL_NO_SURF_UNKNOWN=1 restores the old behaviour.
    {
        extern int nvmtl_vk_format_is_storage(uint32_t vkf);
        static int promote = -1;
        if (promote < 0) { const char *me = getprogname();
            promote = !getenv("NVMTL_NO_SURF_UNKNOWN") && !(me && !strcmp(me, "WindowServer"));
            nvlog("surface textures: usage Unknown promoted to every use %s", promote ? "ON" : "OFF"); }
        // One plane only, to keep this narrow: the planes of a camera frame (420v) arrive with usage Unknown too, are
        // only read, and a writable wrapper of a multi-plane surface is a private image that gets copied back.
        if (promote && surf && d.usage == MTLTextureUsageUnknown && planeCount <= 1) {
            MTLTextureDescriptor *pd = [d copy];
            pd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView
                     | ((!a8 && nvmtl_vk_format_is_storage(vkf)) ? MTLTextureUsageShaderWrite : 0);
            d = pd;
        }
    }
    const int hotOpt = nvmtl_ws_hotpath_enabled();
    const int rootShare = nvmtl_surface_root_share_on();
    const uint32_t surfId = surf ? (uint32_t)IOSurfaceGetID(surf) : 0u;
    // Query the surface geometry/format once and reuse it for the fast key and the shared-root compatibility test
    // (avoid redundant IOSurface queries on every alias cache hit).
    uint32_t surfPixFmt = 0u;
    uint64_t surfAlloc = 0ull;
    size_t surfBpr = 0;
    if (surf) {
        surfPixFmt = (uint32_t)IOSurfaceGetPixelFormat(surf);
        surfAlloc = (uint64_t)IOSurfaceGetAllocSize(surf);
        surfBpr = plane ? IOSurfaceGetBytesPerRowOfPlane(surf, (uint32_t)plane)
                        : IOSurfaceGetBytesPerRow(surf);
    }
    NVMTLWsSurfCacheHolder *fastHolder = nil;
    nvmtl_ws_surf_key fastKey;
    memset(&fastKey, 0, sizeof fastKey);
    if (surf && hotOpt) {
        @synchronized (self) {
            static NVMTLWsSurfCacheHolder *s_mainFastHolder;
            fastHolder = (self == gNVMTLMainDevice && s_mainFastHolder)
                       ? s_mainFastHolder
                       : objc_getAssociatedObject(self, &nvmtl_ws_surf_fast_key);
            if (!fastHolder) {
                fastHolder = [NVMTLWsSurfCacheHolder new];
                objc_setAssociatedObject(self, &nvmtl_ws_surf_fast_key, fastHolder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                if (self == gNVMTLMainDevice) s_mainFastHolder = fastHolder;
            }
        }
        const uint64_t curEpoch = nvmtl_ss_epoch();
        fastKey.surface_id = surfId;
        fastKey.plane = (uint32_t)plane;
        fastKey.width = (uint32_t)w;
        fastKey.height = (uint32_t)h;
        fastKey.bytes_per_row = (uint32_t)surfBpr;
        fastKey.surf_pixel_format = surfPixFmt;
        fastKey.mtl_pixel_format = (uint32_t)reqFmt;
        fastKey.resource_options = (uint32_t)ropt;
        fastKey.usage_flags = 0u; /* root backing is shared across read/write wrapper usages */
        fastKey.fbo = fbo ? 1u : 0u;
        fastKey.surf_seed = 0u;   /* backing maps IOSurface pages across pixel-seed updates */
        fastKey.alloc_size = surfAlloc;
        fastKey.epoch = curEpoch;
        NVMTLTexture *fastBacking = nil;
        uint32_t staleSlot = 0u;
        uint64_t staleGen = 0ull;
        int stale = 0;
        @synchronized (self) {   // the lookup and the slot read stay atomic against inserts/epoch clears
            if (nvmtl_ws_surf_cache_epoch_matches(&fastHolder->_cache, curEpoch)) {
                uint32_t slot = 0u;
                uint64_t gen = 0ull;
                if (nvmtl_ws_surf_cache_lookup(&fastHolder->_cache, &fastKey, &slot, &gen, NULL)) {
                    fastBacking = fastHolder->_slots[slot];
                    if (fastBacking && (rootShare || !fastBacking->_vramOn)) {
                        nvmtl_surface_keep_touch(nvmtl_surface_keep_now(),
                                                 &fastBacking->_surfKeepStamp, &fastBacking->_surfKeepUsed);
                    } else {
                        fastBacking = nil; stale = 1; staleSlot = slot; staleGen = gen;
                    }
                }
            }
        }
        if (stale) {
            nvmtl_ws_surf_cache_invalidate_slot(&fastHolder->_cache, staleSlot, staleGen);
            nvmtl_ws_hotpath_note_stale_reject();
        } else if (fastBacking) {
            NVMTLTexture *alias = nvmtl_surface_make_alias(
                fastBacking, d, reqFmt, ropt, fbo, drawable, hotOpt, self, cache, nil);
            if (alias) return alias;
        }
    }
    int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    // The key is a string: an NSArray hashes to its count, so every 7-element key landed in one bucket and each lookup
    // compared it against all the others (NSArray isEqualToArray / NSNumber compare at the top of the profile). A client
    // that wraps a new surface per frame - VideoToolbox's Metal transfer for a camera - slowed down frame by frame,
    // 4.7 fps falling to 3.5 within twenty seconds in Tencent Meeting. Dead entries of the weak cache are swept too.
    NSString *key = surf ? [NSString stringWithFormat:@"%u/%lu/%zux%zu/%lu/%lu/%d", (unsigned)surfId, (unsigned long)plane, w, h,
                            (unsigned long)reqFmt, (unsigned long)ropt, (int)fbo] : nil;
    NVMTLTexture *backing = nil;
    NVMTLTexture *sharedRoot = nil;
    nvmtl_surface_root_info rootReq;
    memset(&rootReq, 0, sizeof rootReq);
    @synchronized (self) {
        if (key && cache.count > 256) {
            NSMutableArray *dead = [NSMutableArray new];
            for (NSString *k in cache) if (![cache objectForKey:k]) [dead addObject:k];
            for (NSString *k in dead) [cache removeObjectForKey:k];
        }
        if (surf) nvmtl_surface_cache_epoch_sync(self, cache);
        if (fastHolder) {
            const uint64_t syncedEpoch = nvmtl_ss_epoch();
            if (!nvmtl_ws_surf_cache_epoch_matches(&fastHolder->_cache, syncedEpoch)) {
                nvmtl_ws_surf_cache_invalidate_epoch(&fastHolder->_cache, syncedEpoch);
                for (uint32_t si = 0u; si < NVMTL_WS_SURF_CACHE_CAP; si++) fastHolder->_slots[si] = nil;
            }
            fastKey.epoch = syncedEpoch;
        }
        backing = key ? [cache objectForKey:key] : nil;
        if (backing && backing->_vramOn && !rootShare) backing = nil;
        if (!backing && rootShare && surf && key) {
            nvmtl_surface_root_info_desc(&rootReq, surfId, plane, w, h, surfPixFmt, surfBpr, surfAlloc,
                                         reqFmt, vkf, bpp, a8, d.usage);
            sharedRoot = nvmtl_surface_root_find(self, &rootReq);
        }
    }
    // Failed BAR imports use a private image. Repeated wrappers of the same
    // surface must share that image, just as successful family imports do,
    // whether a wrapper reads it or writes it (the image is made writable).
    // Weak entries do not pin the image after the application's last wrapper.
    NVMTLTexture *failedRoot = nil;
    if (backing && !backing->_vramOn) {
        NVMTLTexture *alias = nvmtl_surface_make_alias(backing, d, reqFmt, ropt, fbo, drawable, hotOpt, self, cache, key);
        if (alias) {
            // A hit is active use of the root: clear any grace countdown another insert started while WindowServer's
            // transient local IOSurfaceRef was gone, and refresh LRU recency. Without this a hot surface could be
            // evicted 500 ms after an unrelated miss, then re-imported on the next frame.
            @synchronized (self) {
                nvmtl_surface_keep_touch(nvmtl_surface_keep_now(), &backing->_surfKeepStamp, &backing->_surfKeepUsed);
            }
            return alias;
        }
        failedRoot = backing; backing = nil;
    }
    if (backing && backing->_vramOn) {
        NVMTLTexture *alias = nvmtl_surface_make_alias(backing, d, reqFmt, ropt, fbo, drawable, hotOpt, self, cache, key);
        if (alias) {
            @synchronized (self) {
                nvmtl_surface_keep_touch(nvmtl_surface_keep_now(), &backing->_surfKeepStamp, &backing->_surfKeepUsed);
            }
            return alias;
        }
        failedRoot = backing; backing = nil;
    }
    if (sharedRoot) {
        NVMTLTexture *alias = nvmtl_surface_make_alias(sharedRoot, d, reqFmt, ropt, fbo, drawable, hotOpt, self, cache, key);
        if (alias) {
            @synchronized (self) {
                if (key) [cache setObject:sharedRoot forKey:key];
                if (fastHolder) {
                    uint32_t slot = 0u;
                    if (nvmtl_ws_surf_cache_insert(&fastHolder->_cache, &fastKey, 0ull, &slot, NULL, NULL, NULL))
                        fastHolder->_slots[slot] = sharedRoot;
                }
                nvmtl_surface_keep_touch(nvmtl_surface_keep_now(), &sharedRoot->_surfKeepStamp, &sharedRoot->_surfKeepUsed);
            }
            return alias;
        }
        failedRoot = sharedRoot; sharedRoot = nil;
    }
    // Cold path: if this share-eligible surface arrives while burst churn has accumulated dead shared-grant roots
    // in the keep table, reclaim those dead entries outside @synchronized(self) before creating the new root.
    if (surf && nvmtl_surf_share_usage_eligible((uint32_t)d.usage, fbo ? 1 : 0, drawable ? 1 : 0, 0))
        nvmtl_surface_keep_reclaim_dead_shared(self);
    // Cold path: create one dedicated root under the device monitor, re-checking first so two racing misses import
    // only once. A variant the existing root cannot serve also lands here (fail-closed compatibility).
    @synchronized (self) {
        if (!failedRoot && key) {
            NVMTLTexture *again = [cache objectForKey:key];
            if (again && (!again->_vramOn || rootShare)) backing = again;
            if (!backing && rootShare && surf) {
                if (!rootReq.surface_id)
                    nvmtl_surface_root_info_desc(&rootReq, surfId, plane, w, h, surfPixFmt, surfBpr, surfAlloc,
                                                 reqFmt, vkf, bpp, a8, d.usage);
                sharedRoot = nvmtl_surface_root_find(self, &rootReq);
            }
        }
        if (!backing && !sharedRoot) {
            return nvmtl_surface_make_root(self, d, surf, plane, w, h, reqFmt, ropt, fbo, drawable, vkf, bpp, a8,
                                           wantStex, cache, key, fastHolder, &fastKey, rootShare);
        }
    }
    // A racing thread installed a usable root while we were unlocked: alias it outside the monitor.
    NVMTLTexture *reuse = backing ?: sharedRoot;
    if (reuse) {
        NVMTLTexture *alias = nvmtl_surface_make_alias(reuse, d, reqFmt, ropt, fbo, drawable, hotOpt, self, cache, key);
        if (alias) {
            if (reuse == sharedRoot) {
                @synchronized (self) {
                    if (key) [cache setObject:sharedRoot forKey:key];
                    if (fastHolder) {
                        uint32_t slot = 0u;
                        if (nvmtl_ws_surf_cache_insert(&fastHolder->_cache, &fastKey, 0ull, &slot, NULL, NULL, NULL))
                            fastHolder->_slots[slot] = sharedRoot;
                    }
                }
            }
            return alias;
        }
    }
    return nil;
}

- (id<MTLLibrary>)nvmtlNewLibraryWithSPIRV:(NSDictionary<NSString *, NSData *> *)fns {
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns;
    nvlog("library from SPIR-V: %lu functions", (unsigned long)fns.count); return lib; }

static id nvmtl_fail(NSError **err, NSString *why) {
    nvlog("%s", why ? why.UTF8String : "(no reason given)");
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                    userInfo:@{ NSLocalizedDescriptionKey: why ?: @"failed" }];
    return nil;
}

- (id<MTLLibrary>)nvmtlAppleTwinOf:(NVMTLLibrary *)lib {
    if (![lib isKindOfClass:[NVMTLLibrary class]]) return nil;
    @synchronized (lib) { return [self nvmtlAppleTwinOfLocked:lib]; }
}
- (id<MTLLibrary>)nvmtlAppleTwinOfLocked:(NVMTLLibrary *)lib {
    if (lib->_twinTried) return lib->_appleTwin;
    lib->_twinTried = YES;
    static NSMapTable *twinByKey, *twinByFile; static dispatch_once_t twinOnce;
    dispatch_once(&twinOnce, ^{ twinByKey = [NSMapTable strongToWeakObjectsMapTable]; twinByFile = [NSMapTable strongToWeakObjectsMapTable]; });
    NSData *libKey = objc_getAssociatedObject(lib, &gNVMTLLibKeyAssoc), *ckey = getenv("NVMTL_NO_TWINMEMO") ? nil : libKey;
    if (ckey) {
        id t; @synchronized (twinByKey) { t = [twinByKey objectForKey:ckey]; }
        if (t) { lib->_appleTwin = t; nvlog("apple twin: shared by content key -> %s", object_getClassName(t)); return t; }
    }
    NSArray *file = getenv("NVMTL_NO_TWINURL") ? nil : objc_getAssociatedObject(lib, &gNVMTLLibFileAssoc);
    if (file.count == 2 && libKey && [file[1] length] == sizeof(struct stat)) {
        NSString *fp = file[0]; NSData *then = file[1]; struct stat now; char rp[PATH_MAX];
        Class ub = class_getSuperclass(object_getClass(self));
        NSString *byPath = [@"p:" stringByAppendingString:realpath(fp.fileSystemRepresentation, rp) ? @(rp) : fp];
        NSString *byIno = [NSString stringWithFormat:@"i:%llu:%llu", (unsigned long long)((const struct stat *)then.bytes)->st_dev,
                           (unsigned long long)((const struct stat *)then.bytes)->st_ino];
        id live = nil; NSData *liveKey = nil;
        if (!getenv("NVMTL_TWINURL_NOGUARD_TEST")) @synchronized (twinByKey) {
            for (NSString *k in @[byPath, byIno]) { id t = [twinByFile objectForKey:k]; NSData *tk = t ? objc_getAssociatedObject(t, &gNVMTLLibKeyAssoc) : nil;
                if (t && ![tk isEqual:libKey]) { live = t; liveKey = tk; break; } } }
        if (stat(fp.fileSystemRepresentation, &now) != 0 || !nvmtl_stat_same(then.bytes, &now))
            nvlog("apple twin: %s changed since it was indexed - building from the bytes instead", fp.UTF8String);
        else if (live)
            nvlog("apple twin: a live Apple library of %s holds other content (Apple's file cache would serve it) - building from the bytes instead", fp.UTF8String);
        else if (ub && class_respondsToSelector(ub, @selector(newLibraryWithURL:error:))) {
            struct objc_super usup = { self, ub }; NSError *ue = nil;
            id apple = ((id (*)(struct objc_super *, SEL, NSURL *, NSError **))objc_msgSendSuper)(
                           &usup, @selector(newLibraryWithURL:error:), [NSURL fileURLWithPath:fp], &ue);
            if (apple) {
                lib->_appleTwin = apple;
                objc_setAssociatedObject(apple, &gNVMTLLibKeyAssoc, libKey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                @synchronized (twinByKey) { if (ckey) [twinByKey setObject:apple forKey:ckey];
                                            [twinByFile setObject:apple forKey:byPath]; [twinByFile setObject:apple forKey:byIno]; }
                nvlog("apple twin: %s via its file (no container copy or hash) -> %s", fp.lastPathComponent.UTF8String, object_getClassName(apple));
                return apple; }
            nvlog("apple twin: super refused the file %s: %s - building from the bytes instead", fp.UTF8String,
                  [ue localizedDescription].UTF8String ?: "(no reason given)");
        }
    }
    NSData *raw = lib->_raw;
    if (!raw.length && lib->_rawPath.length)
        raw = [NSData dataWithContentsOfFile:lib->_rawPath options:NSDataReadingMappedIfSafe error:NULL];
    if (!raw.length) { nvlog("apple twin: this library kept no container bytes%s - cannot build one",
                             lib->_rawPath.length ? " and its file could not be re-read" : ""); return nil; }
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithData:error:))) {
        nvlog("apple twin: base class %s has no newLibraryWithData:error: - nothing to build from",
              base ? class_getName(base) : "(none)");
        return nil; }
    dispatch_block_t keep = ^{ (void)raw; };
    dispatch_data_t dd = dispatch_data_create(raw.bytes, raw.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              getenv("NVMTL_NO_NOCOPY") ? DISPATCH_DATA_DESTRUCTOR_DEFAULT : keep);
    struct objc_super sup = { self, base };
    NSError *e = nil;
    id apple = ((id (*)(struct objc_super *, SEL, dispatch_data_t, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithData:error:), dd, &e);
    if (!apple) {
        nvlog("apple twin: super refused the %lu B container: %s", (unsigned long)raw.length,
              [e localizedDescription].UTF8String ?: "(no reason given)");
        return nil; }
    lib->_appleTwin = apple;
    if (ckey) @synchronized (twinByKey) { [twinByKey setObject:apple forKey:ckey]; }
    nvlog("apple twin: %lu B container -> %s", (unsigned long)raw.length, object_getClassName(apple));
    return apple; }

static NSString *nvmtl_link_dump_dir(void);
static void nvmtl_stitch_dump(const char *what, NSString *dag, NSArray *fns, id apple, id<MTLLibrary> mine) {
    NSString *dir = nvmtl_link_dump_dir();
    if (!dir) return;
    static _Atomic int seq; int n = ++seq;
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSArray *names = mine ? [mine.functionNames sortedArrayUsingSelector:@selector(compare:)] : nil;
    NSMutableString *t = [NSMutableString stringWithFormat:@"what %s\nresult %@\n", what, names ? [names componentsJoinedByString:@","] : @"(nil)"];
    for (id f in fns) {
        if ([f isKindOfClass:[NVMTLFunction class]]) {
            NVMTLFunction *o = (NVMTLFunction *)f;
            [t appendFormat:@"fn %@ spec %@ fcv %s\n", o->_fname, o->_specName.length ? o->_specName : @"-", o->_fcv ? "yes" : "no"];
        } else [t appendFormat:@"fn foreign %s %@\n", object_getClassName(f), [f conformsToProtocol:@protocol(MTLFunction)] ? ((id<MTLFunction>)f).name : @"?"];
    }
    [t appendFormat:@"dag %lu B\n%@\n", (unsigned long)dag.length, dag ?: @"(none)"];
    NSString *base = [dir stringByAppendingFormat:@"/stitch-%03d", n];
    BOOL ok = [t writeToFile:[base stringByAppendingString:@".txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    SEL s = sel_registerName("libraryDataContents");
    NSData *c = [apple respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(apple, s) : nil;
    BOOL okc = [c isKindOfClass:[NSData class]] && [c writeToFile:[base stringByAppendingString:@".mtlb"] atomically:YES];
    nvlog("stitch dump %d (%s): %s, container %s", n, what, ok ? base.UTF8String : "text FAILED to write", okc ? "written" : "NOT written");
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    NSArray *graphs = [desc respondsToSelector:@selector(functionGraphs)]
                    ? [desc performSelector:@selector(functionGraphs)] : nil;
    NSArray *fns = [desc respondsToSelector:@selector(functions)]
                 ? [desc performSelector:@selector(functions)] : nil;
    nvlog("newLibraryWithStitchedDescriptor: %lu graph(s), %lu function(s) supplied",
          (unsigned long)graphs.count, (unsigned long)fns.count);
    for (id g in graphs) {
        NSString *gn = [g respondsToSelector:@selector(functionName)]
                     ? [g performSelector:@selector(functionName)] : nil;
        NSArray *nodes = [g respondsToSelector:@selector(nodes)] ? [g performSelector:@selector(nodes)] : nil;
        id outn = [g respondsToSelector:@selector(outputNode)] ? [g performSelector:@selector(outputNode)] : nil;
        NSString *on = [outn respondsToSelector:@selector(name)] ? [outn performSelector:@selector(name)] : nil;
        nvlog("  graph \"%s\": %lu node(s), output \"%s\"", gn.UTF8String ?: "?",
              (unsigned long)nodes.count, on.UTF8String ?: "-");
        for (id n in nodes) {
            NSString *nn = [n respondsToSelector:@selector(name)] ? [n performSelector:@selector(name)] : nil;
            NSArray *args = [n respondsToSelector:@selector(arguments)]
                          ? [n performSelector:@selector(arguments)] : nil;
            NSMutableString *wiring = [NSMutableString new];
            for (id a in args) {
                id idx = [a respondsToSelector:@selector(argumentIndex)] ? [a valueForKey:@"argumentIndex"] : nil;
                NSString *an = [a respondsToSelector:@selector(name)] ? [a performSelector:@selector(name)] : nil;
                if (idx) [wiring appendFormat:@"arg%@ ", idx];
                else if (an.length) [wiring appendFormat:@"%@() ", an];
                else [wiring appendString:@"? "];
            }
            nvlog("    node \"%s\"(%s)", nn.UTF8String ?: "?", wiring.UTF8String);
        }
    }
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithStitchedDescriptor:error:))) {
        nvlog("newLibraryWithStitchedDescriptor: base class %s does not implement it - nothing to bridge",
              base ? class_getName(base) : "(none)");
        return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: the base class does not implement it either");
    }
    id sendDesc = desc;
    if (fns.count) {
        NSUInteger swapped = 0;
        NSArray *subbed = [self nvmtlAppleFunctionsFor:fns what:"newLibraryWithStitchedDescriptor" swapped:&swapped error:err];
        if (!subbed) return nil;
        if (swapped) {
            id copy = [desc conformsToProtocol:@protocol(NSCopying)] ? [desc copy] : nil;
            if (!copy || ![copy respondsToSelector:@selector(setFunctions:)])
                return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: the descriptor cannot be rebuilt with Apple's functions");
            ((void (*)(id, SEL, NSArray *))objc_msgSend)(copy, @selector(setFunctions:), subbed);
            sendDesc = copy;
            nvlog("newLibraryWithStitchedDescriptor: %lu of %lu function(s) swapped for Apple's own",
                  (unsigned long)swapped, (unsigned long)fns.count);
        }
    }
    struct objc_super sup = { self, base };
    id apple = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithStitchedDescriptor:error:), sendDesc, err);
    if (!apple) {
        if (err && *err) { nvlog("newLibraryWithStitchedDescriptor: Apple's stitcher failed: %s",
                                 [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: Apple's stitcher returned nothing and said nothing");
    }
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithStitchedDescriptor" error:err];
    nvmtl_stitch_dump("newLibraryWithStitchedDescriptor", nil, ((MTLStitchedLibraryDescriptor *)desc).functions, apple, mine);
    return mine;
}

- (NSArray *)nvmtlAppleFunctionsFor:(NSArray *)fns what:(const char *)what swapped:(NSUInteger *)swappedOut error:(NSError **)err {
    if (err) *err = nil;
    if (swappedOut) *swappedOut = 0;
    NSMutableArray *subbed = [NSMutableArray arrayWithCapacity:fns.count];
    NSUInteger swapped = 0;
    for (id f in fns) {
        if (![f isKindOfClass:[NVMTLFunction class]]) { [subbed addObject:f]; continue; }
        NVMTLFunction *ours = (NVMTLFunction *)f;
        NSString *fname = ours->_fname ?: @"";
        id<MTLLibrary> twin = [self nvmtlAppleTwinOf:(NVMTLLibrary *)ours->_lib];
        id<MTLFunction> af = nil;
        if (twin && ours->_specName.length) {
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
            fd.name = fname; fd.specializedName = ours->_specName;
            if (ours->_fcv) fd.constantValues = ours->_fcv;
            NSError *fe = nil;
            af = [twin newFunctionWithDescriptor:fd error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" as \"%s\": %s", what, fname.UTF8String,
                           ours->_specName.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
        }
        if (twin && !af && ours->_fcv) {
            NSError *fe = nil;
            af = [twin newFunctionWithName:fname constantValues:ours->_fcv error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" with its constant values: %s", what,
                           fname.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
        }
        if (twin && !af) af = [twin newFunctionWithName:fname];
        if (!af) {
            nvlog("%s: no Apple twin function for \"%s\" - refusing rather than handing Apple's compiler a function "
                  "it cannot read", what, fname.UTF8String);
            return nvmtl_fail(err, [NSString stringWithFormat:@"%s: cannot supply function \"%@\" to Apple's compiler", what, fname]);
        }
        [subbed addObject:af]; swapped++;
    }
    if (swappedOut) *swappedOut = swapped;
    return subbed;
}

- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag functions:(NSArray *)fns error:(NSError **)err {
    if (err) *err = nil;
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithDAG:functions:error:))) {
        nvlog("newLibraryWithDAG: base class %s does not implement it - nothing to bridge", base ? class_getName(base) : "(none)");
        return nvmtl_fail(err, @"newLibraryWithDAG: the base class does not implement it either");
    }
    NSUInteger swapped = 0;
    NSArray *afns = [self nvmtlAppleFunctionsFor:fns what:"newLibraryWithDAG" swapped:&swapped error:err];
    if (!afns) return nil;
    nvlog("newLibraryWithDAG: %lu B DAG, %lu of %lu function(s) swapped for Apple's own",
          (unsigned long)dag.length, (unsigned long)swapped, (unsigned long)fns.count);
    struct objc_super sup = { self, base };
    id apple = ((id (*)(struct objc_super *, SEL, id, id, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithDAG:functions:error:), dag, afns, err);
    if (!apple) {
        if (err && *err) { nvlog("newLibraryWithDAG: Apple's stitcher failed: %s",
                                 [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, @"newLibraryWithDAG: Apple's stitcher returned nothing and said nothing");
    }
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithDAG" error:err];
    nvmtl_stitch_dump("newLibraryWithDAG", dag, fns, apple, mine);
    return mine;
}

- (void)newLibraryWithStitchedDescriptor:(id)desc completionHandler:(void (^)(id<MTLLibrary>, NSError *))handler {
    NSError *e = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:desc error:&e];
    if (handler) handler(lib, lib ? nil : e);
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)desc error:(NSError **)err {
    nvlog("newLibraryWithStitchedDescriptorSPI: routed through the public stitcher bridge");
    return [self newLibraryWithStitchedDescriptor:desc error:err];
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(id)desc destinationBinaryArchive:(id)archive error:(NSError **)err {
    nvlog("newLibraryWithStitchedDescriptor:destinationBinaryArchive: archive %p NOT written (no binary archive support)", archive);
    return [self newLibraryWithStitchedDescriptor:desc error:err];
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)err {
    if (err) *err = nil;
    if (!data || !dispatch_data_get_size(data))
        return nvmtl_fail(err, @"newLibraryWithData: no library bytes");
    const void *buffer = NULL;
    size_t length = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t mapped =
        dispatch_data_create_map(data, &buffer, &length);
    if (!mapped || !buffer || !length)
        return nvmtl_fail(err, @"newLibraryWithData: cannot map library bytes");
    NSData *bytes = [NSData dataWithBytes:buffer length:length];
    NSDictionary *stages = nil, *airs = nil;
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib(bytes, &stages, &airs);
    if (!fns) return nvmtl_fail(err, @"newLibraryWithData: translation produced nothing");
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_raw = bytes;
    nvmtl_vendor_compile_airs((NSDictionary<NSString *, NSString *> *)airs,
                              (NSDictionary<NSString *, NSString *> *)stages);
    return lib; }
- (id<MTLLibrary>)nvmtlBridgeAppleLibrary:(id)apple what:(const char *)what error:(NSError **)err {
    if (!apple) return nil;
    SEL s = sel_registerName("libraryDataContents");
    if (![apple respondsToSelector:s]) return nvmtl_fail(err, [NSString stringWithFormat:@"%s: Apple's library has no libraryDataContents", what]);
    NSData *mtlb = ((id (*)(id, SEL))objc_msgSend)(apple, s);
    if (![mtlb isKindOfClass:[NSData class]] || mtlb.length < 4) return nvmtl_fail(err, [NSString stringWithFormat:@"%s: libraryDataContents is not a container", what]);
    dispatch_data_t dd = dispatch_data_create(mtlb.bytes, mtlb.length, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> mine = [self newLibraryWithData:dd error:err];
    nvlog("%s: Apple's %s (%lu B container) -> %s", what, object_getClassName(apple), (unsigned long)mtlb.length, mine ? "ours" : "FAILED to translate");
    return mine;
}
- (id)nvmtlLinkCI:(SEL)s functions:(id)fns info:(const void *)info error:(NSError **)err {
    struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
    id apple = ((id (*)(struct objc_super *, SEL, id, const void *, NSError **))objc_msgSendSuper)(&sup, s, fns, info, err);
    if (!apple) {
        if (err && *err) { nvlog("%s: Apple's linker failed: %s", sel_getName(s), [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, [NSString stringWithFormat:@"%s: Apple's linker returned nothing and said nothing", sel_getName(s)]);
    }
    if ([apple isKindOfClass:[NVMTLLibrary class]]) return apple;
    return [self nvmtlBridgeAppleLibrary:apple what:sel_getName(s) error:err];
}
- (id)newLibraryWithImageFilterFunctionsSPI:(id)fns imageFilterFunctionInfo:(const void *)info error:(NSError **)err {
    return [self nvmtlLinkCI:_cmd functions:fns info:info error:err];
}
- (id)newLibraryWithCIFilters:(id)fns imageFilterFunctionInfo:(const void *)info error:(NSError **)err {
    return [self nvmtlLinkCI:_cmd functions:fns info:info error:err];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)src options:(MTLCompileOptions *)opt error:(NSError **)err {
    if (nvmtl_air_native_only())
        return nvmtl_fail(err, @"newLibraryWithSource: strict mode requires a precompiled metallib");
    if (err) *err = nil;
    id<MTLLibrary> apple = [super newLibraryWithSource:src options:opt error:err];
    if (!apple) {
        if (err && *err) return nil;
        return nvmtl_fail(err, @"newLibraryWithSource: the system compiler did not return a library");
    }
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithSource" error:err];
    nvmtl_note_compile_dylibs(mine, opt.libraries);
    return mine;
}
- (void)newLibraryWithSource:(NSString *)src options:(MTLCompileOptions *)opt completionHandler:(MTLNewLibraryCompletionHandler)h {
    NSError *e = nil; id<MTLLibrary> lib = [self newLibraryWithSource:src options:opt error:&e];
    if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(lib, e); });
}
- (id)targetDeviceArchitecture {
    static id arch; static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class c = NSClassFromString(@"MTLTargetDeviceArchitecture");
        if (!c) { nvlog("targetDeviceArchitecture: Metal has no MTLTargetDeviceArchitecture class — returning nil"); return; }
        arch = [c new];
        ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setCpuType:"), 0x01000016u);
        ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setSubType:"), 0u);
    });
    return arch;
}
- (id<MTLLibrary>)newDefaultLibrary {
    NSURL *u = [[NSBundle mainBundle] URLForResource:@"default" withExtension:@"metallib"];
    if (!u) { nvlog("newDefaultLibrary: the main bundle has no default.metallib"); return nil; }
    return [self newLibraryWithURL:u error:NULL];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)b error:(NSError **)err {
    NSURL *u = [b URLForResource:@"default" withExtension:@"metallib"];
    if (!u) return nvmtl_fail(err, [NSString stringWithFormat:@"newDefaultLibraryWithBundle: %@ has no default.metallib", b.bundlePath]);
    return [self newLibraryWithURL:u error:err];
}
// Apple's neural-network libraries have separate safety gates. Espresso's convolutions hang RDNA3 even with Wave32
// and fall back cleanly to the CPU when refused, so it remains refused unless NVMTL_ALLOW_ESPRESSO=1 is explicit.
// MPSNeuralNetwork does not provide that fallback, so NVMTL_ALLOW_NN is scoped to its framework only. The NN knob
// accepts "1" for every process or a comma-separated list of exact process names.
// NVMTL_NN_PROBE=1 lets them through for ONE process only: the nnprobe diagnostic tool (tools/mtlprobe/nnprobe.m),
// which dispatches a single kernel into buffers it allocated itself, with a bounded wait. Both conditions must hold -
// the variable, and that this process is nnprobe - so the variable set in the environment of Preview, qlmanage or
// any other program changes nothing for it.
// HARD SAFETY INTERLOCK (nvmtl_nn_allow_process, nvmtl_wave_size.h): on AMD every NN kernel must be wave32, because
// a wave64 NN kernel hangs RDNA3 within seconds and takes WindowServer down. Neither MPS override is honoured on AMD
// unless NVMTL_COMPUTE_WAVE_SIZE=32 is set as well. The decision is pure logic and unit-tested under ASan/UBSan.
static BOOL nvmtl_nn_library(NSString *path) {
    if (!path) return NO;
    if ([path containsString:@"/Espresso.framework/"]) {
        static int allow_espresso = -1;
        if (allow_espresso < 0) {
            const char *e = getenv("NVMTL_ALLOW_ESPRESSO");
            allow_espresso = e && e[0] == '1' && e[1] == '\0';
        }
        if (allow_espresso) return NO;
        static int said_espresso;
        if (!said_espresso++)
            nvlog("library: %s refused - Espresso kernels hang this GPU, falling back to CPU (set NVMTL_ALLOW_ESPRESSO=1 to override)", path.UTF8String);
        return YES;
    }
    static int allow = -1;
    if (allow < 0) {
        int refused_no_w32 = 0;
        allow = nvmtl_nn_allow_process(getenv("NVMTL_ALLOW_NN"), getenv("NVMTL_NN_PROBE"), getenv("NVMTL_COMPUTE_WAVE_SIZE"),
                                       getprogname(), nvmtl_vk_vendor() == 0x1002, &refused_no_w32);
        if (refused_no_w32)
            nvlog("library: %s refused - NVMTL_ALLOW_NN/NVMTL_NN_PROBE ignored on AMD without NVMTL_COMPUTE_WAVE_SIZE=32 (Wave64 hangs RDNA3)", getprogname());
        else if (allow)
            nvlog("library: neural-network libraries allowed in %s (wave32 interlock active)", getprogname());
    }
    if (allow || ![path containsString:@"/MPSNeuralNetwork.framework/"]) return NO;
    static int said; if (!said++) nvlog("library: %s refused - neural-network kernels hang this GPU, the framework runs them on the CPU", path.UTF8String);
    return YES;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)err {
    if (err) *err = nil;
    if (nvmtl_nn_library(url.path)) return nvmtl_fail(err, @"newLibraryWithURL: neural-network kernels are not run on this GPU");
    NSString *fp = url.isFileURL ? url.absoluteURL.path : nil; struct stat s0; int st0 = fp ? stat(fp.fileSystemRepresentation, &s0) : -1;
    NSData *d = [NSData dataWithContentsOfURL:url];
    if (!d && url.path.length) {
        fp = url.path; st0 = stat(fp.fileSystemRepresentation, &s0);
        d = [NSData dataWithContentsOfFile:url.path];
        if (d) nvlog("newLibraryWithURL: %s has no scheme - read %lu bytes by path instead",
                     url.path.UTF8String, (unsigned long)d.length);
    }
    if (!d) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithURL: cannot read %@", url.path ?: url.absoluteString]);
    NSDictionary *stages = nil, *airs = nil;
    NSData *ckey = (st0 == 0 ? nvmtl_libkey_for_file(fp, d, &s0) : nil) ?: nvmtl_lib_sha256(d);
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib_k(d, ckey, &stages, &airs);
    if (!fns) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithURL: translation produced nothing for %@", url.path]);
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_raw = d;
    objc_setAssociatedObject(lib, &gNVMTLLibKeyAssoc, ckey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (st0 == 0) objc_setAssociatedObject(lib, &gNVMTLLibFileAssoc, @[[fp copy], [NSData dataWithBytes:&s0 length:sizeof s0]], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return lib; }

- (id<MTLLibrary>)nvmtlLibraryFromPath:(NSString *)path error:(NSError **)err {
    if (err) *err = nil;
    if (!path) return nvmtl_fail(err, @"newLibraryWithFile: nil path");
    if (nvmtl_nn_library(path)) return nvmtl_fail(err, @"newLibraryWithFile: neural-network kernels are not run on this GPU");
    struct stat s0; const int st0 = stat(path.fileSystemRepresentation, &s0);
    NSData *d = [NSData dataWithContentsOfFile:path];
    if (!d) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithFile: cannot read %@", path]);
    NSDictionary *stages = nil, *airs = nil;
    NSData *ckey = (st0 == 0 ? nvmtl_libkey_for_file(path, d, &s0) : nil) ?: nvmtl_lib_sha256(d);
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib_k(d, ckey, &stages, &airs);
    if (!fns.count) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithFile: translation produced nothing for %@", path]);
    nvlog("newLibraryWithFile: %s -> %lu functions", path.UTF8String, (unsigned long)fns.count);
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_rawPath = [path copy];
    objc_setAssociatedObject(lib, &gNVMTLLibKeyAssoc, ckey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (st0 == 0) objc_setAssociatedObject(lib, &gNVMTLLibFileAssoc, @[lib->_rawPath, [NSData dataWithBytes:&s0 length:sizeof s0]], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return lib; }

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)err {
    return [self nvmtlLibraryFromPath:path error:err]; }

enum { NVMTL_MTLBlendFactorUnspecialized = 19, NVMTL_MTLBlendOperationUnspecialized = 5 };
static int nvmtl_blend_factor(MTLBlendFactor f, uint32_t *v) {
    if ((NSUInteger)f == NVMTL_MTLBlendFactorUnspecialized) {
        nvlog("blend: factor %lu is MTLBlendFactorUnspecialized — the app expects this slot's factor at PSO specialization; not implemented",
            (unsigned long)f); return -1; }
    switch (f) {
        case MTLBlendFactorZero: *v = VK_BLEND_FACTOR_ZERO; return 0;
        case MTLBlendFactorOne: *v = VK_BLEND_FACTOR_ONE; return 0;
        case MTLBlendFactorSourceColor: *v = VK_BLEND_FACTOR_SRC_COLOR; return 0;
        case MTLBlendFactorOneMinusSourceColor: *v = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return 0;
        case MTLBlendFactorSourceAlpha: *v = VK_BLEND_FACTOR_SRC_ALPHA; return 0;
        case MTLBlendFactorOneMinusSourceAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return 0;
        case MTLBlendFactorDestinationColor: *v = VK_BLEND_FACTOR_DST_COLOR; return 0;
        case MTLBlendFactorOneMinusDestinationColor: *v = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return 0;
        case MTLBlendFactorDestinationAlpha: *v = VK_BLEND_FACTOR_DST_ALPHA; return 0;
        case MTLBlendFactorOneMinusDestinationAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return 0;
        case MTLBlendFactorSourceAlphaSaturated: *v = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return 0;
        case MTLBlendFactorBlendColor: *v = VK_BLEND_FACTOR_CONSTANT_COLOR; return 0;
        case MTLBlendFactorOneMinusBlendColor: *v = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return 0;
        case MTLBlendFactorBlendAlpha: *v = VK_BLEND_FACTOR_CONSTANT_ALPHA; return 0;
        case MTLBlendFactorOneMinusBlendAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return 0;
        case MTLBlendFactorSource1Color: case MTLBlendFactorOneMinusSource1Color:
        case MTLBlendFactorSource1Alpha: case MTLBlendFactorOneMinusSource1Alpha:
            if (nvmtl_vk_dual_src()) {
                *v = f == MTLBlendFactorSource1Color ? VK_BLEND_FACTOR_SRC1_COLOR : f == MTLBlendFactorOneMinusSource1Color ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR
                   : f == MTLBlendFactorSource1Alpha ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                return 0; }
            nvlog("blend: factor %lu is DUAL-SOURCE (Source1*) and this device did not enable dualSrcBlend", (unsigned long)f); return -1;
        default:
            nvlog("blend: factor %lu is not a value this driver knows (newer than its Metal enum table)", (unsigned long)f); return -1;
    }
}
static int nvmtl_blend_op(MTLBlendOperation op, uint32_t *v) {
    if ((NSUInteger)op == NVMTL_MTLBlendOperationUnspecialized) {
        nvlog("blend: operation %lu is MTLBlendOperationUnspecialized — supplied at PSO specialization; not implemented",
            (unsigned long)op); return -1; }
    switch (op) {
        case MTLBlendOperationAdd: *v = VK_BLEND_OP_ADD; return 0;
        case MTLBlendOperationSubtract: *v = VK_BLEND_OP_SUBTRACT; return 0;
        case MTLBlendOperationReverseSubtract: *v = VK_BLEND_OP_REVERSE_SUBTRACT; return 0;
        case MTLBlendOperationMin: *v = VK_BLEND_OP_MIN; return 0;
        case MTLBlendOperationMax: *v = VK_BLEND_OP_MAX; return 0;
        default:
            nvlog("blend: operation %lu is not a value this driver knows", (unsigned long)op); return -1;
    }
}
// An A8Unorm attachment is an R8 image on Vulkan whose red lane holds Metal's alpha (the shader variant broadcasts alpha
// to every lane). A factor that reads the destination's alpha must read its colour instead: R8 has no alpha to read.
static uint32_t nvmtl_a8_factor(uint32_t f) {
    switch (f) {
    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case VK_BLEND_FACTOR_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    default: return f;
    }
}
static int nvmtl_blend_from(MTLRenderPipelineColorAttachmentDescriptor *ca, int noWrite, int a8, nvk_blend_state *b) {
    *b = (nvk_blend_state){ .enabled = ca.blendingEnabled,
        .src_rgb = VK_BLEND_FACTOR_ONE, .dst_rgb = VK_BLEND_FACTOR_ZERO, .op_rgb = VK_BLEND_OP_ADD,
        .src_alpha = VK_BLEND_FACTOR_ONE, .dst_alpha = VK_BLEND_FACTOR_ZERO, .op_alpha = VK_BLEND_OP_ADD };
    if (!noWrite && a8) {
        if (ca.writeMask & MTLColorWriteMaskAlpha) b->write_mask |= VK_COLOR_COMPONENT_R_BIT;
    } else if (!noWrite) {
        if (ca.writeMask & MTLColorWriteMaskRed) b->write_mask |= VK_COLOR_COMPONENT_R_BIT;
        if (ca.writeMask & MTLColorWriteMaskGreen) b->write_mask |= VK_COLOR_COMPONENT_G_BIT;
        if (ca.writeMask & MTLColorWriteMaskBlue) b->write_mask |= VK_COLOR_COMPONENT_B_BIT;
        if (ca.writeMask & MTLColorWriteMaskAlpha) b->write_mask |= VK_COLOR_COMPONENT_A_BIT;
    }
    if (b->enabled && (nvmtl_blend_factor(ca.sourceRGBBlendFactor, &b->src_rgb) ||
        nvmtl_blend_factor(ca.destinationRGBBlendFactor, &b->dst_rgb) || nvmtl_blend_op(ca.rgbBlendOperation, &b->op_rgb) ||
        nvmtl_blend_factor(ca.sourceAlphaBlendFactor, &b->src_alpha) || nvmtl_blend_factor(ca.destinationAlphaBlendFactor, &b->dst_alpha) ||
        nvmtl_blend_op(ca.alphaBlendOperation, &b->op_alpha)))
        return -1;
    return 0;
}
static NVMTLFunction *nvmtl_empty_fragment(void) {
    static NVMTLFunction *fn; static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const uint32_t w[] = { 0x07230203, 0x00010000, 0, 5, 0,
            0x00020011, 1, 0x0003000E, 0, 1,
            0x0005000F, 4, 1, 0x6E69616D, 0, 0x00030010, 1, 7,
            0x00020013, 2, 0x00030021, 3, 2,
            0x00050036, 2, 1, 0, 3, 0x000200F8, 4, 0x000100FD, 0x00010038 };
        NVMTLFunction *f = [NVMTLFunction new];
        f->_spirv = [NSData dataWithBytes:w length:sizeof w]; f->_fname = @"(no fragment function)"; f->_stage = @"fragment";
        fn = f;
    });
    return fn;
}
MTLRenderPipelineDescriptor *nvmtl_gl_rewrite_descriptor(MTLRenderPipelineDescriptor *d, NSError **err);
NSData *nvmtl_translate_samplers(NVMTLFunction *fn, NSDictionary *states, uint32_t a8, NSString **err);
void nvmtl_gl_tag_reflection(id refl, MTLRenderPipelineDescriptor *d);
static NSString *nvmtl_strict_render_pipeline_why(MTLRenderPipelineDescriptor *d) {
    if (!d)
        return @"strict AIR mode: render pipeline refused - nil descriptor (no legacy SPIR-V/translator fallback)";
    id<MTLFunction> sv = d.vertexFunction, sf = d.fragmentFunction;
    if ((sv && [sv isKindOfClass:[NVMTLFunction class]] &&
         nvmtl_air_is_nvsc_blob(((NVMTLFunction *)sv)->_spirv)) ||
        (sf && [sf isKindOfClass:[NVMTLFunction class]] &&
         nvmtl_air_is_nvsc_blob(((NVMTLFunction *)sf)->_spirv)))
        return @"strict AIR compiled to native NIR/ACO (NVSC); render pipeline state bootstrap is not wired to consume a native-only result (no legacy SPIR-V/translator fallback)";
    return @"strict AIR mode: render pipeline refused - functions have no native NIR/ACO result (no legacy SPIR-V/translator fallback)";
}
static NSString *nvmtl_strict_compute_pipeline_why(id<MTLFunction> fn) {
    if (fn && [(id)fn isKindOfClass:[NVMTLFunction class]] &&
        nvmtl_air_is_nvsc_blob(((NVMTLFunction *)fn)->_spirv))
        return @"strict AIR compiled to native NIR/ACO (NVSC); compute pipeline state bootstrap is not wired to consume a native-only result (no legacy SPIR-V/translator fallback)";
    return @"strict AIR mode: compute pipeline refused - function has no native NIR/ACO result (no legacy SPIR-V/translator fallback)";
}
static int nvmtl_strict_linked_nonempty(MTLLinkedFunctions *lf) {
    if (!lf) return 0;
    NSUInteger n = lf.functions.count + lf.binaryFunctions.count + lf.groups.count;
    if ([lf respondsToSelector:@selector(privateFunctions)]) {
        id pfo = [lf valueForKey:@"privateFunctions"];
        if ([pfo isKindOfClass:[NSArray class]]) n += ((NSArray *)pfo).count;
    }
    return n != 0u;
}
static BOOL nvmtl_strict_vertex_layout(MTLVertexDescriptor *vd, uint32_t inputs, NVMTLRenderPipelineState *ps) {
    if (inputs > NVMTL_AIR_RENDER_MAX_ATTRIBUTES) return NO;
    if (!vd) return inputs == 0u;
    uint32_t mask = 0u;
    for (NSUInteger i = 0; i < 31u; i++) {
        MTLVertexAttributeDescriptor *attr = vd.attributes[i];
        if (attr.format == MTLVertexFormatInvalid) continue;
        if (!inputs || i >= NVMTL_AIR_RENDER_MAX_ATTRIBUTES ||
            attr.bufferIndex >= NVMTL_AIR_RENDER_MAX_VERTEX_SLOTS ||
            attr.format > UINT32_MAX || attr.offset > UINT32_MAX) return NO;
        MTLVertexBufferLayoutDescriptor *layout = vd.layouts[attr.bufferIndex];
        if (!layout || layout.stride > UINT32_MAX || layout.stepRate > UINT32_MAX ||
            layout.stepFunction > UINT32_MAX) return NO;
        const nvmtl_air_render_attribute_layout_t captured = {
            (uint32_t)attr.bufferIndex, (uint32_t)attr.offset, (uint32_t)layout.stride,
            (uint32_t)attr.format, (uint32_t)layout.stepFunction, (uint32_t)layout.stepRate,
        };
        if (!nvmtl_air_render_attribute_layout_valid(&captured)) return NO;
        ps->_strictAttributes[i] = captured;
        mask |= 1u << i;
    }
    const uint32_t required = (1u << inputs) - 1u;
    if ((mask & required) != required) return NO;
    ps->_strictAttributeMask = mask;
    return YES;
}
static id<MTLRenderPipelineState> nvmtl_strict_new_render_pipeline(MTLRenderPipelineDescriptor *d, NSError **err) {
    if (!d) return nvmtl_fail(err, nvmtl_strict_render_pipeline_why(d));
    if (d.binaryArchives.count > 0)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - binary archives are not supported (no legacy SPIR-V/translator fallback)");
    if (nvmtl_strict_linked_nonempty(d.vertexLinkedFunctions) ||
        nvmtl_strict_linked_nonempty(d.fragmentLinkedFunctions))
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - linked/private/binary functions are not supported (no legacy translator fallback)");
    if ([d respondsToSelector:@selector(supportIndirectCommandBuffers)] && d.supportIndirectCommandBuffers)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - indirect command buffers are not supported (no legacy fallback)");
    NSUInteger vac = [d respondsToSelector:@selector(maxVertexAmplificationCount)] ? d.maxVertexAmplificationCount : 1u;
    if (vac > 1u)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - vertex amplification is not supported");
    id<MTLFunction> vfn = d.vertexFunction, ffn = d.fragmentFunction;
    if (!vfn || !ffn)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - vertex and fragment functions are required (no legacy SPIR-V/translator fallback)");
    if (![(id)vfn isKindOfClass:[NVMTLFunction class]] || ![(id)ffn isKindOfClass:[NVMTLFunction class]])
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - functions are not native NVMTL functions");
    NVMTLFunction *vf = (NVMTLFunction *)vfn, *ff = (NVMTLFunction *)ffn;
    if (vf.functionType != MTLFunctionTypeVertex || ff.functionType != MTLFunctionTypeFragment)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - vertex/fragment function stages disagree with the descriptor");
    if (!vf->_spirv || !nvmtl_air_is_nvsc_blob(vf->_spirv) ||
        !ff->_spirv || !nvmtl_air_is_nvsc_blob(ff->_spirv))
        return nvmtl_fail(err, nvmtl_strict_render_pipeline_why(d));
    const NSUInteger rsc = [d respondsToSelector:@selector(rasterSampleCount)] ? d.rasterSampleCount : d.sampleCount;
    if (rsc != 1u)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - only single-sample pipelines are supported");
    if (d.depthAttachmentPixelFormat != MTLPixelFormatInvalid || d.stencilAttachmentPixelFormat != MTLPixelFormatInvalid)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - depth/stencil attachments are not supported");
    if (d.alphaToCoverageEnabled || d.alphaToOneEnabled || !d.rasterizationEnabled)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - alpha-to-coverage/alpha-to-one/disabled rasterization are not supported");
    uint32_t targetMask = 0u;
    uint32_t formats[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    nvmtl_air_render_color_state_t colors[NVMTL_AIR_RENDER_MAX_TARGETS] = {0};
    for (uint32_t i = 0u; i < NVMTL_AIR_RENDER_MAX_TARGETS; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (ca.pixelFormat == MTLPixelFormatInvalid) continue;
        if (!nvmtl_air_render_target_bpp(ca.pixelFormat))
            return nvmtl_fail(err, [NSString stringWithFormat:
                @"strict AIR mode: render pipeline refused - unsupported color attachment pixelFormat=%lu at index %u",
                (unsigned long)ca.pixelFormat, i]);
        if (ca.writeMask > MTLColorWriteMaskAll ||
            nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask((uint32_t)ca.writeMask, &colors[i].target_mask) != 0)
            return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - invalid color write mask");
        const nvmtl_g2_blend_state_t blend = {
            .enabled = ca.blendingEnabled ? 1 : 0,
            .src_rgb = (uint32_t)ca.sourceRGBBlendFactor, .dst_rgb = (uint32_t)ca.destinationRGBBlendFactor,
            .rgb_op = (uint32_t)ca.rgbBlendOperation,
            .src_alpha = (uint32_t)ca.sourceAlphaBlendFactor, .dst_alpha = (uint32_t)ca.destinationAlphaBlendFactor,
            .alpha_op = (uint32_t)ca.alphaBlendOperation,
        };
        if (ca.rgbBlendOperation > MTLBlendOperationMax || ca.alphaBlendOperation > MTLBlendOperationMax ||
            ca.sourceRGBBlendFactor > MTLBlendFactorOneMinusBlendAlpha ||
            ca.destinationRGBBlendFactor > MTLBlendFactorOneMinusBlendAlpha ||
            ca.sourceAlphaBlendFactor > MTLBlendFactorOneMinusBlendAlpha ||
            ca.destinationAlphaBlendFactor > MTLBlendFactorOneMinusBlendAlpha ||
            nvmtl_g2_encode_blend_state(&blend, &colors[i].blend_control, &colors[i].blend_opt) != NVMTL_G2_OK)
            return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - invalid or unsupported blend operation or factor");
        formats[i] = (uint32_t)ca.pixelFormat;
        targetMask |= 1u << i;
    }
    if (!targetMask)
        return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - unsupported color attachment pixelFormat=0");
    nvmtl_air_render_pipeline_t *sp = NULL;
    char perr[256] = {0};
    const uint8_t *fragment = ff->_spirv.bytes;
    const size_t fragmentLength = ff->_spirv.length;
    const BOOL legacyColor = targetMask == 1u && fragmentLength >= NVMTL_AIR_NVSC_OFF_VERSION + 4u &&
        nvmtl_air_nvsc_le32(fragment + NVMTL_AIR_NVSC_OFF_VERSION) == NVMTL_AIR_NVSC_VERSION;
    const int prc = legacyColor
        ? nvmtl_air_render_pipeline_create_with_color(vf->_spirv.bytes, vf->_spirv.length,
            fragment, fragmentLength, colors, &sp, perr, sizeof perr)
        : nvmtl_air_render_pipeline_create_with_targets(vf->_spirv.bytes, vf->_spirv.length,
            fragment, fragmentLength, targetMask, formats, colors, &sp, perr, sizeof perr);
    if (prc != NVMTL_AIR_RENDER_OK)
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"strict AIR render pipeline refused: %s (no legacy SPIR-V/translator fallback)",
            perr[0] ? perr : nvmtl_air_render_status_str(prc)]);
    NVMTLRenderPipelineState *ps = [NVMTLRenderPipelineState new];
    ps->_strictPipeline = sp;
    nvmtl_air_render_pipeline_info_t info;
    if (nvmtl_air_render_pipeline_info(sp, &info) != NVMTL_AIR_RENDER_OK)
        return nvmtl_fail(err, @"strict AIR render pipeline reflection unavailable");
    if (!nvmtl_strict_vertex_layout(d.vertexDescriptor, info.vs.num_inputs, ps)) {
        if (!info.vs.num_inputs)
            return nvmtl_fail(err, @"strict AIR mode: render pipeline refused - vertex input attributes are not supported by the guarded vertex-buffer/constant VS subset");
        return nvmtl_fail(err, @"strict AIR render pipeline refused: unsupported or missing vertex descriptor layout");
    }
    ps->_strictUsesCapturedDraw = info.vs.scalable_vs || info.vs.num_inputs != 0u || info.ps.is_compositor ||
        (info.vs.n_buffers == NVMTL_AIR_RENDER_DIRECT_VS_BUFFERS &&
         (info.has_fragment_buffer || info.ps.sample_mode));
    ps->_strictSubmitPipeline = NULL;
    NVMTLDevice *nativeDevice = (NVMTLDevice *)gNVMTLMainDevice;
    if (!ps->_strictUsesCapturedDraw && nativeDevice && nativeDevice->_strictNativeCtx) {
        nvmtl_submit_queue *submitQueue = NULL;
        nvmtl_native_cmdsched_config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.ring_slot_count = 8u; cfg.max_ib_dwords = 4096u; cfg.max_pinned_bos = 32u;
        cfg.retire_depth = 8u; cfg.hang_timeout_threshold = 2u; cfg.default_timeout_ns = 1000000000ull;
        if (nvmtl_submit_queue_create(nativeDevice->_strictNativeCtx, &cfg, &submitQueue) == (nvmtl_native_status)0) {
            nvmtl_submit_render_pipeline_desc rd = {
                .vertex_air_ir = vf->_air.UTF8String, .fragment_air_ir = ff->_air.UTF8String,
                .color_format = formats[0], .depth_format = 0u, .descriptor_supported = 1u
            };
            char se[256]; se[0] = 0;
            (void)nvmtl_submit_render_pipeline_compile(submitQueue, &rd, &ps->_strictSubmitPipeline, se, sizeof se);
            nvmtl_submit_queue_destroy(submitQueue);
            if (!ps->_strictSubmitPipeline && se[0]) nvlog("strict native render ISA compile unavailable: %s", se);
        }
    }
    ps->_strictOnly = YES;
    ps->_descriptor = [d copy];
    ps->_vname = vf->_fname;
    ps->_fname = ff->_fname;
    ps->_blend = [NSString stringWithFormat:@"strict color attachments 0x%x", targetMask];
    nvlog("newRenderPipelineStateWithDescriptor: %s / %s -> %p (strict native NVSC graphics pipeline)",
          vf->_fname.UTF8String, ff->_fname.UTF8String, (__bridge void *)ps);
    return ps;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = nil;
    if (nvmtl_air_native_only())
        return nvmtl_strict_new_render_pipeline(d, err);
    // Work on a copy: some descriptor getters (vertexLinkedFunctions, ...) create their object on first read, and the
    // caller's descriptor then no longer equals a fresh one. Apple's GL keys its built-in (blit) pipelines by the
    // descriptor it passed here, so every blit missed and built a new pipeline.
    d = [d copy];
    d = nvmtl_gl_rewrite_descriptor(d, err); if (!d) return nil;
    /* Vertex amplification: the render encoder does not implement
     * setVertexAmplificationCount:viewMappings:, so the device answers
     * supportsVertexAmplificationCount: NO for every count but 1 (the
     * identity path). Refuse a descriptor asking for more here with a
     * readable error instead of silently building the single-view pipeline
     * that would draw once and misrender. */
    {
        NSUInteger vac = [d respondsToSelector:@selector(maxVertexAmplificationCount)] ? d.maxVertexAmplificationCount : 1;
        if (vac > 1)
            return nvmtl_fail(err, [NSString stringWithFormat:
                @"pipeline: REFUSED - maxVertexAmplificationCount %lu is not supported: the render encoder does not carry "
                "setVertexAmplificationCount:viewMappings: view mappings (supportsVertexAmplificationCount: answers NO for %lu)",
                (unsigned long)vac, (unsigned long)vac]);
    }
    if (nvmtl_vk_init()) return nvmtl_fail(err, @"pipeline: Vulkan is not up in this process");
    id<MTLFunction> vfn = d.vertexFunction, ffn = d.fragmentFunction;
    if (!vfn) return nvmtl_fail(err, @"pipeline: descriptor is missing a vertex function");
    int noFrag = ffn == nil;
    if (noFrag) ffn = nvmtl_empty_fragment();
    if (![(id)vfn isKindOfClass:[NVMTLFunction class]] || ![(id)ffn isKindOfClass:[NVMTLFunction class]])
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"pipeline: REFUSED - these functions are not ours: vertex %s, fragment %s "
             "(from a library entry point this driver does not implement)",
            object_getClassName(vfn), object_getClassName(ffn)]);
    NVMTLFunction *vf = (NVMTLFunction *)vfn, *ff = (NVMTLFunction *)ffn;
    { NSError *le = nil;
      id<MTLFunction> lv = nvmtl_link_stage(vfn, d.vertexLinkedFunctions, d.vertexPreloadedLibraries, &le);
      id<MTLFunction> lfr = lv ? (noFrag ? ffn : nvmtl_link_stage(ffn, d.fragmentLinkedFunctions, d.fragmentPreloadedLibraries, &le)) : nil;
      if (!lv || !lfr) { if (err) *err = le; return nil; }
      vf = (NVMTLFunction *)lv; ff = (NVMTLFunction *)lfr; }
    id samplePayload = nvmtl_function_reflection(ff)[@"fragment_sample_positions"];
    if (samplePayload && samplePayload != [NSNull null] && !nvmtl_sample_payload_abi(samplePayload))
        return nvmtl_fail(err, @"pipeline: fragment sample-position payload ABI mismatch");
    if ([samplePayload isKindOfClass:[NSDictionary class]] && !nvmtl_vk_sample_positions_backend())
        return nvmtl_fail(err, @"pipeline: fragment sample positions require the checked NVIDIA runtime payload contract");
    NVMTLRenderPipelineState *ps = [NVMTLRenderPipelineState new];
    nvk_rt rt; memset(&rt, 0, sizeof rt); uint32_t a8mask = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (ca.pixelFormat == MTLPixelFormatInvalid) continue;
        uint32_t svk = 0, sbpp = 0; int sa8 = 0;
        if (nvmtl_pixfmt(ca.pixelFormat, &svk, &sbpp, &sa8))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u pixel format %lu not carried by this driver", i, (unsigned long)ca.pixelFormat]);
        if (nvmtl_blend_from(ca, noFrag, sa8, &rt.blend[i]))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u has a blend factor or operation this driver cannot translate (the reason is the preceding \"blend:\" log line)", i]);
        if (sa8) {
            a8mask |= 1u << i;
            if (rt.blend[i].enabled) {   // the red lane is Metal's alpha: blend it with the alpha factors and operation
                rt.blend[i].src_rgb = nvmtl_a8_factor(rt.blend[i].src_alpha); rt.blend[i].dst_rgb = nvmtl_a8_factor(rt.blend[i].dst_alpha);
                rt.blend[i].op_rgb = rt.blend[i].op_alpha; }
        }
        rt.cfmt[i] = svk; rt.ncol = i + 1;
    }
    for (uint32_t i = 0; i < rt.ncol; i++) {
        const nvk_blend_state *b = &rt.blend[i];
        int dual = b->enabled && ((b->src_rgb >= 15 && b->src_rgb <= 18) || (b->dst_rgb >= 15 && b->dst_rgb <= 18) ||
                                  (b->src_alpha >= 15 && b->src_alpha <= 18) || (b->dst_alpha >= 15 && b->dst_alpha <= 18));
        if (!dual) continue;
        if (i != 0) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u uses a dual-source factor; only attachment 0 may (Metal and Vulkan alike)", i]);
        if (!nvmtl_spirv_has_index1(ff->_spirv.bytes, ff->_spirv.length))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: %@ uses a dual-source blend factor and its fragment SPIR-V has no Index 1 output (the translator predates dual-source)", ff->_fname]);
        static int said; if (said++ < 4) nvlog("pipeline: par2 dual-source blending on %s", ff->_fname.UTF8String);
    }
    uint32_t dvk = 0, dasp = 0;
    MTLPixelFormat dpf = d.depthAttachmentPixelFormat != MTLPixelFormatInvalid ? d.depthAttachmentPixelFormat : d.stencilAttachmentPixelFormat;
    if (dpf != MTLPixelFormatInvalid && nvmtl_depthfmt(dpf, &dvk, &dasp)) return nvmtl_fail(err, @"pipeline: depth/stencil attachment pixel format not carried by this driver");
    rt.dfmt = dvk; rt.discard = d.rasterizationEnabled ? 0u : 1u;
    rt.a2c = d.alphaToCoverageEnabled ? 1u : 0u; rt.a2one = d.alphaToOneEnabled ? 1u : 0u;
    nvk_blend_state blend = rt.blend[0]; uint32_t cvk = rt.cfmt[0];
    ps->_vname = vf->_fname; ps->_fname = ff->_fname;
    ps->_blend = [NSString stringWithFormat:@"%u rgb(%u,%u,op %u) a(%u,%u,op %u) mask %x fmt %u", blend.enabled, blend.src_rgb, blend.dst_rgb,
        blend.op_rgb, blend.src_alpha, blend.dst_alpha, blend.op_alpha, blend.write_mask, (unsigned)cvk];
    if (blend.enabled || blend.write_mask != 0xf) nvlog("pipeline: blend %u rgb(%u,%u,op %u) alpha(%u,%u,op %u) vkmask %x", blend.enabled,
        blend.src_rgb, blend.dst_rgb, blend.op_rgb, blend.src_alpha, blend.dst_alpha, blend.op_alpha, blend.write_mask);
    for (uint32_t i = 0; i < rt.ncol; i++)
        if (rt.cfmt[i]) nvlog("pipeline: rt slot %u/%u cfmt %u blend %u rgb(%u,%u,op %u) alpha(%u,%u,op %u) vkmask %x%s",
            i, rt.ncol, rt.cfmt[i], rt.blend[i].enabled, rt.blend[i].src_rgb, rt.blend[i].dst_rgb, rt.blend[i].op_rgb,
            rt.blend[i].src_alpha, rt.blend[i].dst_alpha, rt.blend[i].op_alpha, rt.blend[i].write_mask,
            rt.blend[i].write_mask ? "" : "  <- writes NO colour");
    if (rt.a2c || rt.a2one) nvlog("pipeline: alphaToCoverage %u alphaToOne %u", rt.a2c, rt.a2one);
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin); NSMutableString *vdesc = [NSMutableString string];
    MTLVertexDescriptor *vd = d.vertexDescriptor;
    for (NSUInteger a = 0; vd && a < NVMTL_NVIN; a++) {
        MTLVertexAttributeDescriptor *ad = vd.attributes[a]; if (!ad || ad.format == MTLVertexFormatInvalid) continue;
        NSUInteger bi = ad.bufferIndex; if (bi >= NVMTL_NVIN) return nvmtl_fail(err, @"pipeline: vertex attribute names a buffer index outside [0,31)");
        MTLVertexBufferLayoutDescriptor *ld = vd.layouts[bi];
        vin.attr[vin.nattr].location = (uint32_t)a; vin.attr[vin.nattr].buffer = (uint32_t)bi;
        vin.attr[vin.nattr].mtlfmt = (uint32_t)ad.format; vin.attr[vin.nattr].offset = (uint32_t)ad.offset; vin.nattr++;
        vin.layout[bi].stride = ld.stride == MTLBufferLayoutStrideDynamic ? NVMTL_STRIDE_DYNAMIC : (uint32_t)ld.stride; vin.layout[bi].step = (uint32_t)ld.stepFunction; vin.layout[bi].rate = (uint32_t)ld.stepRate;
        [vdesc appendFormat:@" a%lu=fmt%lu@buf%lu+%lu(stride %lu step %lu/%lu)", (unsigned long)a, (unsigned long)ad.format, (unsigned long)bi,
            (unsigned long)ad.offset, (unsigned long)ld.stride, (unsigned long)ld.stepFunction, (unsigned long)ld.stepRate];
    }
    ps->_vdesc = vdesc; ps->_descriptor = [d copy];
    /* _descriptor keeps the caller's (unlinked) functions; a pixel-sampler variant re-translates from these, the
     * stages the pipeline was actually built from (RenderBox's custom_fn fragments only translate once linked). */
    ps->_linkedVert = vf; ps->_linkedFrag = noFrag ? nil : ff;
    if (!vf->_spirv.length || !ff->_spirv.length)
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"pipeline: REFUSED — %@ is a visible function, not an entry point (vertex %lu B, fragment %lu B)",
            !vf->_spirv.length ? vf->_fname : ff->_fname,
            (unsigned long)vf->_spirv.length, (unsigned long)ff->_spirv.length]);
    NVMTLFunction *ffx = ff;   // the fragment stage as built: an A8-target variant when a colour attachment is A8Unorm
    ps->_a8mask = a8mask;
    if (a8mask && !noFrag) {
        NSString *why = nil; NSData *fa = nvmtl_translate_samplers(ff, nil, a8mask, &why);
        if (!fa) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: A8 target variant of %@ REFUSED: %@", ff->_fname, why ?: @"?"]);
        if (fa != ff->_spirv) {
            ffx = [NVMTLFunction new]; ffx->_spirv = fa; ffx->_fname = ff->_fname; ffx->_stage = ff->_stage; ffx->_fc = ff->_fc;
            ffx->_refl = ff->_refl; ffx->_airNames = ff->_airNames; ffx->_arguments = ff->_arguments; ffx->_embedded = ff->_embedded;
            static _Atomic unsigned na8; if (atomic_fetch_add(&na8, 1) < 8)
                nvlog("pipeline: %s writes alpha into A8 target(s) mask %#x (%lu B variant)", ff->_fname.UTF8String, a8mask, (unsigned long)fa.length);
        }
    }
    uint32_t rsc = (uint32_t)([d respondsToSelector:@selector(rasterSampleCount)] ? d.rasterSampleCount : d.sampleCount); if (!rsc) rsc = 1;
    NSData *flk = nvmtl_varying_link(vf, ffx); const void *fsb = flk ? flk.bytes : ffx->_spirv.bytes; size_t fsl = flk ? flk.length : ffx->_spirv.length;
    uint32_t tpt = 0, tcps = 0; int prc;
    if (nvmtl_spirv_tess_info(vf->_spirv.bytes, vf->_spirv.length, &tpt, &tcps)) {
        if (d.tessellationFactorFormat != MTLTessellationFactorFormatHalf)
            return nvmtl_fail(err, @"tess pipeline: REFUSED - tessellationFactorFormat is not Half");
        NSDictionary *tr = nvmtl_function_reflection(vf)[@"tessellation"]; if (![tr isKindOfClass:[NSDictionary class]]) tr = nil;
        NSNumber *rn = [tr[@"control_point_count"] isKindOfClass:[NSNumber class]] ? tr[@"control_point_count"] : nil;
        NSNumber *ra = [tr[@"amplification_count"] isKindOfClass:[NSNumber class]] ? tr[@"amplification_count"] : nil;
        NSDictionary *ri = [tr[@"instance_id"] isKindOfClass:[NSDictionary class]] ? tr[@"instance_id"] : nil;
        NSNumber *rl = [ri[@"location"] isKindOfClass:[NSNumber class]] ? ri[@"location"] : nil;
        if (ra.unsignedIntValue > 1) return nvmtl_fail(err, @"tess pipeline: REFUSED - vertex amplification with tessellation is not carried");
        uint32_t n = rn.unsignedIntValue ? rn.unsignedIntValue : tcps;
        if (rn.unsignedIntValue && tcps && rn.unsignedIntValue != tcps)
            return nvmtl_fail(err, [NSString stringWithFormat:@"tess pipeline: REFUSED - %@ reflects %u control points and its module reads %u", vf->_fname, rn.unsignedIntValue, tcps]);
        if (!n || n > 32)
            return nvmtl_fail(err, [NSString stringWithFormat:@"tess pipeline: REFUSED - %@ has no fixed control-point count in 1..32 (%u)", vf->_fname, n]);
        if (!tr) nvlog("tess pipeline: %s has no reflection - its instance_id Location is inferred from the interface", vf->_fname.UTF8String ?: "?");
        float mf = (float)d.maxTessellationFactor; if (!(mf <= 64.0f)) mf = 64.0f; if (!(mf >= 1.0f)) mf = 1.0f;
        nvk_tess_desc td = { tpt, n, (uint32_t)d.tessellationPartitionMode, (uint32_t)d.tessellationOutputWindingOrder,
            (uint32_t)d.tessellationFactorStepFunction, d.isTessellationFactorScaleEnabled ? 1u : 0u, (uint32_t)d.tessellationControlPointIndexType,
            mf, rl ? rl.intValue : -1 };
        prc = nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes, vf->_spirv.length, fsb, fsl, &rt, vin.nattr ? &vin : NULL, rsc, &td, &ps->_p);
    } else
        prc = nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes, vf->_spirv.length, fsb, fsl, &rt, vin.nattr ? &vin : NULL, rsc, NULL, &ps->_p);
    if (prc) {
        nvlog("pipeline FAILED: %s / %s — see the vk: line above for the VkResult", vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?");
        return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: vkCreateGraphicsPipelines FAILED (%@ / %@)", vf->_fname, ff->_fname]); }
    nvlog("newRenderPipelineStateWithDescriptor: -> %p (VkPipeline from %lu+%lu B of SPIR-V)",
          (__bridge void *)ps, (unsigned long)vf->_spirv.length, (unsigned long)ff->_spirv.length); nvmtl_render_keep_linked(ps, vf, ff); return ps; }

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    if (nvmtl_air_native_only()) {
        if (r) *r = nil;
        if (o != MTLPipelineOptionNone)
            return nvmtl_fail(err, @"strict AIR mode: render pipeline options are not supported (no legacy SPIR-V/translator fallback)");
        return nvmtl_strict_new_render_pipeline(d, err);
    }
    d = nvmtl_gl_rewrite_descriptor(d, err); if (!d) { if (r) *r = nil; return nil; }
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(d.binaryArchives, nvmtl_archive_key_render(d));
        if (why) { if (r) *r = nil; return nvmtl_fail(err, why); }
    }
    id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:d error:err];
    if (r) *r = ps ? (MTLRenderPipelineReflection *)nvmtl_render_reflection(d) : nil;
    if (r && *r) nvmtl_gl_tag_reflection(*r, d);
    return ps;
}
// Asynchronous pipeline builds share a bounded pool. A serial queue made an app that creates its pipelines up front
// (games, a browser's GPU process) wait for them one after another on one core.
// Width: one less than the physical cores (the performance cores on a CPU with two kinds), 1 to 8, and at most half
// the memory in GB: translating a large kernel alone peaks near 300 MB. NVMTL_PIPELINE_THREADS sets it; 1 is the old
// serial behaviour.
static int nvmtl_sysctl_int(const char *name) {
    int value = 0; size_t size = sizeof value;
    return sysctlbyname(name, &value, &size, NULL, 0) == 0 && size == sizeof value ? value : 0;
}
static NSInteger nvmtl_pipeline_compile_width(void) {
    const char *e = getenv("NVMTL_PIPELINE_THREADS");
    if (e && *e) { const long v = strtol(e, NULL, 10); if (v >= 1 && v <= 64) return v; }
    int cores = nvmtl_sysctl_int("hw.nperflevels") > 1 ? nvmtl_sysctl_int("hw.perflevel0.physicalcpu") : 0;
    if (cores <= 0) cores = nvmtl_sysctl_int("hw.physicalcpu");
    if (cores <= 0) cores = (int)NSProcessInfo.processInfo.activeProcessorCount;
    NSInteger width = cores > 1 ? cores - 1 : 1;
    if (width > 8) width = 8;
    const NSInteger byMemory = (NSInteger)(NSProcessInfo.processInfo.physicalMemory >> 31);
    if (byMemory >= 1 && width > byMemory) width = byMemory;
    return width;
}
static NSOperationQueue *nvmtl_pipeline_compile_queue(void) {
    static NSOperationQueue *queue; static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = [NSOperationQueue new];
        queue.name = @"nvmtl.pipeline.compile";
        queue.qualityOfService = NSQualityOfServiceUserInitiated;   // what the completion handlers run at
        queue.maxConcurrentOperationCount = nvmtl_pipeline_compile_width();
        nvlog("pipeline compile: %ld asynchronous builds at a time", (long)queue.maxConcurrentOperationCount);
    });
    return queue;
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    MTLRenderPipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:snapshot error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    MTLRenderPipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:snapshot options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)err {
    id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn error:err];
    if (r) *r = ps ? (MTLComputePipelineReflection *)nvmtl_compute_reflection(fn) : nil;
    return ps;
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}

static NSString *nvmtl_tg_mismatch(id fn, NSUInteger ask, const char *who) {
    if (!ask || ![(id)fn isKindOfClass:[NVMTLFunction class]]) return nil;
    NSUInteger attr = nvmtl_air_max_tg((NVMTLFunction *)fn);
    if (!attr || attr == ask) return nil;
    return [NSString stringWithFormat:@"Kernel specified max total threads per threadgroup (%lu) must match %s specified max total threads "
            "per threadgroup (%lu) - \"%@\" REFUSED, as both real drivers refuse it", (unsigned long)attr, who, (unsigned long)ask, ((NVMTLFunction *)fn)->_fname];
}
static void nvmtl_log_compute_descriptor(MTLComputePipelineDescriptor *d) {
    if (!d) return;
    MTLLinkedFunctions *lf = d.linkedFunctions;
    unsigned long f = 0, p = 0, b = 0, g = 0;
    if (lf) {
        f = (unsigned long)lf.functions.count;
        b = (unsigned long)lf.binaryFunctions.count;
        g = (unsigned long)lf.groups.count;
        if ([lf respondsToSelector:@selector(privateFunctions)])
            p = (unsigned long)[(NSArray *)[lf valueForKey:@"privateFunctions"] count];
    }
    nvlog("computePipelineDescriptor: \"%s\" linked=%s functions=%lu private=%lu binary=%lu groups=%lu maxTG=%lu multWidth=%d",
          d.computeFunction.name.UTF8String ?: "(nil)", lf ? "YES" : "no", f, p, b, g,
          (unsigned long)d.maxTotalThreadsPerThreadgroup,
          (int)d.threadGroupSizeIsMultipleOfThreadExecutionWidth);
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)err {
    if (nvmtl_air_native_only()) {
        /* Item 323: supported strict compute descriptors create a native NVSC
         * pipeline state that the encoder captures offline; linked functions,
         * binary archives and indirect command buffers stay fail-closed before
         * any legacy linker/Vulkan bootstrap. */
        if (r) *r = nil;
        if (!d) return nvmtl_fail(err, nvmtl_strict_compute_pipeline_why(nil));
        if (d.binaryArchives.count > 0)
            return nvmtl_fail(err, @"strict AIR mode: compute pipeline refused - binary archives are not supported (no legacy SPIR-V/translator fallback)");
        MTLLinkedFunctions *lf = d.linkedFunctions;
        if (lf) {
            NSUInteger lfCount = lf.functions.count + lf.binaryFunctions.count + lf.groups.count;
            if ([lf respondsToSelector:@selector(privateFunctions)]) {
                id pfo = [lf valueForKey:@"privateFunctions"];
                if ([pfo isKindOfClass:[NSArray class]]) lfCount += ((NSArray *)pfo).count;
            }
            if (lfCount) return nvmtl_fail(err, @"strict AIR mode: compute pipeline refused - linked/private/binary functions are not supported (no legacy translator fallback)");
        }
        if (d.supportIndirectCommandBuffers)
            return nvmtl_fail(err, @"strict AIR mode: compute pipeline refused - indirect command buffers are not supported (no legacy fallback)");
        id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:d.computeFunction error:err];
        if (!ps) return nil;
        if ([(id)ps isKindOfClass:[NVMTLComputePipelineState class]]) {
            ((NVMTLComputePipelineState *)ps)->_icb = NO;
            ((NVMTLComputePipelineState *)ps)->_askT = d.maxTotalThreadsPerThreadgroup;
            ((NVMTLComputePipelineState *)ps)->_label = [d.label copy];
        }
        if (r) *r = (MTLComputePipelineReflection *)nvmtl_compute_reflection(d.computeFunction);
        return ps;
    }
    nvmtl_log_compute_descriptor(d);
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(d.binaryArchives, nvmtl_archive_key_compute(d.computeFunction));
        if (why) { if (r) *r = nil; return nvmtl_fail(err, why); }
    }
    NSError *le = nil; id<MTLFunction> kfn = nvmtl_link_kernel(d, &le);
    if (!kfn) { if (err) *err = le; if (r) *r = nil; return nil; }
    NSString *tgWhy = nvmtl_tg_mismatch(kfn, d.maxTotalThreadsPerThreadgroup, "compute pipeline");
    if (tgWhy) { if (r) *r = nil; return nvmtl_fail(err, tgWhy); }
    id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:kfn error:err];
    if ([(id)ps isKindOfClass:[NVMTLComputePipelineState class]]) { ((NVMTLComputePipelineState *)ps)->_icb = d.supportIndirectCommandBuffers;
        ((NVMTLComputePipelineState *)ps)->_askT = d.maxTotalThreadsPerThreadgroup;
        ((NVMTLComputePipelineState *)ps)->_label = [d.label copy]; }
    if (r) *r = ps ? (MTLComputePipelineReflection *)nvmtl_compute_reflection(kfn) : nil;
    return ps;
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    MTLComputePipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> ps = [self newComputePipelineStateWithDescriptor:snapshot options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)err {
    nvlog("cpdesc: withDescriptor:error: -> options route");
    return [self newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:err];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    MTLComputePipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLComputePipelineState> ps = [self newComputePipelineStateWithDescriptor:snapshot options:MTLPipelineOptionNone reflection:nil error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)lib error:(NSError **)err { return nvmtl_new_dylib(lib, err); }
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)err { return nvmtl_new_dylib_url(url, err); }
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)err { return nvmtl_new_binary_archive(d, err); }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)d {
    const char *why = NULL; uint32_t vkf = 0, bpp = 0; int a8 = 0; MTLPixelFormat f = d ? d.pixelFormat : MTLPixelFormatInvalid;
    if (!d) why = "no descriptor";
    else if (d.textureType != MTLTextureType2D) why = "not a 2D texture";
    else if (d.mipmapLevelCount != 1) why = "mipmapped";
    else if (d.sampleCount > 1 || d.arrayLength != 1 || d.depth != 1) why = "multisampled, arrayed or deep";
    else if (!d.width || !d.height || d.width > 16384 || d.height > 16384) why = "size out of range";
    else if (f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float || f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8
             || f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatX32_Stencil8 || f == MTLPixelFormatX24_Stencil8) why = "a depth/stencil format";
    else if (f >= 130 && f < 250) why = "a block-compressed or subsampled format";
    else if (nvmtl_pixfmt(f, &vkf, &bpp, &a8) || !bpp) why = "a pixel format this driver cannot make";
    if (why) {
        nvlog("copyIOSurfaceSharedTextureProperties: fmt %lu %lux%lu type %lu mips %lu -> nil (%s; apps3)", (unsigned long)f,
              (unsigned long)(d ? d.width : 0), (unsigned long)(d ? d.height : 0), (unsigned long)(d ? d.textureType : 0), (unsigned long)(d ? d.mipmapLevelCount : 0), why);
        return nil; }
    size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)d.width * bpp);
    size_t alloc = IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * (size_t)d.height);
    NSMutableDictionary *p = [@{ (__bridge NSString *)kIOSurfaceWidth: @(d.width), (__bridge NSString *)kIOSurfaceHeight: @(d.height),
                                 (__bridge NSString *)kIOSurfaceBytesPerElement: @(bpp), (__bridge NSString *)kIOSurfaceBytesPerRow: @(row),
                                 (__bridge NSString *)kIOSurfaceAllocSize: @(alloc) } mutableCopy];
    nvlog("copyIOSurfaceSharedTextureProperties: fmt %lu %lux%lu -> %zu B/row, %zu B (apps1)", (unsigned long)f, (unsigned long)d.width, (unsigned long)d.height, row, alloc);
    return p;
}
- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)h {
    id<MTLTexture> t = [super newSharedTextureWithHandle:h];
    BOOL ours = [(id)t isKindOfClass:[NVMTLTexture class]];
    if (ours) ((NVMTLTexture *)t)->_shareable = YES;
    nvlog("newSharedTextureWithHandle: %p -> %p%s", (__bridge void *)h, (__bridge void *)t, !t ? " (nil)" : ours ? " shareable" : " NOT ours - left as it is");
    return t;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)h {
    nvlog("newSharedEventWithHandle: %p -> nil (cross-process shared events are not built; apps3)", (__bridge void *)h);
    return nil;
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)dd {
    NVMTLDepthStencilState *s = [NVMTLDepthStencilState new];
    s->_label = [dd.label copy];
    s->_write = dd.isDepthWriteEnabled ? 1 : 0;
    s->_compare = (int)dd.depthCompareFunction;
    MTLStencilDescriptor *sd[2] = { dd.frontFaceStencil, dd.backFaceStencil }; uint32_t *o[2] = { s->_sf, s->_sb };
    for (int f = 0; f < 2; f++) {
        MTLStencilDescriptor *x = sd[f];
        o[f][0] = x ? (uint32_t)x.stencilCompareFunction : 7u;   o[f][1] = x ? (uint32_t)x.stencilFailureOperation : 0u;
        o[f][2] = x ? (uint32_t)x.depthFailureOperation : 0u;    o[f][3] = x ? (uint32_t)x.depthStencilPassOperation : 0u;
        o[f][4] = x ? (uint32_t)(x.readMask & 0xffu) : 0xffu;   o[f][5] = x ? (uint32_t)(x.writeMask & 0xffu) : 0xffu;
        if (o[f][0] != 7u || o[f][1] || o[f][2] || o[f][3]) s->_stencil = 1;
    }
    nvlog("newDepthStencilStateWithDescriptor: -> %p (write %d, compare %d, stencil %d f{%u %u %u %u %x %x} b{%u %u %u %u %x %x})",
          (__bridge void *)s, s->_write, s->_compare, s->_stencil, s->_sf[0], s->_sf[1], s->_sf[2], s->_sf[3], s->_sf[4], s->_sf[5],
          s->_sb[0], s->_sb[1], s->_sb[2], s->_sb[3], s->_sb[4], s->_sb[5]);
    return s; }

static NVMTLWsSamplerCacheHolder *nvmtl_ws_sampler_holder(void) {
    static NVMTLWsSamplerCacheHolder *holder;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ holder = [NVMTLWsSamplerCacheHolder new]; });
    return holder;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)sd {
    if (nvmtl_air_native_only()) {
        if (!sd) return nil;
        static const nvmtl_g1_wrap wraps[] = {
            [MTLSamplerAddressModeClampToEdge] = NVMTL_G1_WRAP_CLAMP_TO_EDGE,
            [MTLSamplerAddressModeMirrorClampToEdge] = NVMTL_G1_WRAP_MIRROR_CLAMP_TO_EDGE,
            [MTLSamplerAddressModeRepeat] = NVMTL_G1_WRAP_REPEAT,
            [MTLSamplerAddressModeMirrorRepeat] = NVMTL_G1_WRAP_MIRROR_REPEAT,
            [MTLSamplerAddressModeClampToZero] = NVMTL_G1_WRAP_CLAMP_TO_ZERO,
            [MTLSamplerAddressModeClampToBorderColor] = NVMTL_G1_WRAP_CLAMP_TO_BORDER,
        };
        const MTLSamplerAddressMode u = sd.sAddressMode, v = sd.tAddressMode, w = sd.rAddressMode;
        const MTLSamplerMinMagFilter min = sd.minFilter, mag = sd.magFilter;
        const MTLSamplerMipFilter mip = sd.mipFilter;
        const MTLCompareFunction compare = sd.compareFunction;
        const NSUInteger aniso = sd.maxAnisotropy;
        const MTLSamplerBorderColor border = sd.borderColor;
        if (u >= sizeof wraps / sizeof wraps[0] || v >= sizeof wraps / sizeof wraps[0] ||
            w >= sizeof wraps / sizeof wraps[0] || min > MTLSamplerMinMagFilterLinear ||
            mag > MTLSamplerMinMagFilterLinear || mip > MTLSamplerMipFilterLinear ||
            compare > MTLCompareFunctionAlways || aniso < 1u || aniso > 16u ||
            border > MTLSamplerBorderColorOpaqueWhite)
            return nil;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (@available(macOS 26.0, *)) {
            if (sd.reductionMode != MTLSamplerReductionModeWeightedAverage || sd.lodBias != 0.0f)
                return nil;
        }
#endif
        const nvmtl_g1_sampler_desc native = {
            .min_filter = min == MTLSamplerMinMagFilterLinear ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST,
            .mag_filter = mag == MTLSamplerMinMagFilterLinear ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST,
            .address_u = wraps[u], .address_v = wraps[v], .address_w = wraps[w],
            .mip_filter = (uint32_t)mip, .max_anisotropy = (uint32_t)aniso,
            .compare_enable = compare != MTLCompareFunctionNever, .compare_function = (uint32_t)compare,
            .unnormalized_coords = !sd.normalizedCoordinates, .border_color = (uint32_t)border,
            .min_lod = sd.lodMinClamp, .max_lod = sd.lodMaxClamp,
        };
        uint32_t words[4];
        if (nvmtl_g1_exec_encode_sampler_desc(&native, words) != NVMTL_G1_EXEC_OK)
            return nil;
        NVMTLSamplerState *s = [NVMTLSamplerState new];
        s->_strictSampler = YES;
        s->_strictSamplerDesc = native;
        s->_label = [sd.label copy];
        return s;
    }
    if (nvmtl_vk_init()) return nil;
    // WindowServer: every sampler filters linearly. Liquid Glass came out in 4-pixel blocks - its quarter-resolution
    // backdrop reached the panel through a nearest sampler in CoreAnimation's fixed_frag_lpf_cpf (the uber shader reads
    // its textures through the bindless heap; which binding goes wrong is not pinned down yet). For the compositor's
    // 1:1 copies linear and nearest sample the same texel centres (menu text compared pixel for pixel), and scaled
    // content (glass, Mission Control) comes out smooth as on Apple's GPUs. Apps keep nearest (pixel art).
    // NVMTL_WS_NEAREST=1 keeps WindowServer's own filters; NVMTL_FORCE_LINEAR_DYN=1 forces linear in any process.
    static int forceLinear = -1, noContract = -1;
    if (forceLinear < 0) { const char *me = getprogname();
        forceLinear = getenv("NVMTL_FORCE_LINEAR_DYN") || (me && !strcmp(me, "WindowServer") && !getenv("NVMTL_WS_NEAREST"));
        if (forceLinear) nvlog("samplers: nearest filters made linear in %s (compositor; NVMTL_WS_NEAREST=1 keeps them)", me ?: "?"); }
    if (noContract < 0) noContract = getenv("NVMTL_NO_SAMPLER_CONTRACT") != NULL;

    /* Snapshot descriptor properties once to avoid 15+ duplicate objc_msgSend calls and [sd copy]. */
    NSUInteger minF = (NSUInteger)sd.minFilter;
    NSUInteger magF = (NSUInteger)sd.magFilter;
    if (forceLinear) {
        minF = (NSUInteger)MTLSamplerMinMagFilterLinear;
        magF = (NSUInteger)MTLSamplerMinMagFilterLinear;
    }
    const NSUInteger mipF = (NSUInteger)sd.mipFilter;
    const NSUInteger addrS = (NSUInteger)sd.sAddressMode;
    const NSUInteger addrT = (NSUInteger)sd.tAddressMode;
    const NSUInteger addrR = (NSUInteger)sd.rAddressMode;
    const NSUInteger cmpFn = (NSUInteger)sd.compareFunction;
    const NSUInteger maxAniso = sd.maxAnisotropy;
    const NSUInteger borderCol = (NSUInteger)sd.borderColor;
    const float lodMin = sd.lodMinClamp;
    const float lodMax = sd.lodMaxClamp;
    const BOOL norm = sd.normalizedCoordinates;
    NSString *sdLabel = sd.label;

    const int useFastCache = nvmtl_ws_hotpath_enabled() && norm && !sdLabel.length;
    nvmtl_ws_sampler_key sk;
    memset(&sk, 0, sizeof sk);
    NVMTLWsSamplerCacheHolder *scHolder = nil;
    if (useFastCache) {
        sk.min_filter = (uint32_t)minF;
        sk.mag_filter = (uint32_t)magF;
        sk.mip_filter = (uint32_t)mipF;
        sk.address_s = (uint32_t)addrS;
        sk.address_t = (uint32_t)addrT;
        sk.address_r = (uint32_t)addrR;
        sk.compare_function = (uint32_t)cmpFn;
        sk.max_anisotropy = (uint32_t)maxAniso;
        sk.border_color = (uint32_t)borderCol;
        sk.lod_min_bits = nvmtl_ws_float_bits(lodMin);
        sk.lod_max_bits = nvmtl_ws_float_bits(lodMax);
        sk.flags = (norm ? 1u : 0u) | (noContract ? 2u : 0u);
        scHolder = nvmtl_ws_sampler_holder();
        uint32_t slot = 0u;
        uint64_t gen = 0ull;
        if (nvmtl_ws_sampler_cache_lookup(&scHolder->_cache, &sk, &slot, &gen)) {
            os_unfair_lock_lock(&scHolder->_slotLock);
            NVMTLSamplerState *cached = (scHolder->_slotGen[slot] == gen) ? scHolder->_slots[slot] : nil;
            os_unfair_lock_unlock(&scHolder->_slotLock);
            if (cached) return cached;
        }
    }

    NVMTLSamplerState *s = [NVMTLSamplerState new];
    s->_label = [sdLabel copy];
    if (!norm) {
        NSArray *addresses=@[@"ClampToEdge",@"MirrorClampToEdge",@"Repeat",@"MirroredRepeat",@"ClampToZero",@"ClampToBorder"];
        NSArray *compare=@[@"None",@"Less",@"Equal",@"LessEqual",@"Greater",@"NotEqual",@"GreaterEqual",@"Always"];
        if(addrS>=addresses.count || addrT>=addresses.count || addrR>=addresses.count || cmpFn>=compare.count) return nil;
        s->_pixelState=@{@"min_filter":minF==MTLSamplerMinMagFilterLinear?@"Linear":@"Nearest",
            @"mag_filter":magF==MTLSamplerMinMagFilterLinear?@"Linear":@"Nearest",
            @"mip_filter":(@[@"None",@"Nearest",@"Linear"])[MIN(mipF,2u)],
            @"address_mode_s":addresses[addrS],@"address_mode_t":addresses[addrT],@"address_mode_r":addresses[addrR],
            @"coordinates":@"Pixel",@"compare_function":compare[cmpFn],@"max_anisotropy":@(maxAniso),
            @"lod_min_clamp":@(lodMin),@"lod_max_clamp":@(lodMax),
            @"border_color":(@[@"TransparentBlack",@"OpaqueBlack",@"OpaqueWhite"])[MIN(borderCol,2u)],
            @"reduction":@"WeightedAverage",@"lod_bias":@0};
        nvlog("pixel sampler: %s",s->_pixelState.description.UTF8String);
    }
    int linear = (minF == MTLSamplerMinMagFilterLinear || magF == MTLSamplerMinMagFilterLinear);
    int repeat = (addrS == MTLSamplerAddressModeRepeat);
    int failed;
    if (norm && !noContract) {
        if (minF > 1 || magF > 1 || mipF > 2 ||
            addrS > 5 || addrT > 5 || addrR > 5 ||
            cmpFn > 7 || borderCol > 2 || maxAniso < 1 || maxAniso > 16) return nil;
        nvmtl_sampler_desc request = { .min_filter = (uint32_t)minF, .mag_filter = (uint32_t)magF,
            .mip_filter = (uint32_t)mipF, .address_s = (uint32_t)addrS, .address_t = (uint32_t)addrT,
            .address_r = (uint32_t)addrR, .compare_function = (uint32_t)cmpFn,
            .max_anisotropy = (uint32_t)maxAniso, .border_color = (uint32_t)borderCol,
            .lod_min = lodMin, .lod_max = lodMax };
        failed = nvmtl_vk_sampler_create_desc(&request, &s->_s);
    } else
        failed = nvmtl_vk_sampler_create(linear, repeat, &s->_s);
    if (failed) { nvlog("newSamplerStateWithDescriptor: FAILED"); return nil; }
    if (useFastCache && scHolder) {
        uint32_t slot = 0u;
        uint64_t gen = 0ull;
        if (nvmtl_ws_sampler_cache_insert(&scHolder->_cache, &sk, &slot, &gen, NULL)) {
            os_unfair_lock_lock(&scHolder->_slotLock);
            if (gen >= scHolder->_slotGen[slot]) {
                scHolder->_slots[slot] = s;
                scHolder->_slotGen[slot] = gen;
            }
            os_unfair_lock_unlock(&scHolder->_slotLock);
        }
    }
    nvlog("newSamplerStateWithDescriptor: -> %p vk %p (%s, %s) min %lu mag %lu mip %lu lod %.2f..%.2f norm %d addr %lu/%lu aniso %lu label %s",
          (__bridge void *)s, s->_s.s, linear ? "linear" : "nearest", repeat ? "repeat" : "clamp", (unsigned long)minF, (unsigned long)magF,
          (unsigned long)mipF, lodMin, lodMax, (int)norm, (unsigned long)addrS,
          (unsigned long)addrT, (unsigned long)maxAniso, sdLabel.UTF8String ?: "-");
    return s; }

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
    if (err) *err = nil;
    if (nvmtl_air_native_only()) {
        /* Item 323: only a strict NVSC compute result creates a native
         * pipeline state; this path never calls nvmtl_vk_init or the legacy
         * SPIR-V/Vulkan pipeline bootstrap. */
        if (!fn || ![(id)fn isKindOfClass:[NVMTLFunction class]])
            return nvmtl_fail(err, nvmtl_strict_compute_pipeline_why(fn));
        NVMTLFunction *sf = (NVMTLFunction *)fn;
        if (sf.functionType != MTLFunctionTypeKernel)
            return nvmtl_fail(err, @"strict AIR mode: compute pipeline refused - function is not a kernel");
        if (!sf->_spirv || !nvmtl_air_is_nvsc_blob(sf->_spirv))
            return nvmtl_fail(err, nvmtl_strict_compute_pipeline_why(fn));
        nvmtl_air_compute_pipeline_t *strictPipe = NULL;
        char perr[256];
        perr[0] = 0;
        const int prc = nvmtl_air_compute_pipeline_create(
            (const uint8_t *)sf->_spirv.bytes, sf->_spirv.length, &strictPipe,
            perr, sizeof perr);
        if (prc != NVMTL_AIR_COMPUTE_OK)
            return nvmtl_fail(err, [NSString stringWithFormat:
                @"strict AIR compute pipeline refused: %s (no legacy SPIR-V/translator fallback)",
                perr[0] ? perr : nvmtl_air_compute_status_str(prc)]);
        NVMTLComputePipelineState *ps = [NVMTLComputePipelineState new];
        ps->_function = sf;
        ps->_attrT = nvmtl_air_max_tg(sf);
        ps->_strictPipeline = strictPipe;
        ps->_strictSubmitPipeline = NULL;
        NVMTLDevice *nativeDevice = (NVMTLDevice *)gNVMTLMainDevice;
        if (nativeDevice && nativeDevice->_strictNativeCtx && sf->_air.length) {
            nvmtl_submit_queue *submitQueue = NULL;
            nvmtl_native_cmdsched_config cfg; memset(&cfg, 0, sizeof cfg);
            cfg.ring_slot_count = 8u; cfg.max_ib_dwords = 4096u; cfg.max_pinned_bos = 32u;
            cfg.retire_depth = 8u; cfg.hang_timeout_threshold = 2u; cfg.default_timeout_ns = 1000000000ull;
            if (nvmtl_submit_queue_create(nativeDevice->_strictNativeCtx, &cfg, &submitQueue) == (nvmtl_native_status)0) {
                nvmtl_submit_pipeline_desc pd = { .air_ir = sf->_air.UTF8String, .stage = 1u,
                    .workgroup = { 1u, 1u, 1u }, .wave_size = 32u, .descriptor_supported = 1u };
                char se[256]; se[0] = 0;
                (void)nvmtl_submit_pipeline_compile(submitQueue, &pd, &ps->_strictSubmitPipeline, se, sizeof se);
                nvmtl_submit_queue_destroy(submitQueue);
                if (!ps->_strictSubmitPipeline && se[0]) nvlog("strict native compute ISA compile unavailable: %s", se);
            }
        }
        ps->_strictOnly = YES;
        nvlog("newComputePipelineStateWithFunction: %s -> %p (strict native NVSC, offline capture only)",
              sf->_fname.UTF8String, (__bridge void *)ps);
        return ps;
    }
    if (nvmtl_vk_init()) return nvmtl_fail(err, @"newComputePipelineState: Vulkan is not up in this process");
    if (fn && ![(id)fn isKindOfClass:[NVMTLFunction class]])
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"newComputePipelineState: REFUSED - this function is not ours: %s", object_getClassName(fn)]);
    NVMTLFunction *f = (NVMTLFunction *)fn;
    if (f && f->_needsLink) { NSError *le = nil; id<MTLFunction> lk = nvmtl_link_stage(fn, nil, nil, &le); if (!lk) { if (err) *err = le; return nil; } f = (NVMTLFunction *)lk; fn = lk; }
    // Machine code compiled ahead of time (NVMTLSass.m), from the linker or looked up for this function, runs
    // instead of a Vulkan pipeline, which is then never built for it.
    id sass = f ? (f->_sassKernel ?: nvmtl_sass_kernel_for_function(f)) : nil;
    if (sass && f.functionType == MTLFunctionTypeKernel) {
        NVMTLComputePipelineState *ps = [NVMTLComputePipelineState new];
        ps->_function = f; ps->_attrT = nvmtl_air_max_tg(f); ps->_sassKernel = sass; ps->_sassOnly = YES;
        nvlog("newComputePipelineStateWithFunction: %s -> %p from compiled machine code",
              f->_fname.UTF8String, (__bridge void *)ps);
        return ps;
    }
    if (!f || !f->_spirv) return nvmtl_fail(err, @"newComputePipelineState: function has no SPIR-V");
    if (f.functionType != MTLFunctionTypeKernel) {
        nvlog("newComputePipelineState: \"%s\" is a %s, not a kernel — REFUSED",
              f->_fname.UTF8String, f->_stage.length ? f->_stage.UTF8String : "non-kernel");
        if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                        userInfo:@{ NSLocalizedDescriptionKey: @"function is not a kernel" }];
        return nil;
    }
    NVMTLComputePipelineState *ps = [NVMTLComputePipelineState new];
    ps->_function = f;
    ps->_attrT = nvmtl_air_max_tg(f);
    if (nvmtl_vk_compute_pipeline_create(f->_spirv.bytes, f->_spirv.length, &ps->_p)) {
        return nvmtl_fail(err, @"newComputePipelineState: vkCreateComputePipelines FAILED"); }
    /* Stage 3 Phase 5/15: remember the AIR text (and optional marshaled FC specs) only when the strict opt-in is
     * active. Default path: no-op. */
    if (f->_air.length) {
        if (f->_airFcSpecs.length && (f->_airFcSpecs.length % sizeof(nullarc_air_nir_fc_spec_t)) == 0) {
            nvmtl_vk_compute_pipeline_attach_air_fc(
                &ps->_p, f->_air.UTF8String, f->_airFcSpecs.bytes,
                (uint32_t)(f->_airFcSpecs.length / sizeof(nullarc_air_nir_fc_spec_t)));
        } else {
            nvmtl_vk_compute_pipeline_attach_air(&ps->_p, f->_air.UTF8String);
        }
    }
    nvlog("newComputePipelineStateWithFunction: %s -> %p (%lu B of SPIR-V)",
          f->_fname.UTF8String, (__bridge void *)ps, (unsigned long)f->_spirv.length);
    nvmtl_vendor_attach_sass(self, ps, f);
    { id apple = nvmtl_vendor_apple_pipeline(self, f); if (apple) return apple; }
    return ps; }

- (BOOL)supportsRaytracing {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return NO;
#else
    return nvmtl_vk_supports_raytracing() != 0;
#endif
}
- (BOOL)supportsRaytracingFromRender { return [self supportsRaytracing]; }
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = { 0, 0, 0 };
    static nvmtl_geom geoms[NVMTL_MAX_GEOMS]; int instance = 0; uint32_t icount = 0;
    uint32_t n = nvmtl_geoms_from_descriptor(desc, geoms, NVMTL_MAX_GEOMS, &instance, &icount, nil);
    size_t as = 0, sc = 0;
    if (nvmtl_vk_accel_sizes(geoms, n, instance, icount, &as, &sc)) {
        nvlog("accelerationStructureSizesWithDescriptor: FAILED (%s)", nvmtl_vk_rt_available() ? "sizes" : "no ray tracing on this NVK"); return s; }
    s.accelerationStructureSize = as; s.buildScratchBufferSize = sc + 256; s.refitScratchBufferSize = sc + 256;
    nvlog("accelerationStructureSizesWithDescriptor: %s -> %zu bytes, scratch %zu", instance ? "instances" : "primitives", as, sc);
    return s;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    if (nvmtl_vk_init() || !nvmtl_vk_rt_available()) { nvlog("newAccelerationStructureWithSize: no ray tracing on this NVK"); return nil; }
    NVMTLAccelerationStructure *a = [NVMTLAccelerationStructure new];
    a->_storage = MTLStorageModePrivate;
    if (nvmtl_vk_buffer_create(size < 256 ? 256 : size, 0, &a->_b)) { nvlog("newAccelerationStructureWithSize: FAILED"); return nil; }
    nvlog("newAccelerationStructureWithSize:%lu -> %p", (unsigned long)size, (__bridge void *)a); return a;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = [self accelerationStructureSizesWithDescriptor:desc];
    return s.accelerationStructureSize ? [self newAccelerationStructureWithSize:s.accelerationStructureSize] : nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    size_t want = size < 256 ? 256 : size, sz = want, al = 256;
    if (nvmtl_vk_buffer_size_align(want, &sz, &al)) { sz = want; al = 256; }
    if (sz < want) sz = want;
    if (al < 256) al = 256;
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = [self accelerationStructureSizesWithDescriptor:desc];
    if (!s.accelerationStructureSize) { MTLSizeAndAlign r = { 0, 256 }; return r; }
    return [self heapAccelerationStructureSizeAndAlignWithSize:s.accelerationStructureSize];
}
- (BOOL)supportsBCTextureCompression {
    // Strict linear textures do not carry GFX1103's block-compressed formats.
    if (nvmtl_air_native_only()) return NO;
    nvmtl_capability_snapshot caps;
    if (nvmtl_vk_capability_snapshot(&caps)) {
        static int said; if (!said++) nvlog("supportsBCTextureCompression: the RADV capability snapshot is unavailable - answering NO (UNKNOWN)");
        return NO;
    }
    return nvmtl_cap_supports_bc_texture_compression(&caps) ? YES : NO;
}
- (BOOL)supports32BitFloatFiltering {
    // This flag requires R32Float, RG32Float and RGBA32Float. Strict sampling
    // has no RG32Float descriptor.
    if (nvmtl_air_native_only()) return NO;
    nvmtl_capability_snapshot caps;
    if (nvmtl_vk_capability_snapshot(&caps)) {
        static int said; if (!said++) nvlog("supports32BitFloatFiltering: the RADV capability snapshot is unavailable - answering NO (UNKNOWN)");
        return NO;
    }
    return nvmtl_cap_supports_32bit_float_filtering(&caps) ? YES : NO;
}
- (BOOL)supports32BitMSAA {
    // Strict texture allocation and render capture only carry one sample.
    if (nvmtl_air_native_only()) return NO;
    nvmtl_capability_snapshot caps;
    if (nvmtl_vk_capability_snapshot(&caps)) {
        static int said; if (!said++) nvlog("supports32BitMSAA: the RADV capability snapshot is unavailable - answering NO (UNKNOWN)");
        return NO;
    }
    return nvmtl_cap_supports_32bit_msaa(&caps) ? YES : NO;
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {
    // One view is the identity path. Strict rendering has no view mappings.
    if (nvmtl_air_native_only()) return count == 1u;
    nvmtl_capability_snapshot caps;
    if (nvmtl_vk_capability_snapshot(&caps)) {
        /* Count 1 is the identity path and needs no amplification state. */
        if (count == 1) return YES;
        static int said; if (!said++) nvlog("supportsVertexAmplificationCount:%lu: the RADV capability snapshot is unavailable - answering NO (UNKNOWN)", (unsigned long)count);
        return NO;
    }
    return nvmtl_cap_supports_vertex_amplification_count(&caps, (uint32_t)count) ? YES : NO;
}
- (BOOL)supportsInt64 { return YES; }
- (BOOL)isQuadDataSharingSupported { return YES; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)p {
    // The strict backend does not expose Metal counter sample buffers.
    if (nvmtl_air_native_only()) return NO;
    return p == MTLCounterSamplingPointAtDrawBoundary || p == MTLCounterSamplingPointAtDispatchBoundary || p == MTLCounterSamplingPointAtBlitBoundary;
}
- (NSArray *)counterSets {
    return nvmtl_air_native_only() ? @[] : @[nvmtl_timestamp_counter_set()];
}
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)desc error:(NSError **)err {
    const NSUInteger n = desc.sampleCount;
    NSInteger code = MTLCounterSampleBufferErrorInvalid;
    const char *why = !desc ? "no descriptor"
                    : ![desc.counterSet.name isEqualToString:MTLCommonCounterSetTimestamp] ? "a counter set this device does not offer"
                    : (!n || n > 32768) ? "a sample count outside 1..32768" : NULL;
    void *pool = why ? NULL : nvmtl_vk_ts_pool_create((uint32_t)n);
    if (!why && !pool) { why = "the query pool could not be made"; code = MTLCounterSampleBufferErrorInternal; }
    if (why) {
        nvlog("newCounterSampleBuffer: refused - %s (set %s, %lu samples)", why, desc.counterSet.name.UTF8String ?: "nil", (unsigned long)n);
        if (err) *err = [NSError errorWithDomain:MTLCounterErrorDomain code:code
                                        userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"counter sample buffer refused: %s", why]}];
        return nil;
    }
    NVMTLCounterSampleBuffer *b = [NVMTLCounterSampleBuffer new];
    b->_pool = pool; b->_count = n; b->_storage = desc.storageMode; b->_label = [desc.label copy]; b->_dev = self;
    if (err) *err = nil;
    return b;
}
- (void)sampleTimestamps:(MTLTimestamp *)cpu gpuTimestamp:(MTLTimestamp *)gpu {
    uint64_t c = 0, g = 0;
    if (nvmtl_vk_gpu_timestamp(&c, &g)) {
        static int said; if (!said++) nvlog("sampleTimestamps: the GPU clock could not be read - gpu answers 0 (said once)");
    }
    if (cpu) *cpu = c;
    if (gpu) *gpu = g;
}
- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)d error:(NSError **)err {
    if (err) *err = nil;
    NVMTLResidencySet *r = [NVMTLResidencySet new]; r->_dev = self; r->_label = d.label; r->_allocs = [NSMutableArray new];
    nvlog("newResidencySetWithDescriptor: -> %p (residency is implicit here)", (__bridge void *)r); return r;
}
- (id<MTLEvent>)newEvent { NVMTLEvent *e = [NVMTLEvent new]; e->_dev = self; if (nvmtl_air_native_only()) { int s = 0; e->_strictSync = nvmtl_native_event_create(_strictNativeCtx, 0, &s); if (!e->_strictSync) return nil; } return e; }
- (id<MTLSharedEvent>)newSharedEvent { NVMTLSharedEvent *e = [NVMTLSharedEvent new]; e->_dev = self; if (nvmtl_air_native_only()) { int s = 0; e->_strictSync = nvmtl_native_event_create(_strictNativeCtx, 1, &s); if (!e->_strictSync) return nil; } return e; }
- (MTLArgumentBuffersTier)argumentBuffersSupport {
    // Tier 1 is the lowest public tier. Strict shader capture requires a
    // validated direct ABI and cannot promise Tier 2 indexed bindings.
    return nvmtl_air_native_only() ? MTLArgumentBuffersTier1 : MTLArgumentBuffersTier2;
}
- (BOOL)supportsFamily:(MTLGPUFamily)f {
    // The native device uses the existing desktop compatibility families.
    switch ((NSInteger)f) {
        case MTLGPUFamilyMac1: case MTLGPUFamilyMac2:
        case MTLGPUFamilyCommon1: case MTLGPUFamilyCommon2: case MTLGPUFamilyCommon3:
        case MTLGPUFamilyMetal3: return YES;
        default: return NO;
    }
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)fs {
    if (fs == MTLFeatureSet_macOS_ReadWriteTextureTier2)
        return [self readWriteTextureSupport] == MTLReadWriteTextureTier2;
    return fs >= MTLFeatureSet_macOS_GPUFamily1_v1 && fs <= MTLFeatureSet_macOS_GPUFamily2_v1;
}
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
// The system GL renderer queries these private selectors after loading its shaders.
- (BOOL)supports32bpcMSAATextures { return [self supports32BitMSAA]; }
- (BOOL)supportsTexture2DMultisampleArray { return NO; }
- (BOOL)supportsArgumentBuffersTier2 { return [self argumentBuffersSupport] == MTLArgumentBuffersTier2; }
#endif
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)hd {
    if (!hd || !hd.size) { nvlog("newHeapWithDescriptor: no size"); return nil; }
    NVMTLHeap *h = [NVMTLHeap new];
    h->_dev = self; h->_size = hd.size; h->_used = 0; h->_storage = hd.storageMode; h->_cache = hd.cpuCacheMode; h->_type = hd.type;
    h->_hazard = hd.hazardTrackingMode;
    if (nvmtl_air_native_only()) {
        if ((hd.type != MTLHeapTypeAutomatic && hd.type != MTLHeapTypePlacement) ||
            (hd.storageMode != MTLStorageModeShared && hd.storageMode != MTLStorageModeManaged &&
             hd.storageMode != MTLStorageModePrivate)) {
            nvlog("newHeapWithDescriptor(strict): unsupported type %lu or storage mode %lu",
                  (unsigned long)hd.type, (unsigned long)hd.storageMode);
            return nil;
        }
        const nvmtl_native_heap_desc desc = {hd.size, (uint32_t)hd.type,
            (uint32_t)hd.storageMode, (uint32_t)hd.hazardTrackingMode};
        h->_strictHeap = nvmtl_native_heap_create(_strictNativeCtx, &desc, NULL);
        return h->_strictHeap ? h : nil;
    }
    if (hd.type == MTLHeapTypePlacement) {
        if (nvmtl_vk_heap_create(hd.size, hd.storageMode == MTLStorageModeShared, &h->_hm)) { nvlog("newHeapWithDescriptor: PLACEMENT %lu bytes FAILED", (unsigned long)hd.size); return nil; }
        nvlog("newHeapWithDescriptor: PLACEMENT %lu bytes (%s) -> %p", (unsigned long)hd.size, hd.storageMode == MTLStorageModeShared ? "shared" : "private", (__bridge void *)h);
        return h;
    }
    if (!getenv("NVMTL_NO_HEAP_ALIAS") && (hd.storageMode == MTLStorageModePrivate || hd.storageMode == MTLStorageModeShared))
        nvmtl_heap_back(h, hd.size, hd.storageMode == MTLStorageModeShared);
    nvlog("newHeapWithDescriptor: %lu bytes -> %p", (unsigned long)hd.size, (__bridge void *)h);
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    if (nvmtl_air_native_only()) {
        const NSUInteger storage = (opt >> MTLResourceStorageModeShift) & 0xFu;
        return (MTLSizeAndAlign){storage <= MTLStorageModePrivate ? len : 0u, 256u};
    }
    size_t sz = len, al = 256;
    if (nvmtl_vk_buffer_size_align(len, &sz, &al)) { sz = len; al = 256; }
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    if (nvmtl_air_native_only()) {
        NVMTLTexture *t = nvmtl_strict_texture_layout(d);
        return (MTLSizeAndAlign){t ? t->_strictMemLen : 0u, 256u};
    }
    uint32_t dvk = 0, dasp = 0, vkf = 0, bpp = 0; int a8 = 0; size_t sz = 0, al = 256;
    int depth = d && nvmtl_depthfmt(d.pixelFormat, &dvk, &dasp) == 0;
    if (!d || (!depth && nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8))) { MTLSizeAndAlign r = { 0, 256 }; return r; }
    uint32_t mtl_type = (uint32_t)d.textureType;
    uint32_t layers = nvmtl_vk_layers_for_desc(mtl_type, (uint32_t)d.arrayLength, (uint32_t)d.depth);
    if (nvmtl_vk_image_size_align((uint32_t)d.width, (uint32_t)d.height, depth ? dvk : vkf, (uint32_t)d.mipmapLevelCount, mtl_type, layers, depth,
                                  (d.usage & MTLTextureUsageShaderWrite) != 0 && !a8, &sz, &al)) { sz = d.width * d.height * (bpp ? bpp : 4); al = 256; }
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d
                                                       maxCommandCount:(NSUInteger)n options:(MTLResourceOptions)o {
    if (!n) { nvlog("newIndirectCommandBufferWithDescriptor: maxCommandCount 0"); return nil; }
    NVMTLIndirectCommandBuffer *icb = [NVMTLIndirectCommandBuffer new];
    icb->_dev = self; icb->_cmds = [NSMutableArray arrayWithCapacity:n];
    icb->_opts = o;
    for (NSUInteger i = 0; i < n; i++) [icb->_cmds addObject:[NVMTLIndirectCommand new]];
    nvlog("newIndirectCommandBufferWithDescriptor: %lu slots -> %p", (unsigned long)n, (__bridge void *)icb);
    return icb;
}
- (id<MTLFence>)newFence {
    NVMTLFence *f = [NVMTLFence new]; f->_dev = self; if (nvmtl_air_native_only()) { int s = 0; f->_strictSync = nvmtl_native_event_create(_strictNativeCtx, 0, &s); if (!f->_strictSync) return nil; } return f;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)args {
    if (!args.count) { nvlog("newArgumentEncoderWithArguments: 0 argument(s) -> nil"); return nil; }
    NSMutableArray *fields = [NSMutableArray new]; NSUInteger off = 0;
    for (MTLArgumentDescriptor *a in args) {
        NSUInteger sz = 8;
        switch (a.dataType) {
            case MTLDataTypeFloat: case MTLDataTypeInt: case MTLDataTypeUInt: sz = 4; break;
            case MTLDataTypeFloat2: case MTLDataTypeInt2: case MTLDataTypeUInt2: sz = 8; break;
            case MTLDataTypeFloat3: case MTLDataTypeFloat4: case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeInt3: case MTLDataTypeUInt3: sz = 16; break;
            case MTLDataTypeFloat4x4: sz = 64; break; case MTLDataTypeFloat3x3: sz = 48; break;
            case MTLDataTypeHalf: case MTLDataTypeShort: case MTLDataTypeUShort: sz = 2; break;
            case MTLDataTypeChar: case MTLDataTypeUChar: case MTLDataTypeBool: sz = 1; break;
            default: sz = 8; break;
        }
        NSUInteger align = sz >= 16 ? 16 : sz, n = a.arrayLength ? a.arrayLength : 1;
        off = (off + align - 1) / align * align;
        for (NSUInteger k = 0; k < n; k++)
            [fields addObject:@{ @"argument_index": @(a.index + k), @"field_offset": @(off + k * sz), @"buffer_index": @(NSUIntegerMax), @"descriptor_built": @YES }];
        off += n * sz;
    }
    NVMTLArgumentEncoder *e = [NVMTLArgumentEncoder new];
    e->_fields = fields; e->_fieldByIndex = nvmtl_index_argument_fields(fields);
    nvlog("newArgumentEncoderWithArguments: %lu descriptor(s) -> %lu field(s), %lu bytes", (unsigned long)args.count, (unsigned long)fields.count, (unsigned long)off);
    return e;
}
- (NSUInteger)currentAllocatedSize {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return (NSUInteger)(_strictNativeCaps.vram_bytes - _strictNativeCaps.vram_visible_bytes);
#else
    return (NSUInteger)nvmtl_vk_allocated_bytes();
#endif
}
- (uint64_t)recommendedMaxWorkingSetSize {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return _strictNativeCaps.wired_budget_bytes;
#else
    uint64_t ws = nvmtl_vk_working_set();
    nvlog("recommendedMaxWorkingSetSize -> %llu MB", (unsigned long long)(ws >> 20));
    return ws;
#endif
}
- (BOOL)hasUnifiedMemory {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return YES;
#else
    return NO;
#endif
}
- (uint64_t)dedicatedMemorySize {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return _strictNativeCaps.vram_visible_bytes;
#else
    return nvmtl_vk_vram_bytes();
#endif
}

- (BOOL)nvmtlSampleCountOK:(NSUInteger)n {
    if (nvmtl_air_native_only()) return n == 1u;
    nvmtl_capability_snapshot caps;
    if (nvmtl_vk_capability_snapshot(&caps)) {
        static int said; if (!said++) nvlog("supportsTextureSampleCount:%lu: the RADV capability snapshot is unavailable - answering NO (UNKNOWN)", (unsigned long)n);
        return NO;
    }
    return nvmtl_cap_supports_texture_sample_count(&caps, (uint32_t)n) ? YES : NO;
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)n { return [self nvmtlSampleCountOK:n]; }
- (BOOL)supportsSampleCount:(NSUInteger)n { return [self nvmtlSampleCountOK:n]; }

- (NSUInteger)maxBufferLength {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return (NSUInteger)_strictNativeCaps.max_buffer_length;
#else
    uint64_t range = 0; nvmtl_vk_pubcaps(NULL, NULL, &range, NULL);
    if (!range) { static int said; if (!said++) nvlog("maxBufferLength: NVK limits unavailable - answering 0 (UNKNOWN)"); return 0; }
    uint64_t three_q = nvmtl_vk_working_set() / 4 * 3;
    uint64_t v = range < three_q ? range : three_q;
    static int said;
    if (!said++) nvlog("maxBufferLength -> %llu MB (NVK maxStorageBufferRange %llu MB, 3/4 of working set %llu MB)",
                       (unsigned long long)(v >> 20), (unsigned long long)(range >> 20), (unsigned long long)(three_q >> 20));
    return (NSUInteger)v;
#endif
}

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    (void)fmt;
    return 256u;
#else
    (void)fmt;
    uint64_t a = 0; nvmtl_vk_pubcaps(NULL, NULL, NULL, &a);
    uint64_t v = a > 256 ? a : 256;
    static int said;
    if (!said++) nvlog("minimumLinearTextureAlignmentForPixelFormat: -> %llu (NVK asked %llu, Apple's D300 ruler 256)",
                       (unsigned long long)v, (unsigned long long)a);
    return (NSUInteger)v;
#endif
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    (void)fmt;
    return 256;
}

- (MTLReadWriteTextureTier)readWriteTextureSupport {
    // Strict compute capture currently rejects texture bindings.
    return nvmtl_air_native_only() ? MTLReadWriteTextureTierNone : MTLReadWriteTextureTier2;
}

- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return NO;
#else
    return nvmtl_vk_sample_positions_backend() != 0;
#endif
}
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    if (positions && count == 1u) positions[0] = (MTLSamplePosition){0.5f, 0.5f};
#else
    nvmtl_sample_pattern p;
    if (!positions || count > UINT32_MAX || nvmtl_vk_sample_positions_default((uint32_t)count, &p)) return;
    for (NSUInteger i = 0; i < count; ++i) positions[i] = (MTLSamplePosition){ p.position[i].x, p.position[i].y };
#endif
}

- (BOOL)shouldMaximizeConcurrentCompilation { return [objc_getAssociatedObject(self, _cmd) boolValue]; }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)v {
    objc_setAssociatedObject(self, @selector(shouldMaximizeConcurrentCompilation), @(v ? YES : NO), OBJC_ASSOCIATION_RETAIN);
    nvlog("setShouldMaximizeConcurrentCompilation:%d - recorded; the translator path is still serialised", v ? 1 : 0);
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)d {
    NSUInteger n = d ? d.maxCommandBufferCount : 0;
    if (d && [d respondsToSelector:@selector(logState)] && [d logState]) {
        static int said;
        if (!said++) nvlog("newCommandQueueWithDescriptor: an MTLLogState was set - shader logging is not implemented; the queue is created without it");
    }
    return [self newCommandQueueWithMaxCommandBufferCount:n ? n : 64];
}

- (MTLArchitecture *)architecture {
    id cached = objc_getAssociatedObject(self, _cmd);
    if (cached) return cached;
    Class ac = objc_getClass("MTLArchitecture");
    Ivar nv = ac ? class_getInstanceVariable(ac, "_name") : NULL;
    if (!ac || !nv) {
        static int said;
        if (!said++) nvlog("architecture: MTLArchitecture%s unavailable on this macOS - answering nil (UNKNOWN)", ac ? "'s _name ivar" : "");
        return nil;
    }
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    NSString *s = @"gfx1103";
#else
    NSMutableString *s = [NSMutableString stringWithString:@"nvk_"];
    int gap = 1;
    for (const char *p = nvmtl_vk_device_name(); *p; p++) {
        char c = *p;
        int alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum) { if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a'); [s appendFormat:@"%c", c]; gap = 0; }
        else if (!gap) { [s appendString:@"_"]; gap = 1; }
    }
#endif
    id a = [[ac alloc] init];
    if (!a) { static int said; if (!said++) nvlog("architecture: [MTLArchitecture alloc] init failed - answering nil (UNKNOWN)"); return nil; }
    object_setIvar(a, nv, (__bridge id)CFBridgingRetain([s copy]));
    objc_setAssociatedObject(self, _cmd, a, OBJC_ASSOCIATION_RETAIN);
    nvlog("architecture -> %s", [s UTF8String]);
    return a;
}

- (NSUInteger)maxTextureLayers {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    // The GFX1103 texture layout and strict allocator allow 2048 array layers.
    return 2048u;
#else
    uint32_t l = 0; nvmtl_vk_limits(&l, NULL, NULL, NULL, NULL); return l;
#endif
}
- (NSUInteger)maxComputeThreadgroupMemory {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return _strictNativeCaps.max_threadgroup_memory;
#else
    uint32_t b = 0; nvmtl_vk_limits(NULL, &b, NULL, NULL, NULL); return b;
#endif
}
- (NSUInteger)maxThreadgroupMemoryLength { return [self maxComputeThreadgroupMemory]; }
- (MTLSize)maxThreadsPerThreadgroup {
    if (nvmtl_air_native_only()) {
        // Each GFX1103 axis can reach 1024. Dispatch validation still caps
        // the product of the three axes at 1024.
        return MTLSizeMake(1024, 1024, 1024);
    }
    uint32_t wg[3] = { 0, 0, 0 }; nvmtl_vk_limits(NULL, NULL, wg, NULL, NULL); return MTLSizeMake(wg[0], wg[1], wg[2]);
}
- (NSUInteger)gpuCoreCount {
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    return _strictNativeCaps.cu_count;
#else
    uint32_t sm = 0; nvmtl_vk_limits(NULL, NULL, NULL, NULL, &sm);
    if (!sm) { static int said; if (!said++) nvlog("gpuCoreCount: NVK reported no SM count; answering 1 so MPS divides by something real"); return 1; }
    return sm;
#endif
}

@end

#import "NVMTLDevice_contract.m"

#import "NVMTLObjects.m"
#import "NVMTLForward.m"
#import "NVMTLLibraryLoad.m"
#import "NVMTLGL.m"
#import "NVMTLGLVBlank.m"
#import "NVMTLEmbedded.m"
#import "NVMTLVendorCompiler.m"
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
#include "nvmtl_vk_standalone.c"
#include "nvmtl_native_vk_runtime.c"
#else
#include "nvmtl_vk.c"
#endif
#import "NVMTLSass.m"

// Item 130 (VCN-TAKEOVER-01): synchronous load-time AMD VideoToolbox registration.
// Placed after NVMTLObjects.m in this umbrella TU so nvmtl_conf_knobs (also default-priority
// __attribute__((constructor))) has already loaded /Library/GPUBundles/nvmtl/nvrm610.conf into
// the process environment before this constructor runs.
//
// Registers synchronously (no dispatch_async race!) in:
//   1. VTDecoderXPCService / VTDecoderXPCServiceZonto (where Metal maps NVMTLDriver.bundle
//      without necessarily instantiating an NVMTLDevice), and
//   2. Any non-WindowServer GUI/browser/player process when VideoToolbox is already present
//      in the process image (eliminating the Pass-1 VTIsHardwareDecodeSupported() race before
//      MTLCreateSystemDefaultDevice()).
//
// Strictly gated by nvmtl_nmxvt_registration_allowed(0x1002, me, enable) (WindowServer returns
// immediately, NVMTL_VCNVT=0 kill switch disables cleanly, and nvmtl_loadable_root_only() enforces
// root-only load safety). dispatch_once keeps -[NVMTLDevice initWithAcceleratorPort:] idempotent.
__attribute__((constructor)) static void nvmtl_nmxvt_register_at_load(void)
{
    const char *me = getprogname();
    if (!me || !strcmp(me, "WindowServer")) return;
    const char *enable = nvmtl_vcnvt_enabled(getenv("NVMTL_VCNVT"), getenv("NVMTL_VCN_VT"),
                                             getenv("NMXVT"), getenv("PHXVCNVT_REAL"));
    if (!nvmtl_nmxvt_registration_allowed(0x1002, me, enable)) return;
    // In non-XPC processes, only register at bundle load when VideoToolbox is already mapped;
    // processes that load VideoToolbox later will still register in initWithAcceleratorPort:.
    if (!nvmtl_is_vt_decode_service(me) && !dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo"))
        return;
    // Read-only I/O Registry check (zero IOKit user-client opens, safe in every sandbox).
    if (nvmtl_amd_gpu_vendor_readonly() != 0x1002) return;
    nvmtl_nmxvt_register();
}
