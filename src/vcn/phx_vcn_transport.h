//
//  phx_vcn_transport.h — userspace VCN 4.0.2 decode transport interface and deterministic mock.
//
//  This is the seam between a VideoToolbox decoder and PhxBringup's future VCN user client. The
//  structs and selector numbers below are the planned M2 ABI (VCN_CTX / VCN_SUBMIT / VCN_WAIT /
//  VCN_STATS); nothing here opens a device, and the mock runs entirely in-process.
//
//  Planned live-callable surface (M2, not implemented here):
//    - user client selectors 120..124, fixed-width little-endian structs below;
//    - sysctls debug.phx_vcn_decodes, debug.phx_vcn_errors, debug.phx_vcn_power;
//    - IORegistry property phx-vcn-decodes on the accelerator.
//  All counters are cumulative since kext load; errors count failed submissions and waits.
//
//  One submit is one decode command buffer, i.e. one decoded picture. The mock increments its
//  hardware-decode counter once per accepted submit, which is what the VT bridge test checks.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <unordered_map>

namespace phx_vcn {

// User client selector numbers. They are part of the planned ABI: do not renumber.
enum VcnSelector : uint32_t {
    kVcnSelectorCreateContext = 120,
    kVcnSelectorReleaseContext = 121,
    kVcnSelectorSubmit = 122,
    kVcnSelectorWait = 123,
    kVcnSelectorStats = 124,
    kVcnSelectorLast = kVcnSelectorStats,
};

// Counter names, shared by the kext's sysctl/IORegistry publication and the host-side checks.
static constexpr const char *kVcnSysctlDecodes = "debug.phx_vcn_decodes";
static constexpr const char *kVcnSysctlErrors = "debug.phx_vcn_errors";
static constexpr const char *kVcnSysctlPower = "debug.phx_vcn_power";
static constexpr const char *kVcnIoregDecodesKey = "phx-vcn-decodes";

// Power state values reported by VCN_STATS and debug.phx_vcn_power.
enum VcnPowerState : uint32_t {
    kVcnPowerOff = 0,
    kVcnPowerOn = 1,
};

struct VcnCreateContext {
    uint32_t codecFourcc = 0;  // 'avc1' or 'hvc1'
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t bitDepth = 8;
    uint32_t dpbSlots = 0;
    uint32_t ringDwords = 0;  // ring size in 32-bit words; 0 = driver default
    uint32_t reserved = 0;
};

struct VcnContextInfo {
    uint32_t handle = 0;
    uint32_t vmid = 0;
    uint64_t ringVa = 0;
    uint64_t writebackVa = 0;
    uint32_t ringDwords = 0;
    uint32_t writebackDwords = 0;
    uint32_t doorbellOffset = 0;
    uint32_t reserved = 0;
};

struct VcnSubmit {
    uint64_t ibVa = 0;
    uint32_t ibDwords = 0;
    uint32_t timeoutMs = 2000;
    uint64_t fenceSeq = 0;  // 0 = let the driver assign the next sequence
};

struct VcnWait {
    uint64_t fenceSeq = 0;
    uint32_t timeoutMs = 2000;
    uint32_t reserved = 0;
};

struct VcnStats {
    uint64_t decodedFrames = 0;  // accepted decode submissions
    uint64_t errorCount = 0;     // rejected submissions and timed-out waits
    uint32_t powerState = kVcnPowerOff;
    uint32_t reserved = 0;
};

// Transport is the only thing the VT backend needs from the driver. Implementations must be
// synchronous and bounded: submit queues one IB chain, wait blocks until its fence or timeout.
class VcnTransport {
public:
    virtual ~VcnTransport() = default;

    virtual int createContext(const VcnCreateContext &request, VcnContextInfo &infoOut) = 0;
    virtual int releaseContext(uint32_t handle) = 0;
    virtual int submit(uint32_t handle, const VcnSubmit &request, uint64_t &fenceOut) = 0;
    virtual int wait(uint32_t handle, const VcnWait &request) = 0;
    virtual int stats(uint32_t handle, VcnStats &statsOut) = 0;
};

// Deterministic in-process transport. Every accepted submit counts one decoded frame; a context
// exists from createContext until releaseContext, and powerState tracks whether any context is
// open. injectSubmitFailure/injectWaitTimeout exist so callers can test their fault paths.
class MockVcnTransport final : public VcnTransport {
public:
    int createContext(const VcnCreateContext &request, VcnContextInfo &infoOut) override;
    int releaseContext(uint32_t handle) override;
    int submit(uint32_t handle, const VcnSubmit &request, uint64_t &fenceOut) override;
    int wait(uint32_t handle, const VcnWait &request) override;
    int stats(uint32_t handle, VcnStats &statsOut) override;

    // Fault injection. 0 (the default) means no injection. A submit failure and a wait timeout
    // both increment that context's errorCount.
    void injectSubmitFailure(int err) { submitFailure_ = err; }
    void injectWaitTimeout(int err) { waitTimeout_ = err; }
    // When true (default false) a submit leaves its fence outstanding until a wait completes it,
    // so the timeout path can be exercised.
    void setDeferCompletion(bool defer) { deferCompletion_ = defer; }

    // Aggregate view across every context, including ones already released.
    uint64_t totalDecodedFrames() const { return totalDecodedFrames_; }
    uint64_t totalErrors() const { return totalErrors_; }
    uint32_t openContexts() const { return static_cast<uint32_t>(contexts_.size()); }
    uint32_t powerState() const { return contexts_.empty() ? kVcnPowerOff : kVcnPowerOn; }
    const VcnSubmit &lastSubmit() const { return lastSubmit_; }

private:
    struct Context {
        VcnContextInfo info{};
        VcnStats stats{};
        uint64_t nextFence = 1;
        uint64_t completedFence = 0;
    };

    Context *find(uint32_t handle);

    std::unordered_map<uint32_t, Context> contexts_;
    uint32_t nextHandle_ = 1;
    uint32_t nextVmid_ = 1;
    int submitFailure_ = 0;
    int waitTimeout_ = 0;
    bool deferCompletion_ = false;
    uint64_t totalDecodedFrames_ = 0;
    uint64_t totalErrors_ = 0;
    VcnSubmit lastSubmit_{};
};

// Retired high-level seam from M1. M2's real decode path needs raw access units and a kernel-owned
// ring, so it uses phx_vcn::Transport (phx_vcn_userclient_transport.h) plus H264Decoder/HevcDecoder
// instead; the plug-in probes it with phx_vcn::probeUserClientAbi(). This factory stays for the
// historical mock contract and returns null.
std::unique_ptr<VcnTransport> createUserClientTransport();

} // namespace phx_vcn
