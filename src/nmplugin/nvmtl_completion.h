/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_COMPLETION_H
#define NVMTL_COMPLETION_H
/*
 * Command-buffer completion and first-failure state.
 *
 * A Metal command buffer has one outcome. Once its first error is recorded (an encoding refusal, a failed
 * vkQueueSubmit, VK_ERROR_DEVICE_LOST from vkWaitForFences, a publication failure) later errors must not replace
 * it: that first cause is what the app's -[MTLCommandBuffer error] and completion callbacks report. The final
 * transition and the dispatch of the completion handlers each happen exactly once, even when the completion path
 * is entered twice (the synchronous pump and the asynchronous worker can both reach it) or when handlers are
 * added after completion. note_fault and finalize share one lock: a fault accepted before the transition forces
 * ERROR, and a fault offered after it is refused rather than rewriting the completed outcome.
 *
 * This header is deliberately free of Metal and Vulkan headers so the state machine can be exercised against a
 * fake backend on a machine with no GPU. The driver maps NVMTL_CB_FAULT_LOST to MTLCommandBufferErrorDeviceRemoved
 * and every other fault to MTLCommandBufferErrorInternal.
 */
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#ifdef __cplusplus
#include <atomic>
#define NVMTL_CB_ATOMIC_INT  std::atomic<int>
#define NVMTL_CB_ATOMIC_UINT std::atomic<unsigned int>
#define NVMTL_CB_ATOMIC_INIT(p, v) (p)->store((v), std::memory_order_relaxed)
#define NVMTL_CB_ATOMIC_STORE_REL(p, v) (p)->store((v), std::memory_order_release)
#define NVMTL_CB_ATOMIC_CAS_WEAK(p, exp, des) \
    (p)->compare_exchange_weak(*(exp), (des), std::memory_order_acquire, std::memory_order_relaxed)
#define NVMTL_CB_ATOMIC_CAS_STRONG(p, exp, des) \
    (p)->compare_exchange_strong(*(exp), (des), std::memory_order_acq_rel, std::memory_order_acquire)
#define NVMTL_CB_ATOMIC_FETCH_ADD(p, v) (p)->fetch_add((v), std::memory_order_relaxed)
#else
#include <stdatomic.h>
#define NVMTL_CB_ATOMIC_INT  atomic_int
#define NVMTL_CB_ATOMIC_UINT atomic_uint
#define NVMTL_CB_ATOMIC_INIT(p, v) atomic_init((p), (v))
#define NVMTL_CB_ATOMIC_STORE_REL(p, v) atomic_store_explicit((p), (v), memory_order_release)
#define NVMTL_CB_ATOMIC_CAS_WEAK(p, exp, des) \
    atomic_compare_exchange_weak_explicit((p), (exp), (des), memory_order_acquire, memory_order_relaxed)
#define NVMTL_CB_ATOMIC_CAS_STRONG(p, exp, des) \
    atomic_compare_exchange_strong_explicit((p), (exp), (des), memory_order_acq_rel, memory_order_acquire)
#define NVMTL_CB_ATOMIC_FETCH_ADD(p, v) atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Vulkan's VkResult values this file names (vulkan_core.h: VK_ERROR_DEVICE_LOST = -4). */
#define NVMTL_VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)
#define NVMTL_VK_ERROR_INITIALIZATION_FAILED (-3)
#define NVMTL_VK_ERROR_DEVICE_LOST (-4)
#define NVMTL_VK_ERROR_UNKNOWN (-13)

/* MTLCommandBufferError codes, kept here so the mapping does not need Metal.framework. */
#define NVMTL_CB_METAL_NONE 0
#define NVMTL_CB_METAL_INTERNAL 1
#define NVMTL_CB_METAL_TIMEOUT 2
#define NVMTL_CB_METAL_PAGE_FAULT 7
#define NVMTL_CB_METAL_OUT_OF_MEMORY 8
#define NVMTL_CB_METAL_DEVICE_REMOVED 11

typedef enum {
    NVMTL_CB_FAULT_NONE = 0,
    NVMTL_CB_FAULT_ENCODING,   /* recording refused by the Metal front end */
    NVMTL_CB_FAULT_SUBMIT,     /* vkEndCommandBuffer / vkQueueSubmit failed without a device loss */
    NVMTL_CB_FAULT_WAIT,       /* vkWaitForFences returned an error other than a lost device */
    NVMTL_CB_FAULT_LOST,       /* VK_ERROR_DEVICE_LOST, or the backend was disabled by an earlier loss */
    NVMTL_CB_FAULT_PUBLISH,    /* the GPU finished but a surface could not be published */
    NVMTL_CB_FAULT_EVENT,      /* an MTLEvent wait/signal could not be honoured */
    NVMTL_CB_FAULT_TIMEOUT,    /* GPU wait timeout without permanent device removal */
    NVMTL_CB_FAULT_PAGE_FAULT  /* GPUVM page fault attributed to this context */
} nvmtl_cb_fault;

