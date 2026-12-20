//
//  phx_vcn_fake_kernel.h — deterministic in-process VCN kernel behind UserClientOps.
//
//  Test-only. Emulates the selectors PhxBringupVcnTransport is allowed to use: HELLO, QUERYINFO,
//  BOCREATE, BOFREE, GEMVA, VCN_CTX/RELEASE, VCN_SUBMIT, VCN_WAIT, ARENA_IO (126) and, for a
//  coherent all-MC context, BULK_IO (127). Any other selector is denied, so a transport that reaches
//  for a DBG_* or STAGE_FW call fails loudly. Optional painting writes a constant byte into every
//  live BO (or the whole coherent arena) on submit, standing in for the GPU's decode output.
//
#pragma once

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <set>
#include <string>
#include <vector>

#include "amd/phx_vcn_msg.h"
#include "phxbringup/PhxNativeABI.h"
#include "vcn/phx_vcn_userclient_transport.h"

namespace phx_vcn_fake {

constexpr int kOk = 0;
constexpr int kDenied = static_cast<int>(0xe00002e2u);         // kIOReturnNotPermitted
constexpr int kNotFound = static_cast<int>(0xe00002f0u);       // kIOReturnNotFound
constexpr int kUnsupported = static_cast<int>(0xe00002c7u);    // kIOReturnUnsupported
constexpr int kNoResources = static_cast<int>(0xe00002beu);    // kIOReturnNoResources

// phx::Status values the kernel puts in phxn_vcn_ctx_out.status.
constexpr uint32_t kStatusOk = 0u;
constexpr uint32_t kStatusNoMemory = 1u;
constexpr uint32_t kStatusNoResources = 2u;
constexpr uint32_t kStatusBadArgument = 3u;
constexpr uint32_t kStatusNotFound = 4u;
constexpr uint32_t kStatusUnsupported = 7u;

struct KernelBuffer {
    uint64_t size = 0;
    uint8_t *cpu = nullptr;
    uint64_t va = 0;
    uint32_t mapFlags = 0;
    bool live = true;
};

struct FakeKernel {
    std::set<std::string> available{"NMXAccel", "PhxBringup"};
    std::set<std::string> deny;
    bool advertiseVcn = true;
    bool contextCreateFails = false;
    bool submitFails = false;
    bool waitFaults = false;
    bool autoComplete = true;
    bool paintOnSubmit = false;
    uint8_t paintByte = 0x5A;
    // Coherent all-MC arena (PHXN_VCN_F_COHERENT_MC). `arenaCreateFails` models a kernel that
    // predates the additive flag: it refuses the selector with kIOReturnUnsupported, exactly the
    // only failure the transport may answer with the GPUVM fallback. A resource refusal is separate:
    // `arenaCreateNoResources`, or an `arenaPoolBytes` budget the kernel's charge exceeds. Both
    // answer kIOReturnSuccess with ctx_out.status = NoResources and no handle, and the transport
    // must fail closed instead of retrying GPUVM.
    bool arenaCreateFails = false;        // pre-flag kernel: kIOReturnUnsupported + no create
    bool arenaCreateNoResources = false;  // resource refusal: status NoResources, no handle
    bool arenaCreateIoNoResources = false;  // IOReturn-level kIOReturnNoResources, no handle
    bool coherentContext = false;
    uint64_t arenaPoolBytes = 0;          // 0 = unlimited; else the live 58 MiB coherent pool
    uint64_t arenaVa = 0;
    uint64_t arenaBytes = 0;
    std::vector<uint8_t> arena;
    std::vector<uint32_t> arenaIoChunks;   // bytes per selector-126 call (must be <= 1024)
    // Selector 127 (bulk BO <-> arena). `bulkUnsupported` models a pre-Stage-9A kernel, which knows
    // neither the selector (externalMethod default -> kIOReturnBadArgument) nor the struct; the
    // transport must fall back to the selector-126 loop for the rest of the connection.
    bool bulkUnsupported = false;
    struct BulkIo {
        uint32_t op = 0;
        uint32_t boHandle = 0;
        uint32_t bytes = 0;
        uint64_t arenaOffset = 0;
        uint64_t boOffset = 0;
    };
    std::vector<BulkIo> bulkIos;           // every selector-127 copy the transport issued
    std::vector<uint32_t> waitTimeouts;    // timeout_ms of every selector-123 call
    std::vector<uint32_t> ctxCreateFlags;  // flags of every VCN_CTX CREATE attempt
    // Dynamic per-BO VCN GPUVM (Stage 2). `gpuVmAvailable` models a kernel with
    // debug.phx_vcn_gpuvm=1: HELLO grants PHXN_HELLO_F_VCN_GPUVMB, QUERYINFO advertises
    // PHXN_INFO_VCN_GPUVMB and VCN_CTX accepts PHXN_VCN_F_GPUVM_BO. The create-failure flags model
    // the flag-unknown/gate-off and resource refusals the transport must handle.
    bool gpuVmAvailable = false;
    bool gpuVmCreateFails = false;        // flag unknown / gate off: kIOReturnUnsupported
    bool gpuVmCreateNoResources = false;  // ctx_out.status = NoResources, no handle
    bool gpuVmCreateIoNoResources = false;
    bool gpuVmBoCreateNoResources = false;
    bool gpuVmBoIoUnsupported = false;
    bool gpuVmBoIoFails = false;
    uint64_t gpuVmPoolBytes = 0;          // property phx-vcn-gpuvm-pool-bytes (0 = unknown)
    // VCN-TAKEOVER-06: model the additive selector-returned pool budgets. When `vcnPoolsAbi` is
    // true the fake kernel behaves like a new kext (QUERYINFO reserved[1] == PHXN_VCN_POOLS_ABI,
    // reserved[0] = selectorCoherentPoolBytes, VCN_STATS reserved = gpuVmPoolBytes); when false
    // (default) it behaves like an older kext whose reserved words stay zero and whose client
    // falls back to the property seam. `propertyDenied` models WebKit.GPU's (deny
    // iokit-get-properties): the property seam then returns 0 while the selectors still answer.
    bool vcnPoolsAbi = false;
    uint64_t selectorCoherentPoolBytes = 0;
    uint64_t propertyGpuVmPoolBytes = 0;   // optional stale property distinct from the selector value
    bool propertyDenied = false;
    bool dynamicContext = false;
    struct VcnBo {
        bool live = true;
        uint64_t size = 0;
        uint64_t va = 0;
        uint32_t flags = 0;
        std::vector<uint8_t> data;   // lazily allocated on first selector-131 I/O
    };
    std::map<uint32_t, VcnBo> vcnBos;     // connection-local BO handle -> record
    uint32_t nextVcnBoHandle = 1;
    // Stage 3C-2 Option 1: high-UMA dynamic BOs receive MC-identity VAs in the FB MC aperture
    // [0x80_1000_0000, 0x80_FC00_0000).
    uint64_t nextVcnBoVa = 0x0000008010000000ull;
    struct VcnBoIo {
        uint32_t op = 0;
        uint32_t boHandle = 0;
        uint32_t stagingHandle = 0;
        uint32_t bytes = 0;
        uint64_t boOffset = 0;
        uint64_t stagingOffset = 0;
    };
    std::vector<VcnBoIo> vcnBoIos;
    std::vector<uint32_t> freedVcnBos;    // selector-130 FREE accepted for a live BO
    std::vector<uint32_t> createdVcnBos;  // selector-130 CREATE handles issued
    VcnBo *findVcnBo(uint32_t handle) {
        const auto it = vcnBos.find(handle);
        return it == vcnBos.end() || !it->second.live ? nullptr : &it->second;
    }
    VcnBo *vcnBoForVa(uint64_t va) {
        for (auto &entry : vcnBos)
            if (entry.second.live && entry.second.va == va) return &entry.second;
        return nullptr;
    }
    void ensureVcnBoData(VcnBo &bo) {
        if (bo.data.size() != bo.size)
            bo.data.assign(static_cast<size_t>(bo.size), 0);
    }
    uint32_t nextHandle = 1;
    uint64_t nextVa = 0x1000000000ull;
    uint64_t nextArenaVa = 0x8000000000ull;
    uint32_t contextHandle = 0;
    uint32_t vmid = 0;
    uint32_t nextFence = 1;
    uint32_t completedFence = 0;
    uint32_t liveContexts = 0;
    std::string openedService;
    std::vector<std::string> attemptedServices;
    std::vector<uint32_t> selectors;
    std::vector<uint32_t> freedHandles;
    std::map<uint32_t, KernelBuffer> buffers;
    std::vector<uint32_t> lastIb;

