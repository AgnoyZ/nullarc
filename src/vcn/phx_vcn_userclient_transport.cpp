//
//  phx_vcn_userclient_transport.cpp — real VCN decode transport over PhxBringup's user client.
//
#include "phx_vcn_userclient_transport.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "../amd/phx_vcn_msg.h"
#include "../phxbringup/PhxNativeABI.h"  // phxn_info, phxn_gem_create_in, phxn_gem_va
#include "nmplugin/nvmtl_video_decode_gate.h"  // unified NVMTL_VCNVT/NVMTL_VCN_VT/NMXVT/PHXVCNVT_REAL gate

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif

namespace phx_vcn {
namespace {

constexpr uint32_t kUserClientType = 0x4E34384Eu;  // 'N48N'
constexpr uint32_t kVmPageSize = 4096u;
constexpr uint64_t kDefaultArenaVa = 0x1000000000ull;  // 64 GiB, canonical, page aligned
constexpr uint32_t kIbBufferBytes = 4096u;             // >= maxDecodeCmdDwords (512 dw = 2048 B)
// The coherent bulk path's one staging BO. Created lazily at the first transfer larger than the
// selector-126 inline cap, at least this big so a stream's bitstream/message pushes reuse it, and
// grown up to PHXN_VCN_BULK_IO_MAX when one transfer needs more. A larger logical transfer is split
// at the staging BO size, still one selector-127 call per chunk.
constexpr uint64_t kStagingBoInitialBytes = 4u << 20;
// Internal result of bulkChunk(): the kernel does not implement selector 127 (pre-Stage-9A kext).
// Distinct from every errno the I/O helpers can return.
constexpr int kBulkUnsupported = -ENOSYS;
// The VCN 4.0.2 unified-queue IB signature package (RADEON_VCN_SIGNATURE_SIZE, RADEON_VCN_SIGNATURE,
// checksum, payload_dw) always precedes the decode IB.
constexpr uint32_t kSignatureDwords = 4u;

// IOReturn values we map without including IOKit on every platform.
constexpr int kIokitSuccess = 0;
constexpr int kIokitBadArgument = static_cast<int>(0xe00002c2u);   // kIOReturnBadArgument
constexpr int kIokitNotPermitted = static_cast<int>(0xe00002e2u);  // kIOReturnNotPermitted
constexpr int kIokitUnsupported = static_cast<int>(0xe00002c7u);   // kIOReturnUnsupported
constexpr int kIokitNoResources = static_cast<int>(0xe00002beu);   // kIOReturnNoResources
constexpr int kIokitNoMemory = static_cast<int>(0xe00002bdu);      // kIOReturnNoMemory
constexpr int kIokitNotFound = static_cast<int>(0xe00002f0u);      // kIOReturnNotFound
constexpr int kIokitBusy = static_cast<int>(0xe00002d5u);          // kIOReturnBusy
constexpr int kIokitTimeout = static_cast<int>(0xe00002d6u);       // kIOReturnTimeout
constexpr int kIokitNotReady = static_cast<int>(0xe00002d8u);      // kIOReturnNotReady

// phx::Status values as carried in phxn_vcn_ctx_out.status (kernel core/phx_err.h). Only the two
// "this kernel does not know the additive flag" results permit the GPUVM fallback.
constexpr uint32_t kPhxStatusOk = 0u;
constexpr uint32_t kPhxStatusBadArgument = 3u;
constexpr uint32_t kPhxStatusUnsupported = 7u;

int errnoFor(int ioreturn) {
    if (ioreturn == kIokitSuccess)
        return 0;
    switch (ioreturn) {
    case kIokitBadArgument:
        return -EINVAL;
    case kIokitNotPermitted:
        return -EACCES;
    case kIokitUnsupported:
        return -ENOTSUP;
    case kIokitNoMemory:
        return -ENOMEM;
    case kIokitNoResources:
        return -ENOMEM;
    case kIokitNotFound:
        return -ENOENT;
    case kIokitBusy:
        return -EBUSY;
    case kIokitTimeout:
        return -ETIMEDOUT;
    case kIokitNotReady:
        return -EAGAIN;
    default:
        return -EIO;
    }
}

bool validConfig(const UserClientConfig &c) {
    if (c.codecFourcc != PHXN_VCN_CODEC_AVC1 && c.codecFourcc != PHXN_VCN_CODEC_HVC1 &&
        c.codecFourcc != PHXN_VCN_CODEC_VP9 && c.codecFourcc != PHXN_VCN_CODEC_AV1)
        return false;
    if (c.codedWidth < 16 || c.codedWidth > 8192 || c.codedHeight < 16 || c.codedHeight > 8192)
        return false;
    if ((c.codedWidth & 1u) || (c.codedHeight & 1u))
        return false;
    if (c.bitDepth != 8 && c.bitDepth != 10)
        return false;
    if (c.bitDepth == 10 && c.codecFourcc == PHXN_VCN_CODEC_AVC1)
        return false;
    if (c.dpbSlots == 0 || c.dpbSlots > PHXN_VCN_MAX_DPB)
        return false;
    if (c.ringDwords != 0 &&
        (c.ringDwords < PHXN_VCN_MIN_RING_DW || c.ringDwords > PHXN_VCN_MAX_RING_DW))
        return false;
    if (c.waitTimeoutMs == 0 || c.waitTimeoutMs > PHXN_VCN_MAX_WAIT_MS)
        return false;
    // Exactly one client-visible address-space mode: the isolated legacy GPUVM Space, the coherent
    // all-MC VRAM arena, or dynamic per-BO VCN GPUVM. F_MC is debug-only and never requested here.
    const uint32_t knownFlags =
        PHXN_VCN_F_GPUVM | PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE | PHXN_VCN_F_GPUVM_BO;
    if ((c.flags & ~knownFlags) != 0)
        return false;
    const bool coherent = (c.flags & PHXN_VCN_F_COHERENT_MC) != 0;
    const bool gpuvm = (c.flags & PHXN_VCN_F_GPUVM) != 0;
    const bool dynamic = (c.flags & PHXN_VCN_F_GPUVM_BO) != 0;
    if (static_cast<uint32_t>(coherent) + static_cast<uint32_t>(gpuvm) +
            static_cast<uint32_t>(dynamic) != 1u)
        return false;   // neither mode, or more than one at once
    return true;
}

bool openFirstService(UserClientOps &ops) {
    // Sandbox-safe order: NMXAccel first (VTDecoderXPCService / WebKit.GPU may only open an
    // IOAccelerator). If NMXAccel is present in I/O Registry and explicitly refuses the 'N48N'
    // open with kIOReturnNotPermitted, fail cleanly without falling through to a doomed direct
    // PhxBringup open that spams sandbox denials. Only fall back to PhxBringup when NMXAccel is
    // absent (kIOReturnNotFound) or fails with a non-permission error.
    static const char *const kCandidates[] = {"NMXAccel", "PhxBringup"};
    for (size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); i++) {
        const int kr = ops.openService(kCandidates[i], kUserClientType);
        if (kr == kIokitSuccess)
            return true;
        if (i == 0 && kr == kIokitNotPermitted)
            return false;
    }
    return false;
}

} // namespace

bool readSelectorPoolBudgets(UserClientOps &ops, const phxn_info &info, uint64_t *coherentOut,
                             uint64_t *gpuVmOut) {
    if (coherentOut)
        *coherentOut = 0;
    if (gpuVmOut)
        *gpuVmOut = 0;
    // reserved[1] is the explicit layout/version flag: an older kext leaves it zero (and the
    // reserved words are zeroed), so the caller falls back to the ioreg property seam.
    if (info.reserved[1] != PHXN_VCN_POOLS_ABI)
        return false;
    if (coherentOut)
        *coherentOut = info.reserved[0];
    // Device-wide stats (handle 0) carry the dynamic VCN GPUVM pool budget in the reserved tail.
    phxn_vcn_stats_out stats{};
    const uint64_t handleIn[1] = {0};
    if (ops.callStructWithScalarInput(PHXN_SEL_VCN_STATS, handleIn, 1, &stats, sizeof(stats)) ==
        kIokitSuccess) {
        if (gpuVmOut)
            *gpuVmOut = stats.reserved;
    }
    return true;
}

