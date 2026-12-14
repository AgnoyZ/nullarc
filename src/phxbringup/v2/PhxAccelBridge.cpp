// SPDX-License-Identifier: MIT
// PhxAccelBridge.cpp — the two directions of the PhxBringup <-> PhxAccel contract.
//
// Outbound (here): WindowServer's composite marks. The swap of a surface marked pending waits in NMXAccel until it
// is marked ready, so WindowServer need not wait for each composite itself. The mark reaches the accelerator
// through its own entry point -- callPlatformFunction("nvSurfVram") with an NVRMSurfShareEsc (40 B, version 2) and
// the NVRM_ESC_SURF_DIRTY selector 0xE3 -- exactly as the live 4A5DC6E3 sends it. The accelerator checks that the
// caller is WindowServer; this file does not have to.
//
// Inbound: phxGpuTelemetry. PhxAccel finds this service by class name and calls callPlatformFunction on it; the
// service answers with the PhxGpuTelemetrySnapshot the tracker built (PhxBringupService.cpp::callPlatformFunction).
// Keeping both halves in one file is the point: the escape layout and the telemetry ABI are one contract, and a
// change to either must be read here.
#include "PhxNativeClient.h"

#include <string.h>

// Process name of the calling task, as the accelerator's own gate already uses (kern/proc.h via the kext SDK;
// declared by hand here, exactly as nvrm-accel.cpp does).
extern "C" void proc_selfname(char *buf, int size);

using namespace phx::v2;

static bool markShape(const IOExternalMethodArguments *a) {
    return a->scalarInputCount == 2 && a->scalarOutputCount == 1 && a->structureInputSize == 0 &&
           a->structureOutputSize == 0 && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

IOReturn IOAccelPhxNativeClient::doSurfGpuMark(IOExternalMethodArguments *a) {
    if (!markShape(a)) return kIOReturnBadArgument;
    // Selector 22 is not a debug selector, but it is a WindowServer-only composite mark. The accelerator repeats
    // this check (nvSurfGpuEscape); doing it here as well keeps a sandboxed process from using PhxBringup as a
    // relay, and costs the legitimate caller one strcmp. proc_selfname is the same weak identity PhxAccel trusts.
    char caller[32] = {0};
    proc_selfname(caller, sizeof caller);
    if (strcmp(caller, "WindowServer") != 0) return kIOReturnNotPrivileged;
    static IOService *accel;
    static OSSymbol *fn;
    if (!accel) {
        IOService *s = IOService::copyMatchingService(IOService::serviceMatching(kNmxAccelClass));
        if (s && !OSCompareAndSwapPtr(nullptr, s, reinterpret_cast<void *volatile *>(&accel))) s->release();
        if (!accel) return kIOReturnNotFound;
    }
    if (!fn) {
        OSSymbol *f = const_cast<OSSymbol *>(OSSymbol::withCStringNoCopy(kNvSurfVramFn));
        if (f && !OSCompareAndSwapPtr(nullptr, static_cast<void *>(f), reinterpret_cast<void *volatile *>(&fn)))
            f->release();
        if (!fn) return kIOReturnNoMemory;
    }
    NvrmSurfShareEsc e{};
    e.version = 2;
    e.surfaceID = static_cast<uint32_t>(a->scalarInput[0]);
    e.plane = kNvrmSsPlaneGpuMark | (a->scalarInput[1] ? 1u : 0u);
    e.status = kNvrmSsOff;
    const IOReturn r = accel->callPlatformFunction(fn, false, &e, task_, reinterpret_cast<void *>(kNvrmEscSurfDirty), nullptr);
    a->scalarOutput[0] = r == kIOReturnSuccess ? e.status : kNvrmSsOff;
    // Selector 22 keeps its ORIGINAL semantics: forward WindowServer's mark and report the accelerator's status.
    // It no longer advances the async version fence -- an id-only mark cannot name which version was composited,
    // so it must not stand in for the version-specific COMPOSITE handoff (selector 23, op 8). Presented is never
    // reachable from this path at all: only the display path's latch confirmation can set it.
    return kIOReturnSuccess;
}
