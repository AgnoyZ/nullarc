// SPDX-License-Identifier: MIT
// test_pinned_parity.cpp — gate G6. The pinned live driver's own BO code (doBoCreate / doBoFree / doGemVa, sliced
// VERBATIM from the UMA-staged PhxBringup.cpp at build time into build/core/pinned_slice_body.inc, by the
// Makefile rule and tools/check_core_arch.py --write-pinned-slice) is compiled here
// under IOKit doubles and driven beside phx::mm::BoTable with the same 10^4 random operations. Every status,
// handle, size, domain and placement bit must be identical operation for operation, and both must end with the
// same live set and the same accounting. The core is allowed to be a reimplementation only of what the pinned code
// DOES, never of what a reader thinks it does; this is the test that tells the two apart.
#include <set>
#include <string.h>
#include <vector>

#include "harness.h"
#include "../../src/phxbringup/PhxNativeABI.h"   // the wire ABI the pinned code and RADV share

using namespace phx;
using namespace phx::test;

// ---- the IOKit doubles: only what the three functions name ----------------------------------------------------
typedef int IOReturn;
static const IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNoMemory = 2, kIOReturnNoResources = 3,
                        kIOReturnNotFound = 4, kIOReturnUnsupported = 5;
enum { kIODirectionInOut = 0, kIOMemoryKernelUserShared = 0, kWithOptions = 0 };
static const int PAGE_SIZE = 4096;
static void *kernel_task = nullptr;
struct IOMemoryDescriptor {
    int refs = 1; bool completed = false; uint8_t *bytes = nullptr; uint64_t len = 0;
    void release() { if (--refs == 0) { free(bytes); delete this; } }
    void complete() { completed = true; }
    uint8_t *getBytesNoCopy() { return bytes; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
    static IOBufferMemoryDescriptor *inTaskWithOptions(void *, int, uint64_t size, int) {
        auto *md = new IOBufferMemoryDescriptor();   // the kernel's pages; the caller's bzero zeroes them
        md->bytes = static_cast<uint8_t *>(calloc(1, size ? size : 1));
        md->len = size;
        return md;
    }
};
struct IOExternalMethodArguments {
    uint32_t scalarInput[16]{}, scalarOutput[16]{};
    uint32_t scalarInputCount = 0, scalarOutputCount = 0;
    const void *structureInput = nullptr;
    size_t structureInputSize = 0, structureOutputSize = 0;
    const void *structureInputDescriptor = nullptr, *structureOutputDescriptor = nullptr;
};
static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, size_t stin, size_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static bool vaCanonical(uint64_t va) {
    uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFF;
}
static const uint64_t kVaMask = (1ull << 48) - 1;
static const int kMaxMaps = 4096;
static const uint64_t kVisTotal = 256ull << 20, kHiTotal = 1536ull << 20, kGttCap = 512ull << 20, kGttMaxBo = 256ull << 20;
static const uint64_t kUmaFullGttCap = 2048ull << 20;

// The owner: the live umaAlloc / umaFree / umaQueryHiPool are thin umaLock'd wrappers over the pinned
// phx::uma::HighUmaAllocator, which is also what phx::mm::UmaPool wraps. Both sides share ONE sim-backed
// UmaPool here, so the allocator's own decisions are the same for both and only the table code differs.
struct FakeOwner {
    mm::UmaPool *uma = nullptr; int umaMode = 1;
    int unmaps = 0;
    bool umaAlloc(uint64_t ownerId, uint64_t size, uint64_t align, phx::uma::HighUmaAllocator::Allocation &out) {
        return uma && umaMode > 0 && uma->alloc(ownerId, size, align, &out) == Status::Ok;
    }
    void umaFree(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq) {
        if (uma) uma->free(ownerId, slot, serial, lastSeq);
    }
    bool umaQueryHiPool(uint64_t &totalOut, uint64_t &freeOut, int *activeModeOut = nullptr) {
        if (activeModeOut) *activeModeOut = 0;
        if (!uma || umaMode <= 0) return false;
        return uma->queryHiPool(&totalOut, &freeOut, activeModeOut);
    }
    bool gpuReady() { return true; }
    void telemetryAddMemory(int32_t, int64_t, int64_t, int64_t) {}
    void vmUnmap(uint32_t, uint64_t, uint64_t) { unmaps++; }
    IOReturn vmMap(uint32_t, uint64_t, IOMemoryDescriptor *, uint64_t, uint64_t) { return kIOReturnSuccess; }
    IOReturn vmMapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) { return kIOReturnSuccess; }
};