bool querySelectorPoolBudgets(UserClientOps &ops, uint64_t *coherentOut, uint64_t *gpuVmOut) {
    if (coherentOut)
        *coherentOut = 0;
    if (gpuVmOut)
        *gpuVmOut = 0;
    if (!openFirstService(ops))
        return false;
    bool ok = false;
    const uint64_t helloIn[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN};
    uint64_t helloOut[4] = {0};
    uint32_t helloCount = 4;
    if (ops.callScalar(PHXN_SEL_HELLO, helloIn, 2, helloOut, &helloCount) == kIokitSuccess &&
        helloCount >= 1 && (helloOut[0] & PHXN_HELLO_F_VCN) != 0) {
        phxn_info info{};
        if (ops.callStruct(PHXN_SEL_QUERYINFO, nullptr, 0, &info, sizeof(info), nullptr, nullptr) ==
                kIokitSuccess &&
            (info.flags & PHXN_INFO_VCN) != 0 && info.reserved[3] == PHXN_VCN_ABI)
            ok = readSelectorPoolBudgets(ops, info, coherentOut, gpuVmOut);
    }
    ops.closeService();
    return ok;
}

namespace {

uint64_t alignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

#if defined(__APPLE__)

class IOKitUserClientOps final : public UserClientOps {
public:
    ~IOKitUserClientOps() override { closeService(); }

    int openService(const char *serviceName, uint32_t userClientType) override {
        closeService();
        io_service_t service = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(serviceName));
        if (!service)
            return kIokitNotFound;
        io_connect_t conn = IO_OBJECT_NULL;
        const kern_return_t kr = IOServiceOpen(service, mach_task_self(), userClientType, &conn);
        IOObjectRelease(service);
        if (kr != KERN_SUCCESS)
            return static_cast<int>(kr);
        connection_ = conn;
        return kIokitSuccess;
    }

    void closeService() override {
        if (connection_ != IO_OBJECT_NULL) {
            IOServiceClose(connection_);
            connection_ = IO_OBJECT_NULL;
        }
    }

    int callScalar(uint32_t selector, const uint64_t *in, uint32_t inCount, uint64_t *out,
                   uint32_t *outCount) override {
        if (connection_ == IO_OBJECT_NULL)
            return kIokitNotReady;
        uint64_t local[8] = {0};
        uint32_t n = outCount ? *outCount : 0;
        if (n > 8)
            n = 8;
        const kern_return_t kr = IOConnectCallScalarMethod(connection_, selector, in, inCount,
                                                           n ? local : nullptr, n ? &n : nullptr);
        if (kr == KERN_SUCCESS && out && outCount) {
            for (uint32_t i = 0; i < n; i++)
                out[i] = local[i];
            *outCount = n;
        }
        return static_cast<int>(kr);
    }

    int callStruct(uint32_t selector, const void *in, size_t inSize, void *out, size_t outSize,
                   uint64_t *scalarOut, uint32_t *scalarOutCount) override {
        if (connection_ == IO_OBJECT_NULL)
            return kIokitNotReady;
        uint64_t scalars[8] = {0};
        uint32_t scalarN = scalarOutCount ? *scalarOutCount : 0;
        if (scalarN > 8)
            scalarN = 8;
        size_t outSizeValue = outSize;
        const kern_return_t kr = IOConnectCallMethod(
            connection_, selector, nullptr, 0, in, inSize, scalarN ? scalars : nullptr,
            scalarN ? &scalarN : nullptr, outSize ? out : nullptr,
            outSize ? &outSizeValue : nullptr);
        if (kr == KERN_SUCCESS && scalarOut && scalarOutCount) {
            for (uint32_t i = 0; i < scalarN; i++)
                scalarOut[i] = scalars[i];
            *scalarOutCount = scalarN;
        }
        return static_cast<int>(kr);
    }

    int callStructWithScalarInput(uint32_t selector, const uint64_t *scalarIn,
                                  uint32_t scalarInCount, void *out, size_t outSize) override {
        if (connection_ == IO_OBJECT_NULL)
            return kIokitNotReady;
        size_t outSizeValue = outSize;
        const kern_return_t kr = IOConnectCallMethod(
            connection_, selector, scalarIn, scalarInCount, nullptr, 0, nullptr, nullptr,
            outSize ? out : nullptr, outSize ? &outSizeValue : nullptr);
        return static_cast<int>(kr);
    }

    int mapMemory(uint32_t handle, uint64_t size, void **address) override {
        if (connection_ == IO_OBJECT_NULL)
            return kIokitNotReady;
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = size;
        const kern_return_t kr = IOConnectMapMemory64(connection_, handle, mach_task_self(), &addr,
                                                      &sz, kIOMapAnywhere);
        if (kr != KERN_SUCCESS)
            return static_cast<int>(kr);
        *address = reinterpret_cast<void *>(static_cast<uintptr_t>(addr));
        return kIokitSuccess;
    }

    void unmapMemory(uint32_t handle, void *address, uint64_t size) override {
        if (connection_ == IO_OBJECT_NULL || !address)
            return;
        IOConnectUnmapMemory64(connection_, handle, mach_task_self(),
                               static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(address)));
        (void)size;
    }

    uint64_t queryCoherentPoolBytes() override {
        // Independent of the open connection: the property lives on the PhxBringup service node, so
        // read it even when the sandbox admitted us through NMXAccel. A missing property or service
        // is not an error; the caller falls back to PHXN_VCN_MAX_MC_ARENA.
        io_service_t service =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
        if (!service)
            return 0;
        uint64_t bytes = 0;
        CFTypeRef value = IORegistryEntryCreateCFProperty(
            service, CFSTR("phx-vcn-arena-pool-bytes"), kCFAllocatorDefault, 0);
        if (value) {
            if (CFGetTypeID(value) == CFNumberGetTypeID())
                (void)CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt64Type, &bytes);
            CFRelease(value);
        }
        IOObjectRelease(service);
        return bytes;
    }

    uint64_t queryGpuVmPoolBytes() override {
        io_service_t service =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
        if (!service)
            return 0;
        uint64_t bytes = 0;
        CFTypeRef value = IORegistryEntryCreateCFProperty(
            service, CFSTR("phx-vcn-gpuvm-pool-bytes"), kCFAllocatorDefault, 0);
        if (value) {
            if (CFGetTypeID(value) == CFNumberGetTypeID())
                (void)CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt64Type, &bytes);
            CFRelease(value);
        }
        IOObjectRelease(service);
        return bytes;
    }

private:
    io_connect_t connection_ = IO_OBJECT_NULL;
};

#endif // __APPLE__

} // namespace

std::unique_ptr<UserClientOps> makeIOKitUserClientOps() {
#if defined(__APPLE__)
    return std::make_unique<IOKitUserClientOps>();
#else
    return nullptr;
#endif
}

uint64_t queryCoherentPoolBytesWith(UserClientOps &ops) {
    uint64_t coherent = 0, gpuVm = 0;
    if (querySelectorPoolBudgets(ops, &coherent, &gpuVm))
        return coherent;
    return ops.queryCoherentPoolBytes();
}

uint64_t queryCoherentPoolBytes() {
    std::unique_ptr<UserClientOps> ops = makeIOKitUserClientOps();
    return ops ? queryCoherentPoolBytesWith(*ops) : 0;
}

uint64_t queryGpuVmPoolBytesWith(UserClientOps &ops) {
    uint64_t coherent = 0, gpuVm = 0;
    if (querySelectorPoolBudgets(ops, &coherent, &gpuVm))
        return gpuVm;
    return ops.queryGpuVmPoolBytes();
}

uint64_t queryGpuVmPoolBytes() {
    std::unique_ptr<UserClientOps> ops = makeIOKitUserClientOps();
    return ops ? queryGpuVmPoolBytesWith(*ops) : 0;
}

bool gpuVmModeEnvAllowed() {
    const char *v = getenv("NVMTL_VCN_GPUVM");
    if (v && *v && strcmp(v, "0") == 0)
        return false;
    const char *no = getenv("PHXVCNVT_NO_GPUVMB");
    if (no && *no && strcmp(no, "0") != 0)
        return false;
    return true;
}

bool probeUserClientGpuVmBoWith(UserClientOps &ops, uint64_t *poolBytesOut) {
    if (poolBytesOut)
        *poolBytesOut = 0;
    if (!gpuVmModeEnvAllowed())
        return false;
    if (!openFirstService(ops))
        return false;
    bool ok = false;
    uint64_t helloOut[4] = {0};
    uint32_t helloCount = 4;
    const uint64_t helloIn[2] = {
        PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB};
    if (ops.callScalar(PHXN_SEL_HELLO, helloIn, 2, helloOut, &helloCount) == kIokitSuccess &&
        helloCount >= 1 &&
        (helloOut[0] & (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB)) ==
            (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB)) {
        phxn_info info{};
        if (ops.callStruct(PHXN_SEL_QUERYINFO, nullptr, 0, &info, sizeof(info), nullptr, nullptr) ==
                kIokitSuccess &&
            (info.flags & PHXN_INFO_VCN) != 0 && (info.flags & PHXN_INFO_VCN_GPUVMB) != 0 &&
            info.reserved[3] == PHXN_VCN_ABI) {
            ok = true;
            if (poolBytesOut) {
                uint64_t coherent = 0, gpuVm = 0;
                *poolBytesOut = readSelectorPoolBudgets(ops, info, &coherent, &gpuVm)
                                    ? gpuVm
                                    : ops.queryGpuVmPoolBytes();
            }
        }
    }
    ops.closeService();
    return ok;
}

