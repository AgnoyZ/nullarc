// SPDX-License-Identifier: MIT
// tsan_log_ring.cpp — gate G3 for Item 268 Part A: the log ring under ThreadSanitizer.
// One set of writers publishes into a single Ring while reader threads snapshot and read entries concurrently, and
// a second phase drives the backend_sim phx_os_log path from several threads at once. TSan must report 0 races:
// every slot field is accessed through the compiler's __atomic_* builtins (seqlock + per-slot CAS).
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "os_sim_harness.h"
#include "phx_log_ring.h"

using namespace phx;

static const char *patternOf(int t) {
    static const char *patterns[3] = {
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
        "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB",
        "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC",
    };
    return patterns[t % 3];
}

int main() {
    logring::Ring r{};
    constexpr int kThreads = 3;
    constexpr int kWrites = 6000;
    std::atomic<int> stop{0};
    std::atomic<long> bad{0};
    std::atomic<long> valid{0};

    std::thread readers[2];
    for (int rd = 0; rd < 2; rd++) {
        readers[rd] = std::thread([&, rd] {
            uint64_t cursor = 1;
            while (!stop.load(std::memory_order_acquire)) {
                const phx_log_ring_info info = r.info();
                if (!info.last_seq) continue;
                if (cursor < info.first_seq || cursor > info.last_seq) cursor = info.first_seq;
                phx_log_ring_entry e{};
                if (r.readEntry(cursor, &e)) {
                    bool ok = false;
                    for (int t = 0; t < kThreads; t++)
                        if (std::strcmp(e.text, patternOf(t)) == 0 && e.level == static_cast<uint8_t>('A' + t))
                            ok = true;
                    if (ok) valid.fetch_add(1); else bad.fetch_add(1);
                    cursor++;
                } else {
                    cursor = (rd == 0) ? cursor + 1 : info.first_seq;
                }
            }
        });
    }

    std::thread writers[kThreads];
    for (int t = 0; t < kThreads; t++) {
        writers[t] = std::thread([&, t] {
            for (int k = 0; k < kWrites; k++) r.write(static_cast<char>('A' + t), patternOf(t));
        });
    }
    for (auto &w : writers) w.join();
    stop.store(1, std::memory_order_release);
    for (auto &rd : readers) rd.join();
    CHECK_EQ(bad.load(), 0l);
    CHECK(valid.load() > 0);
    CHECK_EQ(r.info().last_seq, static_cast<uint64_t>(kThreads * kWrites));

    // Phase 2: the sim backend's phx_os_log (which formats + records into its static ring) from several threads.
    struct phx_os_pci_info pci{};
    phx_os_ctx *os = phx_os_ctx_create(&pci);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 12;
    phx_os_sim_configure(os, &cfg);
    phx_log_ring_info before{};
    CHECK(phx_log_ring_get_info(&before));
    std::thread loggers[4];
    for (int t = 0; t < 4; t++) {
        loggers[t] = std::thread([&, t] {
            for (int k = 0; k < 500; k++) phx_os_log(os, PHX_OS_LOG_INFO, "tsan logger %d line %d", t, k);
        });
    }
    for (auto &l : loggers) l.join();
    phx_log_ring_info after{};
    CHECK(phx_log_ring_get_info(&after));
    CHECK_EQ(after.last_seq, before.last_seq + 4ull * 500ull);
    for (uint64_t seq = after.first_seq; seq <= after.last_seq; seq++) {
        phx_log_ring_entry e{};
        if (!phx_log_ring_read(seq, &e)) continue;
        CHECK(std::strncmp(e.text, "tsan logger ", 12) == 0);
        CHECK(std::strlen(e.text) < sizeof(e.text));
    }
    phx_os_ctx_destroy(os);
    printf("tsan_log_ring: OK\n");
    return 0;
}
