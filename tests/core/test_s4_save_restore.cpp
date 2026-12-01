// SPDX-License-Identifier: MIT
// test_s4_save_restore.cpp — the high-UMA half of S4 (PR #20, ported): save copies every live slot out through WC
// windows and holds the copies; restore writes them back and flushes BEFORE the mapping goes (the dirty-cache
// NEGATIVE test: a restore that skips the publish leaves the GPU reading what the firmware left); abort drops
// the copies and restores nothing; the cap fails closed; a copy allocation failure fails closed; an orphaned copy
// is never written back; a free during the hold is deferred and goes through afterwards; failClosed trips the
// pool and revokes the window through the callback.
#include "harness.h"

using namespace phx;
using namespace phx::test;

static phx::uma::HighUmaAllocator::Allocation allocBytes(SimDev &dev, uint64_t bytes, uint64_t ownerId = 1) {
    phx::uma::HighUmaAllocator::Allocation a{};
    CHECK(dev.pool.alloc(ownerId, bytes, 4096, &a) == Status::Ok);
    return a;
}
static void gpuFill(SimDev &dev, const phx::uma::HighUmaAllocator::Allocation &a, uint8_t v) {
    std::vector<uint8_t> d(a.bytes, v);
    phx_os_sim_carveout_gpu_write(dev.os, a.vramOffset - SimDev::kPilotOff, d.data(), a.bytes);
}
static uint8_t gpuByte(SimDev &dev, const phx::uma::HighUmaAllocator::Allocation &a, uint64_t off = 0) {
    return gpuView(dev.os)[a.vramOffset - SimDev::kPilotOff + off];
}
// what a suspend does to the carve-out: the GPU's power is lost, the firmware leaves whatever it leaves
static void firmwareClobbers(SimDev &dev) {
    std::vector<uint8_t> junk(SimDev::kPilotBytes, 0xC5);
    phx_os_sim_carveout_gpu_write(dev.os, 0, junk.data(), junk.size());
}

static void testSaveRestoreRoundTrip() {
    SimDev dev(false /*dirty cache*/, true /*s4*/);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 4096);
    auto b = allocBytes(dev, 1ull << 20);
    gpuFill(dev, a, 0xA1); gpuFill(dev, b, 0xB2);
    uint32_t entries = 0; uint64_t held = 0;
    dev.s4.mirrorStats(&entries, &held);
    CHECK_EQ(entries, 2u); CHECK_EQ(held, 0ull);              // the mirror follows the pool
    // save: the hold starts, every live slot gets a copy
    CHECK(dev.s4.save() == Status::Ok);
    CHECK(dev.s4.suspended());
    CHECK(dev.pool.suspended());
    dev.s4.mirrorStats(&entries, &held);
    CHECK_EQ(entries, 2u); CHECK_EQ(held, a.bytes + b.bytes);
    CHECK_EQ(dev.s4.heldSlots(), 2u);
    CHECK_EQ(dev.s4.counters().savedBos, 2);
    CHECK_EQ(dev.s4.counters().savedBytes, static_cast<int64_t>(a.bytes + b.bytes));
    // while suspended: no new allocation, a free is deferred
    phx::uma::HighUmaAllocator::Allocation c{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &c) == Status::NoMemory);
    // the power is lost: the carve-out is garbage
    firmwareClobbers(dev);
    CHECK_EQ(gpuByte(dev, a), 0xC5u);
    // restore: the saved bytes come back
    CHECK(dev.s4.restore() == Status::Ok);
    CHECK(!dev.s4.suspended());
    CHECK_EQ(gpuByte(dev, a), 0xA1u); CHECK_EQ(gpuByte(dev, a, 4095), 0xA1u);
    CHECK_EQ(gpuByte(dev, b), 0xB2u); CHECK_EQ(gpuByte(dev, b, b.bytes - 1), 0xB2u);
    CHECK_EQ(dev.s4.counters().restoredBos, 2);
    dev.s4.mirrorStats(&entries, &held);
    CHECK_EQ(held, 0ull);                                     // every copy released after the restore
    // a repeated save (second setPowerState(0) before any wake) saves nothing new but reports what it holds
    CHECK(dev.s4.save() == Status::Ok);
    CHECK_EQ(dev.s4.heldSlots(), 2u);
    CHECK(dev.s4.abort() == Status::Ok);
    dev.s4.mirrorStats(&entries, &held); CHECK_EQ(held, 0ull);
    // the pool is still healthy and the allocations are still the pool's
    CHECK(!dev.pool.stats().faulted); CHECK_EQ(dev.pool.stats().liveCount, 2u);
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);
    CHECK(dev.pool.free(1, b.slot, b.serial, 0) == Status::Ok);
    dev.expectNoLeaks();
}