typedef enum {
    NVMTL_CB_OUTCOME_PENDING = 0,
    NVMTL_CB_OUTCOME_COMPLETED,
    NVMTL_CB_OUTCOME_ERROR
} nvmtl_cb_outcome;

/* Classify an NSError/MTLCommandBufferError code arriving on a completion path. A DeviceRemoved error is a
 * device loss and must retain NVMTL_CB_FAULT_LOST (so -error keeps MTLCommandBufferErrorDeviceRemoved) instead
 * of being downgraded to an internal submit error; OutOfMemory keeps the existing encoding classification. */
static inline int nvmtl_cb_fault_from_metal_error(int code)
{
    if (code == NVMTL_CB_METAL_DEVICE_REMOVED) return NVMTL_CB_FAULT_LOST;
    if (code == NVMTL_CB_METAL_TIMEOUT) return NVMTL_CB_FAULT_TIMEOUT;
    if (code == NVMTL_CB_METAL_PAGE_FAULT) return NVMTL_CB_FAULT_PAGE_FAULT;
    return code == NVMTL_CB_METAL_OUT_OF_MEMORY ? NVMTL_CB_FAULT_ENCODING : NVMTL_CB_FAULT_SUBMIT;
}

/* Return values of nvmtl_cb_finalize. */
#define NVMTL_CB_FINALIZE_DUPLICATE 0
#define NVMTL_CB_FINALIZE_COMPLETED 1
#define NVMTL_CB_FINALIZE_ERROR 2

/*
 * One short spin lock serializes every mutation and every reader. The two transitions that must not race are
 * note_fault and finalize: whichever takes the lock first defines the order. If a fault gets the lock first,
 * finalize sees recorded and publishes ERROR even when the caller asked for COMPLETED. If finalize gets it first,
 * a later fault is refused (returns 0) and cannot mutate the completed outcome or the retained cause.
 */
typedef struct {
    NVMTL_CB_ATOMIC_INT lock;        /* 0 = free, 1 = held; held for a few field copies, never across a callback */
    int recorded;                    /* the first fault has been accepted and its fields are final */
    int fault;                       /* nvmtl_cb_fault */
    int vk_result;                   /* VkResult behind the fault, 0 when the fault was not Vulkan's */
    char detail[192];                /* stage name for submit/wait faults, message for the others */
    int finalized;                   /* exactly one caller wins the completion transition */
    int outcome;                     /* nvmtl_cb_outcome once finalized */
    NVMTL_CB_ATOMIC_INT callbacks_dispatched; /* exactly one caller takes the completed handler list */
    NVMTL_CB_ATOMIC_UINT late_callbacks;      /* handlers added after completion; each is dispatched once */
} nvmtl_cb_state;

static inline void nvmtl_cb_lock(nvmtl_cb_state *s)
{
    int expected = 0;
    while (!NVMTL_CB_ATOMIC_CAS_WEAK(&s->lock, &expected, 1)) {
        expected = 0;
        sched_yield();
    }
}

static inline void nvmtl_cb_unlock(nvmtl_cb_state *s)
{
    NVMTL_CB_ATOMIC_STORE_REL(&s->lock, 0);
}

static inline void nvmtl_cb_state_init(nvmtl_cb_state *s)
{
    if (!s) return;
    memset((void *)s, 0, sizeof *s);
    NVMTL_CB_ATOMIC_INIT(&s->lock, 0);
    NVMTL_CB_ATOMIC_INIT(&s->callbacks_dispatched, 0);
    NVMTL_CB_ATOMIC_INIT(&s->late_callbacks, 0);
}

/* 1 when the first fault has been accepted. */
static inline int nvmtl_cb_recorded(nvmtl_cb_state *s)
{
    int v;
    if (!s) return 0;
    nvmtl_cb_lock(s);
    v = s->recorded;
    nvmtl_cb_unlock(s);
    return v != 0;
}

