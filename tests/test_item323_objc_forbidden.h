/*
 * NullArc Item 323 Objective-C production-integration instrumentation.
 * Force-included only when compiling the NVMTLDevice.m umbrella and the native
 * frontend loader for tests/test_item323_objc_strict_compute.m. Dynamic loader
 * and subprocess edges are routed through test counters so strict mode can
 * prove it never loads libLLVM, air-opt, the legacy translator or Vulkan/RADV.
 * SPDX-License-Identifier: MIT
 */
#ifndef ITEM323_OBJC_FORBIDDEN_H
#define ITEM323_OBJC_FORBIDDEN_H
#include <dlfcn.h>
#include <spawn.h>
void *item323_dlopen(const char *path, int mode);
void *item323_dlsym(void *handle, const char *symbol);
int item323_posix_spawn(pid_t *pid, const char *path,
                        const posix_spawn_file_actions_t *file_actions,
                        const posix_spawnattr_t *attrp,
                        char *const argv[], char *const envp[]);
#define dlopen item323_dlopen
#define dlsym item323_dlsym
#define posix_spawn item323_posix_spawn
#endif