bool probeUserClientGpuVmBo() {
    if (!realModeEnabled())
        return false;
    std::unique_ptr<UserClientOps> ops = makeIOKitUserClientOps();
    return ops && probeUserClientGpuVmBoWith(*ops, nullptr);
}

bool realModeEnabled() {
    static const bool enabled = [] {
        return nvmtl_vcnvt_enabled(getenv("NVMTL_VCNVT"),
                                   getenv("NVMTL_VCN_VT"),
                                   getenv("NMXVT"),
                                   getenv("PHXVCNVT_REAL")) != nullptr;
    }();
    return enabled;
}

PhxBringupVcnTransport::PhxBringupVcnTransport(std::unique_ptr<UserClientOps> ops)
    : ops_(std::move(ops)) {}

PhxBringupVcnTransport::~PhxBringupVcnTransport() { close(); }

bool PhxBringupVcnTransport::open(const UserClientConfig &config) {
    close();
    if (!ops_ || !validConfig(config))
        return false;

    // Sandbox-safe order: NMXAccel first (VTDecoderXPCService may only open an IOAccelerator).
    if (!openFirstService(*ops_))
        return false;

    // HELLO: request the 1.12 minor and the VCN capability together, and require the grant.
    const uint64_t helloIn[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN};
    uint64_t helloOut[4] = {0};
    uint32_t helloCount = 4;
    if (ops_->callScalar(PHXN_SEL_HELLO, helloIn, 2, helloOut, &helloCount) != kIokitSuccess ||
        helloCount < 1 || (helloOut[0] & PHXN_HELLO_F_VCN) == 0) {
        ops_->closeService();
        return false;
    }

    // QUERYINFO: require the kernel to advertise VCN and the exact ABI version.
    phxn_info info{};
    if (ops_->callStruct(PHXN_SEL_QUERYINFO, nullptr, 0, &info, sizeof(info), nullptr, nullptr) !=
        kIokitSuccess) {
        ops_->closeService();
        return false;
    }
    if ((info.flags & PHXN_INFO_VCN) == 0 || info.reserved[3] != PHXN_VCN_ABI) {
        ops_->closeService();
        return false;
    }

    // VCN-TAKEOVER-06: prefer the additive selector-returned pool budgets (no ioreg property read,
    // so WebKit.GPU's (deny iokit-get-properties) cannot zero them). A pre-pools kext
    // (reserved[1] != PHXN_VCN_POOLS_ABI) falls back to the registry property seam; if that is
    // unreadable too the values stay 0 and the planners use their bounded defaults.
    poolBudgetsFromSelector_ = readSelectorPoolBudgets(*ops_, info, &coherentPoolBytes_,
                                                       &gpuVmPoolBytes_);
    if (!poolBudgetsFromSelector_) {
        coherentPoolBytes_ = ops_->queryCoherentPoolBytes();
        gpuVmPoolBytes_ = ops_->queryGpuVmPoolBytes();
    }

    // Dynamic VCN GPUVM capability: an additive second HELLO asks for PHXN_HELLO_F_VCN_GPUVMB
    // and QUERYINFO must also advertise PHXN_INFO_VCN_GPUVMB. A pre-Stage-1 kernel rejects the
    // unknown HELLO bit; that (and the env opt-out) simply leaves dynamic mode unavailable.
    bool dynamicCap = false;
    if (gpuVmModeEnvAllowed()) {
        const uint64_t dynHelloIn[2] = {PHXN_ABI_VERSION,
                                        PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN |
                                            PHXN_HELLO_F_VCN_GPUVMB};
        uint64_t dynHelloOut[4] = {0};
        uint32_t dynHelloCount = 4;
        if (ops_->callScalar(PHXN_SEL_HELLO, dynHelloIn, 2, dynHelloOut, &dynHelloCount) ==
                kIokitSuccess &&
            dynHelloCount >= 1 &&
            (dynHelloOut[0] & (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB)) ==
                (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB) &&
            (info.flags & (PHXN_INFO_VCN | PHXN_INFO_VCN_GPUVMB)) ==
                (PHXN_INFO_VCN | PHXN_INFO_VCN_GPUVMB) &&
            info.reserved[3] == PHXN_VCN_ABI)
            dynamicCap = true;
    }

    // VCN_CTX create. Mode preference:
    //   * explicit PHXN_VCN_F_GPUVM_BO, or a decode context on a kernel advertising dynamic mode:
    //     try the dynamic per-BO mode first. A flag-unknown refusal falls back to coherent;
    //     NoResources and every runtime failure fail closed.
    //   * PHXN_VCN_F_COHERENT_MC (and F_ENCODE, which stays coherent): the Stage 6E coherent arena;
    //     a flag-unknown refusal on a decode context falls back to legacy GPUVM as before.
    //   * PHXN_VCN_F_GPUVM: legacy client GPUVM Space path unchanged when dynamic is unavailable.
    // The legacy GPUVM IB path is known-unfetchable on the live bring-up, so resource refusals
    // never retry another mode.
    struct CreateAttempt {
        int ioReturn = kIokitNotReady;
        phxn_vcn_ctx_out out{};
        bool ok = false;
    };
    const auto createOnce = [&](uint32_t flags, CreateAttempt &attempt) -> bool {
        phxn_vcn_ctx_in create{};
        create.abi = PHXN_VCN_ABI;
        create.op = PHXN_VCN_OP_CREATE;
        create.codec = config.codecFourcc;
        create.coded_width = config.codedWidth;
        create.coded_height = config.codedHeight;
        create.bit_depth = config.bitDepth;
        create.dpb_slots = config.dpbSlots;
        create.ring_dwords = config.ringDwords;
        create.flags = flags;
        attempt = CreateAttempt{};
        attempt.ioReturn = ops_->callStruct(PHXN_SEL_VCN_CTX, &create, sizeof(create), &attempt.out,
                                            sizeof(attempt.out), nullptr, nullptr);
        attempt.ok = attempt.ioReturn == kIokitSuccess &&
                     attempt.out.status == kPhxStatusOk && attempt.out.handle != 0;
        return attempt.ok;
    };
    const auto flagUnknown = [](const CreateAttempt &attempt) {
        // A pre-flag kernel either rejects the selector call outright with an argument/unsupported
        // IOReturn, or returns the core Status in ctx_out without a handle. NoResources, NoMemory,
        // Busy, NotReady, a timeout, a permission error or a malformed successful reply are all
        // resource/runtime failures and MUST NOT be retried in another mode.
        if (attempt.ioReturn == kIokitBadArgument || attempt.ioReturn == kIokitUnsupported)
            return true;
        return attempt.ioReturn == kIokitSuccess && attempt.out.handle == 0 &&
               (attempt.out.status == kPhxStatusBadArgument ||
                attempt.out.status == kPhxStatusUnsupported);
    };

    phxn_vcn_ctx_out created{};
    const bool wantEncode = (config.flags & PHXN_VCN_F_ENCODE) != 0;
    const bool requestedDynamic = (config.flags & PHXN_VCN_F_GPUVM_BO) != 0;
    const bool requestedCoherent = (config.flags & PHXN_VCN_F_COHERENT_MC) != 0;
    const bool requestedLegacy = !requestedDynamic && !requestedCoherent;
    const uint32_t encodeBit = wantEncode ? PHXN_VCN_F_ENCODE : 0u;
    const uint32_t dynamicFlags = PHXN_VCN_F_GPUVM_BO | encodeBit;
    const uint32_t coherentFlags = PHXN_VCN_F_COHERENT_MC | encodeBit;
    const uint32_t legacyFlags = PHXN_VCN_F_GPUVM | encodeBit;
    const bool envAllowed = gpuVmModeEnvAllowed();
    // An explicit legacy F_GPUVM request is honoured as before; otherwise a decode context (or an
    // explicit F_GPUVM_BO request) prefers dynamic mode whenever the kernel advertises it.
    const bool tryDynamic =
        envAllowed && !wantEncode && (requestedDynamic || (!requestedLegacy && dynamicCap));
    bool dynamic = false, coherent = false;
    const auto releaseCreated = [&]() {
        if (created.handle != 0) {
            uint64_t h = created.handle;
            (void)ops_->callScalar(PHXN_SEL_VCN_CTX_RELEASE, &h, 1, nullptr, nullptr);
        }
        ops_->closeService();
    };
    const auto adopt = [&](const phxn_vcn_ctx_out &out) {
        created = out;
        dynamic = (created.reserved & PHXN_VCN_CTX_F_GPUVM_BO) != 0;
        coherent = (created.reserved & PHXN_VCN_CTX_F_MC_ARENA) != 0;
    };

    if (tryDynamic) {
        CreateAttempt first{};
        if (createOnce(dynamicFlags, first)) {
            adopt(first.out);
            if (!dynamic) {   // a dynamic attempt must report the output-only dynamic flag
                releaseCreated();
                return false;
            }
        } else if (flagUnknown(first)) {
            CreateAttempt fallback{};
            // A dynamic request falls back to the coherent arena (never to the legacy GPUVM path).
            if (!createOnce(coherentFlags, fallback)) {
                ops_->closeService();
                return false;
            }
            adopt(fallback.out);
            if (!coherent) {
                releaseCreated();
                return false;
            }
        } else {
            ops_->closeService();
            return false;
        }
    } else if (requestedCoherent || requestedDynamic) {
        // Coherent path: explicit coherent request, encoder (stays coherent), or an env opt-out
        // that forced an explicit GPUVM_BO request onto the fallback path.
        CreateAttempt first{};
        if (createOnce(coherentFlags, first)) {
            adopt(first.out);
            if (!coherent && !dynamic) {
                releaseCreated();
                return false;
            }
        } else if (!wantEncode && flagUnknown(first)) {
            CreateAttempt fallback{};
            if (!createOnce(legacyFlags, fallback)) {
                ops_->closeService();
                return false;
            }
            adopt(fallback.out);
        } else {
            ops_->closeService();
            return false;
        }
    } else {
        // Explicit legacy client GPUVM request (decoder/plugin never relies on this live path).
        CreateAttempt first{};
        if (!createOnce(legacyFlags, first)) {
            ops_->closeService();
            return false;
        }
        adopt(first.out);
    }

    if (dynamic && (created.arena_va != 0 || created.arena_bytes != 0 || created.vmid != 0 ||
                    created.handle == 0)) {
        releaseCreated();
        return false;
    }
    if (coherent &&
        (created.arena_va == 0 || created.arena_bytes == 0 ||
         created.arena_bytes > PHXN_VCN_MAX_MC_ARENA || created.vmid != 0)) {
        releaseCreated();
        return false;
    }

    config_ = config;
    config_.flags = (dynamic ? PHXN_VCN_F_GPUVM_BO
                             : (coherent ? PHXN_VCN_F_COHERENT_MC : PHXN_VCN_F_GPUVM)) |
                    encodeBit;
    contextHandle_ = created.handle;
    vmid_ = created.vmid;
    coherentMc_ = coherent;
    dynamicBo_ = dynamic;
    if (coherent) {
        arenaVa_ = created.arena_va;
        arenaBytes_ = created.arena_bytes;
        arenaCursor_ = 0;
        nextVa_ = 0;
    } else if (dynamic) {
        arenaVa_ = 0;
        arenaBytes_ = 0;
        arenaCursor_ = 0;
        nextVa_ = 0;
    } else {
        arenaBytes_ = created.arena_bytes;
        arenaVa_ = created.arena_va != 0 ? created.arena_va : kDefaultArenaVa;
        nextVa_ = alignUp(arenaVa_, kVmPageSize);
        arenaCursor_ = 0;
    }
    contextOpen_ = true;
    open_ = true;
    fault_ = 0;
    return true;
}