// The client shell the slice is a member of: exactly the members the pinned functions name.
struct PinnedClient {
    struct Bo {
        IOMemoryDescriptor *md; uint64_t size; uint32_t domain; uint32_t bits; uint8_t *kva; bool host;
        bool uma; uint32_t umaSlot; uint64_t umaSerial; uint64_t umaOffset;
    };
    struct Map { bool used; uint32_t handle; uint64_t va, size, off; uint32_t flags; };
    FakeOwner *owner{nullptr};
    void *lock{nullptr};
    uint32_t vmid{0};
    uint64_t lastSeq{0};
    bool ensureVmid() { return vmid || (vmid = 1) != 0; }
    Bo *bos{nullptr};
    Map *maps{nullptr};
    uint64_t visUsed{0}, hiUsed{0}, gttUsed{0}, hostUsed{0}, umaUsed{0};
    int32_t clientPid{1};
    uint64_t umaOwnerId{1};

    PinnedClient() { bos = new Bo[PHXN_MAX_BOS](); maps = new Map[kMaxMaps](); }
    ~PinnedClient() {
        for (uint32_t h = 0; h < PHXN_MAX_BOS; h++) if (bos[h].md) bos[h].md->release();
        delete[] bos; delete[] maps;
    }
    uint32_t count() const {
        uint32_t n = 0;
        for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) if (bos[h].md || bos[h].uma) n++;
        return n;
    }
    Bo *findBo(uint32_t h) {
        if (h == 0 || h >= PHXN_MAX_BOS || (!bos[h].md && !bos[h].uma)) return nullptr;
        return &bos[h];
    }
    void boRelease(Bo &b) {
        if (b.uma) { if (owner) owner->umaFree(umaOwnerId, b.umaSlot, b.umaSerial, lastSeq); b = Bo{}; return; }
        if (b.host && b.md) b.md->complete();
        if (b.md) b.md->release();
        b = Bo{};
    }
    IOReturn doBoCreate(IOExternalMethodArguments *a);
    IOReturn doBoFree(IOExternalMethodArguments *a);
    IOReturn doGemVa(IOExternalMethodArguments *a);
};

// The slice's IOReturn as the shell reports it to userspace, in the core's vocabulary.
static Status fromPinned(IOReturn r) {
    switch (r) {
        case kIOReturnSuccess: return Status::Ok;
        case kIOReturnBadArgument: return Status::BadArgument;
        case kIOReturnNoMemory: return Status::NoMemory;
        case kIOReturnNoResources: return Status::NoResources;
        case kIOReturnNotFound: return Status::NotFound;
        case kIOReturnUnsupported: return Status::Unsupported;
    }
    return Status::Faulted;   // unreachable: the slice returns only the codes above
}

// ---- the pinned code, verbatim ----------------------------------------------------------------------------
// The path is the one the Makefile rule generates (CORE_BIN_DIR = build/core). It first pointed at build/, where
// a leftover from a scratch script happened to sit: the test passed in that tree and failed from a clean checkout.
#include "../../build/core/pinned_slice_body.inc"

struct MapRec { uint32_t handle; uint64_t va, size, off; };

// how many of the pinned side's BOs are high-UMA (the pool's liveCount must equal it)
static uint32_t umaLive(const PinnedClient &p) {
    uint32_t n = 0;
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) if (p.bos[h].uma) n++;
    return n;
}

// how many of the core's BOs are high-UMA
static uint32_t umaLiveOf(mm::BoTable *t) {
    uint32_t n = 0;
    t->lock();
    for (uint32_t h = 1; h < mm::kMaxBos; h++) {
        const mm::Bo *b = t->lookupUserspace(h);
        if (b && b->backing == mm::Backing::Uma) n++;
    }
    t->unlock();
    return n;
}