    // The Device's charge: stack + context + fw_shared + fence + ring + DPB frames + output frame,
    // rounded to a page by the backend's arena allocator.
    static uint64_t coherentArenaBytes(const phxn_vcn_ctx_in &in) {
        const uint64_t w = in.coded_width, h = in.coded_height;
        uint64_t frame = (w * h * 3u) / 2u;
        if (in.bit_depth == 10)
            frame = w * h * 3u;
        frame = (frame + 4095u) & ~4095ull;
        const uint64_t dpb = static_cast<uint64_t>(in.dpb_slots ? in.dpb_slots : 1u) * frame;
        const uint32_t ringDwords = in.ring_dwords ? in.ring_dwords : 1024u;
        uint64_t bytes = 128ull * 1024ull + 512ull * 1024ull + 4096ull + 4096ull +
                         static_cast<uint64_t>(ringDwords) * 4ull + dpb + frame;
        return (bytes + 4095ull) & ~4095ull;
    }

    KernelBuffer *find(uint32_t handle) {
        const auto it = buffers.find(handle);
        return it == buffers.end() ? nullptr : &it->second;
    }
    uint32_t bufferForVa(uint64_t va) {
        for (auto &entry : buffers) {
            if (entry.second.live && entry.second.va == va)
                return entry.first;
        }
        return 0;
    }
    void completeAll() { completedFence = nextFence - 1; }
};

class FakeOps final : public phx_vcn::UserClientOps {
public:
    explicit FakeOps(FakeKernel &k) : kernel_(k) {}