void PhxBringupVcnTransport::close() {
    if (!ops_)
        return;
    // The staging BO holds no decode state and is never referenced by an IB; free it first, even
    // after a fault, so no BO is leaked.
    freeStaging();
    bulkDisabled_ = false;
    for (LiveBuffer &b : buffers_) {
        if (b.handle != 0)
            freeLive(b);
    }
    buffers_.clear();
    releaseContext();
    ops_->closeService();
    open_ = false;
    fault_ = 0;
    coherentMc_ = false;
    dynamicBo_ = false;
    poolBudgetsFromSelector_ = false;
    coherentPoolBytes_ = 0;
    gpuVmPoolBytes_ = 0;
    arenaVa_ = 0;
    arenaBytes_ = 0;
    arenaCursor_ = 0;
    nextVa_ = 0;
    nextSyntheticHandle_ = 0x40000000u;
    ib_ = Buffer{};
    directTarget_ = nullptr;
}

void PhxBringupVcnTransport::releaseContext() {
    if (!contextOpen_ || !ops_)
        return;
    uint64_t in = contextHandle_;
    uint64_t out = 0;
    uint32_t outCount = 1;
    (void)ops_->callScalar(PHXN_SEL_VCN_CTX_RELEASE, &in, 1, &out, &outCount);
    contextOpen_ = false;
    contextHandle_ = 0;
}

int PhxBringupVcnTransport::gpuVmFree(uint32_t boHandle) {
    if (!ops_ || boHandle == 0 || contextHandle_ == 0)
        return -ENOTCONN;
    phxn_vcn_bo req{};
    req.abi = PHXN_VCN_ABI;
    req.handle = contextHandle_;
    req.op = PHXN_VCN_BO_OP_FREE;
    req.bo_handle = boHandle;
    phxn_vcn_bo rep{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_BO, &req, sizeof(req), &rep, sizeof(rep), nullptr,
                                    nullptr);
    if (kr != kIokitSuccess)
        return errnoFor(kr);
    if (rep.status == kPhxStatusOk || rep.status == 4u)   // Ok or NotFound (already gone)
        return 0;
    return rep.status == kPhxStatusUnsupported ? -ENOTSUP : -EIO;
}

void PhxBringupVcnTransport::freeLive(LiveBuffer &b) {
    if (!ops_)
        return;
    if (b.dynamic) {
        // Dynamic GPUVM: free the CPU staging shadow and ask selector 130 to release the kernel
        // BO. The kernel quarantines it instead of freeing if the GPU may still DMA it.
        free(b.cpu);
        b.cpu = nullptr;
        if (b.vcnBoHandle != 0)
            (void)gpuVmFree(b.vcnBoHandle);
    } else if (coherentMc_) {
        // No kernel BO and no mmap in coherent mode: the arena belongs to the context and is
        // returned by VCN_CTX_RELEASE; only the CPU staging shadow is ours.
        free(b.cpu);
        b.cpu = nullptr;
    } else {
        if (b.cpu) {
            ops_->unmapMemory(b.handle, b.cpu, b.size);
            b.cpu = nullptr;
        }
        // BOFREE is scalar-in only (shape(a, 1, 0, 0, 0)): a scalar-output tail is rejected by the
        // kernel, which would leak the BO. Ignore its status during teardown.
        uint64_t in = b.handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
    }
    b.handle = 0;
    b.size = 0;
    b.va = 0;
    b.arenaOffset = 0;
    b.vcnBoHandle = 0;
    b.dynamic = false;
}

PhxBringupVcnTransport::LiveBuffer *PhxBringupVcnTransport::find(uint32_t handle) {
    if (handle == 0)
        return nullptr;
    for (LiveBuffer &b : buffers_) {
        if (b.handle == handle)
            return &b;
    }
    return nullptr;
}

Transport::Buffer PhxBringupVcnTransport::allocate(uint64_t size, uint32_t alignment) {
    return allocateInternal(size, alignment, false);
}

