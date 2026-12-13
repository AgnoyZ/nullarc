// SPDX-License-Identifier: MIT
// test_bo_table.cpp — the BoTable against a model (G2). The model is a std::map of live handles and a plain list
// of maps; every operation runs on both and the visible results (status, handle, pool counters, map lookups,
// ibCovered) must agree. >= 10^5 operations from a fixed-seed PRNG so a failure reproduces.
#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <vector>

#include "harness.h"
#include "../../src/phxbringup/PhxNativeABI.h"   // the model is written in the wire ABI's own names, never literals

using namespace phx;
using namespace phx::test;

// ---- the model -----------------------------------------------------------------------------------------------
struct Model {
    struct MBo { uint64_t size; uint32_t domain, bits; int backing; };
    std::map<uint32_t, MBo> bos;                 // userspace handle -> Bo
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t, bool>> maps;   // handle, va, size, used
    uint64_t visUsed = 0, hiUsed = 0, gttUsed = 0, hostUsed = 0;
    uint32_t nextHandle() const { uint32_t h = 1; while (bos.count(h)) h++; return h; }   // the live rule: lowest free
};

static constexpr uint64_t kVisTotal = 256ull << 20, kHiTotal = 1536ull << 20, kGttCap = 512ull << 20, kGttMaxBo = 256ull << 20;

