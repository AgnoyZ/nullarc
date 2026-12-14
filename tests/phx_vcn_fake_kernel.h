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
constexpr int kUnsupported = static_cast<int>(0xe00002c7u);    // kIOReturnUnsupported
constexpr int kNoResources = static_cast<int>(0xe00002beu);    // kIOReturnNoResources

// phx::Status values the kernel puts in phxn_vcn_ctx_out.status.
constexpr uint32_t kStatusOk = 0u;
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
    uint32_t nextHandle = 1;
    uint64_t nextVa = 0x1000000000ull;
    uint64_t nextArenaVa = 0x8000000000ull;
    uint32_t contextHandle = 0;
    uint32_t vmid = 0;
    uint32_t nextFence = 1;
    uint32_t completedFence = 0;
    uint32_t liveContexts = 0;
    std::string openedService;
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
        if (type != 0x4E34384Eu)
            return kDenied;
        if (kernel_.deny.count(serviceName))
            return kDenied;
        if (!kernel_.available.count(serviceName))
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
            if ((flags & ~(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN)) != 0)
                return kDenied;
            if (out && outCount && *outCount >= 4) {
                out[0] = PHXN_ABI_VERSION | (static_cast<uint64_t>(PHXN_ABI_MINOR) << 16);
                if (kernel_.advertiseVcn)
                    out[0] |= PHXN_HELLO_F_VCN;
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
                info.reserved[3] = PHXN_VCN_ABI;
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
            const bool wantCoherent = (create->flags & PHXN_VCN_F_COHERENT_MC) != 0;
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
            if (kernel_.coherentContext) {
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
                if (kernel_.coherentContext) {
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
        return kDenied;  // DBG_* / STAGE_FW and anything else is a transport bug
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

    // The fake kernel has no IORegistry property; report the same budget a coherent create is
    // charged against (0 = unlimited/default) so the seam can be exercised end to end.
    uint64_t queryCoherentPoolBytes() override { return kernel_.arenaPoolBytes; }

private:
    FakeKernel &kernel_;
};

inline void freeKernel(FakeKernel &k) {
    for (auto &entry : k.buffers) {
        free(entry.second.cpu);
        entry.second.cpu = nullptr;
    }
    k.buffers.clear();
}

} // namespace phx_vcn_fake