Transport::Buffer PhxBringupVcnTransport::allocateInternal(uint64_t size, uint32_t alignment,
                                                           bool executable) {
    Buffer result{};
    if (!open_ || fault_ != 0 || !ops_)
        return result;
    if (size == 0 || size > PHXN_VCN_MAX_ARENA)
        return result;
    if (alignment == 0)
        alignment = kVmPageSize;
    if ((alignment & (alignment - 1u)) != 0 || alignment > (2u << 20))
        return result;

    const uint64_t limitedSize = alignUp(size, kVmPageSize);
    if (limitedSize == 0 || limitedSize > PHXN_VCN_MAX_ARENA)
        return result;

    if (dynamicBo_) {
        // Dynamic per-BO VCN GPUVM (selector 130). The kernel validates size/alignment and maps
        // the BO in the shared VCN page table; the returned VA is what the IB names. Each BO has
        // a zeroed CPU staging shadow; selector 131 moves bytes through the shared Sys staging BO.
        if (limitedSize > PHXN_VCN_MAX_BO_BYTES)
            return result;
        const uint32_t boAlign = alignment < kVmPageSize ? kVmPageSize : alignment;
        uint8_t *cpu = static_cast<uint8_t *>(calloc(1, static_cast<size_t>(limitedSize)));
        if (!cpu)
            return result;
        phxn_vcn_bo req{};
        req.abi = PHXN_VCN_ABI;
        req.handle = contextHandle_;
        req.op = PHXN_VCN_BO_OP_CREATE;
        req.flags = PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE |
                    (executable ? PHXN_VCN_BO_F_EXEC : 0u);
        req.size = limitedSize;
        req.alignment = boAlign;
        phxn_vcn_bo rep{};
        const int kr = ops_->callStruct(PHXN_SEL_VCN_BO, &req, sizeof(req), &rep, sizeof(rep),
                                        nullptr, nullptr);
        if (kr != kIokitSuccess || rep.status != kPhxStatusOk || rep.bo_handle == 0 ||
            rep.va == 0 || (rep.va & (kVmPageSize - 1u)) != 0 || rep.size != limitedSize ||
            rep.size > PHXN_VCN_MAX_BO_BYTES) {
            free(cpu);
            return result;
        }
        LiveBuffer live{};
        live.va = rep.va;
        live.cpu = cpu;
        live.size = limitedSize;
        live.handle = rep.bo_handle;
        live.vcnBoHandle = rep.bo_handle;
        live.dynamic = true;
        buffers_.push_back(live);
        result.va = live.va;
        result.cpu = live.cpu;
        result.size = live.size;
        result.handle = live.handle;
        return result;
    }

    if (coherentMc_) {
        // Sequential sub-allocation inside [arenaVa_, arenaVa_ + arenaBytes_). Every buffer keeps a
        // zeroed CPU staging shadow; selector 126 carries it to/from the arena. The returned va is an
        // MC address (arena base + offset), which is what every in-IB pointer must be.
        if (limitedSize == 0 || limitedSize > arenaBytes_)
            return result;
        const uint64_t offset = alignUp(arenaCursor_, alignment);
        if (offset > arenaBytes_ || limitedSize > arenaBytes_ - offset)
            return result;
        uint8_t *cpu = static_cast<uint8_t *>(calloc(1, static_cast<size_t>(limitedSize)));
        if (!cpu)
            return result;
        LiveBuffer live{};
        live.va = arenaVa_ + offset;
        live.cpu = cpu;
        live.size = limitedSize;
        live.handle = nextSyntheticHandle_++;
        live.arenaOffset = offset;
        if (live.handle == 0) {   // synthetic handle space exhausted; never wrap onto a live buffer
            free(cpu);
            return result;
        }
        buffers_.push_back(live);
        arenaCursor_ = offset + limitedSize;

        result.va = live.va;
        result.cpu = live.cpu;
        result.size = live.size;
        result.handle = live.handle;
        return result;
    }

    phxn_gem_create_in create{};
    create.bo_size = size;
    create.alignment = alignment;
    create.domains = PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM;
    create.domain_flags = PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;

    uint64_t scalarOut[4] = {0};
    uint32_t scalarCount = 4;
    if (ops_->callStruct(PHXN_SEL_BOCREATE, &create, sizeof(create), nullptr, 0, scalarOut,
                         &scalarCount) != kIokitSuccess)
        return result;
    if (scalarCount < 2 || scalarOut[0] == 0)
        return result;
    const uint32_t handle = static_cast<uint32_t>(scalarOut[0]);
    const uint64_t actualSize = scalarOut[1] != 0 ? scalarOut[1] : limitedSize;
    if (actualSize == 0 || actualSize > PHXN_VCN_MAX_ARENA) {
        uint64_t in = handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
        return result;
    }

    const uint64_t va = alignUp(nextVa_, kVmPageSize);
    phxn_gem_va map{};
    map.handle = handle;
    map.operation = PHX_AMDGPU_VA_OP_MAP;
    // The kernel's doVcnSubmit rejects every IB whose GPUVM mapping is not readable, writable and
    // executable; the IB itself must be executable for the VCN to fetch it.
    map.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE |
                PHX_AMDGPU_VM_PAGE_EXECUTABLE;
    map.va_address = va;
    map.offset_in_bo = 0;
    map.map_size = actualSize;
    if (ops_->callStruct(PHXN_SEL_GEMVA, &map, sizeof(map), nullptr, 0, nullptr, nullptr) !=
        kIokitSuccess) {
        uint64_t in = handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
        return result;
    }

    void *cpu = nullptr;
    if (ops_->mapMemory(handle, actualSize, &cpu) != kIokitSuccess || !cpu) {
        uint64_t in = handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
        return result;
    }

    LiveBuffer live{};
    live.va = va;
    live.cpu = static_cast<uint8_t *>(cpu);
    live.size = actualSize;
    live.handle = handle;
    buffers_.push_back(live);
    nextVa_ = va + actualSize;

    result.va = va;
    result.cpu = live.cpu;
    result.size = actualSize;
    result.handle = handle;
    return result;
}