// The dirty-cache negative test, on the restore path. With the dirty-line model on, a restore that writes the
// carve-out through the WC window and closes it WITHOUT the WB_INV leaves the lines dirty: the GPU then reads the
// firmware's bytes (the lines were never published) and, later, the eviction overwrites whatever the GPU wrote.
// The live umaCopyRange publishes before release; replaying the step without it shows the corruption.
static void testRestoreWithoutPublishCorrupts() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.dirty_cache = 1; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    const uint64_t kCarve = 0x300000000ull;
    phx_os_sim_carveout_set(os, kCarve, 4096);
    std::vector<uint8_t> saved(4096), firmware(4096, 0xC5);
    for (uint32_t i = 0; i < 4096; i++) saved[i] = static_cast<uint8_t>(i * 7);
    phx_os_sim_carveout_gpu_write(os, 0, firmware.data(), 4096);   // after the power loss
    // (1) the buggy restore: copy through the WC window, close, no publish
    {
        phx_os_mem *w = nullptr;
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &w), 0);
        struct phx_os_mem_info wi{}; CHECK_EQ(phx_os_mem_info(os, w, 0, &wi), 0);
        memcpy(wi.kva, saved.data(), 4096);
        phx_os_mem_free(os, w);
        CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 64u);
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0xC5u);          // the GPU reads the firmware's bytes
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[1], 0xC5u);
    }
    // (2) the live umaCopyRange: copy, WB_INV while the mapping is live, then close
    phx_os_sim_carveout_set(os, kCarve, 4096);
    phx_os_sim_carveout_gpu_write(os, 0, firmware.data(), 4096);
    phx_os_sim_reset_wc_closed_dirty_lines(os);
    {
        phx_os_mem *w = nullptr;
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &w), 0);
        struct phx_os_mem_info wi{}; CHECK_EQ(phx_os_mem_info(os, w, 0, &wi), 0);
        memcpy(wi.kva, saved.data(), 4096);
        __asm__ __volatile__("sfence" ::: "memory");
        CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WB_INV, wi.kva, 4096), 0);
        __asm__ __volatile__("mfence" ::: "memory");
        phx_os_mem_free(os, w);
        CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 0u);
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], saved[0]);        // restored, as the GPU must see it
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[4095], saved[4095]);
    }
    uint32_t obj; uint64_t bytes; phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u);
    phx_os_ctx_destroy(os);
}

// ...and the same through the pool's own S4 with the model on: save -> clobber -> restore gives the saved bytes back.
static void testRoundTripDirtyModel() {
    SimDev dev(true /*dirty cache*/, true /*s4*/);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 8192);
    std::vector<uint8_t> pat(8192);
    for (uint32_t i = 0; i < 8192; i++) pat[i] = static_cast<uint8_t>(i * 13);
    phx_os_sim_carveout_gpu_write(dev.os, a.vramOffset - SimDev::kPilotOff, pat.data(), 8192);
    CHECK(dev.s4.save() == Status::Ok);
    firmwareClobbers(dev);
    CHECK(dev.s4.restore() == Status::Ok);
    const uint8_t *g = gpuView(dev.os);
    for (uint32_t i = 0; i < 8192; i++) CHECK_EQ(g[a.vramOffset - SimDev::kPilotOff + i], pat[i]);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(dev.os), 0u);   // nothing was closed dirty, anywhere
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);
    dev.expectNoLeaks();
}

static void testAbortRestoresNothing() {
    SimDev dev(false, true);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 4096);
    gpuFill(dev, a, 0x11);
    CHECK(dev.s4.save() == Status::Ok);
    // the GPU stayed up: the carve-out still holds 0x11, but say it changed: abort must NOT overwrite it
    gpuFill(dev, a, 0x22);
    CHECK(dev.s4.abort() == Status::Ok);
    CHECK_EQ(gpuByte(dev, a), 0x22u);
    CHECK(!dev.s4.suspended());
    CHECK(dev.gpu.revoked.empty());                          // no fail-closed
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);
    dev.expectNoLeaks();
}

