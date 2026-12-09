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
 * added after completion.
 *
 * This header is deliberately free of Metal and Vulkan headers so the state machine can be exercised against a
 * fake backend on a machine with no GPU. The driver maps NVMTL_CB_FAULT_LOST to MTLCommandBufferErrorDeviceRemoved
 * and every other fault to MTLCommandBufferErrorInternal.
 */
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Vulkan's VkResult values this file names (vulkan_core.h: VK_ERROR_DEVICE_LOST = -4). */
#define NVMTL_VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)
#define NVMTL_VK_ERROR_INITIALIZATION_FAILED (-3)
#define NVMTL_VK_ERROR_DEVICE_LOST (-4)
#define NVMTL_VK_ERROR_UNKNOWN (-13)

/* MTLCommandBufferError codes, kept here so the mapping does not need Metal.framework. */
#define NVMTL_CB_METAL_NONE 0
#define NVMTL_CB_METAL_INTERNAL 1
#define NVMTL_CB_METAL_OUT_OF_MEMORY 8
#define NVMTL_CB_METAL_DEVICE_REMOVED 11

typedef enum {
    NVMTL_CB_FAULT_NONE = 0,
    NVMTL_CB_FAULT_ENCODING,   /* recording refused by the Metal front end */
    NVMTL_CB_FAULT_SUBMIT,     /* vkEndCommandBuffer / vkQueueSubmit failed without a device loss */
    NVMTL_CB_FAULT_WAIT,       /* vkWaitForFences returned an error other than a lost device */
    NVMTL_CB_FAULT_LOST,       /* VK_ERROR_DEVICE_LOST, or the backend was disabled by an earlier loss */
    NVMTL_CB_FAULT_PUBLISH,    /* the GPU finished but a surface could not be published */
    NVMTL_CB_FAULT_EVENT       /* an MTLEvent wait/signal could not be honoured */
} nvmtl_cb_fault;

typedef enum {
    NVMTL_CB_OUTCOME_PENDING = 0,
    NVMTL_CB_OUTCOME_COMPLETED,
    NVMTL_CB_OUTCOME_ERROR
} nvmtl_cb_outcome;

typedef struct {
    atomic_int recorded;    /* 0 = none, -1 = a writer is publishing, 1 = the first fault is readable */
    int fault;              /* nvmtl_cb_fault */
    int vk_result;          /* VkResult behind the fault, 0 when the fault was not Vulkan's */
    char detail[192];       /* stage name for submit/wait faults, message for the others */
    atomic_int finalized;   /* exactly one caller wins the completion transition */
    int outcome;            /* nvmtl_cb_outcome once finalized */
    atomic_int callbacks_dispatched; /* exactly one caller takes the completed handler list */
    atomic_uint late_callbacks;      /* handlers added after completion; each is dispatched once */
} nvmtl_cb_state;

static inline void nvmtl_cb_state_init(nvmtl_cb_state *s)
{
    if (!s) return;
    memset(s, 0, sizeof *s);
    atomic_init(&s->recorded, 0);
    atomic_init(&s->finalized, 0);
    atomic_init(&s->callbacks_dispatched, 0);
    atomic_init(&s->late_callbacks, 0);
}

/* 1 when the first fault has been published and its fields may be read. Waits out a writer mid-publish. */
static inline int nvmtl_cb_recorded(nvmtl_cb_state *s)
{
    int v;
    if (!s) return 0;
    v = atomic_load_explicit(&s->recorded, memory_order_acquire);
    while (v == -1) {
        sched_yield();
        v = atomic_load_explicit(&s->recorded, memory_order_acquire);
    }
    return v == 1;
}

/*
 * Retain the first fault. Returns 1 only for the caller that recorded it, so the log line is emitted once.
 * Later callers leave the fields untouched: first cause wins.
 */
static inline int nvmtl_cb_note_fault(nvmtl_cb_state *s, int fault, int vk_result, const char *detail)
{
    int expected = 0;
    if (!s) return 0;
    if (!atomic_compare_exchange_strong_explicit(&s->recorded, &expected, -1,
            memory_order_acq_rel, memory_order_acquire)) {
        if (expected == -1) (void)nvmtl_cb_recorded(s);
        return 0;
    }
    s->fault = fault;
    s->vk_result = vk_result;
    if (detail && *detail) {
        strncpy(s->detail, detail, sizeof s->detail - 1);
        s->detail[sizeof s->detail - 1] = 0;
    } else {
        s->detail[0] = 0;
    }
    atomic_store_explicit(&s->recorded, 1, memory_order_release);
    return 1;
}