    int openService(const char *serviceName, uint32_t type) override {
        kernel_.attemptedServices.push_back(serviceName ? serviceName : "");
        if (type != 0x4E34384Eu)
            return kDenied;
        if (!kernel_.available.count(serviceName))
            return kNotFound;
        if (kernel_.deny.count(serviceName))
            return kDenied;
        kernel_.openedService = serviceName;
        return kOk;
    }

    void closeService() override { kernel_.openedService.clear(); }

    int callScalar(uint32_t selector, const uint64_t *in, uint32_t inCount, uint64_t *out,
                   uint32_t *outCount) override {
        kernel_.selectors.push_back(selector);
        if (selector == PHXN_SEL_HELLO) {
            if (inCount != 2 || in[0] != PHXN_ABI_VERSION)
                return kDenied;
            const uint32_t flags = static_cast<uint32_t>(in[1]);
            const uint32_t allowed = PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN |
                                     (kernel_.gpuVmAvailable ? PHXN_HELLO_F_VCN_GPUVMB : 0u);
            if ((flags & ~allowed) != 0)
                return kDenied;
            if (out && outCount && *outCount >= 4) {
                out[0] = PHXN_ABI_VERSION | (static_cast<uint64_t>(PHXN_ABI_MINOR) << 16);
                if (kernel_.advertiseVcn)
                    out[0] |= PHXN_HELLO_F_VCN;
                if (kernel_.advertiseVcn && kernel_.gpuVmAvailable &&
                    (flags & PHXN_HELLO_F_VCN_GPUVMB))
                    out[0] |= PHXN_HELLO_F_VCN_GPUVMB;
                out[1] = 36;
                out[2] = PHXN_MAX_IBS;
                out[3] = PHXN_VMID;
                *outCount = 4;
            }
            return kOk;
        }
        if (selector == PHXN_SEL_BOFREE) {
            // Real doBoFree enforces shape(a, 1, 0, 0, 0): scalar in, no scalar out. A transport
            // that asks for an output tail leaks the BO because the kernel rejects the call.
            if (outCount && *outCount != 0)
                return kDenied;
            if (inCount != 1)
                return kDenied;
            const uint32_t handle = static_cast<uint32_t>(in[0]);
            KernelBuffer *b = kernel_.find(handle);
            if (b && b->live) {
                b->live = false;
                kernel_.freedHandles.push_back(handle);
            }
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_CTX_RELEASE) {
            const uint32_t handle = static_cast<uint32_t>(in[0]);
            if (handle == 0 || handle != kernel_.contextHandle)
                return kDenied;
            kernel_.contextHandle = 0;
            kernel_.coherentContext = false;
            kernel_.dynamicContext = false;
            for (auto &entry : kernel_.vcnBos) {
                if (entry.second.live) {
                    entry.second.live = false;
                    kernel_.freedVcnBos.push_back(entry.first);
                }
            }
            kernel_.arenaVa = 0;
            kernel_.arenaBytes = 0;
            kernel_.arena.clear();
            if (kernel_.liveContexts)
                kernel_.liveContexts--;
            if (out && outCount && *outCount >= 1) {
                out[0] = 0;
                *outCount = 1;
            }
            return kOk;
        }
        return kDenied;  // any other scalar selector is a transport bug
    }