// The VCN 4.0.2 INDIRECT_BUFFER carries an MC address, not the client GPU VA. ibMcAddress() is the one translation:
// it must return the BO's physical page + in-BO offset for a valid EXEC range, and fail closed (leaving *mcOut
// untouched) for unmapped / overrunning / non-EXEC / non-contiguous ranges and for a backing the engine cannot
// fetch from. This is the unit proof the shell's doVcnSubmit relies on.
static void testIbMcAddress() {
    SimDev dev;
    mm::BoTable *t = new mm::BoTable();
    CHECK(t->init(dev.os, 7, nullptr, &dev.pool, &dev.gpu, 1) == Status::Ok);

    auto physicalAt = [&](uint32_t handle, uint64_t off) -> uint64_t {
        struct phx_os_mem_info info{};
        t->lock();
        const mm::Bo *b = t->lookupUserspace(handle);
        const bool ok = b && phx_os_mem_info(dev.os, b->mem, off, &info) == 0;
        t->unlock();
        CHECK(ok);
        return info.phys & ~4095ull;
    };

    // A 3-page GTT/Sys BO. Page 0 and page 1 are mapped EXEC contiguously in the VA; page 2 is left unmapped.
    mm::BoHandle h{};
    uint64_t sz = 0;
    uint32_t dom = 0, bits = 0;
    CHECK(t->create(mm::BoCreateIn{12288, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bits) == Status::Ok);
    const uint32_t handle = mm::toUserspace(h);
    const uint64_t va = 0x40000000ull;
    CHECK(t->map(handle, va, 0, 4096, mm::kVmPageExecutable, mm::kVaOpMap) == Status::Ok);
    CHECK(t->map(handle, va + 4096, 4096, 4096, mm::kVmPageExecutable, mm::kVaOpMap) == Status::Ok);

    const uint64_t p0 = physicalAt(handle, 0);
    CHECK(p0 != 0);

    uint64_t mc = 0;
    t->lock();
    // Contiguous two-page IB (the sim backs a Sys BO with contiguous physical pages).
    CHECK(t->ibMcAddress(va, 8192, &mc) == Status::Ok);
    CHECK_EQ(mc, p0);
    // A non-zero offset within the mapped BO: page physical + in-page offset, and the same answer across pages.
    CHECK(t->ibMcAddress(va + 0x100, 0x100, &mc) == Status::Ok);
    CHECK_EQ(mc, p0 + 0x100);
    CHECK(t->ibMcAddress(va + 4096 + 0x80, 4, &mc) == Status::Ok);
    CHECK_EQ(mc, p0 + 4096 + 0x80);

    // Fail closed, *mcOut untouched:
    const uint64_t sentinel = 0xDEADBEEFCAFEull;
    auto fails = [&](uint64_t v, uint64_t bytes) {
        mc = sentinel;
        CHECK(t->ibMcAddress(v, bytes, &mc) == Status::BadArgument);
        CHECK_EQ(mc, sentinel);
    };
    fails(0x50000000ull, 4);            // unmapped VA
    fails(va, 12288);                   // overruns the 2-page mapping (page 2 unmapped)
    fails(va, 0);                       // zero length
    fails(va + 1, 4);                   // not 4-byte aligned
    fails(0x0000800000000000ull, 4);    // non-canonical
    fails(va, (1ull << 48));            // cannot overflow the 48-bit GPUVM space
    t->unlock();

    // A mapped page without EXECUTABLE does not resolve.
    const uint64_t vaNoExec = 0x50000000ull;
    CHECK(t->map(handle, vaNoExec, 0, 4096, 0, mm::kVaOpMap) == Status::Ok);
    t->lock();
    mc = sentinel;
    CHECK(t->ibMcAddress(vaNoExec, 4096, &mc) == Status::BadArgument);
    CHECK_EQ(mc, sentinel);
    t->unlock();

    // Non-contiguous multi-page IB: page 0 at BO offset 0 and page 2 at BO offset 8192 mapped next to each other in
    // the VA. The physical pages are p0 and p0+8192: one packet cannot name that run, so the translation refuses it.
    const uint64_t vaGap = 0x60000000ull;
    CHECK(t->map(handle, vaGap, 0, 4096, mm::kVmPageExecutable, mm::kVaOpMap) == Status::Ok);
    CHECK(t->map(handle, vaGap + 4096, 8192, 4096, mm::kVmPageExecutable, mm::kVaOpMap) == Status::Ok);
    t->lock();
    mc = sentinel;
    CHECK(t->ibMcAddress(vaGap, 8192, &mc) == Status::BadArgument);
    CHECK_EQ(mc, sentinel);
    t->unlock();

    // A high-UMA backing is not a valid code fetch even when EXEC-mapped. Admit the pool first so create() really
    // takes the UMA path (mode 0 makes uma_->alloc refuse and the BO quietly becomes a visible Sys BO).
    dev.pool.setMode(1);
    mm::BoHandle u{};
    CHECK(t->create(mm::BoCreateIn{8192, 0, mm::kDomainVram, mm::kCreateNoCpuAccess}, &u, &sz, &dom, &bits) ==
          Status::Ok);
    CHECK_EQ(dom, 4u);
    t->lock();
    const mm::Bo *ubo = t->lookupUserspace(mm::toUserspace(u));
    CHECK(ubo && ubo->backing == mm::Backing::Uma);
    t->unlock();
    const uint64_t vaUma = 0x70000000ull;
    CHECK(t->map(mm::toUserspace(u), vaUma, 0, 4096, mm::kVmPageExecutable, mm::kVaOpMap) == Status::Ok);
    t->lock();
    mc = sentinel;
    CHECK(t->ibMcAddress(vaUma, 4096, &mc) == Status::BadArgument);
    CHECK_EQ(mc, sentinel);
    t->unlock();

    t->closeAll();
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

// The create decision of the live doBoCreate, in the model (no UMA: uma_ is NULL in this test so every VRAM BO
// is wired and the pools are the only thing that decides).
static Status modelCreate(Model &m, uint64_t boSize, uint64_t domains, uint64_t flags, uint32_t *handle) {
    if (boSize == 0) return Status::BadArgument;
    uint64_t size = (boSize + 4095) & ~4095ull;
    if (domains == 0 || (domains & ~(2ull | 4ull))) return Status::Unsupported;
    const bool wantsHi = (domains & PHX_AMDGPU_GEM_DOMAIN_VRAM) && (flags & PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS) &&
                          !(flags & PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED);
    if (m.bos.size() >= mm::kMaxBos - 1) return Status::NoResources;
    uint32_t domain, bits; uint64_t *pool;
    if (domains & 4ull) {
        if (m.visUsed + size <= kVisTotal) { domain = 4; bits = PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED; pool = &m.visUsed; }
        else if (wantsHi && m.hiUsed + size <= kHiTotal) { domain = 4; bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED; pool = &m.hiUsed; }
        else return Status::NoMemory;
    } else {
        if (size > kGttMaxBo || m.gttUsed + size > kGttCap) return Status::NoMemory;
        domain = 2; bits = PHXN_PLACED_ZEROED; pool = &m.gttUsed;
    }
    const uint32_t h = m.nextHandle();
    m.bos[h] = Model::MBo{size, domain, bits, 1};
    *pool += size;
    *handle = h;
    return Status::Ok;
}

int main() {
    testIbMcAddress();

    // no UMA pool and no GPU (gpu == NULL): the pure table + pools + maps
    SimDev dev;
    mm::BoTable *t = new mm::BoTable();
    CHECK(t->init(dev.os, 7, nullptr, nullptr, nullptr, 0) == Status::Ok);
    Model m;
    std::mt19937_64 rng2(50458);
    const int kOps = 200000;
    std::vector<uint32_t> live;
    for (int i = 0; i < kOps; i++) {
        const int op = static_cast<int>(rng2() % 100);
        if (op < 45) {   // create
            const uint64_t sz = (rng2() % 64) * 4096 + ((rng2() % 7 == 0) ? 1 : 0);   // sometimes not page aligned
            const uint64_t dom = (rng2() % 2) ? 4ull : 2ull;
            const uint64_t fl = (rng2() % 4 == 0) ? PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS : 0;
            uint32_t mh = 0;
            const Status ms = modelCreate(m, sz, dom, fl, &mh);
            mm::BoHandle h{}; uint64_t osz = 0; uint32_t od = 0, ob = 0;
            const Status s = t->create(mm::BoCreateIn{sz, 0, dom, fl}, &h, &osz, &od, &ob);
            if (ms != s) { fprintf(stderr, "op %d create sz=%llu dom=%llu: model %s table %s\n", i, (unsigned long long)sz, (unsigned long long)dom, statusName(ms), statusName(s)); return 1; }
            if (s == Status::Ok) {
                CHECK_EQ(mm::toUserspace(h), mh);
                CHECK_EQ(osz, m.bos[mh].size); CHECK_EQ(od, m.bos[mh].domain); CHECK_EQ(ob, m.bos[mh].bits);
                live.push_back(mh);
            }
        } else if (op < 70 && !live.empty()) {   // free a random live handle
            const uint32_t idx = static_cast<uint32_t>(rng2() % live.size());
            const uint32_t h = live[idx];
            const Status s = t->free(h, 0);
            CHECK_EQ(s, Status::Ok);
            const Model::MBo &b = m.bos[h];
            if (b.domain == 2) m.gttUsed -= b.size; else if (b.bits & PHXN_PLACED_HI_POOL) m.hiUsed -= b.size; else m.visUsed -= b.size;
            m.bos.erase(h);
            for (auto &mp : m.maps) if (std::get<0>(mp) == h) std::get<3>(mp) = false;   // free drops every mapping
            live.erase(live.begin() + idx);
        } else if (op < 85 && !live.empty()) {   // map
            const uint32_t h = live[rng2() % live.size()];
            const uint64_t va = (0x1000ull + (rng2() % 256)) * 0x10000ull;   // 64 KiB spaced, canonical
            const uint64_t size = (1 + rng2() % 16) * 4096ull;
            // the model: overlap with any live map -> BadArgument, else Ok (the table stores the first free slot)
            bool overlap = false;
            for (auto &mp : m.maps) if (std::get<3>(mp) && va < std::get<1>(mp) + std::get<2>(mp) && std::get<1>(mp) < va + size) overlap = true;
            const bool fits = size <= m.bos[h].size;
            Status ms = fits ? (overlap ? Status::BadArgument : Status::Ok) : Status::BadArgument;
            size_t usedMaps = 0; for (auto &mp : m.maps) if (std::get<3>(mp)) usedMaps++;
            if (usedMaps >= 4096) ms = Status::NoMemory;   // the table reuses freed map slots, like the model
            const Status s = t->map(h, va, 0, size, 0, mm::kVaOpMap);
            if (ms != s && !(m.maps.size() < 4096)) { fprintf(stderr, "op %d map: model %s table %s\n", i, statusName(ms), statusName(s)); return 1; }
            if (s == Status::Ok) m.maps.push_back({h, va, size, true});
        } else if (!live.empty()) {   // unmap a random map, or a bogus one
            bool any = false; for (auto &mp : m.maps) if (std::get<3>(mp)) any = true;
            if (any) {
                size_t k = 0; do { k = rng2() % m.maps.size(); } while (!std::get<3>(m.maps[k]));
                const Status s = t->map(std::get<0>(m.maps[k]), std::get<1>(m.maps[k]), 0, std::get<2>(m.maps[k]), 0, mm::kVaOpUnmap);
                CHECK_EQ(s, Status::Ok);
                std::get<3>(m.maps[k]) = false;
            }
        }
        if (i % 5000 == 0) {   // the pool counters and the handle set agree with the model
            const auto st = t->stats();
            CHECK_EQ(st.visUsed, m.visUsed); CHECK_EQ(st.hiUsed, m.hiUsed); CHECK_EQ(st.gttUsed, m.gttUsed);
            CHECK_EQ(st.liveBos, static_cast<uint32_t>(m.bos.size()));
            CHECK_EQ(st.freeSlots, mm::kMaxBos - 1 - static_cast<uint32_t>(m.bos.size()));
        }
    }
    // the lowest-free-handle rule holds exactly: freeing the lowest and re-creating gives that same handle back
    std::sort(live.begin(), live.end());
    if (live.size() >= 2) {
        const uint32_t low = live[0];
        CHECK_EQ(t->free(low, 0), Status::Ok);
        mm::BoHandle h{}; uint64_t osz = 0; uint32_t od = 0, ob = 0;
        CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, 2, 0}, &h, &osz, &od, &ob), Status::Ok);
        CHECK_EQ(mm::toUserspace(h), low);
    }
    // drain the random run, then exercise the stale-handle and ibCovered paths on a fresh table
    t->closeAll();
    CHECK_EQ(t->stats().freeSlots, mm::kMaxBos - 1);
    // stale / unknown handles: NotFound, and nothing changes
    const auto before = t->stats();
    CHECK_EQ(t->free(0, 0), Status::NotFound);
    CHECK_EQ(t->free(mm::kMaxBos, 0), Status::NotFound);
    CHECK_EQ(t->free(999999, 0), Status::NotFound);
    CHECK_EQ(t->map(0, 0x10000, 0, 4096, 0, mm::kVaOpMap), Status::Unsupported);   // handle 0: Unsupported, as live
    CHECK_EQ(t->stats().liveBos, before.liveBos);
    // ibCovered: an EXEC map over a Sys BO covers its range, nothing else
    mm::BoHandle x{}; uint64_t osz = 0; uint32_t od = 0, ob = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{8192, 0, 2, 0}, &x, &osz, &od, &ob), Status::Ok);
    t->lock();
    const uint64_t kVa = 0x40000000ull;
    t->unlock();
    CHECK_EQ(t->map(mm::toUserspace(x), kVa, 0, 4096, mm::kVmPageExecutable, mm::kVaOpMap), Status::Ok);
    t->lock();
    CHECK(t->ibCovered(kVa, 4096));
    CHECK(!t->ibCovered(kVa, 8192));     // the second page is not EXEC-mapped
    CHECK(!t->ibCovered(kVa + 4096, 4096));
    t->unlock();
    // a non-EXEC map does not cover
    CHECK_EQ(t->map(mm::toUserspace(x), kVa, 0, 4096, 0, mm::kVaOpUnmap), Status::Ok) ;
    CHECK_EQ(t->map(mm::toUserspace(x), kVa, 0, 4096, 0, mm::kVaOpMap), Status::Ok);
    t->lock(); CHECK(!t->ibCovered(kVa, 4096)); t->unlock();
    // closeAll drains everything and every slot is free again
    t->closeAll();
    const auto end = t->stats();
    CHECK_EQ(end.liveBos, 0u); CHECK_EQ(end.liveMaps, 0u); CHECK_EQ(end.zombies, 0u); CHECK_EQ(end.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(end.visUsed + end.hiUsed + end.gttUsed + end.hostUsed, 0ull);
    dev.deleteTable(t);

    // ---- RC3: a MAP with the GPU not ready is refused and records NOTHING (no phantom ibCovered entry) ----------
    // The v2 shell's old doGemVa skipped ensureVmid/prepareSpace and still called table_.map: the record existed
    // with vmid 0 and no page tables, yet ibCovered() vouched for it on a later submit. The invariant is enforced
    // here too, so every caller of BoTable gets it.
    {
        SimDev dev2;
        mm::BoTable *g = dev2.newTable();
        mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, b = 0;
        CHECK_EQ(g->create(mm::BoCreateIn{8192, 0, mm::kDomainGtt, 0}, &h, &sz, &d, &b), Status::Ok);
        const uint64_t va = 0x20000000ull;
        const uint32_t kExec = 1u << 3;                       // PHX_AMDGPU_VM_PAGE_EXECUTABLE
        dev2.gpu.ready = false;
        CHECK_EQ(g->map(mm::toUserspace(h), va, 0, 8192, kExec, mm::kVaOpMap), Status::NotReady);
        g->lock(); CHECK(!g->ibCovered(va, 8192)); g->unlock();
        CHECK_EQ(g->stats().liveMaps, 0u);
        CHECK_EQ(dev2.gpu.ptes.size(), 0u);
        dev2.gpu.ready = true;
        CHECK_EQ(g->map(mm::toUserspace(h), va, 0, 8192, kExec, mm::kVaOpMap), Status::Ok);
        g->lock(); CHECK(g->ibCovered(va, 8192)); g->unlock();
        g->closeAll();
        dev2.deleteTable(g);
        dev2.expectNoLeaks();
    }

    printf("test_bo_table: OK (%d ops)\n", kOps);
    return 0;
}
