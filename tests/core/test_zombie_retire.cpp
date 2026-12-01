// SPDX-License-Identifier: MIT
// test_zombie_retire.cpp — the #18 fence-gated retire, single-threaded and deterministic: a BO freed while the
// GPU may still run the client's work becomes a zombie (PTEs dropped at once, backing held, slot free again for
// userspace); it is released exactly when gpuRetired() >= seq; the list-full path waits and reaps; closeAll drains
// everything; a UMA zombie goes back to the pool through the same gate.
#include <atomic>
#include <thread>
#include <vector>

#include "harness.h"

using namespace phx;
using namespace phx::test;

static mm::BoHandle mk(mm::BoTable *t, uint64_t bytes, uint64_t dom, uint64_t flags, Status expect = Status::Ok) {
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, b = 0;
    CHECK(t->create(mm::BoCreateIn{bytes, 0, dom, flags}, &h, &sz, &d, &b) == expect);
    return h;
}

static void testSysZombie() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    const uint64_t kVa = 0x10000000ull;
    // GPU behind: seq 5 not retired
    dev.gpu.retired = 0;
    mm::BoHandle h = mk(t, 8192, mm::kDomainGtt, 0);
    CHECK_EQ(t->map(mm::toUserspace(h), kVa, 0, 8192, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(dev.gpu.ptes.size(), 1u);
    // free while the GPU may still run seq 5: a zombie
    CHECK_EQ(t->free(mm::toUserspace(h), 5), Status::Ok);
    CHECK_EQ(dev.gpu.unmapped.size(), 1u);            // the PTE went at once
    CHECK_EQ(dev.gpu.ptes.size(), 1u);                // (the fake records unmaps separately; the table's map is gone)
    auto st = t->stats();
    CHECK_EQ(st.liveBos, 0u); CHECK_EQ(st.zombies, 1u); CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(t->deferredCount, 1);
    // the userspace handle is dead: NotFound, and the slot is reusable
    CHECK_EQ(t->free(mm::toUserspace(h), 5), Status::NotFound);
    CHECK_EQ(t->map(mm::toUserspace(h), kVa, 0, 8192, 0, mm::kVaOpMap), Status::NotFound);
    mm::BoHandle h2 = mk(t, 4096, mm::kDomainGtt, 0);
    CHECK_EQ(mm::toUserspace(h2), mm::toUserspace(h));   // the lowest free slot is the same index
    CHECK(h2.gen() != h.gen());                              // ... but a different generation
    // the kernel-side holder of the OLD handle resolves to nothing
    t->lock(); CHECK(t->lookup(h) == nullptr); CHECK(t->lookup(h2) != nullptr); t->unlock();
    // the GPU retires 4: still a zombie; 5: released
    dev.gpu.retired = 4;
    CHECK_EQ(t->reapRetired(4), 1u);
    dev.gpu.retired = 5;
    CHECK_EQ(t->reapRetired(5), 0u);
    st = t->stats(); CHECK_EQ(st.zombies, 0u);
    // the zombie's memory was released: a fresh BO of the same size is a different allocation (leak-free at end)
    CHECK_EQ(t->free(mm::toUserspace(h2), 0), Status::Ok);
    st = t->stats(); CHECK_EQ(st.liveBos, 0u); CHECK_EQ(st.zombies, 0u); CHECK_EQ(st.gttUsed, 0ull);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

static void testNotBusyReleasesNow() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    dev.gpu.retired = 100;
    mm::BoHandle h = mk(t, 8192, mm::kDomainGtt, 0);
    // lastSeq = 0 (nothing submitted) or already retired: no zombie
    CHECK_EQ(t->free(mm::toUserspace(h), 0), Status::Ok);
    CHECK_EQ(t->stats().zombies, 0u);
    mm::BoHandle h2 = mk(t, 8192, mm::kDomainGtt, 0);
    CHECK_EQ(t->free(mm::toUserspace(h2), 100), Status::Ok);
    CHECK_EQ(t->stats().zombies, 0u);
    CHECK_EQ(t->deferredCount, 0);
    // GPU not ready: nothing is "busy"
    dev.gpu.ready = false; dev.gpu.retired = 0;
    mm::BoHandle h3 = mk(t, 8192, mm::kDomainGtt, 0);
    CHECK_EQ(t->free(mm::toUserspace(h3), 7), Status::Ok);
    CHECK_EQ(t->stats().zombies, 0u);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

// A retire source that "advances" after being read N times: the wait loop in deferZombie polls gpuRetired(), so
// the GPU retiring mid-wait is modelled without a thread or a clock.
struct AdvancingGpu : FakeGpu {
    int pollsUntilRetired = 0; uint64_t willRetire = 0;
    uint64_t gpuRetired() const override {
        AdvancingGpu *self = const_cast<AdvancingGpu *>(this);
        if (self->pollsUntilRetired > 0 && --self->pollsUntilRetired == 0) self->retired = self->willRetire;
        return self->retired;
    }
};

static void testListFullWaitsAndReaps() {
    SimDev dev;
    // swap in the advancing GPU (the table gets it at init; the pool keeps the base pointer)
    AdvancingGpu ag;
    ag.ctx = dev.os; ag.pool = &dev.pool; ag.retired = 0;
    mm::BoTable *t = new mm::BoTable();
    CHECK(t->init(dev.os, 7, nullptr, &dev.pool, &ag, 1) == Status::Ok);
    // fill the ring: kMaxZombies zombies with seq 1
    for (uint32_t i = 0; i < mm::BoTable::kMaxZombies; i++) {
        mm::BoHandle h = mk(t, 4096, mm::kDomainGtt, 0);
        CHECK_EQ(t->free(mm::toUserspace(h), 1), Status::Ok);
    }
    CHECK_EQ(t->stats().zombies, mm::BoTable::kMaxZombies);
    CHECK_EQ(t->deferredCount, static_cast<int32_t>(mm::BoTable::kMaxZombies));
    // the ring is full: the next free waits; after 50 polls the GPU retires 1, the reaper frees all 1024, and the
    // new BO is deferred into the room that made
    ag.pollsUntilRetired = 50; ag.willRetire = 1;
    mm::BoHandle hx = mk(t, 4096, mm::kDomainGtt, 0);
    CHECK_EQ(t->free(mm::toUserspace(hx), 1), Status::Ok);
    CHECK_EQ(t->stats().zombies, 1u);
    CHECK_EQ(t->deferredCount, static_cast<int32_t>(mm::BoTable::kMaxZombies) + 1);
    // the stuck case: the ring is full and the GPU never retires (0 polls-away). deferZombie's bounded wait runs
    // out, the caller reaps (nothing to reap), and the backing is released anyway: the tables no longer reach it.
    ag.retired = 0; ag.pollsUntilRetired = 0;
    for (uint32_t i = 0; i < mm::BoTable::kMaxZombies - 1; i++) {
        mm::BoHandle h = mk(t, 4096, mm::kDomainGtt, 0);
        CHECK_EQ(t->free(mm::toUserspace(h), 2), Status::Ok);
    }
    CHECK_EQ(t->stats().zombies, mm::BoTable::kMaxZombies);
    mm::BoHandle hy = mk(t, 4096, mm::kDomainGtt, 0);
    CHECK_EQ(t->free(mm::toUserspace(hy), 2), Status::Ok);   // bounded wait on the fake clock (2000 x 1 ms), then:
    // the live rule when the ring is full and the GPU is stuck: every zombie is released, since no table reaches
    // their pages any more (unmapAllLocked dropped the PTEs at free time). hy and the 1024 others are all gone.
    CHECK_EQ(t->stats().zombies, 0u);
    CHECK_EQ(t->stats().liveBos, 0u);
    t->closeAll();
    CHECK_EQ(t->stats().zombies, 0u);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

static void testUmaZombie() {
    SimDev dev;
    dev.pool.setMode(1);
    mm::BoTable *t = dev.newTable();
    dev.gpu.retired = 0;
    mm::BoHandle h = mk(t, 4096, mm::kDomainVram, mm::kCreateNoCpuAccess);
    t->lock(); CHECK(t->lookup(h) && t->lookup(h)->backing == mm::Backing::Uma); t->unlock();
    const auto before = dev.pool.stats();
    CHECK_EQ(before.liveCount, 1u);
    // free while the GPU may still run seq 3: the slot is a zombie in the table, and the pool still holds it
    CHECK_EQ(t->free(mm::toUserspace(h), 3), Status::Ok);
    CHECK_EQ(t->stats().zombies, 1u);
    CHECK_EQ(dev.pool.stats().liveCount, 1u);   // not returned yet
    CHECK_EQ(t->stats().umaUsed, 0ull);          // the client's UMA accounting went to 0 at once, as live
    // the GPU retires: the slot goes back to the pool through free() (which passes lastSeq = 0 to the pool: the
    // GPU is already past it, no wait needed)
    dev.gpu.retired = 3;
    CHECK_EQ(t->reapRetired(3), 0u);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    CHECK_EQ(dev.pool.counters().frees, 1);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

static void testCloseAllDrains() {
    SimDev dev;
    dev.pool.setMode(1);
    mm::BoTable *t = dev.newTable();
    dev.gpu.retired = 0;
    t->setLastSeq(50);
    std::vector<mm::BoHandle> live;
    for (int i = 0; i < 50; i++) live.push_back(mk(t, 4096 + i * 4096, (i % 2) ? mm::kDomainGtt : mm::kDomainVram, (i % 2) ? 0 : mm::kCreateNoCpuAccess));
    // a few become zombies, the rest stay live; then closeAll
    for (int i = 0; i < 10; i++) CHECK_EQ(t->free(mm::toUserspace(live[i]), 50), Status::Ok);
    CHECK_EQ(t->stats().zombies, 10u);
    t->closeAll();
    const auto st = t->stats();
    CHECK_EQ(st.liveBos, 0u); CHECK_EQ(st.zombies, 0u); CHECK_EQ(st.liveMaps, 0u); CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(st.visUsed + st.hiUsed + st.gttUsed + st.hostUsed + st.umaUsed, 0ull);
    CHECK_EQ(t->closeBusyCount, 1);   // retired(0) < lastSeq(50): the close was counted busy
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

int main() {
    struct Name { const char *n; void (*f)(); };
    const Name tests[] = {{"sys", testSysZombie}, {"now", testNotBusyReleasesNow}, {"full", testListFullWaitsAndReaps}, {"uma", testUmaZombie}, {"close", testCloseAllDrains}};
    for (const Name &t : tests) { fprintf(stderr, "== %s\n", t.n); t.f(); }
    printf("test_zombie_retire: OK\n");
    return 0;
}