    int callStruct(uint32_t selector, const void *in, size_t inSize, void *out, size_t outSize,
                   uint64_t *scalarOut, uint32_t *scalarOutCount) override {
        kernel_.selectors.push_back(selector);
        if (selector == PHXN_SEL_QUERYINFO) {
            if (!out || outSize != sizeof(phxn_info))
                return kDenied;
            phxn_info info{};
            info.abi_version = PHXN_ABI_VERSION;
            info.kext_build = 36;
            info.vmid = PHXN_VMID;
            if (kernel_.advertiseVcn) {
                info.flags = PHXN_INFO_VCN;
                if (kernel_.gpuVmAvailable)
                    info.flags |= PHXN_INFO_VCN_GPUVMB;
                info.reserved[3] = PHXN_VCN_ABI;
                if (kernel_.vcnPoolsAbi) {
                    info.reserved[0] = static_cast<uint32_t>(kernel_.selectorCoherentPoolBytes);
                    info.reserved[1] = PHXN_VCN_POOLS_ABI;
                }
            }
            memcpy(out, &info, sizeof(info));
            return kOk;
        }
        if (selector == PHXN_SEL_BOCREATE) {
            if (!in || inSize != sizeof(phxn_gem_create_in))
                return kDenied;
            const auto *create = static_cast<const phxn_gem_create_in *>(in);
            uint64_t size = (create->bo_size + 4095u) & ~4095ull;
            if (size == 0)
                return kDenied;
            uint32_t handle = kernel_.nextHandle++;
            KernelBuffer b;
            b.size = size;
            b.va = kernel_.nextVa;
            kernel_.nextVa += size;
            b.cpu = static_cast<uint8_t *>(calloc(1, static_cast<size_t>(size)));
            assert(b.cpu);
            kernel_.buffers[handle] = b;
            if (scalarOut && scalarOutCount && *scalarOutCount >= 4) {
                scalarOut[0] = handle;
                scalarOut[1] = size;
                scalarOut[2] = PHX_AMDGPU_GEM_DOMAIN_VRAM;
                scalarOut[3] = PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED;
                *scalarOutCount = 4;
            }
            return kOk;
        }
        if (selector == PHXN_SEL_GEMVA) {
            if (!in || inSize != sizeof(phxn_gem_va))
                return kDenied;
            const auto *map = static_cast<const phxn_gem_va *>(in);
            KernelBuffer *b = kernel_.find(map->handle);
            if (!b || map->operation != PHX_AMDGPU_VA_OP_MAP || map->map_size > b->size)
                return kDenied;
            // doVcnSubmit requires every client BO mapping to be readable, writable and
            // executable; an unset flags field fails the map exactly as the live kext does.
            const uint32_t required = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE |
                                      PHX_AMDGPU_VM_PAGE_EXECUTABLE;
            if ((map->flags & required) != required)
                return kDenied;
            b->va = map->va_address;
            b->mapFlags = map->flags;
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_CTX) {
            if (!in || inSize != sizeof(phxn_vcn_ctx_in) || !out ||
                outSize != sizeof(phxn_vcn_ctx_out))
                return kDenied;
            const auto *create = static_cast<const phxn_vcn_ctx_in *>(in);
            if (create->abi != PHXN_VCN_ABI || create->op != PHXN_VCN_OP_CREATE)
                return kDenied;
            kernel_.ctxCreateFlags.push_back(create->flags);
            if (kernel_.contextCreateFails) {
                auto *result = static_cast<phxn_vcn_ctx_out *>(out);
                memset(result, 0, sizeof(*result));
                result->status = EINVAL;
                return kOk;
            }
            const bool wantDynamic = (create->flags & PHXN_VCN_F_GPUVM_BO) != 0;
            const bool wantCoherent = (create->flags & PHXN_VCN_F_COHERENT_MC) != 0;
            if (wantDynamic && wantCoherent)
                return kDenied;
            if (wantDynamic) {
                if (!kernel_.gpuVmAvailable || kernel_.gpuVmCreateFails)
                    return kUnsupported;   // old kernel / gate off: flag unknown
                if (kernel_.gpuVmCreateIoNoResources)
                    return kNoResources;
                if (kernel_.gpuVmCreateNoResources) {
                    auto *result = static_cast<phxn_vcn_ctx_out *>(out);
                    memset(result, 0, sizeof(*result));
                    result->status = kStatusNoResources;
                    return kOk;
                }
                kernel_.contextHandle = 1;
                kernel_.liveContexts++;
                kernel_.coherentContext = false;
                kernel_.dynamicContext = true;
                kernel_.arena.clear();
                kernel_.arenaBytes = 0;
                kernel_.arenaVa = 0;
                kernel_.vmid = 0;
                kernel_.buffers.clear();
                kernel_.vcnBos.clear();
                kernel_.freedVcnBos.clear();
                kernel_.createdVcnBos.clear();
                phxn_vcn_ctx_out result{};
                result.handle = kernel_.contextHandle;
                result.ring_dwords = create->ring_dwords ? create->ring_dwords : 1024;
                result.power_state = 1;
                result.status = 0;
                result.vmid = 0;
                result.arena_bytes = 0;
                result.arena_va = 0;
                result.reserved = PHXN_VCN_CTX_F_GPUVM_BO;
                memcpy(out, &result, sizeof(result));
                return kOk;
            }
            if (wantCoherent && kernel_.arenaCreateFails)
                return kUnsupported;   // a pre-flag kernel does not know the additive flag
            if (wantCoherent && kernel_.arenaCreateIoNoResources)
                return kNoResources;   // IOReturn-level resource failure: also fail closed
            if (wantCoherent) {
                // The kernel derives the charge from dpb_slots + 1 frames. It knows the flag, so a
                // failure below is a resource refusal, never "use another mode".
                const uint64_t bytes = FakeKernel::coherentArenaBytes(*create);
                if (kernel_.arenaCreateNoResources ||
                    (kernel_.arenaPoolBytes != 0 && bytes > kernel_.arenaPoolBytes)) {
                    auto *result = static_cast<phxn_vcn_ctx_out *>(out);
                    memset(result, 0, sizeof(*result));
                    result->status = kStatusNoResources;
                    return kOk;
                }
            }
            kernel_.contextHandle = 1;
            kernel_.liveContexts++;
            phxn_vcn_ctx_out result{};
            result.handle = kernel_.contextHandle;
            result.ring_dwords = create->ring_dwords ? create->ring_dwords : 1024;
            result.power_state = 1;
            result.status = 0;
            result.ring_va = 0;
            result.wb_va = 0;
            result.doorbell_offset = 0;
            kernel_.buffers.clear();
            kernel_.vcnBos.clear();
            kernel_.dynamicContext = false;
            if (wantCoherent) {
                // Kernel-owned, page-rounded, physically-contiguous arena; vmid 0 and the output flag.
                const uint64_t bytes = FakeKernel::coherentArenaBytes(*create);
                kernel_.arena.assign(static_cast<size_t>(bytes), 0);
                kernel_.coherentContext = true;
                kernel_.vmid = 0;
                kernel_.arenaBytes = bytes;
                kernel_.arenaVa = kernel_.nextArenaVa;
                kernel_.nextArenaVa += 0x4000000ull;   // 64 MiB apart, like the device pool
                result.vmid = 0;
                result.arena_bytes = kernel_.arenaBytes;
                result.arena_va = kernel_.arenaVa;
                result.reserved = PHXN_VCN_CTX_F_MC_ARENA;
            } else {
                kernel_.coherentContext = false;
                kernel_.arena.clear();
                kernel_.arenaBytes = 0;
                kernel_.arenaVa = 0;
                kernel_.vmid = PHXN_VMID;
                result.vmid = kernel_.vmid;
            }
            memcpy(out, &result, sizeof(result));
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_SUBMIT) {
            if (!in || inSize != sizeof(phxn_vcn_submit_in) || !out ||
                outSize != sizeof(phxn_vcn_submit_out))
                return kDenied;
            const auto *submit = static_cast<const phxn_vcn_submit_in *>(in);
            if (submit->flags != 0 || submit->reserved != 0 || submit->ib_dwords == 0 ||
                submit->timeout_ms == 0 || submit->timeout_ms > PHXN_VCN_MAX_WAIT_MS)
                return kDenied;
            const uint32_t *ibDw = nullptr;
            if (kernel_.dynamicContext) {
                // Dynamic VCN GPUVM: the IB VA must be a live BO carrying EXEC and uploaded data.
                FakeKernel::VcnBo *ib = kernel_.vcnBoForVa(submit->ib_va);
                const uint64_t ibBytes = static_cast<uint64_t>(submit->ib_dwords) * 4ull;
                if (!ib || (ib->flags & PHXN_VCN_BO_F_EXEC) == 0 || ibBytes > ib->size ||
                    ib->data.size() < static_cast<size_t>(ibBytes))
                    return kDenied;
                ibDw = reinterpret_cast<const uint32_t *>(ib->data.data());
            } else if (kernel_.coherentContext) {
                // Coherent all-MC: ib_va is an MC address inside this context's arena. There is no
                // BO, no GPUVM mapping and no executable-bit check, exactly like the live kernel.
                const uint64_t ibBytes = static_cast<uint64_t>(submit->ib_dwords) * 4ull;
                if (submit->ib_va < kernel_.arenaVa ||
                    submit->ib_va - kernel_.arenaVa > kernel_.arenaBytes ||
                    ibBytes > kernel_.arenaBytes - (submit->ib_va - kernel_.arenaVa))
                    return kDenied;
                const uint64_t rel = submit->ib_va - kernel_.arenaVa;
                ibDw = reinterpret_cast<const uint32_t *>(kernel_.arena.data() + rel);
            } else {
                const uint32_t handle = kernel_.bufferForVa(submit->ib_va);
                KernelBuffer *ib = kernel_.find(handle);
                if (!ib || submit->ib_dwords * 4ull > ib->size)
                    return kDenied;
                if ((ib->mapFlags & PHX_AMDGPU_VM_PAGE_EXECUTABLE) == 0)
                    return kDenied;
                ibDw = reinterpret_cast<const uint32_t *>(ib->cpu);
            }
            // The unified-queue IB must carry the 4-dword RADEON_VCN_SIGNATURE package ahead of
            // the payload: {size, signature, checksum, payload_dw}.
            if (submit->ib_dwords <= 4)
                return kDenied;
            if (ibDw[0] != phx_vcn_msg::kSignatureSize || ibDw[1] != phx_vcn_msg::kSignature ||
                ibDw[3] != submit->ib_dwords - 4)
                return kDenied;
            uint32_t checksum = 0;
            for (uint32_t i = 4; i < submit->ib_dwords; i++)
                checksum += ibDw[i];
            if (checksum != ibDw[2])
                return kDenied;
            kernel_.lastIb.assign(ibDw, ibDw + submit->ib_dwords);
            if (kernel_.paintOnSubmit) {
                // Stand in for the GPU writing the decoded picture.
                if (kernel_.dynamicContext) {
                    for (auto &entry : kernel_.vcnBos) {
                        if (!entry.second.live) continue;
                        kernel_.ensureVcnBoData(entry.second);
                        memset(entry.second.data.data(), kernel_.paintByte,
                               entry.second.data.size());
                    }
                } else if (kernel_.coherentContext) {
                    if (!kernel_.arena.empty())
                        memset(kernel_.arena.data(), kernel_.paintByte, kernel_.arena.size());
                } else {
                    for (auto &entry : kernel_.buffers) {
                        if (entry.second.live && entry.second.cpu)
                            memset(entry.second.cpu, kernel_.paintByte,
                                   static_cast<size_t>(entry.second.size));
                    }
                }
            }
            phxn_vcn_submit_out result{};
            if (kernel_.submitFails) {
                result.status = EIO;
                memcpy(out, &result, sizeof(result));
                return kOk;
            }
            result.fence_seq = kernel_.nextFence++;
            result.retired_seq = kernel_.completedFence;
            if (kernel_.autoComplete)
                kernel_.completedFence = result.fence_seq;
            memcpy(out, &result, sizeof(result));
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_WAIT) {
            if (!in || inSize != sizeof(phxn_vcn_wait_in) || !out ||
                outSize != sizeof(phxn_vcn_wait_out))
                return kDenied;
            const auto *wait = static_cast<const phxn_vcn_wait_in *>(in);
            if (wait->timeout_ms > PHXN_VCN_MAX_WAIT_MS)
                return kDenied;
            kernel_.waitTimeouts.push_back(wait->timeout_ms);
            phxn_vcn_wait_out result{};
            if (kernel_.waitFaults) {
                result.state = PHXN_VCN_WAIT_FAULTED;
            } else if (wait->fence_seq != 0 && wait->fence_seq <= kernel_.completedFence) {
                result.state = PHXN_VCN_WAIT_RETIRED;
            } else {
                result.state = PHXN_VCN_WAIT_PENDING;
            }
            result.retired_seq = kernel_.completedFence;
            memcpy(out, &result, sizeof(result));
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_ARENA_IO) {
            if (!in || inSize != sizeof(phxn_vcn_arena_io) || !out ||
                outSize != sizeof(phxn_vcn_arena_io))
                return kDenied;
            // Only a coherent-MC context accepts selector 126, exactly like Device::arenaIo.
            if (!kernel_.coherentContext || kernel_.arena.empty())
                return kDenied;
            const auto *io = static_cast<const phxn_vcn_arena_io *>(in);
            auto *reply = static_cast<phxn_vcn_arena_io *>(out);
            for (uint32_t i = 0; i < 4; i++)
                if (io->reserved[i] != 0)
                    return kDenied;
            if (io->handle != kernel_.contextHandle || io->direction > 1 || io->bytes == 0 ||
                io->bytes > PHXN_VCN_ARENA_IO_MAX || (io->offset & 3u))
                return kDenied;
            if (io->offset > kernel_.arenaBytes ||
                io->bytes > kernel_.arenaBytes - io->offset)
                return kDenied;
            memset(reply, 0, sizeof(*reply));
            reply->handle = io->handle;
            reply->direction = io->direction;
            reply->offset = io->offset;
            reply->bytes = io->bytes;
            reply->reserved[0] = 0;
            if (io->direction != 0)
                memcpy(kernel_.arena.data() + io->offset, io->data, io->bytes);
            else
                memcpy(reply->data, kernel_.arena.data() + io->offset, io->bytes);
            kernel_.arenaIoChunks.push_back(io->bytes);
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_BULK_IO) {
            // A pre-127 kernel does not know the selector at all: the dispatch default answers
            // kIOReturnBadArgument. Model the other pre-flag shape too (an explicit Unsupported).
            if (kernel_.bulkUnsupported)
                return kUnsupported;
            if (!in || inSize != sizeof(phxn_vcn_bulk_io) || !out ||
                outSize != sizeof(phxn_vcn_bulk_io))
                return kDenied;
            if (!kernel_.coherentContext || kernel_.arena.empty())
                return kDenied;   // only a coherent-MC context accepts it, exactly like Device::arenaBulk
            const auto *bulk = static_cast<const phxn_vcn_bulk_io *>(in);
            auto *reply = static_cast<phxn_vcn_bulk_io *>(out);
            memset(reply, 0, sizeof(*reply));
            reply->handle = bulk->handle;
            reply->op = bulk->op;
            reply->bo_handle = bulk->bo_handle;
            reply->bytes = bulk->bytes;
            reply->arena_offset = bulk->arena_offset;
            reply->bo_offset = bulk->bo_offset;
            const auto refuse = [&](uint32_t status) {
                reply->status = status;
                reply->copied = 0;
                return kOk;
            };
            // Wire validation (doVcnBulk): op 1/2, 1..32 MiB, both offsets 4-byte aligned.
            if ((bulk->op != PHXN_VCN_BULK_BO_TO_ARENA && bulk->op != PHXN_VCN_BULK_ARENA_TO_BO) ||
                bulk->bytes == 0 || bulk->bytes > PHXN_VCN_BULK_IO_MAX ||
                (bulk->arena_offset & 3ull) || (bulk->bo_offset & 3ull))
                return refuse(kStatusBadArgument);
            if (bulk->handle != kernel_.contextHandle)
                return refuse(kStatusBadArgument);
            // The BO must be one of THIS connection's live, kernel-backed Sys BOs (selector 3),
            // and the range must lie inside it.
            KernelBuffer *bo = kernel_.find(bulk->bo_handle);
            if (!bo || !bo->live || !bo->cpu || bulk->bo_offset > bo->size ||
                bulk->bytes > bo->size - bulk->bo_offset)
                return refuse(kStatusNotFound);
            if (bulk->arena_offset > kernel_.arenaBytes ||
                bulk->bytes > kernel_.arenaBytes - bulk->arena_offset)
                return refuse(kStatusBadArgument);
            if (bulk->op == PHXN_VCN_BULK_BO_TO_ARENA)
                memcpy(kernel_.arena.data() + bulk->arena_offset,
                       bo->cpu + bulk->bo_offset, bulk->bytes);
            else
                memcpy(bo->cpu + bulk->bo_offset,
                       kernel_.arena.data() + bulk->arena_offset, bulk->bytes);
            reply->status = kStatusOk;
            reply->copied = bulk->bytes;
            kernel_.bulkIos.push_back(
                FakeKernel::BulkIo{bulk->op, bulk->bo_handle, bulk->bytes,
                                   bulk->arena_offset, bulk->bo_offset});
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_BO) {
            if (!in || inSize != sizeof(phxn_vcn_bo) || !out || outSize != sizeof(phxn_vcn_bo))
                return kDenied;
            const auto *req = static_cast<const phxn_vcn_bo *>(in);
            auto *reply = static_cast<phxn_vcn_bo *>(out);
            memset(reply, 0, sizeof(*reply));
            reply->abi = req->abi;
            reply->handle = req->handle;
            reply->op = req->op;
            reply->flags = req->flags;
            reply->size = req->size;
            reply->alignment = req->alignment;
            reply->va = req->va;
            reply->bo_handle = req->bo_handle;
            if (!kernel_.gpuVmAvailable)
                return kUnsupported;
            const auto refuse = [&](uint32_t status) {
                reply->va = 0;
                reply->bo_handle = 0;
                reply->size = 0;
                reply->status = status;
                return kOk;
            };
            if (req->abi != PHXN_VCN_ABI || req->op < PHXN_VCN_BO_OP_CREATE ||
                req->op > PHXN_VCN_BO_OP_QUERY)
                return refuse(kStatusBadArgument);
            for (uint32_t i = 0; i < 4; i++)
                if (req->reserved[i] != 0) return refuse(kStatusBadArgument);
            if (req->handle != kernel_.contextHandle || !kernel_.dynamicContext)
                return refuse(kStatusBadArgument);
            if (req->op == PHXN_VCN_BO_OP_CREATE) {
                if (req->flags & ~(PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE |
                                   PHXN_VCN_BO_F_NO_HIGH_UMA))
                    return refuse(kStatusBadArgument);
                if (req->flags & PHXN_VCN_BO_F_NO_HIGH_UMA)
                    return refuse(kStatusNoMemory);
                if (req->size == 0 || req->size > PHXN_VCN_MAX_BO_BYTES)
                    return refuse(kStatusBadArgument);
                if (req->alignment != 0 &&
                    (req->alignment < 4096ull || req->alignment > (2ull << 20) ||
                     (req->alignment & (req->alignment - 1ull)) != 0))
                    return refuse(kStatusBadArgument);
                const uint64_t rounded = (req->size + 4095ull) & ~4095ull;
                if (rounded == 0 || rounded > PHXN_VCN_MAX_BO_BYTES)
                    return refuse(kStatusBadArgument);
                uint64_t total = 0;
                for (const auto &entry : kernel_.vcnBos)
                    if (entry.second.live) total += entry.second.size;
                if (kernel_.gpuVmBoCreateNoResources ||
                    total + rounded > PHXN_VCN_BO_CONN_CAP ||
                    total + rounded > PHXN_VCN_BO_CTX_CAP)
                    return refuse(kStatusNoResources);
                uint32_t handle = 0;
                for (uint32_t cand = 1; cand <= PHXN_VCN_MAX_BO_PER_CONN && !handle; cand++) {
                    bool used = false;
                    for (const auto &entry : kernel_.vcnBos)
                        if (entry.first == cand) used = true;
                    if (!used) handle = cand;
                }
                if (!handle) return refuse(kStatusNoResources);
                const uint64_t align = req->alignment ? req->alignment : 4096ull;
                const uint64_t va = (kernel_.nextVcnBoVa + align - 1ull) & ~(align - 1ull);
                kernel_.nextVcnBoVa = va + rounded;
                FakeKernel::VcnBo bo;
                bo.live = true;
                bo.size = rounded;
                bo.va = va;
                bo.flags = req->flags;
                kernel_.vcnBos[handle] = bo;
                kernel_.createdVcnBos.push_back(handle);
                reply->size = rounded;
                reply->va = va;
                reply->bo_handle = handle;
                reply->status = kStatusOk;
                return kOk;
            }
            const uint32_t boHandle = req->bo_handle;
            if (req->flags != 0 || boHandle == 0)
                return refuse(kStatusBadArgument);
            auto it = kernel_.vcnBos.find(boHandle);
            if (it == kernel_.vcnBos.end() || !it->second.live)
                return refuse(kStatusNotFound);
            if (req->op == PHXN_VCN_BO_OP_QUERY) {
                reply->size = it->second.size;
                reply->va = it->second.va;
                reply->bo_handle = boHandle;
                reply->status = kStatusOk;
                return kOk;
            }
            // FREE
            it->second.live = false;
            kernel_.freedVcnBos.push_back(boHandle);
            reply->bo_handle = boHandle;
            reply->status = kStatusOk;
            return kOk;
        }
        if (selector == PHXN_SEL_VCN_BO_IO) {
            if (!kernel_.gpuVmAvailable)
                return kUnsupported;
            if (!in || inSize != sizeof(phxn_vcn_bo_io) || !out || outSize != sizeof(phxn_vcn_bo_io))
                return kDenied;
            const auto *io = static_cast<const phxn_vcn_bo_io *>(in);
            auto *reply = static_cast<phxn_vcn_bo_io *>(out);
            memset(reply, 0, sizeof(*reply));
            reply->handle = io->handle;
            reply->op = io->op;
            reply->bo_handle = io->bo_handle;
            reply->staging_handle = io->staging_handle;
            reply->bo_offset = io->bo_offset;
            reply->staging_offset = io->staging_offset;
            reply->bytes = io->bytes;
            const auto refuse = [&](uint32_t status) {
                reply->status = status;
                reply->copied = 0;
                return kOk;
            };
            if (kernel_.gpuVmBoIoUnsupported)
                return kUnsupported;
            for (uint32_t i = 0; i < 3; i++)
                if (io->reserved[i] != 0) return refuse(kStatusBadArgument);
            if ((io->op != PHXN_VCN_BO_IO_BO_TO_STAGING && io->op != PHXN_VCN_BO_IO_STAGING_TO_BO) ||
                io->bytes == 0 || io->bytes > PHXN_VCN_BO_IO_MAX || (io->bo_offset & 3ull) ||
                (io->staging_offset & 3ull) || io->bo_handle == 0 || io->staging_handle == 0)
                return refuse(kStatusBadArgument);
            if (io->handle != kernel_.contextHandle || !kernel_.dynamicContext)
                return refuse(kStatusBadArgument);
            KernelBuffer *staging = kernel_.find(io->staging_handle);
            if (!staging || !staging->live || !staging->cpu ||
                io->staging_offset > staging->size ||
                io->bytes > staging->size - io->staging_offset)
                return refuse(kStatusNotFound);
            FakeKernel::VcnBo *bo = kernel_.findVcnBo(io->bo_handle);
            if (!bo) return refuse(kStatusNotFound);
            if (io->bo_offset > bo->size || io->bytes > bo->size - io->bo_offset)
                return refuse(kStatusBadArgument);
            if (kernel_.gpuVmBoIoFails)
                return refuse(8u);   // Faulted
            kernel_.ensureVcnBoData(*bo);
            if (io->op == PHXN_VCN_BO_IO_BO_TO_STAGING)
                memcpy(staging->cpu + io->staging_offset, bo->data.data() + io->bo_offset,
                       io->bytes);
            else
                memcpy(bo->data.data() + io->bo_offset, staging->cpu + io->staging_offset,
                       io->bytes);
            reply->status = kStatusOk;
            reply->copied = io->bytes;
            kernel_.vcnBoIos.push_back(FakeKernel::VcnBoIo{io->op, io->bo_handle,
                                                           io->staging_handle, io->bytes,
                                                           io->bo_offset, io->staging_offset});
            return kOk;
        }
        return kDenied;  // DBG_* / STAGE_FW and anything else is a transport bug
    }

