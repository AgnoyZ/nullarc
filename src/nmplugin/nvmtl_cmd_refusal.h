/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_CMD_REFUSAL_H
#define NVMTL_CMD_REFUSAL_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A refused command buffer: why it was refused.
 *
 * -[MTLCommandQueue commandBuffer] returns nil when the Vulkan side cannot begin a command buffer. WindowServer
 * does not tolerate that: CoreDisplay asserts "Failed to get a MTLCommandBuffer" and the session restarts. The cause
 * is usually an earlier failure that disabled the backend for the rest of the process, so the line that names the
 * refusal says which case it is. The texts are macros so that each cause is logged from its own call site: nvlog
 * throttles by format string, and one shared format would let a flood of one cause hide the first line of another.
 */
typedef enum {
    NVMTL_REFUSE_NONE = 0,
    NVMTL_REFUSE_BACKEND_DOWN,   /* the backend is not running in this process */
    NVMTL_REFUSE_POOL,           /* vkCreateCommandPool failed */
    NVMTL_REFUSE_ALLOC,          /* vkAllocateCommandBuffers failed */
    NVMTL_REFUSE_BEGIN,          /* vkBeginCommandBuffer failed */
    NVMTL_REFUSE_WITNESS_MISSING,/* completion witness missing; backend disabled */
    NVMTL_REFUSE_FENCE_TIMEOUT,  /* fence wait timed out or device lost */
    NVMTL_REFUSE_CTX_BANNED,     /* kernel banned this context after repeated hangs */
    NVMTL_REFUSE_DEVICE_LOST     /* Item 265: kernel/winsys reported the device lost; every role fails closed */
} nvmtl_refusal;

#define NVMTL_REFUSE_TEXT_BACKEND_DOWN \
    "the Vulkan backend is not running in this process: it failed to start, or a submit, a fence wait or the " \
    "completion check disabled it (look for 'disabling backend' or a start-up failure above)"
#define NVMTL_REFUSE_TEXT_POOL            "vkCreateCommandPool failed"
#define NVMTL_REFUSE_TEXT_ALLOC           "vkAllocateCommandBuffers failed"
#define NVMTL_REFUSE_TEXT_BEGIN           "vkBeginCommandBuffer failed"
#define NVMTL_REFUSE_TEXT_WITNESS_MISSING "completion witness missing; backend disabled"
#define NVMTL_REFUSE_TEXT_FENCE_TIMEOUT   "fence wait timed out or device lost"
#define NVMTL_REFUSE_TEXT_CTX_BANNED      "kernel banned this context after repeated GPU hangs"
#define NVMTL_REFUSE_TEXT_DEVICE_LOST \
    "the device was reported lost (VK_ERROR_DEVICE_LOST): the kernel latched deviceLost or a reset did not recover " \
    "the GPU, so the backend is disabled for every role until the driver is reloaded"

static inline const char *nvmtl_refusal_text(nvmtl_refusal why)
{
    switch (why) {
    case NVMTL_REFUSE_BACKEND_DOWN:    return NVMTL_REFUSE_TEXT_BACKEND_DOWN;
    case NVMTL_REFUSE_POOL:            return NVMTL_REFUSE_TEXT_POOL;
    case NVMTL_REFUSE_ALLOC:           return NVMTL_REFUSE_TEXT_ALLOC;
    case NVMTL_REFUSE_BEGIN:           return NVMTL_REFUSE_TEXT_BEGIN;
    case NVMTL_REFUSE_WITNESS_MISSING: return NVMTL_REFUSE_TEXT_WITNESS_MISSING;
    case NVMTL_REFUSE_FENCE_TIMEOUT:   return NVMTL_REFUSE_TEXT_FENCE_TIMEOUT;
    case NVMTL_REFUSE_CTX_BANNED:      return NVMTL_REFUSE_TEXT_CTX_BANNED;
    case NVMTL_REFUSE_DEVICE_LOST:     return NVMTL_REFUSE_TEXT_DEVICE_LOST;
    default:                           return "no refusal";
    }
}

static inline const char *nvmtl_refusal_code_name(nvmtl_refusal why)
{
    switch (why) {
    case NVMTL_REFUSE_NONE:            return "NONE";
    case NVMTL_REFUSE_BACKEND_DOWN:    return "BACKEND_DOWN";
    case NVMTL_REFUSE_POOL:            return "POOL";
    case NVMTL_REFUSE_ALLOC:           return "ALLOC";
    case NVMTL_REFUSE_BEGIN:           return "BEGIN";
    case NVMTL_REFUSE_WITNESS_MISSING: return "WITNESS_MISSING";
    case NVMTL_REFUSE_FENCE_TIMEOUT:   return "FENCE_TIMEOUT";
    case NVMTL_REFUSE_CTX_BANNED:      return "CTX_BANNED";
    case NVMTL_REFUSE_DEVICE_LOST:     return "DEVICE_LOST";
    default:                           return "UNKNOWN";
    }
}

/* True if this refusal reflects a sticky backend/context latch rather than a one-shot allocation failure. */
static inline int nvmtl_refusal_is_sticky(nvmtl_refusal why)
{
    return why == NVMTL_REFUSE_BACKEND_DOWN ||
           why == NVMTL_REFUSE_WITNESS_MISSING ||
           why == NVMTL_REFUSE_FENCE_TIMEOUT ||
           why == NVMTL_REFUSE_CTX_BANNED ||
           why == NVMTL_REFUSE_DEVICE_LOST;
}

#ifdef __cplusplus
}
#endif

#endif
