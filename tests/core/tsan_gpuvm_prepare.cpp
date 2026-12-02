// SPDX-License-Identifier: MIT
// tsan_gpuvm_prepare.cpp — gate G3 for the RC4 race: Space::prepareRange() against Space::walk().
//
// On live 6CDF4F65 (and in the v2 shell before the fix) spacePrepare() called Space::prepareRange() with NO lock
// held, and prepareRange() read `used` directly, while mapSys/mapUma call Space::walk() under gpuLock and advance
// `used`. That is a data race on the reservation computation. The fix: the shell takes `usedTables()` under
// gpuLock (the same lock walk() writes under) and prepareRange() consumes only that snapshot.
//
// This test drives exactly that pattern: one preparer thread snapshots `used` under gpuLock and calls
// prepareRange(va, bytes, snapshot) in a tight loop, while three mapper threads walk/map/unmap pages of the same
// Space under gpuLock. TSan must report zero races (and a regression that reads `used` in prepareRange again
// fails here: the plain read would race the atomic store in walk).
#include <atomic>
#include <thread>

#include "harness.h"
#include "phx_vm.h"

using namespace phx;
using namespace phx::vm;

static uint64_t encodePage(void *, uint64_t off) { return off | 0x77ull; }   // a valid leaf; the walk's shape runs

int main() {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);

    Space s;
    CHECK_EQ(s.init(os), Status::Ok);
    CHECK_EQ(s.acquire(os, 64), Status::Ok);              // 1 + 4*64 = 257 tables reserved: the walk never allocates
    phx_os_mutex *gpu = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
    CHECK(gpu);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> maps{0}, prepares{0};

    // The preparer: the spacePrepare() pattern, verbatim — snapshot under gpuLock, reserve outside it.
    std::thread preparer([&] {
        for (int i = 0; i < 60000; i++) {
            phx_os_mutex_lock(gpu);
            const uint32_t usedNow = s.usedTables();
            phx_os_mutex_unlock(gpu);
            CHECK_EQ(s.prepareRange(0x400000000ull, 2ull << 20, usedNow), Status::Ok);
            prepares.fetch_add(1, std::memory_order_relaxed);
        }
        stop.store(true, std::memory_order_release);
    });

    // The mappers: map + unmap one page of the same Space under gpuLock, each in its own 2 MiB window.
    std::thread mappers[3];
    for (int t = 0; t < 3; t++)
        mappers[t] = std::thread([&, t] {
            const uint64_t va = 0x100000000ull + static_cast<uint64_t>(t) * (2ull << 20);
            uint64_t n = 0;
            while (!stop.load(std::memory_order_acquire) && n < 60000) {
                phx_os_mutex_lock(gpu);
                const Status st = s.mapEncoded(va, 0, kPageBytes, encodePage, nullptr);
                phx_os_mutex_unlock(gpu);
                CHECK_EQ(st, Status::Ok);
                phx_os_mutex_lock(gpu);
                CHECK_EQ(s.unmap(va, kPageBytes), Status::Ok);
                phx_os_mutex_unlock(gpu);
                n++;
            }
            maps.fetch_add(n, std::memory_order_relaxed);
        });
    for (auto &th : mappers) th.join();
    preparer.join();

    CHECK(prepares.load() > 0);
    CHECK(maps.load() > 0);
    CHECK(s.usedTables() >= 1u && s.usedTables() <= s.reserved);
    phx_os_mutex_lock(gpu);
    s.resetTables();                                       // the vmidFree shape, under the same lock
    phx_os_mutex_unlock(gpu);
    s.releaseChunks();
    phx_os_mutex_free(gpu);
    CHECK(phx_os_sim_last_violation(os) == nullptr);
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("tsan_gpuvm_prepare: OK (%llu prepares, %llu maps)\n", (unsigned long long)prepares.load(),
           (unsigned long long)maps.load());
    return 0;
}
