// SPDX-License-Identifier: MIT
// test_budgets.cpp — the #17 all-client wired budget: counted kinds (Sys / Host) vs not counted (Uma), charge /
// uncharge symmetry, the cap refuses with the Cap counter and rolls the reservation back, peak tracking, the
// reserve-then-alloc rule under concurrency (no overshoot), below-zero clamping, every refusal counter, the
// per-client pools at the #17 values, and the sysctl block.
#include <atomic>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#include "harness.h"

using namespace phx;
using namespace phx::test;

static void testChargeUncharge() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    mm::WiredBudget b;
    b.init(os);
    CHECK_EQ(b.bytes(), 0); CHECK_EQ(b.peak(), 0); CHECK_EQ(b.capMb(), mm::kDefaultCapMb);
    CHECK(b.charge(1ull << 20));
    CHECK_EQ(b.bytes(), 1 << 20); CHECK_EQ(b.peak(), 1 << 20);
    CHECK(b.charge(2ull << 20));
    CHECK_EQ(b.bytes(), 3 << 20); CHECK_EQ(b.peak(), 3 << 20);
    b.uncharge(1ull << 20);
    CHECK_EQ(b.bytes(), 2 << 20); CHECK_EQ(b.peak(), 3 << 20);   // peak stays
    b.uncharge(2ull << 20);
    CHECK_EQ(b.bytes(), 0);
    CHECK_EQ(b.refusals(mm::Refusal::Cap), 0);
    // the cap: a charge that would cross it is refused and nothing is reserved
    b.setCapMb(4);
    CHECK(b.charge(3ull << 20));
    CHECK(!b.charge(2ull << 20));
    CHECK_EQ(b.bytes(), 3 << 20);                               // rolled back
    CHECK_EQ(b.refusals(mm::Refusal::Cap), 1);
    CHECK(b.charge(1ull << 20));                                // exactly at the cap is fine
    CHECK_EQ(b.bytes(), 4 << 20);
    b.uncharge(3ull << 20); b.uncharge(1ull << 20);
    CHECK_EQ(b.bytes(), 0);
    b.setCapMb(0);                                              // 0 = no cap
    CHECK(b.charge(1ull << 30));
    b.uncharge(1ull << 30);
    CHECK_EQ(b.bytes(), 0);
    // below zero is clamped at zero (and logged once), never wrapped to a huge total
    b.uncharge(1ull << 20);
    CHECK_EQ(b.bytes(), 0);
    CHECK(b.charge(1ull << 20));                                // a wrapped counter would refuse this
    b.uncharge(1ull << 20);
    // every refusal counter is distinct (Cap was already used once above)
    const char *names[] = {"a", "b", "c", "d", "e", "f", "g", "h", "i"};
    for (uint32_t i = 0; i < mm::kRefusalCount; i++) b.refused(static_cast<mm::Refusal>(i), names[i], 4096);
    for (uint32_t i = 0; i < mm::kRefusalCount; i++)
        CHECK_EQ(b.refusals(static_cast<mm::Refusal>(i)), i == static_cast<uint32_t>(mm::Refusal::Cap) ? 2 : 1);
    phx_os_ctx_destroy(os);
}

// The log callback captures refusal lines without a ctx (the kext logs with the process name; here no proc).
static void testRefusalLog() {
    std::vector<std::string> lines;
    mm::WiredBudget b;
    b.init(nullptr, [](void *u, const char *l) { static_cast<std::vector<std::string> *>(u)->push_back(l); }, &lines);
    b.setCapMb(1);
    b.refused(mm::Refusal::Vis, "CPU-visible VRAM", 4096);
    CHECK(!b.charge(2ull << 20));
    CHECK_EQ(lines.size(), 2u);
    CHECK(lines[0].find("CPU-visible VRAM refused 4 KiB") != std::string::npos);
    CHECK(lines[1].find("phx_mem_cap_mb refused 2048 KiB") != std::string::npos);
    CHECK(lines[1].find("cap 1 MiB") != std::string::npos);
    // only the first 32 refusals are logged
    for (int i = 0; i < 100; i++) b.refused(mm::Refusal::Gtt, "GTT", 4096);
    CHECK_EQ(lines.size(), 32u);
}

// Two clients allocating at once cannot both be told yes against a total the other has not added to yet: the bytes
// are reserved first and rolled back if the cap says no. 8 threads x 1000 charges of 1 MiB against a 4000 MiB cap:
// exactly 4000 succeed and the total is exactly 4000 MiB.
static void testConcurrentCap() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    mm::WiredBudget b; b.init(os); b.setCapMb(4000);
    std::atomic<int> ok{0}, no{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 8; t++) th.emplace_back([&] {
        for (int i = 0; i < 1000; i++) { if (b.charge(1ull << 20)) ok++; else no++; }
    });
    for (auto &x : th) x.join();
    CHECK_EQ(ok.load(), 4000);
    CHECK_EQ(no.load(), 4000);
    CHECK_EQ(b.bytes(), 4000ll << 20);
    CHECK_EQ(b.peak(), 4000ll << 20);
    CHECK_EQ(b.refusals(mm::Refusal::Cap), 4000);
    phx_os_ctx_destroy(os);
}