static inline int nvmtl_cb_is_finalized(nvmtl_cb_state *s)
{
    int v;
    if (!s) return 0;
    nvmtl_cb_lock(s);
    v = s->finalized;
    nvmtl_cb_unlock(s);
    return v != 0;
}

static inline int nvmtl_cb_outcome_of(nvmtl_cb_state *s)
{
    int v;
    if (!s) return NVMTL_CB_OUTCOME_PENDING;
    nvmtl_cb_lock(s);
    v = s->finalized ? s->outcome : NVMTL_CB_OUTCOME_PENDING;
    nvmtl_cb_unlock(s);
    return v;
}

/*
 * Retain the first fault. Returns 1 only for the caller that recorded it, so the log line is emitted once and the
 * caller may publish the matching NSError. Later callers, and callers after finalization, leave the state untouched.
 * Rejects NVMTL_CB_FAULT_NONE so a spurious zero fault can never lock out the real first failure.
 */
static inline int nvmtl_cb_note_fault(nvmtl_cb_state *s, int fault, int vk_result, const char *detail)
{
    int accepted = 0;
    if (!s || fault == NVMTL_CB_FAULT_NONE) return 0;
    nvmtl_cb_lock(s);
    if (!s->finalized && !s->recorded) {
        s->recorded = 1;
        s->fault = fault;
        s->vk_result = vk_result;
        if (detail && *detail) {
            strncpy(s->detail, detail, sizeof s->detail - 1);
            s->detail[sizeof s->detail - 1] = 0;
        } else {
            s->detail[0] = 0;
        }
        accepted = 1;
    }
    nvmtl_cb_unlock(s);
    return accepted;
}

/*
 * The one completion transition. Returns NVMTL_CB_FINALIZE_COMPLETED or NVMTL_CB_FINALIZE_ERROR for the caller that
 * owns it, NVMTL_CB_FINALIZE_DUPLICATE otherwise. A fault accepted before this call forces ERROR even when the
 * caller asked for COMPLETED: a fault that wins the serialization point can never be hidden by a successful finish.
 */
static inline int nvmtl_cb_finalize(nvmtl_cb_state *s, int outcome)
{
    int result;
    if (!s) return NVMTL_CB_FINALIZE_DUPLICATE;
    nvmtl_cb_lock(s);
    if (s->finalized) {
        nvmtl_cb_unlock(s);
        return NVMTL_CB_FINALIZE_DUPLICATE;
    }
    s->finalized = 1;
    s->outcome = (s->recorded || outcome != NVMTL_CB_OUTCOME_COMPLETED)
               ? NVMTL_CB_OUTCOME_ERROR : NVMTL_CB_OUTCOME_COMPLETED;
    result = s->outcome == NVMTL_CB_OUTCOME_COMPLETED ? NVMTL_CB_FINALIZE_COMPLETED
                                                      : NVMTL_CB_FINALIZE_ERROR;
    nvmtl_cb_unlock(s);
    return result;
}

/* The one callback-list owner. A second completion path must not run the handlers again. */
static inline int nvmtl_cb_take_callbacks(nvmtl_cb_state *s)
{
    int expected = 0;
    if (!s) return 0;
    return NVMTL_CB_ATOMIC_CAS_STRONG(&s->callbacks_dispatched, &expected, 1) ? 1 : 0;
}

/* A handler added after the completion handlers were taken runs on its own; count it for the census. */
static inline int nvmtl_cb_late_handler(nvmtl_cb_state *s, int completion_ready)
{
    if (!s || !completion_ready) return 0;
    NVMTL_CB_ATOMIC_FETCH_ADD(&s->late_callbacks, 1u);
    return 1;
}

static inline const char *nvmtl_cb_fault_name(int fault)
{
    switch (fault) {
    case NVMTL_CB_FAULT_ENCODING: return "encoding";
    case NVMTL_CB_FAULT_SUBMIT:   return "submit";
    case NVMTL_CB_FAULT_WAIT:     return "wait";
    case NVMTL_CB_FAULT_LOST:     return "device-lost";
    case NVMTL_CB_FAULT_PUBLISH:    return "publish";
    case NVMTL_CB_FAULT_EVENT:      return "event";
    case NVMTL_CB_FAULT_TIMEOUT:    return "timeout";
    case NVMTL_CB_FAULT_PAGE_FAULT: return "page-fault";
    default:                        return "none";
    }
}

