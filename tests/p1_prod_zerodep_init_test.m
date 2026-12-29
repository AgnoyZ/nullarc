/*
 * NullArc P1-A offline NVMTLDevice initWithAcceleratorPort: & zero-dep
 * fallback-isolation boundary harness.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Compiled WITHOUT ARC and linked against the production Objective-C umbrella
 * (compiled either in default zero-dep standalone mode or in explicit legacy
 * comparison mode, plus p1_prod_zerodep_instrument.h and counting shims).
 * Every external loader, Vulkan, device-superclass, IOKit and host-file
 * boundary is a counting stub that never forwards to a real host service
 * (except allowed log/cache files under P1A_ALLOW_DIR). No driver bundle is
 * dlopen'ed, no GPU/IOKit/WindowServer is touched.
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>

#include "item326_air_fixture.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_strict_compile.h"

/* Production class hierarchy (only the superclass is implemented here). */
@interface MTLIOAccelDevice : NSObject
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end
@interface NVMTLDevice : MTLIOAccelDevice
@end

extern int nvmtl_air_strict_gate_selected(const char *value);
extern NSData *nvmtl_compile_library_entry(NSData *air, NSString *ll, NSString *stage,
                                           NSString *name, NSString **error);
extern void *gNVMTLMainDevice;
extern int p1a_vk_init_count;
extern int p1a_vk_stub_mode;
extern int p1a_bus_init_count;
extern int p1a_bus_dealloc_count;

static char g_allow_dir[PATH_MAX];
static int g_super_mode;   /* 0 = return initialized self, 1 = return nil */
static int g_iokit_mode;   /* 0 = valid AMD accelerator, 1 = deny */
static int g_iokit_calls, g_sysctl_calls;
static int g_dlopen_calls, g_dlopen_forbidden, g_dlsym_calls, g_dlclose_calls;
static int g_spawn_calls, g_host_file_calls, g_allowed_file_calls;
static int g_super_calls;
static char g_last_dlopen[512];
static int g_forbidden_images, g_vk_symbol, g_llvm_symbol, g_translate_symbol;

static int forbidden_image_name(const char *p)
{
    if (!p) return 0;
    static const char *const bad[] = {
        "libLLVM", "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
        "radeon_icd", "turnip", "Turnip", "air-runtime", "air-opt",
        "libnvmtl_translate", "metal2vulkan"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(p, bad[i])) return 1;
    return 0;
}

static void check_no_forbidden_images(void)
{
    const uint32_t n = _dyld_image_count();
    g_forbidden_images = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (forbidden_image_name(name)) g_forbidden_images++;
    }
    g_vk_symbol = dlsym(RTLD_DEFAULT, "vkCreateInstance") != NULL;
    g_llvm_symbol = dlsym(RTLD_DEFAULT, "LLVMContextCreate") != NULL;
    g_translate_symbol = dlsym(RTLD_DEFAULT, "nvmtl_translate") != NULL;
}

static int path_allowed(const char *path)
{
    if (!path || !g_allow_dir[0]) return 0;
    const size_t n = strlen(g_allow_dir);
    if (strncmp(path, g_allow_dir, n) != 0) return 0;
    return path[n] == '\0' || path[n] == '/';
}

static int path_forbidden_load(const char *path)
{
    if (!path) return 1;
    static const char *const bad[] = {
        "libvulkan", "vulkan", "radeon", "Radeon", "intel_icd", "nvk_icd",
        "libLLVM", "LLVM", "air-opt", "air-runtime", "libnvmtl_translate",
        "GPUCompiler", "Turnip", "turnip", "libnvk", "metal2vulkan"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(path, bad[i])) return 1;
    return 0;
}