void PhxBringupVcnTransport::release(const Buffer &b) {
    LiveBuffer *live = find(b.handle);
    if (!live)
        return;
    // A faulted device may still be reading the buffer; keep it mapped and let close() reclaim it.
    if (live->quarantined || fault_ != 0) {
        live->quarantined = true;
        return;
    }
    // LIFO rewind of the coherent arena cursor, so a buffer that grows (bitstream) can take the
    // space its predecessor just returned instead of exhausting the arena.
    const uint64_t releasedStart = live->arenaOffset;
    const uint64_t releasedEnd = releasedStart + live->size;
    const bool wasCoherent = coherentMc_ && !live->dynamic;
    freeLive(*live);
    if (wasCoherent && releasedEnd == arenaCursor_)
        arenaCursor_ = releasedStart;
    for (size_t i = 0; i < buffers_.size(); i++) {
        if (buffers_[i].handle == 0) {
            buffers_.erase(buffers_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }
}

void PhxBringupVcnTransport::flushCpuWrites(const Buffer &buf, uint64_t off, uint64_t len) {
    if (dynamicBo_ || coherentMc_) {
        if (len == 0)
            return;
        LiveBuffer *live = find(buf.handle);
        if (!live) {
            fault_ = -EINVAL;
            return;
        }
        DirectUploadSource *const source = directUpload_;
        directUpload_ = nullptr;
        if (coherentMc_ && source && off == 0 && source->luma && source->chroma &&
            source->lumaBytes != 0 && source->chromaBytes != 0 &&
            source->lumaBytes <= live->size && source->chromaOffsetInSurface <= live->size &&
            source->chromaBytes <= live->size - source->chromaOffsetInSurface &&
            source->chromaOffsetInSurface <= source->lumaBytes &&
            (source->chromaOffsetInSurface & 3ull) == 0 && (source->lumaBytes & 3ull) == 0 &&
            (source->chromaBytes & 3ull) == 0 && len >= source->lumaBytes + source->chromaBytes) {
            int directRc = 0;
            if (source->contiguous &&
                source->chroma == source->luma + source->chromaOffsetInSurface &&
                source->lumaBytes == source->chromaOffsetInSurface) {
                directRc = arenaIoFrom(*live, 0, source->lumaBytes + source->chromaBytes,
                                       source->luma);
            } else {
                directRc = arenaIoFrom(*live, 0, source->lumaBytes, source->luma);
                if (directRc == 0) {
                    directRc = arenaIoFrom(*live, source->chromaOffsetInSurface,
                                           source->chromaBytes, source->chroma);
                }
            }
            if (directRc == 0) {
                std::atomic_thread_fence(std::memory_order_seq_cst);
                source->consumed = true;
                return;
            }
            if (directRc != -EINVAL) {
                fault_ = directRc;
                quarantineAll();
                return;
            }
        }
        const int rc = dynamicBo_ ? gpuVmIo(*live, off, len, true)
                                  : arenaIo(*live, off, len, true);
        if (rc != 0) {
            fault_ = rc;
            quarantineAll();
        }
        return;
    }
    (void)buf;
    (void)off;
    (void)len;
    // x86-64 has coherent CPU/GPU writes through the shared BO; the fence guarantees ordering.
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

int PhxBringupVcnTransport::arenaIoFrom(LiveBuffer &b, uint64_t off, uint64_t len,
                                        const uint8_t *src) {
    if (!src || len == 0 || off > b.size || len > b.size - off)
        return len == 0 ? 0 : -EINVAL;
    if ((off & 3ull) != 0)
        return -EINVAL;
    if (len > PHXN_VCN_ARENA_IO_MAX && !bulkDisabled_) {
        int rc = arenaBulk(b, off, len, true, const_cast<uint8_t *>(src));
        if (rc != kBulkUnsupported)
            return rc;
        bulkDisabled_ = true;
    }
    uint64_t cur = 0;
    while (cur < len) {
        const uint64_t remain = len - cur;
        const uint32_t chunk = static_cast<uint32_t>(
            remain < PHXN_VCN_ARENA_IO_MAX ? remain : PHXN_VCN_ARENA_IO_MAX);
        const int rc = arenaIoChunk(b.arenaOffset + off + cur,
                                    const_cast<uint8_t *>(src + cur), chunk, true);
        if (rc != 0)
            return rc;
        cur += chunk;
    }
    return 0;
}

void PhxBringupVcnTransport::armDirectUpload(DirectUploadSource *source) {
    directUpload_ = source;
}

void PhxBringupVcnTransport::clearDirectUpload() {
    directUpload_ = nullptr;
}

void PhxBringupVcnTransport::armDirectReadback(DirectReadbackTarget *target) {
    directTarget_ = target;
}

void PhxBringupVcnTransport::clearDirectReadback() {
    directTarget_ = nullptr;
}

int PhxBringupVcnTransport::readback(const Buffer &buf, uint64_t off, uint64_t len) {
    if (!open_ || !ops_)
        return -ENOTCONN;
    if (fault_ != 0)
        return fault_;
    // Consume the armed single-frame direct target (if any) on exit so a stale pointer can never
    // outlive one readback call.
    DirectReadbackTarget *const target = directTarget_;
    directTarget_ = nullptr;

    // Legacy GPUVM BOs map device memory directly into buf.cpu: no kernel copy is needed. If the
    // caller armed a direct target, copy once straight from the mapped BO into the locked target
    // planes (or recognize aliased pointers for true zero-memcpy) and issue a coherency barrier.
    if (!coherentMc_ && !dynamicBo_) {
        if (target && off == 0 && target->luma && target->chroma && target->lumaBytes > 0 &&
            target->chromaBytes > 0 && target->lumaBytes <= buf.size &&
            target->chromaOffsetInSurface <= buf.size &&
            target->chromaBytes <= buf.size - target->chromaOffsetInSurface && buf.cpu) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (target->luma == buf.cpu &&
                target->chroma == buf.cpu + target->chromaOffsetInSurface) {
                target->directBoZeroMemcpy = true;
            } else {
                memcpy(target->luma, buf.cpu, static_cast<size_t>(target->lumaBytes));
                memcpy(target->chroma, buf.cpu + target->chromaOffsetInSurface,
                       static_cast<size_t>(target->chromaBytes));
                target->directBoZeroMemcpy = false;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            target->consumed = true;
        }
        return 0;
    }
    if (len == 0)
        return 0;
    LiveBuffer *live = find(buf.handle);
    if (!live || live->quarantined)
        return -EINVAL;
    if (off > live->size || len > live->size - off)
        return -EINVAL;

    // Zero-copy direct-to-IOSurface readback: when the backend verified alignment/stride/format/
    // bounds and armed a target, transfer luma and chroma straight into the locked destination
    // planes, eliminating the shadow-buffer staging copy and row-by-row copy loop.
    if (target && off == 0 && target->luma && target->chroma && target->lumaBytes > 0 &&
        target->chromaBytes > 0 && target->lumaBytes <= live->size &&
        target->chromaOffsetInSurface <= live->size &&
        target->chromaBytes <= live->size - target->chromaOffsetInSurface &&
        (target->chromaOffsetInSurface & 3ull) == 0 &&
        (target->lumaBytes & 3ull) == 0 && (target->chromaBytes & 3ull) == 0) {
        int rc = 0;
        if (target->contiguous &&
            target->chroma == target->luma + target->chromaOffsetInSurface &&
            target->lumaBytes == target->chromaOffsetInSurface) {
            const uint64_t combined = target->lumaBytes + target->chromaBytes;
            if (combined <= live->size) {
                rc = dynamicBo_ ? gpuVmIoTo(*live, 0, combined, target->luma)
                                : arenaIoTo(*live, 0, combined, target->luma);
            } else {
                rc = -EINVAL;
            }
        } else {
            rc = dynamicBo_ ? gpuVmIoTo(*live, 0, target->lumaBytes, target->luma)
                            : arenaIoTo(*live, 0, target->lumaBytes, target->luma);
            if (rc == 0) {
                rc = dynamicBo_
                         ? gpuVmIoTo(*live, target->chromaOffsetInSurface, target->chromaBytes,
                                     target->chroma)
                         : arenaIoTo(*live, target->chromaOffsetInSurface, target->chromaBytes,
                                     target->chroma);
            }
        }
        if (rc != 0) {
            fault_ = rc;
            quarantineAll();
            return rc;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        target->consumed = true;
        target->directBoZeroMemcpy = false;
        return 0;
    }

    const int rc = dynamicBo_ ? gpuVmIo(*live, off, len, false)
                              : arenaIo(*live, off, len, false);
    if (rc != 0) {
        fault_ = rc;
        quarantineAll();
    }
    return rc;
}

int PhxBringupVcnTransport::gpuVmIoTo(LiveBuffer &b, uint64_t off, uint64_t len, uint8_t *dst) {
    if (!ops_ || !b.dynamic || !dst || len == 0)
        return len == 0 ? 0 : -EINVAL;
    if ((off & 3ull) != 0 || off > b.size || len > b.size - off)
        return -EINVAL;
    if (!ensureStaging(len))
        return -ENOMEM;
    uint64_t cur = off;
    const uint64_t end = off + len;
    uint64_t dstOff = 0;
    while (cur < end) {
        uint64_t chunk = end - cur;
        if (chunk > staging_.size)
            chunk = staging_.size;
        if (chunk > PHXN_VCN_BO_IO_MAX)
            chunk = PHXN_VCN_BO_IO_MAX;
        if (chunk == 0)
            return -EINVAL;
        const int rc = gpuVmIoChunk(b.vcnBoHandle, cur, dst + dstOff, static_cast<uint32_t>(chunk),
                                    false);
        if (rc != 0)
            return rc;
        cur += chunk;
        dstOff += chunk;
    }
    return 0;
}

int PhxBringupVcnTransport::gpuVmIo(LiveBuffer &b, uint64_t off, uint64_t len, bool toVm) {
    if (!ops_ || !b.dynamic || len == 0)
        return 0;
    if (off > b.size || len > b.size - off)
        return -EINVAL;
    // Selector 131 requires 4-byte-aligned BO and staging offsets. Round the start down to the
    // 4-byte boundary inside the same buffer (head bytes stay in the shadow and are written back
    // unchanged) and split at the staging BO size, like the coherent selector-127 path. Dynamic
    // mode has no 126 fallback: a staging allocation failure or a selector-131 refusal fails
    // closed (the caller sets fault_ and quarantines the buffers).
    const uint64_t cur0 = off & ~3ull;
    const uint64_t end = off + len;
    if (!ensureStaging(end - cur0))
        return -ENOMEM;
    uint64_t cur = cur0;
    while (cur < end) {
        uint64_t chunk = end - cur;
        if (chunk > staging_.size)
            chunk = staging_.size;
        if (chunk > PHXN_VCN_BO_IO_MAX)
            chunk = PHXN_VCN_BO_IO_MAX;
        if (chunk == 0)
            return -EINVAL;
        const int rc = gpuVmIoChunk(b.vcnBoHandle, cur, b.cpu + cur, static_cast<uint32_t>(chunk),
                                    toVm);
        if (rc != 0)
            return rc;
        cur += chunk;
    }
    return 0;
}

int PhxBringupVcnTransport::gpuVmIoChunk(uint32_t boHandle, uint64_t boOffset, uint8_t *data,
                                         uint32_t bytes, bool toVm) {
    if (!ops_ || !data || bytes == 0 || bytes > PHXN_VCN_BO_IO_MAX || (boOffset & 3ull))
        return -EINVAL;
    if (staging_.handle == 0 || !staging_.cpu || bytes > staging_.size)
        return -EBUSY;
    phxn_vcn_bo_io io{};
    io.handle = contextHandle_;
    io.op = toVm ? PHXN_VCN_BO_IO_STAGING_TO_BO : PHXN_VCN_BO_IO_BO_TO_STAGING;
    io.bo_handle = boHandle;
    io.staging_handle = staging_.handle;
    io.bo_offset = boOffset;
    io.staging_offset = 0;
    io.bytes = bytes;
    if (toVm)
        memcpy(staging_.cpu, data, bytes);
    phxn_vcn_bo_io reply{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_BO_IO, &io, sizeof(io), &reply, sizeof(reply),
                                    nullptr, nullptr);
    if (kr != kIokitSuccess)
        return errnoFor(kr);
    if (reply.status != kPhxStatusOk || reply.copied != bytes) {
        if (reply.status == kPhxStatusBadArgument)
            return -EINVAL;
        if (reply.status == kPhxStatusUnsupported)
            return -ENOTSUP;
        if (reply.status == 4u)
            return -ENOENT;
        return -EIO;
    }
    if (!toVm)
        memcpy(data, staging_.cpu, bytes);
    return 0;
}

int PhxBringupVcnTransport::arenaIoTo(LiveBuffer &b, uint64_t off, uint64_t len, uint8_t *dst) {
    if (!ops_ || !dst || len == 0)
        return len == 0 ? 0 : -EINVAL;
    if ((off & 3ull) != 0 || off > b.size || len > b.size - off)
        return -EINVAL;
    if (len > PHXN_VCN_ARENA_IO_MAX && !bulkDisabled_) {
        const int rc = arenaBulk(b, off, len, false, dst);
        if (rc != kBulkUnsupported)
            return rc;
        bulkDisabled_ = true;
    }
    return arenaIoLoop(b, off, len, false, dst);
}

int PhxBringupVcnTransport::arenaIo(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena) {
    if (!ops_ || len == 0)
        return 0;
    if (off > b.size || len > b.size - off)
        return -EINVAL;
    // Selector 127 moves a whole range with one IOKit round trip and ONE HDP drain; selector 126 is
    // one call and one drain per 1024 bytes. Tiny writes stay inline on 126 (no staging BO needed).
    if (len > PHXN_VCN_ARENA_IO_MAX && !bulkDisabled_) {
        const int rc = arenaBulk(b, off, len, toArena, nullptr);
        if (rc != kBulkUnsupported)
            return rc;
        // A kernel that predates selector 127. The connection stays usable: keep the 126 loop.
        bulkDisabled_ = true;
    }
    return arenaIoLoop(b, off, len, toArena, nullptr);
}

int PhxBringupVcnTransport::arenaIoLoop(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena,
                                        uint8_t *dstOverride) {
    // Selector 126 requires a 4-byte-aligned arena offset; bytes may be any length. Rounding the
    // start down stays inside this buffer, so a readback can never touch a neighbour's bytes.
    if (dstOverride && (off & 3ull) != 0)
        return -EINVAL;
    uint64_t cur = off & ~3ull;
    const uint64_t end = off + len;
    while (cur < end) {
        const uint64_t remain = end - cur;
        const uint32_t chunk =
            static_cast<uint32_t>(remain < PHXN_VCN_ARENA_IO_MAX ? remain : PHXN_VCN_ARENA_IO_MAX);
        uint8_t *ptr = dstOverride ? (dstOverride + (cur - off)) : (b.cpu + cur);
        const int rc = arenaIoChunk(b.arenaOffset + cur, ptr, chunk, toArena);
        if (rc != 0)
            return rc;
        cur += chunk;
    }
    return 0;
}

int PhxBringupVcnTransport::arenaBulk(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena,
                                      uint8_t *dstOverride) {
    if (!ops_ || len == 0)
        return 0;
    if (off > b.size || len > b.size - off)
        return -EINVAL;
    if (dstOverride && (off & 3ull) != 0)
        return -EINVAL;
    // Selector 127 requires a 4-byte-aligned arena offset. Start at the 4-byte boundary at or below
    // `off`, exactly like the 126 loop; that head stays inside this buffer, never a neighbour's. Size
    // the staging BO for the head-rounded range so a single call still covers a transfer that begins
    // unaligned, and keep every non-final chunk a whole staging-BO multiple so the next offset stays
    // 4-byte aligned. The final chunk may carry a non-multiple-of-4 tail: the ABI bounds `bytes` but
    // does not require it to be aligned.
    const uint64_t cur0 = off & ~3ull;
    const uint64_t end = off + len;
    if (!ensureStaging(end - cur0))
        return kBulkUnsupported;   // 126 is still correct; the dispatcher just stops trying 127
    uint64_t cur = cur0;
    while (cur < end) {
        uint64_t chunk = end - cur;
        if (chunk > staging_.size)
            chunk = staging_.size;   // a >32 MiB transfer is split at the staging BO size
        if (chunk == 0 || chunk > PHXN_VCN_BULK_IO_MAX)
            return -EINVAL;
        uint8_t *ptr = dstOverride ? (dstOverride + (cur - off)) : (b.cpu + cur);
        const int rc =
            bulkChunk(b.arenaOffset + cur, ptr, static_cast<uint32_t>(chunk), toArena);
        if (rc != 0)
            return rc;
        cur += chunk;
    }
    return 0;
}

bool PhxBringupVcnTransport::ensureStaging(uint64_t needBytes) {
    if (!ops_ || needBytes == 0)
        return false;
    uint64_t target = needBytes;
    if (target < kStagingBoInitialBytes)
        target = kStagingBoInitialBytes;
    if (target > PHXN_VCN_BULK_IO_MAX)
        target = PHXN_VCN_BULK_IO_MAX;
    target = alignUp(target, kVmPageSize);
    if (target > PHXN_VCN_BULK_IO_MAX)
        target = PHXN_VCN_BULK_IO_MAX;
    // Transfers larger than PHXN_VCN_BULK_IO_MAX (e.g. AV1's 34.83 MiB session+hw_ctx buffer)
    // are split into staging_.size chunks by gpuVmIo()/arenaBulk(), so a staging BO >= target
    // already satisfies the request without thrashing or rejecting the transfer.
    if (staging_.handle != 0 && staging_.size >= target && (staging_.size & 3ull) == 0)
        return true;
    freeStaging();

    phxn_gem_create_in create{};
    create.bo_size = target;
    create.alignment = kVmPageSize;
    create.domains = PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM;
    create.domain_flags = PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;

    uint64_t scalarOut[4] = {0};
    uint32_t scalarCount = 4;
    int kr = ops_->callStruct(PHXN_SEL_BOCREATE, &create, sizeof(create), nullptr, 0, scalarOut,
                              &scalarCount);
    if (kr == kIokitNotPermitted) {
        // Sandboxed IOAccelerator connections (e.g. WebKit/VT XPC) filter selector 3; IOAccelNMXNativeProxy
        // exposes BO_CREATE on selector 15 as well.
        scalarCount = 4;
        kr = ops_->callStruct(15u, &create, sizeof(create), nullptr, 0, scalarOut, &scalarCount);
    }
    if (kr != kIokitSuccess)
        return false;
    if (scalarCount < 2 || scalarOut[0] == 0)
        return false;
    const uint32_t handle = static_cast<uint32_t>(scalarOut[0]);
    const uint64_t actual = scalarOut[1] != 0 ? scalarOut[1] : target;
    if (actual < target || actual > PHXN_VCN_BULK_IO_MAX || (actual & 3ull) != 0) {
        uint64_t in = handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
        return false;
    }
    void *cpu = nullptr;
    if (ops_->mapMemory(handle, actual, &cpu) != kIokitSuccess || !cpu) {
        uint64_t in = handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
        return false;
    }
    staging_.handle = handle;
    staging_.cpu = static_cast<uint8_t *>(cpu);
    staging_.size = actual;
    return true;
}

void PhxBringupVcnTransport::freeStaging() {
    if (staging_.handle != 0 && ops_) {
        if (staging_.cpu)
            ops_->unmapMemory(staging_.handle, staging_.cpu, staging_.size);
        // BOFREE is scalar-in only (shape(a, 1, 0, 0, 0)); ignore its status during teardown.
        uint64_t in = staging_.handle;
        (void)ops_->callScalar(PHXN_SEL_BOFREE, &in, 1, nullptr, nullptr);
    }
    staging_ = StagingBo{};
}

int PhxBringupVcnTransport::bulkChunk(uint64_t arenaOffset, uint8_t *data, uint32_t bytes,
                                      bool toArena) {
    if (!ops_ || !data || bytes == 0 || bytes > PHXN_VCN_BULK_IO_MAX)
        return -EINVAL;
    if (staging_.handle == 0 || !staging_.cpu || bytes > staging_.size)
        return -EBUSY;
    phxn_vcn_bulk_io io{};
    io.handle = contextHandle_;
    io.op = toArena ? PHXN_VCN_BULK_BO_TO_ARENA : PHXN_VCN_BULK_ARENA_TO_BO;
    io.bo_handle = staging_.handle;
    io.bytes = bytes;
    io.arena_offset = arenaOffset;
    io.bo_offset = 0;
    if (toArena)
        memcpy(staging_.cpu, data, bytes);
    phxn_vcn_bulk_io reply{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_BULK_IO, &io, sizeof(io), &reply, sizeof(reply),
                                    nullptr, nullptr);
    if (kr == kIokitBadArgument || kr == kIokitUnsupported)
        return kBulkUnsupported;
    if (kr != kIokitSuccess)
        return errnoFor(kr);
    if (reply.status == kPhxStatusBadArgument || reply.status == kPhxStatusUnsupported)
        return kBulkUnsupported;
    if (reply.status != kPhxStatusOk || reply.copied != bytes)
        return -EIO;
    if (!toArena)
        memcpy(data, staging_.cpu, bytes);
    return 0;
}

int PhxBringupVcnTransport::arenaIoChunk(uint64_t arenaOffset, uint8_t *data, uint32_t bytes,
                                         bool toArena) {
    if (!ops_ || !data || bytes == 0 || bytes > PHXN_VCN_ARENA_IO_MAX)
        return -EINVAL;
    if (arenaOffset > 0xffffffffull)
        return -EINVAL;
    phxn_vcn_arena_io io{};
    io.handle = contextHandle_;
    io.direction = toArena ? 1u : 0u;
    io.offset = static_cast<uint32_t>(arenaOffset);
    io.bytes = bytes;
    if (toArena)
        memcpy(io.data, data, bytes);
    phxn_vcn_arena_io reply{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_ARENA_IO, &io, sizeof(io), &reply, sizeof(reply),
                                    nullptr, nullptr);
    if (kr != kIokitSuccess)
        return errnoFor(kr);
    if (reply.reserved[0] != 0 || reply.bytes != bytes)
        return -EIO;
    if (!toArena)
        memcpy(data, reply.data, bytes);
    return 0;
}

bool PhxBringupVcnTransport::ensureIbBuffer(uint32_t bytes) {
    if (ib_.handle != 0 && ib_.size >= bytes)
        return true;
    if (ib_.handle != 0) {
        release(ib_);
        ib_ = Buffer{};
    }
    if (bytes > kIbBufferBytes)
        return false;
    // The IB is the VCN's code-fetch buffer: in dynamic GPUVM mode its BO must carry EXEC.
    ib_ = allocateInternal(kIbBufferBytes, kVmPageSize, true);
    return ib_.handle != 0;
}

int PhxBringupVcnTransport::submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) {
    seqOut = 0;
    if (!open_ || !ops_)
        return -ENOTCONN;
    if (fault_ != 0)
        return fault_;
    if (!ib || dwords == 0 || dwords > PHXN_VCN_MAX_IB_DW - kSignatureDwords)
        return -EINVAL;
    const uint64_t bytes = (static_cast<uint64_t>(dwords) + kSignatureDwords) * 4ull;
    if (!ensureIbBuffer(static_cast<uint32_t>(bytes)) || ib_.size < bytes)
        return -ENOMEM;

    // VCN 4.0.2 unified queue: the ring fetches the 4-dword RADEON_VCN_SIGNATURE package first.
    // Checksum and payload_dw describe the IB payload that follows (Linux
    // amdgpu_vcn_unified_ring_ib_header / _checksum).
    uint32_t checksum = 0;
    for (uint32_t idx = 0; idx < dwords; idx++)
        checksum += ib[idx];
    uint32_t *dst = reinterpret_cast<uint32_t *>(ib_.cpu);
    dst[0] = phx_vcn_msg::kSignatureSize;
    dst[1] = phx_vcn_msg::kSignature;
    dst[2] = checksum;
    dst[3] = dwords;
    memcpy(dst + kSignatureDwords, ib, static_cast<size_t>(dwords) * 4u);
    flushCpuWrites(ib_, 0, bytes);
    if (fault_ != 0)
        return fault_;   // the arena upload failed, so the IB the kernel would fetch is stale

    phxn_vcn_submit_in in{};
    in.handle = contextHandle_;
    in.ib_dwords = dwords + kSignatureDwords;
    in.timeout_ms = config_.waitTimeoutMs;
    in.flags = 0;
    in.ib_va = ib_.va;
    in.reserved = 0;

    phxn_vcn_submit_out out{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_SUBMIT, &in, sizeof(in), &out, sizeof(out), nullptr,
                                    nullptr);
    if (kr != kIokitSuccess) {
        const int err = errnoFor(kr);
        if (err == -ETIMEDOUT || err == -EIO) {
            fault_ = err;
            quarantineAll();
        }
        return err;
    }
    if (out.status != 0)
        return out.status > 0 ? -EIO : static_cast<int>(out.status);
    if (out.fence_seq == 0)
        return -EIO;
    seqOut = out.fence_seq;
    return 0;
}

int PhxBringupVcnTransport::isComplete(uint32_t seq) {
    // Non-blocking poll; DecodeSession owns the bounded wait loop. On a real hang the session then
    // calls waitBounded() once, which lets the kernel capture the wedged engine state.
    return waitOnce(seq, 0);
}

int PhxBringupVcnTransport::waitBounded(uint32_t seq, uint32_t timeoutMs) {
    if (timeoutMs == 0) {
        // A bounded wait must actually bound; 0 would turn it into another poll.
        return -EINVAL;
    }
    if (timeoutMs > PHXN_VCN_MAX_WAIT_MS)
        timeoutMs = PHXN_VCN_MAX_WAIT_MS;
    return waitOnce(seq, timeoutMs);
}

int PhxBringupVcnTransport::waitOnce(uint32_t seq, uint32_t timeoutMs) {
    if (!open_ || !ops_)
        return -ENOTCONN;
    if (fault_ != 0)
        return fault_;
    if (seq == 0)
        return -EINVAL;

    phxn_vcn_wait_in in{};
    in.handle = contextHandle_;
    in.timeout_ms = timeoutMs;   // 0 = poll; > 0 = the kernel's bounded wait + timeout diagnostics
    in.fence_seq = seq;

    phxn_vcn_wait_out out{};
    const int kr = ops_->callStruct(PHXN_SEL_VCN_WAIT, &in, sizeof(in), &out, sizeof(out), nullptr,
                                    nullptr);
    if (kr != kIokitSuccess) {
        const int err = errnoFor(kr);
        if (err == -EIO || err == -ETIMEDOUT) {
            // The kernel has already faulted the context and run its one bounded recovery.
            fault_ = err;
            quarantineAll();
        }
        return err;
    }
    if (out.status != 0)
        return out.status > 0 ? -EIO : static_cast<int>(out.status);
    switch (out.state) {
    case PHXN_VCN_WAIT_RETIRED:
        return 1;
    case PHXN_VCN_WAIT_PENDING:
        return 0;
    case PHXN_VCN_WAIT_FAULTED:
        fault_ = -EIO;
        quarantineAll();
        return -EIO;
    default:
        return -EIO;
    }
}

void PhxBringupVcnTransport::quarantineAll() {
    for (LiveBuffer &b : buffers_)
        b.quarantined = true;
}

uint64_t PhxBringupVcnTransport::nowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void PhxBringupVcnTransport::sleepMs(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void PhxBringupVcnTransport::pollYield(uint32_t attempt) {
    // Sub-millisecond progressive backoff slashes macOS 1ms sleep_for oversleep (~1.2-2.5ms) for
    // typical low-latency encode/decode frames without spinning CPU on slow or wedged frames.
    if (attempt < 4u)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    else if (attempt < 12u)
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    else if (attempt < 24u)
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    else
        sleepMs(1u);
}

bool probeUserClientAbiWith(UserClientOps &ops) {
    // Lightweight: negotiate HELLO + QUERYINFO only. Never create a VCN context from the probe —
    // VT calls this at decoder-factory time, and a context has real bandwidth/power cost.
    if (!openFirstService(ops))
        return false;

    bool ok = false;
    const uint64_t helloIn[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN};
    uint64_t helloOut[4] = {0};
    uint32_t helloCount = 4;
    if (ops.callScalar(PHXN_SEL_HELLO, helloIn, 2, helloOut, &helloCount) == kIokitSuccess &&
        helloCount >= 1 && (helloOut[0] & PHXN_HELLO_F_VCN) != 0) {
        phxn_info info{};
        if (ops.callStruct(PHXN_SEL_QUERYINFO, nullptr, 0, &info, sizeof(info), nullptr,
                           nullptr) == kIokitSuccess &&
            (info.flags & PHXN_INFO_VCN) != 0 && info.reserved[3] == PHXN_VCN_ABI)
            ok = true;
    }
    ops.closeService();
    return ok;
}

bool probeUserClientAbi() {
    if (!realModeEnabled())
        return false;
    std::unique_ptr<UserClientOps> ops = makeIOKitUserClientOps();
    return ops && probeUserClientAbiWith(*ops);
}

std::unique_ptr<Transport> openRealTransport(const UserClientConfig &config) {
    if (!realModeEnabled())
        return nullptr;
    std::unique_ptr<UserClientOps> ops = makeIOKitUserClientOps();
    if (!ops)
        return nullptr;
    auto transport = std::make_unique<PhxBringupVcnTransport>(std::move(ops));
    if (!transport->open(config))
        return nullptr;
    return transport;
}

} // namespace phx_vcn
