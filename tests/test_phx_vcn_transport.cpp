//
//  test_phx_vcn_transport.cpp — the planned VCN decode user-client ABI, exercised through the
//  deterministic in-process mock. No device, no IOKit.
//
#include "vcn/phx_vcn_transport.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

using namespace phx_vcn;

namespace {

VcnCreateContext avcRequest() {
    VcnCreateContext r{};
    r.codecFourcc = 0x61766331u;  // 'avc1'
    r.codedWidth = 1920;
    r.codedHeight = 1088;
    r.bitDepth = 8;
    r.dpbSlots = 16;
    r.ringDwords = 1024;
    return r;
}

VcnCreateContext hevc10Request() {
    VcnCreateContext r = avcRequest();
    r.codecFourcc = 0x68766331u;  // 'hvc1'
    r.bitDepth = 10;
    r.codedWidth = 3840;
    r.codedHeight = 2160;
    return r;
}

VcnSubmit submitRequest(uint32_t dwords) {
    VcnSubmit s{};
    s.ibVa = 0xdead0000ull;
    s.ibDwords = dwords;
    s.timeoutMs = 500;
    return s;
}

void testAbiConstants() {
    assert(kVcnSelectorCreateContext == 120);
    assert(kVcnSelectorReleaseContext == 121);
    assert(kVcnSelectorSubmit == 122);
    assert(kVcnSelectorWait == 123);
    assert(kVcnSelectorStats == 124);
    assert(kVcnSelectorLast == 124);
    assert(strcmp(kVcnSysctlDecodes, "debug.phx_vcn_decodes") == 0);
    assert(strcmp(kVcnSysctlErrors, "debug.phx_vcn_errors") == 0);
    assert(strcmp(kVcnSysctlPower, "debug.phx_vcn_power") == 0);
    assert(strcmp(kVcnIoregDecodesKey, "phx-vcn-decodes") == 0);
    // The ABI structs are fixed-width and pointer-free; sizes are part of the contract.
    assert(sizeof(VcnCreateContext) == 28);
    assert(sizeof(VcnContextInfo) == 40);
    assert(sizeof(VcnSubmit) == 24);
    assert(sizeof(VcnWait) == 16);
    assert(sizeof(VcnStats) == 24);
}

void testCreateValidation() {
    MockVcnTransport t;
    VcnContextInfo info{};

    // VP9 and AV1 are first-class VCN 4.0.2 decode formats now, including 10-bit.
    VcnCreateContext r = avcRequest();
    r.codecFourcc = 0x76703039u;  // 'vp09'
    assert(t.createContext(r, info) == 0);
    assert(t.releaseContext(info.handle) == 0);
    r.bitDepth = 10;
    assert(t.createContext(r, info) == 0);
    assert(t.releaseContext(info.handle) == 0);
    r = avcRequest();
    r.codecFourcc = 0x61763031u;  // 'av01'
    assert(t.createContext(r, info) == 0);
    assert(t.releaseContext(info.handle) == 0);
    r.bitDepth = 10;
    assert(t.createContext(r, info) == 0);
    assert(t.releaseContext(info.handle) == 0);
    r = avcRequest();
    r.codecFourcc = 0x76703038u;  // 'vp08' is not a VCN 4.0.2 decode format
    assert(t.createContext(r, info) == -EINVAL);

    r = avcRequest();
    r.codedWidth = 0;
    assert(t.createContext(r, info) == -EINVAL);

    r = avcRequest();
    r.bitDepth = 10;  // H.264 Main10 is not a VCN decode format here
    assert(t.createContext(r, info) == -EINVAL);

    r = avcRequest();
    r.dpbSlots = 33;
    assert(t.createContext(r, info) == -EINVAL);

    r = avcRequest();
    r.ringDwords = 32;
    assert(t.createContext(r, info) == -EINVAL);

    assert(t.openContexts() == 0);
    assert(t.powerState() == kVcnPowerOff);
}

void testContextLifecycleAndGeometry() {
    MockVcnTransport t;
    VcnContextInfo a{};
    VcnContextInfo b{};
    assert(t.createContext(avcRequest(), a) == 0);
    assert(t.createContext(hevc10Request(), b) == 0);

    assert(a.handle != 0 && b.handle != 0 && a.handle != b.handle);
    assert(a.vmid != 0 && b.vmid != 0 && a.vmid != b.vmid);
    assert(a.ringVa != 0 && a.writebackVa > a.ringVa);
    assert(a.writebackVa - a.ringVa >= static_cast<uint64_t>(a.ringDwords) * 4u);
    assert(a.ringVa != b.ringVa && a.writebackVa != b.writebackVa);
    assert(a.ringDwords == 1024 && a.writebackDwords == 64);
    assert(a.doorbellOffset != b.doorbellOffset);
    assert(t.openContexts() == 2);
    assert(t.powerState() == kVcnPowerOn);

    VcnStats s{};
    assert(t.stats(a.handle, s) == 0);
    assert(s.decodedFrames == 0 && s.errorCount == 0 && s.powerState == kVcnPowerOn);

    assert(t.releaseContext(a.handle) == 0);
    assert(t.releaseContext(a.handle) == -EINVAL);  // already released
    assert(t.stats(a.handle, s) == -EINVAL);
    assert(t.openContexts() == 1);
    assert(t.powerState() == kVcnPowerOn);
    assert(t.releaseContext(b.handle) == 0);
    assert(t.powerState() == kVcnPowerOff);
    assert(t.openContexts() == 0);
}

void testSubmitWaitAndCounters() {
    MockVcnTransport t;
    VcnContextInfo ctx{};
    assert(t.createContext(avcRequest(), ctx) == 0);

    uint64_t fence = 0;
    assert(t.submit(ctx.handle, submitRequest(64), fence) == 0);
    assert(fence == 1);
    assert(t.submit(ctx.handle, submitRequest(96), fence) == 0);
    assert(fence == 2);
    assert(t.lastSubmit().ibDwords == 96);
    assert(t.totalDecodedFrames() == 2);

    VcnWait w{};
    w.fenceSeq = 2;
    w.timeoutMs = 100;
    assert(t.wait(ctx.handle, w) == 0);
    assert(t.wait(ctx.handle, w) == 0);  // already complete: still 0

    VcnStats s{};
    assert(t.stats(ctx.handle, s) == 0);
    assert(s.decodedFrames == 2 && s.errorCount == 0 && s.powerState == kVcnPowerOn);

    // Explicit fences must be monotonic.
    VcnSubmit explicitFence = submitRequest(32);
    explicitFence.fenceSeq = 5;
    assert(t.submit(ctx.handle, explicitFence, fence) == 0 && fence == 5);
    explicitFence.fenceSeq = 4;
    assert(t.submit(ctx.handle, explicitFence, fence) == -EINVAL);
    assert(t.totalDecodedFrames() == 3);

    // Invalid submits count as errors but not frames.
    VcnSubmit bad = submitRequest(0);
    assert(t.submit(ctx.handle, bad, fence) == -EINVAL);
    bad = submitRequest(64);
    bad.ibVa = 0;
    assert(t.submit(ctx.handle, bad, fence) == -EINVAL);
    assert(t.totalDecodedFrames() == 3);
    assert(t.totalErrors() == 2);
    assert(t.stats(ctx.handle, s) == 0 && s.errorCount == 2);

    // Unknown context.
    assert(t.submit(9999, submitRequest(64), fence) == -EINVAL);
    assert(t.stats(9999, s) == -EINVAL);
    assert(t.totalErrors() == 3);

    // Waits for fences that were never submitted are invalid, not timeouts.
    w.fenceSeq = 5;  // the last submitted (explicit) fence
    assert(t.wait(ctx.handle, w) == 0);
    w.fenceSeq = 6;
    assert(t.wait(ctx.handle, w) == -EINVAL);
    w.fenceSeq = 0;
    assert(t.wait(ctx.handle, w) == -EINVAL);
}

void testFaultInjection() {
    MockVcnTransport t;
    VcnContextInfo ctx{};
    assert(t.createContext(hevc10Request(), ctx) == 0);

    uint64_t fence = 0;
    t.injectSubmitFailure(-EIO);
    assert(t.submit(ctx.handle, submitRequest(64), fence) == -EIO);
    assert(t.totalDecodedFrames() == 0);
    assert(t.totalErrors() == 1);

    // One-shot: the next submit succeeds.
    assert(t.submit(ctx.handle, submitRequest(64), fence) == 0 && fence == 1);
    assert(t.totalDecodedFrames() == 1);

    // Deferred completion + injected timeout; the retry then completes the same fence.
    t.setDeferCompletion(true);
    assert(t.submit(ctx.handle, submitRequest(64), fence) == 0 && fence == 2);
    VcnWait w{};
    w.fenceSeq = fence;
    w.timeoutMs = 1;
    t.injectWaitTimeout(-ETIMEDOUT);
    assert(t.wait(ctx.handle, w) == -ETIMEDOUT);
    assert(t.wait(ctx.handle, w) == 0);

    VcnStats s{};
    assert(t.stats(ctx.handle, s) == 0);
    assert(s.decodedFrames == 2);
    assert(s.errorCount == 2);  // submit failure + wait timeout
    assert(t.totalErrors() == 2);
}

void testTotalsSurviveRelease() {
    MockVcnTransport t;
    VcnContextInfo a{};
    VcnContextInfo b{};
    assert(t.createContext(avcRequest(), a) == 0);
    assert(t.createContext(avcRequest(), b) == 0);
    uint64_t fence = 0;
    for (int i = 0; i < 3; i++)
        assert(t.submit(a.handle, submitRequest(64), fence) == 0);
    for (int i = 0; i < 2; i++)
        assert(t.submit(b.handle, submitRequest(64), fence) == 0);
    assert(t.totalDecodedFrames() == 5);
    assert(t.releaseContext(a.handle) == 0);
    assert(t.releaseContext(b.handle) == 0);
    assert(t.totalDecodedFrames() == 5);
    assert(t.totalErrors() == 0);
}

} // namespace

int main() {
    testAbiConstants();
    testCreateValidation();
    testContextLifecycleAndGeometry();
    testSubmitWaitAndCounters();
    testFaultInjection();
    testTotalsSurviveRelease();

    // Strictly offline: the real user-client transport does not exist in M1.
    assert(createUserClientTransport() == nullptr);

    fprintf(stderr, "test_phx_vcn_transport: all checks passed\n");
    return 0;
}