/* ---- external dynamic loading / subprocess stubs (never forward) ---- */
void *p1a_dlopen(const char *path, int mode)
{
    (void)mode;
    g_dlopen_calls++;
    if (path) snprintf(g_last_dlopen, sizeof g_last_dlopen, "%s", path);
    else g_last_dlopen[0] = '\0';
    if (path_forbidden_load(path)) g_dlopen_forbidden++;
    return NULL;
}
void *p1a_dlsym(void *handle, const char *symbol)
{
    (void)handle; (void)symbol;
    g_dlsym_calls++;
    return NULL;
}
int p1a_dlclose(void *handle)
{
    (void)handle;
    g_dlclose_calls++;
    return 0;
}
char *p1a_dlerror(void)
{
    return (char *)"p1a-stub-no-load";
}
int p1a_posix_spawn(pid_t *pid, const char *path,
                    const posix_spawn_file_actions_t *fa,
                    const posix_spawnattr_t *attr,
                    char *const argv[], char *const envp[])
{
    (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp;
    g_spawn_calls++;
    return ENOSYS;
}
int p1a_posix_spawnp(pid_t *pid, const char *path,
                     const posix_spawn_file_actions_t *fa,
                     const posix_spawnattr_t *attr,
                     char *const argv[], char *const envp[])
{
    return p1a_posix_spawn(pid, path, fa, attr, argv, envp);
}

/* ---- host file / sysctl stubs ---- */
int p1a_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                     void *newp, size_t newlen)
{
    (void)name; (void)oldp; (void)oldlenp; (void)newp; (void)newlen;
    g_sysctl_calls++;
    errno = ENOENT;
    return -1;
}
int p1a_open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    if (path_allowed(path)) {
        g_allowed_file_calls++;
        return open(path, flags, mode);
    }
    g_host_file_calls++;
    errno = ENOENT;
    return -1;
}
FILE *p1a_fopen(const char *path, const char *mode)
{
    if (path_allowed(path)) {
        g_allowed_file_calls++;
        return fopen(path, mode);
    }
    g_host_file_calls++;
    errno = ENOENT;
    return NULL;
}
int p1a_access(const char *path, int amode)
{
    if (path_allowed(path)) {
        g_allowed_file_calls++;
        return access(path, amode);
    }
    g_host_file_calls++;
    errno = ENOENT;
    return -1;
}
int p1a_lstat(const char *path, struct stat *buf)
{
    if (path_allowed(path)) {
        g_allowed_file_calls++;
        return lstat(path, buf);
    }
    g_host_file_calls++;
    errno = ENOENT;
    return -1;
}

/* ---- IOKit stubs (never forward) ---- */
static void iokit_note(void) { g_iokit_calls++; }

kern_return_t p1a_IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry, uint64_t *entryID)
{
    iokit_note();
    if (g_iokit_mode != 0 || !entry || !entryID) return KERN_FAILURE;
    *entryID = 0x4971ull;
    return KERN_SUCCESS;
}
kern_return_t p1a_IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane,
                                                io_registry_entry_t *parent)
{
    (void)plane;
    iokit_note();
    if (g_iokit_mode != 0 || !parent) return KERN_FAILURE;
    *parent = entry ? entry + 1u : 2u;
    return KERN_SUCCESS;
}
CFTypeRef p1a_IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key,
                                              CFAllocatorRef allocator, IOOptionBits options)
{
    (void)entry; (void)allocator; (void)options;
    iokit_note();
    if (g_iokit_mode != 0 || !key) return NULL;
    uint8_t b[2] = {0, 0};
    if (CFEqual(key, CFSTR("vendor-id"))) { b[0] = 0x02; b[1] = 0x10; }
    else if (CFEqual(key, CFSTR("device-id"))) { b[0] = 0x34; b[1] = 0x12; }
    else return NULL;
    return (CFTypeRef)CFDataCreate(kCFAllocatorDefault, b, 2);
}
boolean_t p1a_IOObjectConformsTo(io_object_t object, const io_name_t className)
{
    (void)object; (void)className;
    iokit_note();
    return g_iokit_mode == 0 ? 1 : 0;
}
io_service_t p1a_IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching)
{
    (void)mainPort; (void)matching;
    iokit_note();
    return 0;
}
kern_return_t p1a_IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching,
                                               io_iterator_t *existing)
{
    (void)mainPort; (void)matching; (void)existing;
    iokit_note();
    return KERN_FAILURE;
}
io_object_t p1a_IOIteratorNext(io_iterator_t iterator)
{
    (void)iterator;
    iokit_note();
    return 0;
}
kern_return_t p1a_IOObjectRelease(io_object_t object)
{
    (void)object;
    iokit_note();
    return KERN_SUCCESS;
}
CFMutableDictionaryRef p1a_IOServiceMatching(const char *name)
{
    (void)name;
    iokit_note();
    return NULL;
}
kern_return_t p1a_IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type,
                                io_connect_t *connect)
{
    (void)service; (void)owningTask; (void)type; (void)connect;
    iokit_note();
    return KERN_FAILURE;
}
kern_return_t p1a_IOServiceClose(io_connect_t connect)
{
    (void)connect;
    iokit_note();
    return KERN_SUCCESS;
}
kern_return_t p1a_IOConnectCallScalarMethod(io_connect_t connection, uint32_t selector,
                                            const uint64_t *input, uint32_t inputCnt,
                                            uint64_t *output, uint32_t *outputCnt)
{
    (void)connection; (void)selector; (void)input; (void)inputCnt; (void)output; (void)outputCnt;
    iokit_note();
    return KERN_FAILURE;
}
kern_return_t p1a_IOConnectCallStructMethod(io_connect_t connection, uint32_t selector,
                                            const void *inputStruct, size_t inputStructCnt,
                                            void *outputStruct, size_t *outputStructCnt)
{
    (void)connection; (void)selector; (void)inputStruct; (void)inputStructCnt;
    (void)outputStruct; (void)outputStructCnt;
    iokit_note();
    return KERN_FAILURE;
}
kern_return_t p1a_IOConnectCallMethod(io_connect_t connection, uint32_t selector,
                                      const uint64_t *input, uint32_t inputCnt,
                                      const void *inputStruct, size_t inputStructCnt,
                                      uint64_t *output, uint32_t *outputCnt,
                                      void *outputStruct, size_t *outputStructCnt)
{
    (void)connection; (void)selector; (void)input; (void)inputCnt; (void)inputStruct;
    (void)inputStructCnt; (void)output; (void)outputCnt; (void)outputStruct; (void)outputStructCnt;
    iokit_note();
    return KERN_FAILURE;
}
kern_return_t p1a_IOConnectMapMemory64(io_connect_t connection, uint32_t memoryType,
                                       task_port_t intoTask, mach_vm_address_t *atAddress,
                                       mach_vm_size_t *ofSize, IOOptionBits options)
{
    (void)connection; (void)memoryType; (void)intoTask; (void)atAddress; (void)ofSize; (void)options;
    iokit_note();
    return KERN_FAILURE;
}
kern_return_t p1a_IOConnectUnmapMemory64(io_connect_t connection, uint32_t memoryType,
                                         task_port_t fromTask, mach_vm_address_t atAddress)
{
    (void)connection; (void)memoryType; (void)fromTask; (void)atAddress;
    iokit_note();
    return KERN_FAILURE;
}

