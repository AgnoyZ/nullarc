/*
 * NullArc - Item 338 (stage 3I) strict Objective-C bridge declarations.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Lightweight header deliberately free of native 3E/3D integration headers so
 * it can be included next to NVMTLObjects.h without colliding with the
 * production plugin's existing enum names. The full C ABI lives in
 * nvmtl_native_frontend.h and is compiled in separate translation units.
 */
#ifndef NVMTL_NATIVE_FRONTEND_OBJC_H
#define NVMTL_NATIVE_FRONTEND_OBJC_H

#include <stddef.h>
#include <stdint.h>
#include "nvmtl_native_frontend_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Values match NVMTL_NATIVE_PLAN_PASS_COMPUTE / _RENDER. */
#define NVMTL_NATIVE_FRONTEND_OBJC_KIND_COMPUTE 1u
#define NVMTL_NATIVE_FRONTEND_OBJC_KIND_RENDER  2u

struct nvmtl_native_frontend;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t accepted;
    int32_t status;          /* nvmtl_native_frontend_status_t */
    int64_t terminal_status; /* nvmtl_n3d_status_t */
    uint64_t cmdbuf;
    uint64_t queue;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    uint64_t plan;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    uint32_t reserved;
    char err[256];
} nvmtl_native_frontend_objc_commit_result_t;

typedef struct {
    uint32_t kind; /* NVMTL_NATIVE_FRONTEND_OBJC_KIND_* */
    uint32_t reserved;
    const void *capture;
} nvmtl_native_frontend_objc_source_t;

typedef struct {
    uint64_t cmdbuf;
    uint64_t objc_token;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    uint64_t plan;
    int64_t status; /* nvmtl_n3d_status_t */
    int32_t frontend_status;
    uint32_t timed_out_before_resolution;
    uint32_t resource_count;
    uint64_t resources[32];
    char message[192];
} nvmtl_native_frontend_objc_terminal_t;

/* Optional status: an adapter wrapper with no direct frontend configuration
 * can be created by tests/production callers via nvmtl_native_frontend_create;
 * bind attaches the ObjC terminal bridge listener. */
int nvmtl_native_frontend_objc_available(void);
int nvmtl_native_frontend_objc_optin_enabled(void);
int nvmtl_native_frontend_objc_bridge_attach(struct nvmtl_native_frontend *fe);
struct nvmtl_native_frontend *nvmtl_native_frontend_objc_bridge_bound(void);
void nvmtl_native_frontend_objc_bind(struct nvmtl_native_frontend *fe);
struct nvmtl_native_frontend *nvmtl_native_frontend_objc_bound(void);

int nvmtl_native_frontend_objc_ensure_queue(struct nvmtl_native_frontend *fe,
                                            uint64_t token, uint64_t *out_handle,
                                            char *err, size_t err_len);
int nvmtl_native_frontend_objc_commit(struct nvmtl_native_frontend *fe,
                                      uint64_t queue_handle, uint64_t objc_token,
                                      const nvmtl_native_frontend_objc_source_t *sources,
                                      uint32_t source_count,
                                      nvmtl_native_frontend_objc_commit_result_t *out,
                                      char *err, size_t err_len);
int nvmtl_native_frontend_objc_cmdbuf_destroy(struct nvmtl_native_frontend *fe,
                                              uint64_t handle);
int nvmtl_native_frontend_objc_queue_detach_token(struct nvmtl_native_frontend *fe,
                                                  uint64_t token);
int nvmtl_native_frontend_objc_queue_destroy(struct nvmtl_native_frontend *fe,
                                             uint64_t handle);
const char *nvmtl_native_frontend_objc_status_name(int64_t status);
const char *nvmtl_native_frontend_objc_frontend_status_name(int32_t status);
int nvmtl_native_frontend_objc_terminal_message(const nvmtl_native_frontend_objc_terminal_t *ev,
                                                char *buf, size_t buf_len);

/* Implemented in the ObjC bridge TU and called by the C bridge listener. */
void nvmtl_native_frontend_objc_deliver_terminal(const nvmtl_native_frontend_objc_terminal_t *ev);

/* Strict commit hook called by -[NVMTLCommandBuffer commit]. Returns 1 when the
 * frontend path handled the commit (accepted or refused), 0 to fall through to
 * the unmodified strict refusal path (runtime opt-in off or non-strict CB). */
int nvmtl_native_frontend_objc_handle_commit(void *cb);

#ifdef __cplusplus
}
#endif

#ifdef __OBJC__
@class NVMTLCommandBuffer;
@class NVMTLCommandQueue;
@interface NVMTLCommandBuffer (Item338NativeFrontend)
- (uint64_t)nvmtlNativeFrontendHandle;
@end
@interface NVMTLCommandQueue (Item338NativeFrontend)
- (uint64_t)nvmtlNativeFrontendHandle;
- (BOOL)nvmtlNativeFrontendCommitBatch:(NSArray<NVMTLCommandBuffer *> *)buffers
                                  error:(NSError **)error;
@end
#endif

#endif /* NVMTL_NATIVE_FRONTEND_OBJC_H */
