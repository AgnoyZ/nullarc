/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Item 282: fail-closed guard for the synthetic error-returning Metal command buffer.
 *
 * When WindowServer's compositor recovery path cannot begin a RADV recording
 * (nvmtl_vk_cmd_begin() fails after a fence stall / backend disable), it returns a
 * synthetic NVMTLCommandBuffer with MTLCommandBufferStatusError. That object has no
 * VkCommandBuffer: nvk_cmdbuf.cb remains NULL. Any pvkCmd* entry point dereferences
 * the command buffer inside RADV, so a NULL must never reach one.
 *
 * Pure C11 so the invariant is exercised offline without Metal, Vulkan or a GPU.
 */
#ifndef NVMTL_CMD_CB_GUARD_H
#define NVMTL_CMD_CB_GUARD_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A real RADV recording always owns a non-NULL VkCommandBuffer. The synthetic
 * error command buffer (and any other unbegin/retired recording) does not. */
static inline int nvmtl_cmd_cb_valid(const void *cb)
{
    return cb != NULL;
}

/* Guard for an nvk_cmdbuf-shaped context: both the context and its RADV command
 * buffer must be present before any recording call is allowed. */
static inline int nvmtl_cmd_cb_ready(const void *cmd, const void *cb)
{
    return cmd != NULL && nvmtl_cmd_cb_valid(cb);
}

/* NVMTL_CMD_CB_READY(c) takes the nvk_cmdbuf pointer `c` and evaluates false when
 * `c` is NULL or `c->cb` is NULL (synthetic error CB). Recording entry points must
 * return their fail-closed result without touching pvkCmd*. */
#define NVMTL_CMD_CB_READY(c) nvmtl_cmd_cb_ready((c), (c) ? (c)->cb : NULL)

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_CMD_CB_GUARD_H */