/* ---- device superclass stub (no Metal/IOKit device is created) ---- */
@implementation MTLIOAccelDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
    (void)port;
    g_super_calls++;
    if (g_super_mode == 1) {
        [self release];
        return nil;
    }
    return [super init];
}
@end

/* ---- helpers ---- */
static void reset_counters(void)
{
    g_iokit_calls = g_sysctl_calls = 0;
    g_dlopen_calls = g_dlopen_forbidden = g_dlsym_calls = g_dlclose_calls = 0;
    g_spawn_calls = g_host_file_calls = g_allowed_file_calls = 0;
    g_super_calls = 0;
    g_last_dlopen[0] = '\0';
    p1a_vk_init_count = 0;
    p1a_bus_init_count = 0;
    p1a_bus_dealloc_count = 0;
}

static void evidence(const char *tag, int init_nil, int main_device_set, int main_is_obj)
{
    printf("EVIDENCE %s init_nil=%d super_calls=%d iokit_calls=%d sysctl_calls=%d "
           "dlopen_calls=%d dlopen_forbidden=%d dlsym_calls=%d dlclose_calls=%d spawn_calls=%d "
           "vk_init_calls=%d host_file_calls=%d allowed_file_calls=%d "
           "bus_init_calls=%d bus_dealloc_calls=%d main_device_set=%d main_device_is_obj=%d "
           "forbidden_images=%d vk_symbol=%d llvm_symbol=%d translate_symbol=%d "
           "last_dlopen=%s\n",
           tag, init_nil, g_super_calls, g_iokit_calls, g_sysctl_calls,
           g_dlopen_calls, g_dlopen_forbidden, g_dlsym_calls, g_dlclose_calls, g_spawn_calls,
           p1a_vk_init_count, g_host_file_calls, g_allowed_file_calls,
           p1a_bus_init_count, p1a_bus_dealloc_count, main_device_set, main_is_obj,
           g_forbidden_images, g_vk_symbol, g_llvm_symbol, g_translate_symbol,
           g_last_dlopen[0] ? g_last_dlopen : "-");
    fflush(stdout);
}

static void clear_main_device(void)
{
    id old = (id)gNVMTLMainDevice;
    gNVMTLMainDevice = NULL;
    if (old) [old release];
}

