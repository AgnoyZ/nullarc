/*
 * NullArc - Item 338 shared frontend status and generation-handle types.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Kept free of native 3D/3E headers so both the full C ABI and the strict
 * Objective-C bridge can include it without enum collisions.
 */
#ifndef NVMTL_NATIVE_FRONTEND_STATUS_H
#define NVMTL_NATIVE_FRONTEND_STATUS_H

#include <stdint.h>

#define NVMTL_NATIVE_FRONTEND_ABI_VERSION 1u

typedef enum {
    NVMTL_NATIVE_FRONTEND_OK                = 0,
    NVMTL_NATIVE_FRONTEND_ERR_INVALID       = -22,
    NVMTL_NATIVE_FRONTEND_ERR_NOMEM         = -12,
    NVMTL_NATIVE_FRONTEND_ERR_BUSY          = -16,
    NVMTL_NATIVE_FRONTEND_ERR_STATE         = -37,
    NVMTL_NATIVE_FRONTEND_ERR_STALE         = -70,
    NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST   = -19,
    NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT     = -5,
    NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED   = -45,
    NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT       = -60,
    NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW      = -84,
    NVMTL_NATIVE_FRONTEND_ERR_REJECTED      = -100,
    NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND = -101,
    NVMTL_NATIVE_FRONTEND_ERR_REENTRANT     = -102,
    NVMTL_NATIVE_FRONTEND_ERR_CAPACITY      = -103
} nvmtl_native_frontend_status_t;

typedef uint64_t nvmtl_native_frontend_handle_t;
typedef nvmtl_native_frontend_handle_t nvmtl_native_frontend_queue_handle_t;
typedef nvmtl_native_frontend_handle_t nvmtl_native_frontend_cmdbuf_handle_t;

#define NVMTL_NATIVE_FRONTEND_HANDLE_NONE ((nvmtl_native_frontend_handle_t)0u)

static inline uint32_t nvmtl_native_frontend_handle_generation(nvmtl_native_frontend_handle_t handle)
{
    return (uint32_t)(handle >> 32);
}

static inline uint32_t nvmtl_native_frontend_handle_index(nvmtl_native_frontend_handle_t handle)
{
    return (uint32_t)(handle & 0xFFFFFFFFu);
}

static inline int nvmtl_native_frontend_handle_is_valid(nvmtl_native_frontend_handle_t handle)
{
    return handle != 0u && nvmtl_native_frontend_handle_generation(handle) != 0u &&
           nvmtl_native_frontend_handle_index(handle) != 0u;
}

#endif
