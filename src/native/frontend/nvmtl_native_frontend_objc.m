/*
 * NullArc - Item 338 (stage 3I) strict Objective-C frontend bridge.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Compiled ONLY in the independent NVMTL_NATIVE_FRONTEND image as its own
 * translation unit. Maps real strict NVMTLDevice/NVMTLCommandQueue/
 * NVMTLCommandBuffer captures to the pure-C frontend adapter through the
 * lightweight bridge declarations (no 3H/native headers in this TU). The
 * default production NVMTLDriver.bundle is unchanged and does not compile it.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdlib.h>
#include <string.h>

void nvlog(const char *fmt, ...);
@interface MTLIOAccelDevice : NSObject
@end

#import "NVMTLObjects.h"
#include "nvmtl_native_frontend_objc.h"

#include <objc/runtime.h>

static struct nvmtl_native_frontend *g_item338_fe;
static char g_item338_key_state;
static char g_item338_key_queue;
static NSHashTable *g_item338_states;
static NSObject *g_item338_state_lock;

@interface NVMTLCommandBuffer (Item338FrontendPrivate)
- (void)nvmtlMarkScheduled;
- (void)nvmtlNativeFrontendCompleteWithStatus:(MTLCommandBufferStatus)status
                                      message:(NSString *)message;
@end

@interface NVMTLFrontendCBState : NSObject {
@public
    uint64_t handle;
    BOOL completed;
    BOOL destroyOnDealloc;
    __weak NVMTLCommandBuffer *cb;
}
@end

@implementation NVMTLFrontendCBState
- (void)dealloc {
    if (destroyOnDealloc && handle != 0u && g_item338_fe)
        (void)nvmtl_native_frontend_objc_cmdbuf_destroy(g_item338_fe, handle);
}
@end

@interface NVMTLFrontendQueueState : NSObject {
@public
    uint64_t token;
    uint64_t handle;
}
@end

@implementation NVMTLFrontendQueueState
- (void)dealloc {
    if (g_item338_fe) {
        if (token != 0u)
            (void)nvmtl_native_frontend_objc_queue_detach_token(g_item338_fe, token);
        if (handle != 0u)
            (void)nvmtl_native_frontend_objc_queue_destroy(g_item338_fe, handle);
    }
}
@end

static void item338_state_setup(void) {
    if (!g_item338_states) g_item338_states = [NSHashTable weakObjectsHashTable];
    if (!g_item338_state_lock) g_item338_state_lock = [NSObject new];
}

static void item338_attach_state(NVMTLCommandBuffer *cb, uint64_t handle, BOOL destroyOnDealloc)
{
    item338_state_setup();
    NVMTLFrontendCBState *st = [NVMTLFrontendCBState new];
    st->handle = handle;
    st->completed = NO;
    st->destroyOnDealloc = destroyOnDealloc;
    st->cb = cb;
    objc_setAssociatedObject(cb, &g_item338_key_state, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    @synchronized (g_item338_state_lock) {
        [g_item338_states addObject:st];
    }
}

static void item338_complete_error(NVMTLCommandBuffer *cb, NSString *message)
{
    if (!cb) return;
    [cb nvmtlNativeFrontendCompleteWithStatus:MTLCommandBufferStatusError
                                      message:message ?: @"native frontend command buffer failed"];
}

void nvmtl_native_frontend_objc_deliver_terminal(const nvmtl_native_frontend_objc_terminal_t *ev)
{
    if (!ev) return;
    item338_state_setup();
    NSMutableArray<NVMTLCommandBuffer *> *to_complete = [NSMutableArray array];
    @synchronized (g_item338_state_lock) {
        for (NVMTLFrontendCBState *st in g_item338_states) {
            if (!st || st->handle != ev->cmdbuf || st->completed) continue;
            st->completed = YES;
            NVMTLCommandBuffer *cb = st->cb;
            if (cb) [to_complete addObject:cb];
        }
    }
    MTLCommandBufferStatus mstatus = (ev->status == 0)
        ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
    NSString *msg = nil;
    if (ev->status != 0) {
        char buf[192];
        if (ev->message[0]) {
            msg = [NSString stringWithUTF8String:ev->message];
        } else if (nvmtl_native_frontend_objc_terminal_message(ev, buf, sizeof buf) == 0 &&
                   buf[0]) {
            msg = [NSString stringWithUTF8String:buf];
        } else {
            msg = @"native frontend submission failed";
        }
    }
    for (NVMTLCommandBuffer *cb in to_complete) {
        [cb nvmtlNativeFrontendCompleteWithStatus:mstatus message:msg];
    }
}

static int item338_validate_capture(NVMTLCommandBuffer *cb,
                                    nvmtl_native_frontend_objc_source_t *out_source,
                                    NSString **out_message)
{
    if (out_message) *out_message = nil;
    if (!cb) {
        if (out_message) *out_message = @"native frontend refused: nil command buffer";
        return -22;
    }
    if (cb->_nEnc > cb->_nEnd) {
        if (out_message)
            *out_message = @"native frontend refused: endEncoding is required before commit";
        return -37;
    }
    char verr[256];
    verr[0] = 0;
    if (cb->_strictRenderCapture) {
        if (cb->_strictCapture &&
            nvmtl_air_compute_capture_dispatch_count(cb->_strictCapture) != 0u) {
            if (out_message)
                *out_message = @"native frontend refused: mixed compute and render captures";
            return -45;
        }
        int crc = nvmtl_air_render_capture_validate(cb->_strictRenderCapture, verr, sizeof verr);
        if (crc != NVMTL_AIR_RENDER_OK) {
            if (out_message)
                *out_message = [NSString stringWithFormat:
                    @"native frontend refused: render capture invalid (%s): %s",
                    nvmtl_air_render_status_str(crc), verr[0] ? verr : "invalid"];
            return crc;
        }
        memset(out_source, 0, sizeof(*out_source));
        out_source->kind = NVMTL_NATIVE_FRONTEND_OBJC_KIND_RENDER;
        out_source->capture = (const void *)cb->_strictRenderCapture;
        return 0;
    }
    if (cb->_strictCapture) {
        int crc = nvmtl_air_compute_capture_validate(cb->_strictCapture, verr, sizeof verr);
        if (crc != NVMTL_AIR_COMPUTE_OK) {
            if (out_message)
                *out_message = [NSString stringWithFormat:
                    @"native frontend refused: compute capture invalid (%s): %s",
                    nvmtl_air_compute_status_str(crc), verr[0] ? verr : "invalid"];
            return crc;
        }
        memset(out_source, 0, sizeof(*out_source));
        out_source->kind = NVMTL_NATIVE_FRONTEND_OBJC_KIND_COMPUTE;
        out_source->capture = (const void *)cb->_strictCapture;
        return 0;
    }
    if (out_message) *out_message = @"native frontend refused: no strict capture on command buffer";
    return -37;
}

static int item338_ensure_queue(NVMTLCommandQueue *queue, uint64_t *out_handle)
{
    if (!g_item338_fe || !queue) return -101;
    uint64_t token = (uint64_t)(uintptr_t)(__bridge void *)queue;
    uint64_t h = 0u;
    int rc = nvmtl_native_frontend_objc_ensure_queue(g_item338_fe, token, &h, NULL, 0);
    if (rc != 0) return rc;
    if (!objc_getAssociatedObject(queue, &g_item338_key_queue)) {
        NVMTLFrontendQueueState *qs = [NVMTLFrontendQueueState new];
        qs->token = token;
        qs->handle = h;
        objc_setAssociatedObject(queue, &g_item338_key_queue, qs,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    if (out_handle) *out_handle = h;
    return 0;
}

int nvmtl_native_frontend_objc_available(void) { return 1; }

int nvmtl_native_frontend_objc_optin_enabled(void)
{
    const char *v = getenv("NVMTL_NATIVE_FRONTEND");
    return v && v[0] == '1' && v[1] == '\0';
}

void nvmtl_native_frontend_objc_bind(struct nvmtl_native_frontend *fe)
{
    g_item338_fe = fe;
    item338_state_setup();
    if (fe) (void)nvmtl_native_frontend_objc_bridge_attach(fe);
}

struct nvmtl_native_frontend *nvmtl_native_frontend_objc_bound(void)
{
    return g_item338_fe;
}

static void item338_mark_committed(NVMTLCommandBuffer *cb)
{
    if (!cb) return;
    [cb->_completionCondition lock];
    cb->_committed = YES;
    cb->_commitMarking = NO;
    if (!cb->_executionDone) cb->_cbstatus = MTLCommandBufferStatusCommitted;
    [cb->_completionCondition unlock];
    [cb nvmtlMarkScheduled];
}

int nvmtl_native_frontend_objc_handle_commit(void *opaque_cb)
{
    NVMTLCommandBuffer *cb = (__bridge NVMTLCommandBuffer *)opaque_cb;
    if (!cb) return 0;
    if (!nvmtl_native_frontend_objc_optin_enabled()) return 0;
    if (!cb->_strictRenderCapture && !cb->_strictCapture) return 0;

    if (!g_item338_fe) {
        item338_complete_error(cb, @"native frontend backend unavailable: missing 3H integration backend (strict refusal)");
        return 1;
    }

    nvmtl_native_frontend_objc_source_t src;
    memset(&src, 0, sizeof src);
    NSString *vmsg = nil;
    int vrc = item338_validate_capture(cb, &src, &vmsg);
    if (vrc != 0) {
        item338_complete_error(cb, vmsg ?: @"native frontend refused: invalid strict capture");
        return 1;
    }
    NVMTLCommandQueue *queue = cb->_queue;
    uint64_t qh = 0u;
    int qrc = item338_ensure_queue(queue, &qh);
    if (qrc != 0) {
        item338_complete_error(cb, [NSString stringWithFormat:
            @"native frontend refused: queue registration failed (%d)", qrc]);
        return 1;
    }
    nvmtl_native_frontend_objc_commit_result_t res;
    memset(&res, 0, sizeof res);
    char ferr[256];
    ferr[0] = 0;
    int crc = nvmtl_native_frontend_objc_commit(
        g_item338_fe, qh, (uint64_t)(uintptr_t)(__bridge void *)cb, &src, 1u,
        &res, ferr, sizeof ferr);
    if (crc != 0 || !res.accepted) {
        NSString *msg;
        if (res.err[0]) {
            msg = [NSString stringWithFormat:@"native frontend refused: %s", res.err];
        } else if (ferr[0]) {
            msg = [NSString stringWithFormat:@"native frontend refused: %s", ferr];
        } else {
            msg = [NSString stringWithFormat:@"native frontend refused (%s)",
                    nvmtl_native_frontend_objc_frontend_status_name((int32_t)crc)];
        }
        item338_complete_error(cb, msg);
        return 1;
    }
    item338_attach_state(cb, res.cmdbuf, YES);
    item338_mark_committed(cb);
    return 1;
}

@implementation NVMTLCommandBuffer (Item338NativeFrontend)

- (void)nvmtlNativeFrontendCompleteWithStatus:(MTLCommandBufferStatus)status
                                      message:(NSString *)message
{
    [self nvmtlMarkScheduled];
    if (status == MTLCommandBufferStatusCompleted) {
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_COMPLETED);
    } else {
        NSError *err = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                           code:MTLCommandBufferErrorInternal
                                       userInfo:@{ NSLocalizedDescriptionKey:
                                                       message ?: @"native frontend command buffer failed" }];
        [self nvmtlRecordEncodingError:err];
        (void)nvmtl_cb_finalize(&_fault, NVMTL_CB_OUTCOME_ERROR);
    }
    [_completionCondition lock];
    _cbstatus = status;
    _executionDone = YES;
    [_completionCondition broadcast];
    [_completionCondition unlock];
    [_scratch removeAllObjects];
    [(NVMTLResSet *)_resources removeAllObjects];
    [self nvmtlFinishCallbacks];
}

- (uint64_t)nvmtlNativeFrontendHandle
{
    NVMTLFrontendCBState *st = objc_getAssociatedObject(self, &g_item338_key_state);
    return st ? st->handle : 0u;
}

@end

@implementation NVMTLCommandQueue (Item338NativeFrontend)

- (uint64_t)nvmtlNativeFrontendHandle
{
    if (!g_item338_fe) return 0u;
    uint64_t token = (uint64_t)(uintptr_t)(__bridge void *)self;
    uint64_t h = 0u;
    if (nvmtl_native_frontend_objc_ensure_queue(g_item338_fe, token, &h, NULL, 0) != 0)
        return 0u;
    return h;
}

- (BOOL)nvmtlNativeFrontendCommitBatch:(NSArray<NVMTLCommandBuffer *> *)buffers
                                  error:(NSError **)error
{
    if (error) *error = nil;
    if (!nvmtl_native_frontend_objc_optin_enabled()) {
        if (error)
            *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                         code:MTLCommandBufferErrorInternal
                                     userInfo:@{ NSLocalizedDescriptionKey:
                                                     @"native frontend opt-in is disabled" }];
        return NO;
    }
    if (!g_item338_fe) {
        if (error)
            *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                         code:MTLCommandBufferErrorInternal
                                     userInfo:@{ NSLocalizedDescriptionKey:
                                                     @"native frontend backend unavailable: missing 3H integration backend" }];
        return NO;
    }
    if (!buffers || buffers.count == 0u || buffers.count > 16u) {
        if (error)
            *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                         code:MTLCommandBufferErrorInternal
                                     userInfo:@{ NSLocalizedDescriptionKey:
                                                     @"native frontend batch refused: invalid command buffer list" }];
        return NO;
    }
    uint64_t qh = 0u;
    if (item338_ensure_queue(self, &qh) != 0) {
        if (error)
            *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                         code:MTLCommandBufferErrorInternal
                                     userInfo:@{ NSLocalizedDescriptionKey:
                                                     @"native frontend batch refused: queue registration failed" }];
        return NO;
    }
    nvmtl_native_frontend_objc_source_t srcs[16];
    memset(srcs, 0, sizeof srcs);
    NVMTLCommandBuffer *cbs[16];
    memset(cbs, 0, sizeof cbs);
    NSUInteger n = buffers.count;
    for (NSUInteger i = 0u; i < n; i++) {
        id obj = buffers[i];
        if (![obj isKindOfClass:[NVMTLCommandBuffer class]]) {
            NSString *msg = @"native frontend batch refused: foreign buffer";
            for (NSUInteger j = 0u; j < i; j++)
                if (cbs[j]) item338_complete_error(cbs[j], msg);
            if (error)
                *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                             code:MTLCommandBufferErrorInternal
                                         userInfo:@{ NSLocalizedDescriptionKey: msg }];
            return NO;
        }
        NVMTLCommandBuffer *cb = (NVMTLCommandBuffer *)obj;
        cbs[i] = cb;
        if (cb->_committed || cb->_queue != self) {
            NSString *msg = cb->_queue != self
                ? @"native frontend batch refused: command buffer belongs to another queue"
                : @"native frontend batch refused: command buffer already committed";
            for (NSUInteger j = 0u; j <= i; j++)
                if (cbs[j]) item338_complete_error(cbs[j], msg);
            if (error)
                *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                             code:MTLCommandBufferErrorInternal
                                         userInfo:@{ NSLocalizedDescriptionKey: msg }];
            return NO;
        }
        NSString *vmsg = nil;
        int vrc = item338_validate_capture(cb, &srcs[i], &vmsg);
        if (vrc != 0) {
            NSString *msg = vmsg ?: @"native frontend batch refused: invalid strict capture";
            for (NSUInteger j = 0u; j <= i; j++)
                if (cbs[j]) item338_complete_error(cbs[j], msg);
            if (error)
                *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                             code:MTLCommandBufferErrorInternal
                                         userInfo:@{ NSLocalizedDescriptionKey: msg }];
            return NO;
        }
    }
    nvmtl_native_frontend_objc_commit_result_t res;
    memset(&res, 0, sizeof res);
    char ferr[256];
    ferr[0] = 0;
    int crc = nvmtl_native_frontend_objc_commit(
        g_item338_fe, qh, (uint64_t)(uintptr_t)(__bridge void *)cbs[0], srcs, (uint32_t)n,
        &res, ferr, sizeof ferr);
    if (crc != 0 || !res.accepted) {
        NSString *msg = res.err[0]
            ? [NSString stringWithFormat:@"native frontend batch refused: %s", res.err]
            : (ferr[0] ? [NSString stringWithFormat:@"native frontend batch refused: %s", ferr]
                       : @"native frontend batch refused: submission not accepted");
        for (NSUInteger j = 0u; j < n; j++)
            item338_complete_error(cbs[j], msg);
        if (error)
            *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                         code:MTLCommandBufferErrorInternal
                                     userInfo:@{ NSLocalizedDescriptionKey: msg }];
        return NO;
    }
    for (NSUInteger i = 0u; i < n; i++) {
        item338_attach_state(cbs[i], res.cmdbuf, YES);
        item338_mark_committed(cbs[i]);
    }
    return YES;
}

@end