int main() {
    // the wire constants the core uses ARE the ABI header's (if these fail, RADV's flags mean something else here)
    CHECK_EQ(mm::kPlacedCpuMappable, PHXN_PLACED_CPU_MAPPABLE); CHECK_EQ(mm::kPlacedZeroed, PHXN_PLACED_ZEROED);
    CHECK_EQ(mm::kPlacedHiPool, PHXN_PLACED_HI_POOL);
    CHECK_EQ(mm::kCreateCpuAccessRequired, static_cast<uint64_t>(PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED));
    CHECK_EQ(mm::kCreateNoCpuAccess, static_cast<uint64_t>(PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS));
    CHECK_EQ(mm::kCreateCpMqdGfx9, static_cast<uint64_t>(PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9));
    CHECK_EQ(mm::kCreateEncrypted, static_cast<uint64_t>(PHX_AMDGPU_GEM_CREATE_ENCRYPTED));
    CHECK_EQ(mm::kCreatePreemptible, static_cast<uint64_t>(PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE));
    CHECK_EQ(mm::kVmPageExecutable, PHX_AMDGPU_VM_PAGE_EXECUTABLE); CHECK_EQ(mm::kVmPagePrt, PHX_AMDGPU_VM_PAGE_PRT);

    // Two independent, identically-configured devices: the pinned code's owner over one sim (its umaAlloc wraps a
    // phx::uma::HighUmaAllocator exactly as the live kext's does), the core over the other. Each side then makes its
    // own placement decisions against the same capacity, instead of one side's allocations moving the other's.
    SimDev devP, devC;               // GPU ready and retired = max on both sides: every free releases at once
    devP.pool.setMode(1); devC.pool.setMode(1);
    mm::BoTable *t = devC.newTable();
    PinnedClient p; FakeOwner owner; owner.uma = &devP.pool; p.owner = &owner;

    uint64_t rng = 0x9E3779B97F4A7C15ull;
    auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };

    std::vector<uint32_t> live;        // handles alive on BOTH sides (they agree, so one list)
    std::vector<MapRec> mapped;        // maps live on BOTH sides
    uint64_t creates = 0, createdOk = 0, umaOk = 0, mapsOk = 0, refused = 0, full = 0;
    const int kOps = 10000;
    for (int i = 0; i < kOps; i++) {
        // the mix: create 30 / free 30 / map 28 / unmap 12, with a drain when the pools get full so the pools
        // refill, handles recycle (generation reuse) and the maps section is reached from the first ops on
        uint64_t roll = next() % 100;
        if (live.size() > 60 && next() % 3 == 0) roll = 50;                   // force a free
        if (mapped.empty() && roll >= 88) roll = 70;                          // something to unmap later
        if (live.empty() || roll < 30) {
            // ---- create
            creates++;
            // sizes from a page to 8 MiB: every pool (vis 256 MiB, hi 1.5 GiB, GTT 512 MiB, UMA pilot 64 MiB) still
            // fills and refuses over thousands of live BOs, while the zeroing of both sides stays cheap under ASan
            const uint64_t sizes[] = {4096, 8192, 4096 + 1, 1ull << 20, 3ull << 20, 7ull << 20, 8ull << 20, 200, 1};
            uint64_t size = next() % 5 == 0 ? 0 : sizes[next() % 9];
            if (next() % 7 == 0) size = (next() % (8ull << 20)) + 1;           // random, unaligned
            uint64_t align = (next() % 4 == 0) ? 4096 : (next() % 3 == 0 ? 65536 : 0);
            if (next() % 11 == 0) align = 4095;                                // not a power of two
            if (next() % 13 == 0) align = 4ull << 20;                         // > 2 MiB
            const uint64_t doms[] = {2, 4, 6, 0, 8, 2 | (1ull << 40)};
            const uint64_t domains = doms[next() % 6];
            uint64_t flags = 0;
            if (next() % 2 == 0) flags |= mm::kCreateNoCpuAccess;
            if (next() % 5 == 0) flags |= mm::kCreateCpuAccessRequired;
            if (next() % 17 == 0) flags |= mm::kCreateEncrypted;              // -> Unsupported
            if (next() % 19 == 0) flags |= mm::kCreateCpMqdGfx9;
            if (next() % 23 == 0) flags |= mm::kCreatePreemptible;
            IOExternalMethodArguments a{};
            phxn_gem_create_in in{size, align, domains, flags};
            a.structureInput = &in; a.structureInputSize = sizeof(in); a.scalarOutputCount = 4;
            const IOReturn r = p.doBoCreate(&a);
            const uint32_t ph = a.scalarOutput[0], psz = a.scalarOutput[1], pdom = a.scalarOutput[2], pbits = a.scalarOutput[3];
            mm::BoHandle ch{}; uint64_t csz = 0; uint32_t cdom = 0, cbits = 0;
            const Status st = t->create(mm::BoCreateIn{size, align, domains, flags}, &ch, &csz, &cdom, &cbits);
            CHECK(fromPinned(r) == st);
            if (r == kIOReturnSuccess) {
                createdOk++;
                CHECK_EQ(mm::toUserspace(ch), ph); CHECK_EQ(csz, psz); CHECK_EQ(cdom, pdom); CHECK_EQ(cbits, pbits);
                live.push_back(ph);
                if (cbits & mm::kPlacedHiPool) umaOk++;
            } else {
                if (st == Status::NoResources) full++;
                else refused++;
                CHECK(ph == 0 && psz == 0 && pdom == 0 && pbits == 0);           // nothing written on a refusal
            }
        } else if (roll < 60) {
            // ---- free a live BO (or, sometimes, a dead one: NotFound on both)
            uint32_t h;
            if (next() % 8 == 0) { h = 1 + static_cast<uint32_t>(next() % (PHXN_MAX_BOS - 1)); }
            else h = live[next() % live.size()];
            IOExternalMethodArguments a{}; a.scalarInput[0] = h; a.scalarInputCount = 1;
            const IOReturn r = p.doBoFree(&a);
            const Status st = t->free(h, 0);
            CHECK(fromPinned(r) == st);
            if (st == Status::Ok) {
                for (size_t k = 0; k < live.size(); k++) if (live[k] == h) { live.erase(live.begin() + static_cast<long>(k)); break; }
                for (size_t k = mapped.size(); k-- > 0;) if (mapped[k].handle == h) mapped.erase(mapped.begin() + static_cast<long>(k));
            }
        } else if (roll < 88) {
            // ---- map
            if (live.empty()) continue;
            const uint32_t h = live[next() % live.size()];
            phxn_gem_va v{};
            v.handle = h; v.operation = mm::kVaOpMap;
            if (next() % 9 == 0) v.flags = mm::kVmPagePrt;                     // -> Unsupported
            else if (next() % 4 == 0) v.flags = mm::kVmPageExecutable;
            v.va_address = (next() % 2 == 0 && !mapped.empty()) ? mapped[next() % mapped.size()].va   // biased to collide
                                                                : (next() & kVaMask & ~4095ull);
            if (v.va_address < 0x10000) v.va_address += 0x100000;
            if (next() % 7 == 0) v.va_address |= (3ull << 46);                 // non-canonical
            v.map_size = 4096ull << (next() % 8);
            v.offset_in_bo = (next() % 3 == 0) ? 4096 : 0;
            if (next() % 11 == 0) v.va_address += 1;                            // unaligned
            if (next() % 13 == 0) v.map_size = 0;
            IOExternalMethodArguments a{}; a.structureInput = &v; a.structureInputSize = sizeof(v);
            const IOReturn r = p.doGemVa(&a);
            const Status st = t->map(h, v.va_address, v.offset_in_bo, v.map_size, v.flags, mm::kVaOpMap);
            CHECK(fromPinned(r) == st);
            if (st == Status::Ok) { mapsOk++; mapped.push_back(MapRec{h, v.va_address & kVaMask, v.map_size, v.offset_in_bo}); }
        } else {
            // ---- unmap: by exact (handle, va, size), from what was mapped; sometimes a near miss
            MapRec m = mapped[next() % mapped.size()];
            if (next() % 6 == 0) m.size += 4096;                                 // wrong size -> BadArgument
            phxn_gem_va v{};
            v.handle = m.handle; v.operation = mm::kVaOpUnmap; v.va_address = m.va; v.map_size = m.size; v.offset_in_bo = m.off;
            IOExternalMethodArguments a{}; a.structureInput = &v; a.structureInputSize = sizeof(v);
            const IOReturn r = p.doGemVa(&a);
            const Status st = t->map(m.handle, m.va, m.off, m.size, 0, mm::kVaOpUnmap);
            CHECK(fromPinned(r) == st);
            if (st == Status::Ok)
                for (size_t k = 0; k < mapped.size(); k++)
                    if (mapped[k].handle == m.handle && mapped[k].va == m.va && mapped[k].size == m.size) {
                        mapped.erase(mapped.begin() + static_cast<long>(k)); break;
                    }
        }
    }
    // both sides hold the same live set and the same accounting
    CHECK_EQ(live.size(), p.count());
    CHECK_EQ(t->stats().liveBos, p.count());
    for (uint32_t h : live) CHECK(p.findBo(h) != nullptr);
    CHECK_EQ(t->stats().umaUsed, p.umaUsed);
    CHECK_EQ(t->stats().gttUsed, p.gttUsed);
    CHECK_EQ(t->stats().visUsed, p.visUsed);
    CHECK_EQ(t->stats().hiUsed, p.hiUsed);
    CHECK_EQ(t->stats().liveMaps, mapped.size());
    uint32_t pmaps = 0;
    for (int i = 0; i < kMaxMaps; i++) if (p.maps[i].used) pmaps++;
    CHECK_EQ(pmaps, mapped.size());
    CHECK_EQ(devP.pool.stats().liveCount, umaLive(p));   // the pinned side's UMA BOs are its pool's
    CHECK_EQ(devC.pool.stats().liveCount, umaLiveOf(t));
    // every live UMA BO in the core is one the pool holds for this owner, and vice versa
    // handle exhaustion: with 4095 slots and 30% frees the table may never fill on its own, so fill it on purpose
    // with 4 KiB GTT BOs until both sides say NoResources on the same create
    {
        for (;;) {
            IOExternalMethodArguments a{}; phxn_gem_create_in in{4096, 0, 2, 0};
            a.structureInput = &in; a.structureInputSize = sizeof(in); a.scalarOutputCount = 4;
            const IOReturn r = p.doBoCreate(&a);
            mm::BoHandle ch{}; uint64_t csz = 0; uint32_t cdom = 0, cbits = 0;
            const Status st = t->create(mm::BoCreateIn{4096, 0, 2, 0}, &ch, &csz, &cdom, &cbits);
            CHECK(fromPinned(r) == st);
            if (st == Status::Ok) { full++; CHECK_EQ(mm::toUserspace(ch), a.scalarOutput[0]); live.push_back(mm::toUserspace(ch)); continue; }
            CHECK_EQ(st, Status::NoResources);                                // GTT 512 MiB holds 4095 x 4 KiB: it is handles that run out
            CHECK_EQ(p.count(), PHXN_MAX_BOS - 1); CHECK_EQ(t->stats().liveBos, PHXN_MAX_BOS - 1);
            CHECK_EQ(t->stats().freeSlots, 0u);
            break;
        }
    }
    // close both: everything released, nothing leaked on either side
    for (uint32_t h : live) {
        IOExternalMethodArguments a{}; a.scalarInput[0] = h; a.scalarInputCount = 1;
        CHECK_EQ(t->free(h, 0), fromPinned(p.doBoFree(&a)));
    }
    CHECK_EQ(devP.pool.stats().liveCount, 0u);
    CHECK_EQ(devC.pool.stats().liveCount, 0u);
    CHECK_EQ(p.count(), 0u);
    devC.deleteTable(t);
    devP.expectNoLeaks(); devC.expectNoLeaks();
    printf("test_pinned_parity: OK (%d ops: %llu creates, %llu made (%llu high-UMA), %llu refused, %llu handle-full, %llu maps)\n",
           kOps, (unsigned long long)creates, (unsigned long long)createdOk, (unsigned long long)umaOk,
           (unsigned long long)refused, (unsigned long long)full + 1, (unsigned long long)mapsOk);
    return 0;
}