    // VCN-TAKEOVER-06: scalar-in + struct-out call, used only for PHXN_SEL_VCN_STATS (handle 0)
    // to read the additive dynamic GPUVM pool budget.
    int callStructWithScalarInput(uint32_t selector, const uint64_t *in, uint32_t inCount,
                                  void *out, size_t outSize) override {
        kernel_.selectors.push_back(selector);
        if (selector == PHXN_SEL_VCN_STATS) {
            if (!in || inCount != 1 || !out || outSize != sizeof(phxn_vcn_stats_out))
                return kDenied;
            auto *stats = static_cast<phxn_vcn_stats_out *>(out);
            memset(stats, 0, sizeof(*stats));
            stats->power_state = kernel_.liveContexts ? 1u : 0u;
            stats->ctx_active = kernel_.liveContexts;
            if (kernel_.vcnPoolsAbi)
                stats->reserved = kernel_.gpuVmPoolBytes;
            return kOk;
        }
        return kDenied;
    }

    int mapMemory(uint32_t handle, uint64_t size, void **address) override {
        KernelBuffer *b = kernel_.find(handle);
        if (!b || b->size < size || !b->cpu)
            return kDenied;
        *address = b->cpu;
        return kOk;
    }

    void unmapMemory(uint32_t handle, void *address, uint64_t size) override {
        (void)handle;
        (void)address;
        (void)size;
    }

    // The property seam (IORegistry): an older kext relies on it; WebKit.GPU's sandbox denies it.
    uint64_t queryCoherentPoolBytes() override {
        return kernel_.propertyDenied ? 0 : kernel_.arenaPoolBytes;
    }
    uint64_t queryGpuVmPoolBytes() override {
        if (kernel_.propertyDenied)
            return 0;
        return kernel_.propertyGpuVmPoolBytes ? kernel_.propertyGpuVmPoolBytes
                                              : kernel_.gpuVmPoolBytes;
    }

private:
    FakeKernel &kernel_;
};

inline void freeKernel(FakeKernel &k) {
    for (auto &entry : k.buffers) {
        free(entry.second.cpu);
        entry.second.cpu = nullptr;
    }
    k.buffers.clear();
    k.vcnBos.clear();
}

} // namespace phx_vcn_fake