// Through the table: a wired BO is charged when made and uncharged when released (a zombie stays charged: its
// memory is still wired); a high-UMA BO is never charged; a host import is charged; an alloc failure rolls back.
static void testThroughTable() {
    SimDev dev;
    dev.pool.setMode(1);
    mm::BoTable *t = dev.newTable();
    auto mk = [&](uint64_t bytes, uint64_t dom, uint64_t fl) {
        mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, bt = 0;
        CHECK(t->create(mm::BoCreateIn{bytes, 0, dom, fl}, &h, &sz, &d, &bt) == Status::Ok); return h; };
    mm::BoHandle g = mk(4096, mm::kDomainGtt, 0);
    CHECK_EQ(dev.budget.bytes(), 4096);
    mm::BoHandle u = mk(4096, mm::kDomainVram, mm::kCreateNoCpuAccess);
    t->lock(); CHECK(t->lookup(u)->backing == mm::Backing::Uma); t->unlock();
    CHECK_EQ(dev.budget.bytes(), 4096);                                   // UMA: not counted
    mm::BoHandle v = mk(8192, mm::kDomainVram, 0);                        // CPU-visible VRAM: wired
    CHECK_EQ(dev.budget.bytes(), 4096 + 8192);
    // a zombie stays charged until reaped
    dev.gpu.retired = 0;
    CHECK_EQ(t->free(mm::toUserspace(g), 5), Status::Ok);
    CHECK_EQ(dev.budget.bytes(), 4096 + 8192);
    dev.gpu.retired = 5; t->reapRetired(5);
    CHECK_EQ(dev.budget.bytes(), 8192);
    CHECK_EQ(t->free(mm::toUserspace(v), 0), Status::Ok);
    CHECK_EQ(dev.budget.bytes(), 0);
    // a host import is charged while prepared
    uint8_t *page = nullptr; CHECK_EQ(posix_memalign(reinterpret_cast<void **>(&page), 4096, 4096), 0);
    mm::BoHandle h{}; CHECK_EQ(t->importHost(reinterpret_cast<uint64_t>(page), 4096, (void *)1, &h), Status::Ok);
    CHECK_EQ(dev.budget.bytes(), 4096);
    CHECK_EQ(t->free(mm::toUserspace(h), 0), Status::Ok);
    CHECK_EQ(dev.budget.bytes(), 0);
    free(page);
    // the cap refuses at the table: NoMemory, Cap counter, nothing reserved, handle not consumed
    dev.budget.setCapMb(1);
    mm::BoHandle x{}; uint64_t sz = 0; uint32_t d = 0, bt = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{2ull << 20, 0, mm::kDomainGtt, 0}, &x, &sz, &d, &bt), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Cap), 1);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(t->stats().freeSlots, mm::kMaxBos - 2);   // the UMA BO `u` is still live; the refused create took no slot
    // a kernel allocation failure uncharges what was charged
    dev.budget.setCapMb(0);
    phx_os_sim_fail_next_alloc(dev.os, 1);
    CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, mm::kDomainGtt, 0}, &x, &sz, &d, &bt), Status::NoMemory);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Alloc), 1);
    CHECK_EQ(t->stats().freeSlots, mm::kMaxBos - 2);
    // closeAll takes everything back, UMA BO included
    t->closeAll();
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(t->stats().freeSlots, mm::kMaxBos - 1);
    dev.deleteTable(t);
    dev.expectNoLeaks();
}

// The #17 pools: with the budget module's Budgets a client gets 1 GiB visible / 3 GiB wired high / 2 GiB GTT /
// 512 MiB per BO, and the refusals name the pool that said no.
static void testBudgets17() {
    SimDev dev;
    mm::Budgets b17;   // the #17 values
    b17.visTotal = 1024ull << 20; b17.hiTotal = 3072ull << 20; b17.gttCap = 2048ull << 20; b17.gttMaxBo = 512ull << 20;
    mm::BoTable *t = dev.newTable(b17);
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, bt = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{256ull << 20, 0, mm::kDomainGtt, 0}, &h, &sz, &d, &bt), Status::Ok);   // > live's 256 MiB cap... at it
    CHECK_EQ(t->create(mm::BoCreateIn{(512ull << 20) + 4096, 0, mm::kDomainGtt, 0}, &h, &sz, &d, &bt), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Gtt), 1);
    // the live pools refuse the same BO
    mm::BoTable *live = dev.newTable();   // live Budgets
    CHECK_EQ(live->create(mm::BoCreateIn{257ull << 20, 0, mm::kDomainGtt, 0}, &h, &sz, &d, &bt), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Gtt), 2);
    // sysctl block: 13 defs, names and variables
    phx_os_sysctl_def defs[16];
    CHECK_EQ(dev.budget.fillSysctls(defs, 16), 12u);   // bytes, peak, cap_mb + 9 refusal counters
    CHECK(strcmp(defs[0].name, "phx_mem_bytes") == 0 && defs[0].type == 'q' && defs[0].var != nullptr);
    CHECK_EQ(*static_cast<int64_t *>(defs[0].var), dev.budget.bytes());   // the variable the sysctl reads is the live counter
    CHECK_EQ(*static_cast<int32_t *>(defs[2].var), dev.budget.capMb());
    CHECK(strcmp(defs[2].name, "phx_mem_cap_mb") == 0 && defs[2].type == 'i');
    CHECK(strcmp(defs[11].name, "phx_mem_ref_host") == 0);
    CHECK_EQ(dev.budget.fillSysctls(defs, 11), 0u);   // too small: nothing written
    live->closeAll(); t->closeAll();
    dev.deleteTable(live); dev.deleteTable(t);
    dev.expectNoLeaks();
}

int main() {
    testChargeUncharge();
    testRefusalLog();
    testConcurrentCap();
    testThroughTable();
    testBudgets17();
    printf("test_budgets: OK\n");
    return 0;
}
