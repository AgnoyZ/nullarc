/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_resources_device.c - Real adapter binding the 3E resource
 * manager device_ops table onto the existing pure-C nvmtl_native_device
 * BO/GPUVA interface (src/nmplugin/nvmtl_native_device.h/.c).
 *
 * No hardware allocator is reimplemented here: every BO allocation, IOSurface
 * import, reference release and EOP pin/unpin is delegated to the existing
 * nvmtl_native_device_* entry points, and GPUVA ranges are validated with the
 * existing nvmtl_native_va_validate_range() helper. The device (and its
 * transport) remains caller-owned; this adapter never opens IOKit, never calls
 * a GPU and never registers a signal handler.
 */
#include "nullarc_native_resources.h"

static nvmtl_native_status adapter_bo_alloc(void *ctx, uint64_t size, uint64_t align,
                                            uint32_t flags, uint64_t *out_handle,
                                            nvmtl_native_bo_info *out_info)
{
    nvmtl_native_device *dev = (nvmtl_native_device *)ctx;
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_device_bo_alloc(dev, size, align, flags, out_handle, out_info);
}

static nvmtl_native_status adapter_bo_import_iosurface(void *ctx, uint32_t surface_id,
                                                       uint64_t size, uint64_t align,
                                                       uint32_t flags, uint64_t *out_handle,
                                                       nvmtl_native_bo_info *out_info)
{
    nvmtl_native_device *dev = (nvmtl_native_device *)ctx;
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_device_bo_import_iosurface(dev, surface_id, size, align, flags,
                                                   out_handle, out_info);
}

static nvmtl_native_status adapter_bo_unref(void *ctx, uint64_t handle)
{
    nvmtl_native_device *dev = (nvmtl_native_device *)ctx;
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_device_bo_unref(dev, handle);
}

static nvmtl_native_status adapter_bo_pin(void *ctx, uint64_t handle)
{
    nvmtl_native_device *dev = (nvmtl_native_device *)ctx;
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_device_bo_pin(dev, handle);
}

static nvmtl_native_status adapter_bo_unpin(void *ctx, uint64_t handle)
{
    nvmtl_native_device *dev = (nvmtl_native_device *)ctx;
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    return nvmtl_native_device_bo_unpin(dev, handle);
}

static nvmtl_native_status adapter_va_validate(void *ctx, uint64_t va, uint64_t size,
                                               uint64_t alignment)
{
    (void)ctx;
    return nvmtl_native_va_validate_range(va, size, alignment);
}

nullarc_native_res_device_ops nullarc_native_res_device_ops_native_device(nvmtl_native_device *device)
{
    nullarc_native_res_device_ops ops;
    ops.ctx = device;
    ops.bo_alloc = adapter_bo_alloc;
    ops.bo_import_iosurface = adapter_bo_import_iosurface;
    ops.bo_unref = adapter_bo_unref;
    ops.bo_pin = adapter_bo_pin;
    ops.bo_unpin = adapter_bo_unpin;
    ops.va_validate = adapter_va_validate;
    return ops;
}
