/*
 * Item 318 production strict path forbidden-call instrumentation.
 * Force-included only when compiling the strict loader/gateway/decoder test
 * objects; any future call through these forbidden loader/subprocess/LLVM
 * edges fails or increments the shared counter instead of running.
 */
#ifndef NVMTL_TEST_ITEM318_FORBIDDEN_CALLS_H
#define NVMTL_TEST_ITEM318_FORBIDDEN_CALLS_H
extern int g_forbidden_calls;
void *nvmtl_test_forbidden_dlopen(const char *path, int mode);
void *nvmtl_test_forbidden_dlsym(void *handle, const char *sym);
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[]);
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m);
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o);
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o);
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void);
#define dlopen nvmtl_test_forbidden_dlopen
#define dlsym nvmtl_test_forbidden_dlsym
#define posix_spawn nvmtl_test_forbidden_posix_spawn
#define LLVMParseBitcodeInContext2 nvmtl_test_forbidden_LLVMParseBitcodeInContext2
#define LLVMRunPasses nvmtl_test_forbidden_LLVMRunPasses
#define nvmtl_run_air_opt nvmtl_test_forbidden_nvmtl_run_air_opt
#define nvmtl_xlate_ready nvmtl_test_forbidden_nvmtl_xlate_ready
#endif
