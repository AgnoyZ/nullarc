// SPDX-License-Identifier: MIT
// Copyright (c) 2026 NullArc Contributors
//
// Test-only helper dylib: its exported symbol name intentionally contains
// "VTCompressionSessionCreate" so phxvcnvt_encoder.mm's former backtrace guard
// would classify the call to NVEncVT_Register() as a late registration made
// while VideoToolbox compression-session creation is in flight.

#include <stdint.h>

extern "C" __attribute__((visibility("default"), noinline)) int
VTCompressionSessionCreate_SyntheticLateHook(int (*register_fn)(int)) {
    const int rc = register_fn ? register_fn(1500) : -8888;
    // Keep this frame live across the call (prevent a tail call into register_fn)
    // so the late-registration guard observes the synthetic VTCompressionSessionCreate
    // stack entry when it is present.
    __asm__ volatile("" ::: "memory");
    return rc;
}