static inline const char *nvmtl_vk_result_name(int r)
{
    switch (r) {
    case 0:  return "VK_SUCCESS";
    case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case NVMTL_VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case NVMTL_VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case NVMTL_VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case -5: return "VK_ERROR_MEMORY_MAP_FAILED";
    case -6: return "VK_ERROR_LAYER_NOT_PRESENT";
    case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case -8: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case -10: return "VK_ERROR_TOO_MANY_OBJECTS";
    case -11: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case -12: return "VK_ERROR_FRAGMENTED_POOL";
    case NVMTL_VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
    default: return "VkResult";
    }
}

static inline int nvmtl_cb_metal_code(nvmtl_cb_state *s)
{
    int code;
    if (!s) return NVMTL_CB_METAL_NONE;
    nvmtl_cb_lock(s);
    if (!s->recorded) {
        code = NVMTL_CB_METAL_NONE;
    } else if (s->fault == NVMTL_CB_FAULT_LOST) {
        code = NVMTL_CB_METAL_DEVICE_REMOVED;
    } else if (s->fault == NVMTL_CB_FAULT_TIMEOUT) {
        code = NVMTL_CB_METAL_TIMEOUT;
    } else if (s->fault == NVMTL_CB_FAULT_PAGE_FAULT) {
        code = NVMTL_CB_METAL_PAGE_FAULT;
    } else {
        code = NVMTL_CB_METAL_INTERNAL;
    }
    nvmtl_cb_unlock(s);
    return code;
}

/* One readable sentence naming the retained first cause; never a generic "submission failed". */
static inline const char *nvmtl_cb_cause(nvmtl_cb_state *s, char *buf, size_t n)
{
    char detail[sizeof s->detail];
    int recorded, fault, vk_result;
    if (!s || !buf || !n) return "";
    nvmtl_cb_lock(s);
    recorded = s->recorded;
    fault = s->fault;
    vk_result = s->vk_result;
    memcpy(detail, s->detail, sizeof detail);
    nvmtl_cb_unlock(s);
    if (!recorded) {
        snprintf(buf, n, "no failure recorded");
        return buf;
    }
    switch (fault) {
    case NVMTL_CB_FAULT_ENCODING:
        snprintf(buf, n, "encoding error: %s", detail[0] ? detail : "command buffer refused");
        break;
    case NVMTL_CB_FAULT_SUBMIT:
        if (vk_result)
            snprintf(buf, n, "submission failed: %s (VkResult %d) at %s; first failure retained",
                     nvmtl_vk_result_name(vk_result), vk_result, detail[0] ? detail : "submit");
        else
            snprintf(buf, n, "submission failed: %s; first failure retained",
                     detail[0] ? detail : "submit");
        break;
    case NVMTL_CB_FAULT_WAIT:
        snprintf(buf, n, "fence wait failed: %s (VkResult %d) at %s; first failure retained",
                 nvmtl_vk_result_name(vk_result), vk_result, detail[0] ? detail : "vkWaitForFences");
        break;
    case NVMTL_CB_FAULT_LOST:
        if (vk_result == NVMTL_VK_ERROR_DEVICE_LOST)
            snprintf(buf, n, "device lost: VK_ERROR_DEVICE_LOST (VkResult -4) at %s; first failure retained",
                     detail[0] ? detail : "the Vulkan backend");
        else if (vk_result)
            snprintf(buf, n, "device unavailable: %s (VkResult %d) at %s; first failure retained",
                     nvmtl_vk_result_name(vk_result), vk_result, detail[0] ? detail : "the Vulkan backend");
        else
            snprintf(buf, n, "device unavailable: %s; first failure retained",
                     detail[0] ? detail : "the Vulkan backend was disabled");
        break;
    case NVMTL_CB_FAULT_PUBLISH:
        snprintf(buf, n, "publication failed: %s; first failure retained",
                 detail[0] ? detail : "surface write not published");
        break;
    case NVMTL_CB_FAULT_EVENT:
        snprintf(buf, n, "event failure: %s; first failure retained",
                 detail[0] ? detail : "MTLEvent could not be honoured");
        break;
    case NVMTL_CB_FAULT_TIMEOUT:
        snprintf(buf, n, "GPU timeout: %s; first failure retained",
                 detail[0] ? detail : "command buffer timed out");
        break;
    case NVMTL_CB_FAULT_PAGE_FAULT:
        snprintf(buf, n, "GPU page fault: %s; first failure retained",
                 detail[0] ? detail : "GPUVM page fault");
        break;
    default:
        snprintf(buf, n, "failure: %s", detail[0] ? detail : "unknown");
        break;
    }
    return buf;
}

#ifdef __cplusplus
}
#endif

#endif