/* The one completion transition. Returns 1 for the caller that owns it, 0 when completion already happened. */
static inline int nvmtl_cb_finalize(nvmtl_cb_state *s, int outcome)
{
    int expected = 0;
    if (!s) return 0;
    /* Do not freeze a success while another thread is publishing the first fault. */
    if (atomic_load_explicit(&s->recorded, memory_order_acquire) == -1) (void)nvmtl_cb_recorded(s);
    if (!atomic_compare_exchange_strong_explicit(&s->finalized, &expected, 1,
            memory_order_acq_rel, memory_order_acquire)) return 0;
    s->outcome = outcome == NVMTL_CB_OUTCOME_COMPLETED ? NVMTL_CB_OUTCOME_COMPLETED
                                                       : NVMTL_CB_OUTCOME_ERROR;
    return 1;
}

/* The one callback-list owner. A second completion path must not run the handlers again. */
static inline int nvmtl_cb_take_callbacks(nvmtl_cb_state *s)
{
    int expected = 0;
    if (!s) return 0;
    return atomic_compare_exchange_strong_explicit(&s->callbacks_dispatched, &expected, 1,
        memory_order_acq_rel, memory_order_acquire) ? 1 : 0;
}

/* A handler added after the completion handlers were taken runs on its own; count it for the census. */
static inline int nvmtl_cb_late_handler(nvmtl_cb_state *s, int completion_ready)
{
    if (!s || !completion_ready) return 0;
    atomic_fetch_add_explicit(&s->late_callbacks, 1, memory_order_relaxed);
    return 1;
}

static inline const char *nvmtl_cb_fault_name(int fault)
{
    switch (fault) {
    case NVMTL_CB_FAULT_ENCODING: return "encoding";
    case NVMTL_CB_FAULT_SUBMIT:   return "submit";
    case NVMTL_CB_FAULT_WAIT:     return "wait";
    case NVMTL_CB_FAULT_LOST:     return "device-lost";
    case NVMTL_CB_FAULT_PUBLISH:  return "publish";
    case NVMTL_CB_FAULT_EVENT:    return "event";
    default:                      return "none";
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
    if (!nvmtl_cb_recorded(s)) return NVMTL_CB_METAL_NONE;
    return s->fault == NVMTL_CB_FAULT_LOST ? NVMTL_CB_METAL_DEVICE_REMOVED : NVMTL_CB_METAL_INTERNAL;
}

/* One readable sentence naming the retained first cause; never a generic "submission failed". */
static inline const char *nvmtl_cb_cause(nvmtl_cb_state *s, char *buf, size_t n)
{
    if (!buf || !n) return "";
    if (!nvmtl_cb_recorded(s)) {
        snprintf(buf, n, "no failure recorded");
        return buf;
    }
    switch (s->fault) {
    case NVMTL_CB_FAULT_ENCODING:
        snprintf(buf, n, "encoding error: %s", s->detail[0] ? s->detail : "command buffer refused");
        break;
    case NVMTL_CB_FAULT_SUBMIT:
        if (s->vk_result)
            snprintf(buf, n, "submission failed: %s (VkResult %d) at %s; first failure retained",
                     nvmtl_vk_result_name(s->vk_result), s->vk_result, s->detail[0] ? s->detail : "submit");
        else
            snprintf(buf, n, "submission failed: %s; first failure retained",
                     s->detail[0] ? s->detail : "submit");
        break;
    case NVMTL_CB_FAULT_WAIT:
        snprintf(buf, n, "fence wait failed: %s (VkResult %d) at %s; first failure retained",
                 nvmtl_vk_result_name(s->vk_result), s->vk_result, s->detail[0] ? s->detail : "vkWaitForFences");
        break;
    case NVMTL_CB_FAULT_LOST:
        if (s->vk_result == NVMTL_VK_ERROR_DEVICE_LOST)
            snprintf(buf, n, "device lost: VK_ERROR_DEVICE_LOST (VkResult -4) at %s; first failure retained",
                     s->detail[0] ? s->detail : "the Vulkan backend");
        else if (s->vk_result)
            snprintf(buf, n, "device unavailable: %s (VkResult %d) at %s; first failure retained",
                     nvmtl_vk_result_name(s->vk_result), s->vk_result, s->detail[0] ? s->detail : "the Vulkan backend");
        else
            snprintf(buf, n, "device unavailable: %s; first failure retained",
                     s->detail[0] ? s->detail : "the Vulkan backend was disabled");
        break;
    case NVMTL_CB_FAULT_PUBLISH:
        snprintf(buf, n, "publication failed: %s; first failure retained",
                 s->detail[0] ? s->detail : "surface write not published");
        break;
    case NVMTL_CB_FAULT_EVENT:
        snprintf(buf, n, "event failure: %s; first failure retained",
                 s->detail[0] ? s->detail : "MTLEvent could not be honoured");
        break;
    default:
        snprintf(buf, n, "failure: %s", s->detail[0] ? s->detail : "unknown");
        break;
    }
    return buf;
}

#endif