static void testCapFailsClosed() {
    SimDev dev(false, true);
    dev.pool.setMode(1);
    dev.s4.setCapMb(1);                                      // 1 MiB cap
    auto a = allocBytes(dev, 2ull << 20);                    // over the cap
    gpuFill(dev, a, 0x33);
    CHECK(dev.s4.save() == Status::Faulted);
    CHECK(dev.pool.stats().faulted);                         // tripped
    CHECK_EQ(dev.gpu.revoked.size(), 1u);                    // every PTE into the window revoked
    CHECK_EQ(dev.gpu.revoked[0].first, SimDev::kFbPhys + SimDev::kPilotOff);
    CHECK_EQ(dev.gpu.revoked[0].second, SimDev::kFbPhys + SimDev::kPilotOff + SimDev::kPilotBytes);
    CHECK_EQ(dev.s4.counters().fails, 1);
    // a faulted pool: nothing more is given out, nothing is encoded
    phx::uma::HighUmaAllocator::Allocation b{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &b) == Status::NoMemory);
    uint64_t pte = 0; CHECK(!dev.pool.encodePagePte(1, a.slot, a.serial, 0, true, &pte));
    dev.s4.abort();
    dev.expectNoLeaks();
}

static void testCopyAllocFailureFailsClosed() {
    SimDev dev(false, true);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 4096);
    auto b = allocBytes(dev, 4096);
    gpuFill(dev, a, 0x44); gpuFill(dev, b, 0x55);
    // the first copy allocation fails -> every copy released, fail closed
    phx_os_sim_fail_next_alloc(dev.os, 1);
    CHECK(dev.s4.save() == Status::Faulted);
    CHECK(dev.pool.stats().faulted);
    CHECK_EQ(dev.s4.heldSlots(), 0u);
    uint32_t e = 0; uint64_t h = 0; dev.s4.mirrorStats(&e, &h); CHECK_EQ(h, 0ull);
    dev.s4.abort();
    dev.expectNoLeaks();
}

static void testFreeDuringHoldIsDeferred() {
    SimDev dev(false, true);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 4096);
    CHECK(dev.s4.save() == Status::Ok);
    // a free while suspended: Busy now, the slot stays the pool's, released after the hold
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Busy);
    CHECK_EQ(dev.pool.stats().liveCount, 1u);
    CHECK(dev.s4.restore() == Status::Ok);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);                // releaseDeferred ran
    CHECK_EQ(dev.pool.counters().frees, 1);
    uint32_t e = 0; uint64_t h = 0; dev.s4.mirrorStats(&e, &h);
    CHECK_EQ(e, 0u);                                         // the mirror entry is gone
    dev.expectNoLeaks();
}

// An orphan: the slot is given up while its copy is held (a free that passed its check before the hold was
// published). The copy is never written back over a slot the pool no longer has.
static void testOrphanCopyNotRestored() {
    SimDev dev(false, true);
    dev.pool.setMode(1);
    auto a = allocBytes(dev, 4096, 1);
    auto b = allocBytes(dev, 4096, 2);
    gpuFill(dev, a, 0x66); gpuFill(dev, b, 0x77);
    CHECK(dev.s4.save() == Status::Ok);
    CHECK_EQ(dev.s4.heldSlots(), 2u);
    // the pool gives slot `a` up directly (what a racing umaFree did): the mirror entry is now an orphan holding
    // a copy. Through the observer, as the pool would notify it.
    dev.pool.setSuspended(false);                            // the pool's own free needs the hold lifted for this
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);   // onFreed -> slotRemove sees the copy -> orphan
    dev.pool.setSuspended(true);
    // the carve-out changes; restore must write back ONLY b
    firmwareClobbers(dev);
    CHECK(dev.s4.restore() == Status::Ok);
    CHECK_EQ(dev.s4.counters().restoredBos, 1);
    CHECK_EQ(gpuByte(dev, b), 0x77u);
    CHECK_EQ(dev.pool.stats().liveCount, 1u);                // b only
    CHECK(dev.pool.free(2, b.slot, b.serial, 0) == Status::Ok);
    dev.expectNoLeaks();
}

int main() {
    testSaveRestoreRoundTrip();
    testRestoreWithoutPublishCorrupts();
    testRoundTripDirtyModel();
    testAbortRestoresNothing();
    testCapFailsClosed();
    testCopyAllocFailureFailsClosed();
    testFreeDuringHoldIsDeferred();
    testOrphanCopyNotRestored();
    printf("test_s4_save_restore: OK\n");
    return 0;
}
