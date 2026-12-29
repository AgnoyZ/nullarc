// SPDX-License-Identifier: MIT
//
// phx_vcn_cm_plugin.c — Thin CoreMedia CMClassImplementations VideoToolbox plug-in shim for
// PhxVcnVideoDecoder.bundle (/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle).
//
// Purpose (Item 153 + UU host encoder path):
//   Solves the cold-process Pass-1 VTIsHardwareDecodeSupported('avc1') == False race by providing
//   a standard CoreMedia static plug-in bundle discovered by VideoToolbox/CoreMedia BEFORE the
//   first VT query (without waiting for NVMTLDriver.bundle to map or create an MTLDevice).
//   The same bundle carries static videoencoder entries for H.264 ('avc1') and HEVC ('hvc1') so
//   VTCompressionSession clients (for example UURemoteServer and VTEncoderXPCService) can select
//   the VCN hardware encoder even when NVMTLDriver/libnmxvt never load in that process.
//
// Delegation & Zero Code Duplication:
//   - Never duplicates VCN decode/encode logic or IOKit transport code.
//   - Strictly excludes WindowServer and honors the canonical NVMTL_VCNVT=0 kill switch (and
//     legacy NVMTL_VCN_VT / NMXVT / PHXVCNVT_REAL spellings, reading /Library/GPUBundles/nvmtl/
//     nvrm610.conf when env vars are unset).
//   - Verifies the target dylib is root-owned (uid 0, non-group/world-writable regular file inside
//     a root-owned non-group/world-writable directory) before calling dlopen().
//   - Resolves PhxVcnVtCreateInstance()/PhxVcnVtCreateEncoderInstance() when exported by the
//     target dylib, and additionally ensures NMXVT_Register() has run so VideoToolbox's dynamic
//     table and encoder registrations stay in sync. Fails closed (kVTCouldNotFindVideoDecoderErr =
//     -12906 / kVTCouldNotFindVideoEncoderErr = -12908) whenever disabled, excluded, unsafe, or
//     unavailable so VideoToolbox cleanly falls back to Apple's software codecs.

#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "nmplugin/nvmtl_video_decode_gate.h"

#ifndef PHX_VCN_PLUGIN_DEFAULT_DYLIB
#define PHX_VCN_PLUGIN_DEFAULT_DYLIB "/Library/GPUBundles/nvmtl/libphxvcnvt.dylib"
#endif

#ifndef PHX_VCN_PLUGIN_DEFAULT_CONF
#define PHX_VCN_PLUGIN_DEFAULT_CONF "/Library/GPUBundles/nvmtl/nvrm610.conf"
#endif

#ifndef PHX_VCN_PLUGIN_DEFAULT_RATING
#define PHX_VCN_PLUGIN_DEFAULT_RATING 1100
#endif

#if defined(__GNUC__)
#define PHX_VCN_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define PHX_VCN_PLUGIN_EXPORT
#endif

// Match VideoToolbox's kVTCouldNotFindVideoDecoderErr (-12906) even if compiled standalone.
enum {
    kPhxVtCouldNotFindDecoderErr = -12906,
    kPhxVtCouldNotFindEncoderErr = -12908,
    kPhxVtBadDataErr = -12909,
};

// Supported clear FourCCs. Protected FairPlay FourCCs (drmi, cavc, chvc, etc.) are NEVER accepted.
static bool phx_vcn_plugin_codec_allowed(uint32_t codec) {
    switch (codec) {
    case 0x61766331u:  // 'avc1'
    case 0x61766333u:  // 'avc3'
    case 0x68766331u:  // 'hvc1'
    case 0x68657631u:  // 'hev1'
        return true;
    case 0x61763031u: {  // 'av01'
        const char *no_av1 = getenv("PHXVCNVT_NO_AV1");
        return !(no_av1 && *no_av1 && strcmp(no_av1, "0") != 0);
    }
    case 0x76703039u: {  // 'vp09' (opt-in diagnostic evaluation; respects PHXVCNVT_NO_VP9)
        const char *no_vp9 = getenv("PHXVCNVT_NO_VP9");
        return !(no_vp9 && *no_vp9 && strcmp(no_vp9, "0") != 0);
    }
    default:
        return false;
    }
}

