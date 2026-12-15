/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_ACCEL_WAIT_H
#define NVMTL_ACCEL_WAIT_H

#include <string.h>

/*
 * Pure matching rule for nvmtl_vk_accel_surface_wait().
 *
 * macOS publishes the accelerator as NMXAccel in this tree (see
 * src/phxaccel/accel/nmx_accel_names.h), while older packages publish
 * NVAccel. Both set NVAccelSurfaceWait=1 from start() when their page-off
 * waits for a pending WindowServer surface mark. An unknown class, a missing
 * service, a property value other than 1, or the documented opt-out
 * NVMTL_NO_WS_EARLY_MARK=1 yields 0 (legacy whole-command-buffer ordering).
 */
static inline int nvmtl_accel_surface_wait_match(const char *class_name,
                                                 int service_found,
                                                 int property_value,
                                                 const char *opt_out)
{
    if (!service_found || !class_name) return 0;
    if (strcmp(class_name, "NVAccel") != 0 &&
        strcmp(class_name, "NMXAccel") != 0) return 0;
    if (opt_out && opt_out[0] == '1') return 0;
    return property_value == 1;
}

#endif
