//
//  phx_vcn_transport.cpp — deterministic mock of the planned VCN decode user-client ABI.
//
#include "phx_vcn_transport.h"

#include <errno.h>

namespace phx_vcn {
namespace {

constexpr uint32_t kAvc1 = 0x61766331u;
constexpr uint32_t kHvc1 = 0x68766331u;
constexpr uint32_t kVp09 = 0x76703039u;
constexpr uint32_t kAv01 = 0x61763031u;

bool validCreate(const VcnCreateContext &r) {
    if (r.codecFourcc != kAvc1 && r.codecFourcc != kHvc1 && r.codecFourcc != kVp09 &&
        r.codecFourcc != kAv01)
        return false;
    if (r.codedWidth == 0 || r.codedHeight == 0 || r.codedWidth > 8192 || r.codedHeight > 8192)
        return false;
    if (r.bitDepth != 8 && r.bitDepth != 10)
        return false;
    if (r.bitDepth == 10 && r.codecFourcc == kAvc1)
        return false;
    if (r.dpbSlots == 0 || r.dpbSlots > 32)
        return false;
    if (r.ringDwords != 0 && (r.ringDwords < 64 || r.ringDwords > 65536))
        return false;
    return true;
}

} // namespace

MockVcnTransport::Context *MockVcnTransport::find(uint32_t handle) {
    const auto it = contexts_.find(handle);
    return it == contexts_.end() ? nullptr : &it->second;
}

int MockVcnTransport::createContext(const VcnCreateContext &request, VcnContextInfo &infoOut) {
    if (!validCreate(request))
        return -EINVAL;
    if (nextHandle_ == 0)
        return -EMFILE;  // handle space exhausted; never wrap onto a live context

    Context ctx{};
    ctx.info.handle = nextHandle_++;
    ctx.info.vmid = nextVmid_++;
    ctx.info.ringDwords = request.ringDwords != 0 ? request.ringDwords : 1024;
    ctx.info.writebackDwords = 64;
    // Distinct, non-zero, page-separated synthetic addresses, like a real user-client mapping.
    ctx.info.ringVa = 0x1000000000ull + static_cast<uint64_t>(ctx.info.handle) * 0x200000ull;
    ctx.info.writebackVa = ctx.info.ringVa + static_cast<uint64_t>(ctx.info.ringDwords) * 4ull;
    ctx.info.doorbellOffset = 0x100u + ctx.info.handle * 4u;
    ctx.stats.powerState = kVcnPowerOn;

    infoOut = ctx.info;
    contexts_.emplace(ctx.info.handle, ctx);
    return 0;
}

int MockVcnTransport::releaseContext(uint32_t handle) {
    const auto it = contexts_.find(handle);
    if (it == contexts_.end())
        return -EINVAL;
    contexts_.erase(it);
    return 0;
}

int MockVcnTransport::submit(uint32_t handle, const VcnSubmit &request, uint64_t &fenceOut) {
    Context *ctx = find(handle);
    if (!ctx) {
        totalErrors_++;
        return -EINVAL;
    }
    if (request.ibVa == 0 || request.ibDwords == 0 || request.ibDwords > 0x40000u) {
        ctx->stats.errorCount++;
        totalErrors_++;
        return -EINVAL;
    }
    if (submitFailure_ != 0) {
        const int err = submitFailure_;
        submitFailure_ = 0;  // one-shot: the next submit can succeed
        ctx->stats.errorCount++;
        totalErrors_++;
        return err;
    }

    const uint64_t fence = request.fenceSeq != 0 ? request.fenceSeq : ctx->nextFence;
    if (request.fenceSeq != 0 && request.fenceSeq < ctx->nextFence)
        return -EINVAL;  // fences are monotonic per context
    ctx->nextFence = fence + 1;
    if (!deferCompletion_)
        ctx->completedFence = fence;  // by default the mock device completes synchronously

    ctx->stats.decodedFrames++;
    ctx->stats.powerState = kVcnPowerOn;
    totalDecodedFrames_++;
    lastSubmit_ = request;
    fenceOut = fence;
    return 0;
}

int MockVcnTransport::wait(uint32_t handle, const VcnWait &request) {
    Context *ctx = find(handle);
    if (!ctx) {
        totalErrors_++;
        return -EINVAL;
    }
    if (request.fenceSeq == 0 || request.fenceSeq >= ctx->nextFence) {
        ctx->stats.errorCount++;
        totalErrors_++;
        return -EINVAL;  // never submitted
    }
    if (request.fenceSeq <= ctx->completedFence)
        return 0;
    if (waitTimeout_ != 0) {
        const int err = waitTimeout_;
        waitTimeout_ = 0;  // one-shot
        ctx->stats.errorCount++;
        totalErrors_++;
        return err;
    }
    ctx->completedFence = request.fenceSeq;
    return 0;
}

int MockVcnTransport::stats(uint32_t handle, VcnStats &statsOut) {
    Context *ctx = find(handle);
    if (!ctx)
        return -EINVAL;
    statsOut = ctx->stats;
    statsOut.powerState = kVcnPowerOn;
    return 0;
}

std::unique_ptr<VcnTransport> createUserClientTransport() {
    // Retired: M2's real path is phx_vcn::Transport over PhxBringupVcnTransport (which needs raw
    // access units, not this per-frame IB seam). Kept as the historical null mock contract.
    return nullptr;
}

} // namespace phx_vcn