// Pure process-exclusion predicate (also exported for offline unit testing).
// WindowServer must never load or invoke VCN video decoder plug-ins.
PHX_VCN_PLUGIN_EXPORT int PhxVcnPluginProcessAllowed(const char *process_name) {
    if (!process_name || !process_name[0])
        return 0;
    if (strcmp(process_name, "WindowServer") == 0)
        return 0;
    return 1;
}

PHX_VCN_PLUGIN_EXPORT int PhxVcnPluginEncoderProcessAllowed(const char *process_name) {
    if (!process_name || !process_name[0] || strcmp(process_name, "WindowServer") == 0 ||
        strcmp(process_name, "VTDecoderXPCService") == 0)
        return 0;
    return 1;
}

PHX_VCN_PLUGIN_EXPORT int PhxVcnPluginEncoderEnabled(void) {
    const char *disabled = getenv("PHXVCNVT_NO_ENCODER");
    return !(disabled && strcmp(disabled, "1") == 0);
}

// Pure root-owned file + parent directory check, matching NVMTLDevice.m's nvmtl_loadable_root_only.
// Note: /Library/GPUBundles/nvmtl may be a root-owned symlink into CoreTypes/PhxGPU/nvmtl, so we
// check the target file itself with lstat() (must be regular, uid 0, no group/other write) AND
// validate the containing directory via stat() (must be a directory, uid 0, no group/other write).
// Rejects symlinks for the dylib itself and rejects any path containing ".." segments.
static bool phx_has_dotdot_segment(const char *path) {
    if (!path || path[0] != '/')
        return true;
    const char *p = path + 1;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0'))
            return true;
        while (*p && *p != '/')
            p++;
        if (*p == '/')
            p++;
    }
    return false;
}

PHX_VCN_PLUGIN_EXPORT int PhxVcnPluginPathIsRootOwnedSafe(const char *path) {
    if (!path || phx_has_dotdot_segment(path))
        return 0;

    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)
        return 0;

    char dir_buf[PATH_MAX];
    if (strlcpy(dir_buf, path, sizeof(dir_buf)) >= sizeof(dir_buf))
        return 0;
    char *dir = dirname(dir_buf);
    if (!dir || dir[0] != '/')
        return 0;

    struct stat dst;
    if (stat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode))
        return 0;
    if (dst.st_uid != 0 || (dst.st_mode & (S_IWGRP | S_IWOTH)) != 0)
        return 0;

    // If the parent directory path itself is a symlink (e.g. /Library/GPUBundles/nvmtl), verify
    // the symlink inode is also root-owned so a non-root actor cannot repoint it.
    struct stat ldst;
    if (lstat(dir, &ldst) != 0)
        return 0;
    if (S_ISLNK(ldst.st_mode) && ldst.st_uid != 0)
        return 0;

    return 1;
}

