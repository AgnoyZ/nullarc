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

using namespace phx::v2;

static bool markShape(const IOExternalMethodArguments *a) {
    return a->scalarInputCount == 2 && a->scalarOutputCount == 1 && a->structureInputSize == 0 &&
           a->structureOutputSize == 0 && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

IOReturn IOAccelPhxNativeClient::doSurfGpuMark(IOExternalMethodArguments *a) {
    if (!markShape(a)) return kIOReturnBadArgument;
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
    // The mark also advances the async version fence: the accelerator accepted WindowServer's "the composite of
    // this surface is done" (pending == 0), so the newest Ready version for it becomes Composited. The presented
    // transition stays with the display path (a VBL/flip belongs to the framebuffer, not to this mark).
    if (r == kIOReturnSuccess && e.status == 0 && a->scalarInput[1] == 0) owner_->surfaceMark(e.surfaceID, 1);
    return kIOReturnSuccess;
}
