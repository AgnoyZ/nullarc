/*
 * NullArc P1-A offline harness instrumentation header (forced-include).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Redirects every external loader / IOKit / host-file boundary call made by
 * the production umbrella translation unit to counting stubs that never
 * forward to real host services. System declarations are included BEFORE the
 * function-like macros so the headers stay consistent.
 */
#ifndef NULLARC_P1_PROD_ZERODEP_INSTRUMENT_H
#define NULLARC_P1_PROD_ZERODEP_INSTRUMENT_H

#include <dlfcn.h>
#include <spawn.h>
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdarg.h>

/* ---- external dynamic loading / subprocess ---- */
#define dlopen(...) p1a_dlopen(__VA_ARGS__)
#define dlsym(...) p1a_dlsym(__VA_ARGS__)
#define dlclose(...) p1a_dlclose(__VA_ARGS__)
#define dlerror(...) p1a_dlerror(__VA_ARGS__)
#define posix_spawn(...) p1a_posix_spawn(__VA_ARGS__)
#define posix_spawnp(...) p1a_posix_spawnp(__VA_ARGS__)

/* ---- IOKit ---- */
#define IORegistryEntryGetRegistryEntryID(...) p1a_IORegistryEntryGetRegistryEntryID(__VA_ARGS__)
#define IORegistryEntryGetParentEntry(...) p1a_IORegistryEntryGetParentEntry(__VA_ARGS__)
#define IORegistryEntryCreateCFProperty(...) p1a_IORegistryEntryCreateCFProperty(__VA_ARGS__)
#define IOObjectConformsTo(...) p1a_IOObjectConformsTo(__VA_ARGS__)
#define IOServiceGetMatchingService(...) p1a_IOServiceGetMatchingService(__VA_ARGS__)
#define IOServiceGetMatchingServices(...) p1a_IOServiceGetMatchingServices(__VA_ARGS__)
#define IOIteratorNext(...) p1a_IOIteratorNext(__VA_ARGS__)
#define IOObjectRelease(...) p1a_IOObjectRelease(__VA_ARGS__)
#define IOServiceMatching(...) p1a_IOServiceMatching(__VA_ARGS__)
#define IOServiceOpen(...) p1a_IOServiceOpen(__VA_ARGS__)
#define IOServiceClose(...) p1a_IOServiceClose(__VA_ARGS__)
#define IOConnectCallScalarMethod(...) p1a_IOConnectCallScalarMethod(__VA_ARGS__)
#define IOConnectCallStructMethod(...) p1a_IOConnectCallStructMethod(__VA_ARGS__)
#define IOConnectCallMethod(...) p1a_IOConnectCallMethod(__VA_ARGS__)
#define IOConnectMapMemory64(...) p1a_IOConnectMapMemory64(__VA_ARGS__)
#define IOConnectUnmapMemory64(...) p1a_IOConnectUnmapMemory64(__VA_ARGS__)

/* ---- host queries / host files ---- */
#define sysctlbyname(...) p1a_sysctlbyname(__VA_ARGS__)
#define open(...) p1a_open(__VA_ARGS__)
#define fopen(...) p1a_fopen(__VA_ARGS__)
#define access(...) p1a_access(__VA_ARGS__)
#define lstat(...) p1a_lstat(__VA_ARGS__)

/* ---- stub prototypes (implemented by the offline test harness) ---- */
void *p1a_dlopen(const char *path, int mode);
void *p1a_dlsym(void *handle, const char *symbol);
int p1a_dlclose(void *handle);
char *p1a_dlerror(void);
int p1a_posix_spawn(pid_t *pid, const char *path,
                    const posix_spawn_file_actions_t *fa,
                    const posix_spawnattr_t *attr,
                    char *const argv[], char *const envp[]);
int p1a_posix_spawnp(pid_t *pid, const char *path,
                     const posix_spawn_file_actions_t *fa,
                     const posix_spawnattr_t *attr,
                     char *const argv[], char *const envp[]);

kern_return_t p1a_IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry, uint64_t *entryID);
kern_return_t p1a_IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane,
                                                io_registry_entry_t *parent);
CFTypeRef p1a_IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key,
                                              CFAllocatorRef allocator, IOOptionBits options);
boolean_t p1a_IOObjectConformsTo(io_object_t object, const io_name_t className);
io_service_t p1a_IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
kern_return_t p1a_IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching,
                                               io_iterator_t *existing);
io_object_t p1a_IOIteratorNext(io_iterator_t iterator);
kern_return_t p1a_IOObjectRelease(io_object_t object);
CFMutableDictionaryRef p1a_IOServiceMatching(const char *name);
kern_return_t p1a_IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type,
                                io_connect_t *connect);
kern_return_t p1a_IOServiceClose(io_connect_t connect);
kern_return_t p1a_IOConnectCallScalarMethod(io_connect_t connection, uint32_t selector,
                                            const uint64_t *input, uint32_t inputCnt,
                                            uint64_t *output, uint32_t *outputCnt);
kern_return_t p1a_IOConnectCallStructMethod(io_connect_t connection, uint32_t selector,
                                            const void *inputStruct, size_t inputStructCnt,
                                            void *outputStruct, size_t *outputStructCnt);
kern_return_t p1a_IOConnectCallMethod(io_connect_t connection, uint32_t selector,
                                      const uint64_t *input, uint32_t inputCnt,
                                      const void *inputStruct, size_t inputStructCnt,
                                      uint64_t *output, uint32_t *outputCnt,
                                      void *outputStruct, size_t *outputStructCnt);
kern_return_t p1a_IOConnectMapMemory64(io_connect_t connection, uint32_t memoryType,
                                       task_port_t intoTask, mach_vm_address_t *atAddress,
                                       mach_vm_size_t *ofSize, IOOptionBits options);
kern_return_t p1a_IOConnectUnmapMemory64(io_connect_t connection, uint32_t memoryType,
                                         task_port_t fromTask, mach_vm_address_t atAddress);

int p1a_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                     void *newp, size_t newlen);
int p1a_open(const char *path, int flags, ...);
FILE *p1a_fopen(const char *path, const char *mode);
int p1a_access(const char *path, int amode);
int p1a_lstat(const char *path, struct stat *buf);

#endif /* NULLARC_P1_PROD_ZERODEP_INSTRUMENT_H */