// Read a single NVMTL_VCNVT / NVMTL_VCN_VT knob from nvrm610.conf without mutating process env
// (cold processes may call CoreMedia before NVMTLDriver.bundle's nvmtl_conf_knobs() ever runs).
static void phx_read_conf_knobs(const char *conf_path,
                                char *canonical_buf, size_t canonical_cap,
                                char *legacy_buf, size_t legacy_cap) {
    canonical_buf[0] = '\0';
    legacy_buf[0] = '\0';
    if (!conf_path || !conf_path[0])
        return;

    // Only read nvrm610.conf when it is a regular file (never follow attacker-owned symlinks).
    struct stat st;
    if (lstat(conf_path, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    // Production path must be root-owned; in offline test builds, caller overrides conf_path via
    // PhxVcnPluginEvaluateGateWithConf().
    FILE *f = fopen(conf_path, "r");
    if (!f)
        return;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
            continue;
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;

        char *end = key + strlen(key);
        while (end > key && (end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        while (*val == ' ' || *val == '\t')
            val++;
        end = val + strlen(val);
        while (end > val &&
               (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';

        if (strcmp(key, "NVMTL_VCNVT") == 0) {
            strlcpy(canonical_buf, val, canonical_cap);
        } else if (strcmp(key, "NVMTL_VCN_VT") == 0) {
            strlcpy(legacy_buf, val, legacy_cap);
        }
    }
    fclose(f);
}

// Evaluates the unified gate: environment takes precedence over nvrm610.conf, and canonical
// NVMTL_VCNVT takes precedence over legacy spellings (exact NVMTL_VCNVT=0 always disables).
PHX_VCN_PLUGIN_EXPORT int PhxVcnPluginEvaluateGateWithConf(const char *process_name,
                                                           const char *conf_path,
                                                           int require_root_conf) {
    if (!PhxVcnPluginProcessAllowed(process_name))
        return 0;

    // 1. Environment variables take strict precedence (matching NVMTLObjects.m + NVMTLDevice.m).
    const char *env_canonical = getenv("NVMTL_VCNVT");
    const char *env_legacy_vcn = getenv("NVMTL_VCN_VT");
    const char *env_nmxvt = getenv("NMXVT");
    const char *env_phx = getenv("PHXVCNVT_REAL");

    if ((env_canonical && env_canonical[0]) || (env_legacy_vcn && env_legacy_vcn[0]) ||
        (env_nmxvt && env_nmxvt[0]) || (env_phx && env_phx[0])) {
        const char *en = nvmtl_vcnvt_enabled(env_canonical, env_legacy_vcn, env_nmxvt, env_phx);
        return nvmtl_nmxvt_registration_allowed(0x1002u, process_name, en);
    }

    // 2. Fall back to nvrm610.conf for cold processes where NVMTLDriver.bundle has not loaded yet.
    if (!conf_path || !conf_path[0])
        return 0;
    if (require_root_conf && !PhxVcnPluginPathIsRootOwnedSafe(conf_path))
        return 0;

    char conf_canonical[64];
    char conf_legacy[64];
    phx_read_conf_knobs(conf_path, conf_canonical, sizeof(conf_canonical),
                        conf_legacy, sizeof(conf_legacy));
    const char *en = nvmtl_vcnvt_enabled(conf_canonical[0] ? conf_canonical : NULL,
                                         conf_legacy[0] ? conf_legacy : NULL,
                                         NULL, NULL);
    return nvmtl_nmxvt_registration_allowed(0x1002u, process_name, en);
}

// -------------------------------------------------------------------------------------------------
// Lazy dylib delegation to /Library/GPUBundles/nvmtl/libphxvcnvt.dylib
// -------------------------------------------------------------------------------------------------

typedef int32_t (*PhxCreateInstanceFn)(uint32_t codecType, CFAllocatorRef allocator,
                                       void **instanceOut);
typedef int (*PhxRegisterFn)(int rating);

static pthread_mutex_t g_delegate_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_delegate_handle = NULL;
static PhxCreateInstanceFn g_delegate_create = NULL;
static PhxCreateInstanceFn g_delegate_create_encoder = NULL;
static PhxRegisterFn g_delegate_register = NULL;
static bool g_delegate_attempted = false;
static bool g_delegate_registered = false;

static void phx_load_delegate_locked(void) {
    if (g_delegate_attempted)
        return;
    g_delegate_attempted = true;

    const char *path = PHX_VCN_PLUGIN_DEFAULT_DYLIB;
    if (!PhxVcnPluginPathIsRootOwnedSafe(path))
        return;

    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return;

    g_delegate_handle = h;
    // Direct factory symbols (available when libphxvcnvt exports them).
    g_delegate_create = (PhxCreateInstanceFn)dlsym(h, "PhxVcnVtCreateInstance");
    g_delegate_create_encoder = (PhxCreateInstanceFn)dlsym(h, "PhxVcnVtCreateEncoderInstance");
    // Always resolve NMXVT_Register so dynamic VT registration + encoder hooks stay synchronized.
    g_delegate_register = (PhxRegisterFn)dlsym(h, "NMXVT_Register");
}

// Best-effort synchronization with libphxvcnvt's NMXVT_Register() (runs once per process).
// Safe inside CoreMedia plug-in load/factory paths because it is gated by ProcessAllowed,
// NVMTL_VCNVT=1, and root-only file ownership.
PHX_VCN_PLUGIN_EXPORT int PhxVcnVideoDecoder_EnsureRegistered(void) {
    const char *me = getprogname();
    if (!PhxVcnPluginEvaluateGateWithConf(me, PHX_VCN_PLUGIN_DEFAULT_CONF, 1))
        return -1;

    pthread_mutex_lock(&g_delegate_lock);
    phx_load_delegate_locked();
    PhxRegisterFn reg = g_delegate_register;
    bool already = g_delegate_registered;
    if (reg && !already)
        g_delegate_registered = true;
    pthread_mutex_unlock(&g_delegate_lock);

    if (!reg)
        return -1;
    if (already)
        return 0;
    return reg(PHX_VCN_PLUGIN_DEFAULT_RATING);
}

// CoreMedia CMClassImplementations entry point referenced by Info.plist CMFactoryFunction.
// Signature matches VTVideoDecoderFunction_CreateInstance and Apple's shipped plug-ins:
//   OSStatus CreateInstance(FourCharCode codecType, CFAllocatorRef allocator, void **instanceOut)
PHX_VCN_PLUGIN_EXPORT OSStatus PhxVcnVideoDecoder_CreateInstance(FourCharCode codecType,
                                                                 CFAllocatorRef allocator,
                                                                 void **instanceOut) {
    if (!instanceOut)
        return kPhxVtBadDataErr;
    *instanceOut = NULL;

    const char *me = getprogname();
    if (!PhxVcnPluginEvaluateGateWithConf(me, PHX_VCN_PLUGIN_DEFAULT_CONF, 1))
        return kPhxVtCouldNotFindDecoderErr;

    if (!phx_vcn_plugin_codec_allowed((uint32_t)codecType))
        return kPhxVtCouldNotFindDecoderErr;

    pthread_mutex_lock(&g_delegate_lock);
    phx_load_delegate_locked();
    PhxCreateInstanceFn create_fn = g_delegate_create;
    PhxRegisterFn reg_fn = g_delegate_register;
    bool need_reg = (reg_fn != NULL && !g_delegate_registered);
    if (need_reg)
        g_delegate_registered = true;
    pthread_mutex_unlock(&g_delegate_lock);

    if (need_reg)
        (void)reg_fn(PHX_VCN_PLUGIN_DEFAULT_RATING);

    if (!create_fn) {
        // Fail closed when libphxvcnvt.dylib does not export PhxVcnVtCreateInstance yet;
        // VideoToolbox cleanly falls back to dynamic NMXVT_Register entries or Apple SW decoders.
        return kPhxVtCouldNotFindDecoderErr;
    }

    return (OSStatus)create_fn((uint32_t)codecType, allocator, instanceOut);
}

// CoreMedia CMClassImplementations videoencoder entry point referenced by Info.plist
// CMFactoryFunction for H.264 ('avc1') and HEVC ('hvc1'). Mirrors the decoder gate and
// root-owned delegate checks; unsupported codecs, WindowServer, disabled gates and a missing
// libphxvcnvt encoder export all fail closed so VideoToolbox falls back to software encode.
PHX_VCN_PLUGIN_EXPORT OSStatus PhxVcnVideoEncoder_CreateInstance(FourCharCode codecType,
                                                                 CFAllocatorRef allocator,
                                                                 void **instanceOut) {
    if (!instanceOut)
        return kPhxVtBadDataErr;
    *instanceOut = NULL;

    const char *me = getprogname();
    if (!PhxVcnPluginEncoderEnabled() || !PhxVcnPluginEncoderProcessAllowed(me))
        return kPhxVtCouldNotFindEncoderErr;
    if (!PhxVcnPluginEvaluateGateWithConf(me, PHX_VCN_PLUGIN_DEFAULT_CONF, 1))
        return kPhxVtCouldNotFindEncoderErr;

    if ((uint32_t)codecType != 0x61766331u && (uint32_t)codecType != 0x68766331u)
        return kPhxVtCouldNotFindEncoderErr;

    pthread_mutex_lock(&g_delegate_lock);
    phx_load_delegate_locked();
    PhxCreateInstanceFn create_fn = g_delegate_create_encoder;
    pthread_mutex_unlock(&g_delegate_lock);

    if (!create_fn)
        return kPhxVtCouldNotFindEncoderErr;
    return (OSStatus)create_fn((uint32_t)codecType, allocator, instanceOut);
}