static void gate_checks(void)
{
    struct { const char *v; int want; } cases[] = {
        { "1", 1 }, { NULL, 0 }, { "0", 0 }, { "true", 0 }, { "01", 0 },
        { "1 ", 0 }, { " 1", 0 }, { "2", 0 }, { "", 0 }, { "yes", 0 },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int got = nvmtl_air_strict_gate_selected(cases[i].v);
        if (got != cases[i].want) {
            fprintf(stderr, "FAIL gate value %s: got %d want %d\n",
                    cases[i].v ? cases[i].v : "(null)", got, cases[i].want);
            fails++;
        }
    }
    printf("GATE_CASES %zu failures=%d\n", sizeof cases / sizeof cases[0], fails);
}

static int run_loader_routing_tests(const char *cache_dir)
{
    int fails = 0;
    reset_counters();
    check_no_forbidden_images();

    /* 1. Positive: valid hand-authored fragment AIR bitcode decodes via native
     *    strict loader with 0 forbidden dlopen / spawn / IOKit calls. */
    spec_t spec;
    fixture_t fx;
    memset(&fx, 0, sizeof fx);
    make_item326_ps_const(&spec, "p1a_ps_const");
    build_fixture(&spec, &fx);
    if (fx.size == 0u) {
        fprintf(stderr, "FAIL build_fixture produced empty bitcode\n");
        return 1;
    }

    nvmtl_air_strict_result_t sres;
    memset(&sres, 0, sizeof sres);
    int drc = nvmtl_air_strict_air_to_text(fx.data, fx.size, cache_dir, 0u, &sres);
    int decode_ok = (drc == NVMTL_AIR_GATEWAY_OK && sres.status == NVMTL_AIR_GATEWAY_OK &&
                     sres.gw.text != NULL && sres.gw.text_len > 0u &&
                     strstr(sres.gw.text, "p1a_ps_const") != NULL);
    nvmtl_air_strict_result_free(&sres);
    if (!decode_ok) fails++;

    /* 2. Negative: compile entry with missing libnullarc_air_nir.dylib must
     *    fail closed (nil + non-empty error), 0 forbidden dlopen, 0 spawn. */
    NSData *air = [NSData dataWithBytes:fx.data length:fx.size];
    NSString *err1 = nil;
    NSData *blob1 = nvmtl_compile_library_entry(air, nil, @"fragment", @"p1a_ps_const", &err1);
    int missing_fail_closed = (blob1 == nil && err1 != nil && err1.length > 0u);
    if (!missing_fail_closed) fails++;

    /* 3. Negative: corrupt / malformed bitcode must fail closed at both
     *    strict decoder and compile entry without falling back to LLVM/air-opt. */
    static const uint8_t corrupt_bytes[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01, 0x02, 0x03 };
    memset(&sres, 0, sizeof sres);
    int crc = nvmtl_air_strict_air_to_text(corrupt_bytes, sizeof corrupt_bytes, cache_dir, 0u, &sres);
    int corrupt_decode_rejected = (crc != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_result_free(&sres);
    if (!corrupt_decode_rejected) fails++;

    NSData *corrupt_air = [NSData dataWithBytes:corrupt_bytes length:sizeof corrupt_bytes];
    NSString *err2 = nil;
    NSData *blob2 = nvmtl_compile_library_entry(corrupt_air, nil, @"fragment", @"bad_entry", &err2);
    int corrupt_compile_rejected = (blob2 == nil && err2 != nil && err2.length > 0u);
    if (!corrupt_compile_rejected) fails++;

    /* 4. Negative: empty / unsupported stage input fails closed. */
    NSString *err3 = nil;
    NSData *blob3 = nvmtl_compile_library_entry([NSData data], nil, @"compute", @"empty_fn", &err3);
    int empty_rejected = (blob3 == nil);
    if (!empty_rejected) fails++;

    /* 5. Direct strict compile adapter negative on missing dylib. */
    nvmtl_air_strict_compile_result_t comp;
    memset(&comp, 0, sizeof comp);
    int scrc = nvmtl_air_strict_compile_expected(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                 "p1a_ps_const", cache_dir, 0u, &comp);
    int adapter_rejected = (scrc != NVMTL_AIR_GATEWAY_OK && comp.status != 0 &&
                            comp.graphics.isa == NULL && comp.graphics.isa_bytes == 0u);
    nvmtl_air_strict_compile_result_free(&comp);
    if (!adapter_rejected) fails++;

    /* 6. Repeated strict device init + release cycles under loader routing. */
    int repeat_ok = 1;
    for (int i = 0; i < 4; i++) {
        NVMTLDevice *d = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)(0x500 + i)];
        if (d != nil || gNVMTLMainDevice != NULL) {
            repeat_ok = 0;
            if (d) [d release];
        }
    }
    if (!repeat_ok) fails++;

    check_no_forbidden_images();
    printf("LOADER_ROUTING decode_ok=%d missing_fail_closed=%d corrupt_decode_rejected=%d "
           "corrupt_compile_rejected=%d empty_rejected=%d adapter_rejected=%d repeat_ok=%d "
           "super_calls=%d iokit_calls=%d dlopen_calls=%d dlopen_forbidden=%d "
           "spawn_calls=%d vk_init_calls=%d bus_init_calls=%d bus_dealloc_calls=%d "
           "forbidden_images=%d vk_symbol=%d llvm_symbol=%d translate_symbol=%d failures=%d\n",
           decode_ok, missing_fail_closed, corrupt_decode_rejected,
           corrupt_compile_rejected, empty_rejected, adapter_rejected, repeat_ok,
           g_super_calls, g_iokit_calls, g_dlopen_calls, g_dlopen_forbidden,
           g_spawn_calls, p1a_vk_init_count, p1a_bus_init_count, p1a_bus_dealloc_count,
           g_forbidden_images, g_vk_symbol, g_llvm_symbol, g_translate_symbol, fails);
    fflush(stdout);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <single|lifecycle|allow_missing|missing_dylib|loader_routing> [cache_dir]\n", argv[0]);
        return 2;
    }
    const char *allow = getenv("P1A_ALLOW_DIR");
    if (allow && *allow) snprintf(g_allow_dir, sizeof g_allow_dir, "%s", allow);
    const char *env_vk = getenv("P1A_VK_STUB");
    if (env_vk) {
        if (!strcmp(env_vk, "ok")) p1a_vk_stub_mode = 1;
        else if (!strcmp(env_vk, "fail")) p1a_vk_stub_mode = 2;
        else p1a_vk_stub_mode = 0;
    }
    const char *env_super = getenv("P1A_SUPER_MODE");
    if (env_super && !strcmp(env_super, "nil")) g_super_mode = 1;
    const char *env_iokit = getenv("P1A_IOKIT_MODE");
    if (env_iokit && !strcmp(env_iokit, "deny")) g_iokit_mode = 1;

    gate_checks();

    if (!strcmp(argv[1], "loader_routing")) {
        const char *cache_dir = (argc > 2 && argv[2][0]) ? argv[2] : g_allow_dir;
        return run_loader_routing_tests(cache_dir);
    }

    if (!strcmp(argv[1], "single") || !strcmp(argv[1], "allow_missing") ||
        !strcmp(argv[1], "missing_dylib")) {
        reset_counters();
        check_no_forbidden_images();
        NVMTLDevice *dev = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        int init_nil = (dev == nil);
        int main_set = (gNVMTLMainDevice != NULL);
        int main_is_obj = (dev != nil && gNVMTLMainDevice == (void *)dev);
        evidence(argv[1], init_nil, main_set, main_is_obj);
        if (dev) [dev release];
        if (gNVMTLMainDevice != NULL) {
            printf("EVIDENCE main_device_dangling_before_cleanup=1\n");
            clear_main_device();
        }
        printf("EVIDENCE after_cleanup bus_dealloc_calls=%d main_device_set=%d\n",
               p1a_bus_dealloc_count, gNVMTLMainDevice != NULL ? 1 : 0);
        fflush(stdout);
        return 0;
    }

    if (!strcmp(argv[1], "lifecycle")) {
        int fails = 0;
        reset_counters();
        /* 1. non-strict success via deterministic nvmtl_vk_init test double */
        unsetenv("NVMTL_AIR_STRICT");
        p1a_vk_stub_mode = 1;
        NVMTLDevice *dev1 = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        printf("LIFECYCLE dev1_ok=%d bus_init=%d bus_dealloc=%d super=%d iokit=%d vk=%d\n",
               dev1 != nil, p1a_bus_init_count, p1a_bus_dealloc_count,
               g_super_calls, g_iokit_calls, p1a_vk_init_count);
        if (!dev1) fails++;
        if (p1a_bus_init_count != 1 || p1a_bus_dealloc_count != 0) fails++;

        /* 2. duplicate concurrent creation (same accelerator accepted) */
        NVMTLDevice *dev3 = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        printf("LIFECYCLE dev3_ok=%d bus_init=%d bus_dealloc=%d\n",
               dev3 != nil, p1a_bus_init_count, p1a_bus_dealloc_count);
        if (!dev3) fails++;
        if (p1a_bus_init_count != 2 || p1a_bus_dealloc_count != 0) fails++;

        /* 3. strict creation refused while devices live: zero forbidden calls, no
         *    erroneous bus dealloc, existing main device untouched. */
        setenv("NVMTL_AIR_STRICT", "1", 1);
        int b_super = g_super_calls, b_iokit = g_iokit_calls, b_vk = p1a_vk_init_count;
        int b_dl = g_dlopen_calls, b_host = g_host_file_calls, b_bd = p1a_bus_dealloc_count;
        void *main_before = gNVMTLMainDevice;
        NVMTLDevice *dev2 = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        printf("LIFECYCLE dev2_ok=%d d_super=%d d_iokit=%d d_vk=%d d_dlopen=%d d_host=%d "
               "d_bus_dealloc=%d main_unchanged=%d\n",
               dev2 != nil, g_super_calls - b_super, g_iokit_calls - b_iokit,
               p1a_vk_init_count - b_vk, g_dlopen_calls - b_dl,
               g_host_file_calls - b_host, p1a_bus_dealloc_count - b_bd,
               gNVMTLMainDevice == main_before);
        if (dev2 != nil) fails++;
        if (g_super_calls != b_super || g_iokit_calls != b_iokit ||
            p1a_vk_init_count != b_vk || g_dlopen_calls != b_dl ||
            g_host_file_calls != b_host || p1a_bus_dealloc_count != b_bd ||
            gNVMTLMainDevice != main_before) fails++;

        /* 4. release dev3 then dev1: bus dealloc must balance init twice. */
        clear_main_device();
        [dev3 release];
        int bd_after_dev3 = p1a_bus_dealloc_count;
        clear_main_device();
        [dev1 release];
        int bd_after_dev1 = p1a_bus_dealloc_count;
        printf("LIFECYCLE release bus_dealloc_after_dev3=%d after_dev1=%d main_device_set=%d\n",
               bd_after_dev3, bd_after_dev1, gNVMTLMainDevice != NULL ? 1 : 0);
        if (bd_after_dev3 != 1 || bd_after_dev1 != 2 || gNVMTLMainDevice != NULL) fails++;

        /* 5. failure at super init: clean nil, no bus dealloc. */
        setenv("NVMTL_AIR_STRICT", "0", 1);
        g_super_mode = 1;
        reset_counters();
        NVMTLDevice *dev4 = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        printf("LIFECYCLE super_nil dev4_ok=%d super=%d bus_init=%d bus_dealloc=%d main_set=%d\n",
               dev4 != nil, g_super_calls, p1a_bus_init_count, p1a_bus_dealloc_count,
               gNVMTLMainDevice != NULL ? 1 : 0);
        if (dev4 != nil || g_super_calls != 1 || p1a_bus_init_count != 0 ||
            p1a_bus_dealloc_count != 0 || gNVMTLMainDevice != NULL) fails++;
        g_super_mode = 0;

        /* 6. failure at nvmtl_vk_init: clean nil, no half-initialized global,
         *    no bus dealloc. */
        p1a_vk_stub_mode = 2;
        reset_counters();
        NVMTLDevice *dev5 = [[NVMTLDevice alloc] initWithAcceleratorPort:(mach_port_t)0x497];
        int main_set5 = gNVMTLMainDevice != NULL;
        printf("LIFECYCLE vk_fail dev5_ok=%d super=%d vk=%d bus_init=%d bus_dealloc=%d main_set=%d\n",
               dev5 != nil, g_super_calls, p1a_vk_init_count, p1a_bus_init_count,
               p1a_bus_dealloc_count, main_set5);
        if (dev5 != nil || p1a_vk_init_count != 1 || p1a_bus_init_count != 0 ||
            p1a_bus_dealloc_count != 0 || main_set5 != 0) fails++;
        if (gNVMTLMainDevice != NULL) {
            printf("LIFECYCLE vk_fail_dangling_main_device=1\n");
            clear_main_device();
        }
        printf("LIFECYCLE failures=%d\n", fails);
        return fails ? 1 : 0;
    }

    fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
