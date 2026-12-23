// SPDX-License-Identifier: MIT
// test_log_ring.cpp — Item 268 Part A: the bounded, allocation-free, lock-free static log ring (phx_log_ring.h).
// Covers monotonic sequence numbers, wraparound (> 64 entries), truncation, concurrent reader/writer safety, zero
// heap allocation, and the backend_sim phx_os_log recording path. Pure userspace (ASan/UBSan).
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "os_sim_harness.h"
#include "phx_log_ring.h"

using namespace phx;

// Count global heap allocations so the ring's write/read paths can be proven allocation-free.
static std::atomic<long> g_newCalls{0};
void *operator new(std::size_t n) {
    g_newCalls.fetch_add(1, std::memory_order_relaxed);
    void *p = std::malloc(n ? n : 1);
    if (!p) std::abort();   // -fno-exceptions: the test harness has no recovery path
    return p;
}
void *operator new[](std::size_t n) { return operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

static void testBasicsAndSize() {
    CHECK_EQ(sizeof(phx_log_ring_entry), 192u);
    CHECK_EQ(sizeof(logring::Slot), 192u);
    CHECK_EQ(sizeof(logring::Ring), logring::kSlots * logring::kSlotBytes + sizeof(uint64_t));
    CHECK_EQ(logring::kSlots * logring::kSlotBytes, 12u * 1024u);   // 12 KiB static BSS

    logring::Ring r{};
    phx_log_ring_info i{};
    phx_log_ring_entry e{};
    i = r.info();
    CHECK_EQ(i.last_seq, 0ull);
    CHECK_EQ(i.first_seq, 0ull);
    CHECK_EQ(i.count, 0u);
    CHECK_EQ(i.capacity, logring::kSlots);
    CHECK(!r.readEntry(1, &e));
    CHECK(!r.readEntry(0, &e));

    r.write('I', "hello world");
    i = r.info();
    CHECK_EQ(i.last_seq, 1ull);
    CHECK_EQ(i.first_seq, 1ull);
    CHECK_EQ(i.count, 1u);
    CHECK(r.readEntry(1, &e));
    CHECK_EQ(e.seq, 1ull);
    CHECK_EQ(e.level, static_cast<uint8_t>('I'));
    CHECK(std::strcmp(e.text, "hello world") == 0);
    for (int k = 0; k < 7; k++) CHECK_EQ(e.reserved[k], 0u);
    CHECK(!r.readEntry(2, &e));
    CHECK(!r.readEntry(0, &e));

    r.write('E', "an error");
    r.write('D', "a debug line");
    CHECK(r.readEntry(2, &e) && e.level == 'E' && std::strcmp(e.text, "an error") == 0);
    CHECK(r.readEntry(3, &e) && e.level == 'D' && std::strcmp(e.text, "a debug line") == 0);
    printf("  basics + 12 KiB layout: OK\n");
}

static void testWraparoundAndMonotonic() {
    logring::Ring r{};
    char buf[64];
    for (uint64_t n = 1; n <= 100; n++) {
        std::snprintf(buf, sizeof(buf), "line-%llu", static_cast<unsigned long long>(n));
        r.write('I', buf);
    }
    const phx_log_ring_info i = r.info();
    CHECK_EQ(i.last_seq, 100ull);
    CHECK_EQ(i.first_seq, 37ull);      // 100 - 64 + 1
    CHECK_EQ(i.count, 64u);
    CHECK_EQ(i.capacity, 64u);

    // Evicted entries are gone; retained entries are readable in strictly monotonic sequence order.
    phx_log_ring_entry e{};
    CHECK(!r.readEntry(36, &e));
    uint64_t prev = 0;
    for (uint64_t seq = 37; seq <= 100; seq++) {
        CHECK(r.readEntry(seq, &e));
        CHECK_EQ(e.seq, seq);
        CHECK(e.seq > prev);
        prev = e.seq;
        std::snprintf(buf, sizeof(buf), "line-%llu", static_cast<unsigned long long>(seq));
        CHECK(std::strcmp(e.text, buf) == 0);
        CHECK_EQ(e.level, static_cast<uint8_t>('I'));
    }
    CHECK(!r.readEntry(101, &e));
    printf("  wraparound (>64) + monotonic sequence numbers: OK\n");
}

static void testTruncation() {
    logring::Ring r{};
    char longBuf[300];
    std::memset(longBuf, 'Z', sizeof(longBuf));
    longBuf[sizeof(longBuf) - 1] = 0;
    r.write('E', longBuf);
    phx_log_ring_entry e{};
    CHECK(r.readEntry(1, &e));
    CHECK_EQ(std::strlen(e.text), static_cast<size_t>(logring::kTextBytes - 1));   // 175
    CHECK_EQ(e.text[logring::kTextBytes - 1], 0);
    for (uint32_t k = 0; k < logring::kTextBytes - 1; k++) CHECK_EQ(e.text[k], 'Z');

    // Exactly the maximum length survives intact; the next character is truncated and NUL terminated.
    char maxBuf[180];
    std::memset(maxBuf, 'A', sizeof(maxBuf));
    maxBuf[logring::kTextBytes - 1] = 'B';       // char 175: must be truncated
    maxBuf[logring::kTextBytes] = 0;
    r.write('I', maxBuf);
    CHECK(r.readEntry(2, &e));
    CHECK_EQ(e.text[logring::kTextBytes - 1], 0);
    for (uint32_t k = 0; k < logring::kTextBytes - 1; k++) CHECK_EQ(e.text[k], 'A');

    // Empty and NULL text are stored as an empty NUL-terminated string, never stale bytes.
    r.write('D', "");
    CHECK(r.readEntry(3, &e));
    CHECK_EQ(e.text[0], 0);
    r.write('D', nullptr);
    CHECK(r.readEntry(4, &e));
    CHECK_EQ(e.text[0], 0);
    printf("  truncation + NUL termination: OK\n");
}

static void testNoHeapAllocation() {
    logring::Ring r{};
    char buf[128];
    for (int k = 0; k < 100; k++) {
        std::snprintf(buf, sizeof(buf), "alloc-check-%d", k);
        r.write('I', buf);
    }
    phx_log_ring_entry e{};
    const long before = g_newCalls.load();
    for (int k = 0; k < 500; k++) {
        std::snprintf(buf, sizeof(buf), "steady-%d", k);
        r.write('I', buf);
        const phx_log_ring_info i = r.info();
        (void)r.readEntry(i.last_seq, &e);
        (void)r.readEntry(i.first_seq, &e);
    }
    const long after = g_newCalls.load();
    CHECK_EQ(after - before, 0l);
    printf("  zero heap allocation: OK\n");
}

static const char *patternOf(int t) {
    static const char *patterns[4] = {
        "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
        "1111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111111",
        "2222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222222",
        "3333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333333",
    };
    return patterns[t & 3];
}
static char levelOf(int t) { return "EIDD"[t & 3]; }

static void testConcurrentReaderWriter() {
    logring::Ring r{};
    constexpr int kThreads = 4;
    constexpr int kWritesPerThread = 4000;
    std::atomic<int> stop{0};
    std::atomic<long> validReads{0};
    std::atomic<long> badReads{0};

    std::thread readers[2];
    for (int rd = 0; rd < 2; rd++) {
        readers[rd] = std::thread([&, rd] {
            uint64_t cursor = 1;
            while (!stop.load(std::memory_order_acquire)) {
                const phx_log_ring_info info = r.info();
                if (!info.last_seq) continue;
                if (cursor < info.first_seq) cursor = info.first_seq;
                if (cursor > info.last_seq) cursor = info.first_seq;
                phx_log_ring_entry e{};
                if (r.readEntry(cursor, &e)) {
                    int match = -1;
                    for (int t = 0; t < kThreads; t++)
                        if (std::strcmp(e.text, patternOf(t)) == 0) { match = t; break; }
                    // A torn entry would mix a level from one writer with text from another (or corrupt bytes).
                    if (match < 0 || e.level != static_cast<uint8_t>(levelOf(match)) ||
                        std::strlen(e.text) != 154)
                        badReads.fetch_add(1);
                    else
                        validReads.fetch_add(1);
                    cursor++;
                } else {
                    cursor = (rd == 0) ? (cursor + 1) : info.first_seq;
                }
            }
        });
    }

    std::thread writers[kThreads];
    for (int t = 0; t < kThreads; t++) {
        writers[t] = std::thread([&, t] {
            for (int k = 0; k < kWritesPerThread; k++) r.write(levelOf(t), patternOf(t));
        });
    }
    for (auto &w : writers) w.join();
    stop.store(1, std::memory_order_release);
    for (auto &rd : readers) rd.join();

    const phx_log_ring_info i = r.info();
    CHECK_EQ(i.last_seq, static_cast<uint64_t>(kThreads * kWritesPerThread));
    CHECK_EQ(i.count, 64u);
    CHECK_EQ(badReads.load(), 0l);
    CHECK(validReads.load() > 0);
    // The final 64 entries are all readable and untorn after the writers stopped.
    for (uint64_t seq = i.first_seq; seq <= i.last_seq; seq++) {
        phx_log_ring_entry e{};
        CHECK(r.readEntry(seq, &e));
        int match = -1;
        for (int t = 0; t < kThreads; t++)
            if (std::strcmp(e.text, patternOf(t)) == 0) { match = t; break; }
        CHECK(match >= 0);
        CHECK_EQ(e.level, static_cast<uint8_t>(levelOf(match)));
    }
    printf("  concurrent reader/writer safety: OK (%ld valid reads)\n", validReads.load());
}

static void testBackendSimRecordsLog() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 12;
    phx_os_sim_configure(os, &cfg);
    phx_log_ring_info before{};
    CHECK(phx_log_ring_get_info(&before));
    phx_os_log(os, PHX_OS_LOG_ERROR, "boom %d", 42);
    phx_os_log(os, PHX_OS_LOG_INFO, "info line");
    phx_os_log(os, PHX_OS_LOG_DEBUG, "debug line");
    phx_log_ring_info after{};
    CHECK(phx_log_ring_get_info(&after));
    CHECK_EQ(after.last_seq, before.last_seq + 3ull);
    phx_log_ring_entry e{};
    CHECK(phx_log_ring_read(before.last_seq + 1, &e));
    CHECK_EQ(e.level, static_cast<uint8_t>('E'));
    CHECK(std::strcmp(e.text, "boom 42") == 0);
    CHECK(phx_log_ring_read(before.last_seq + 2, &e));
    CHECK_EQ(e.level, static_cast<uint8_t>('I'));
    CHECK(std::strcmp(e.text, "info line") == 0);
    CHECK(phx_log_ring_read(before.last_seq + 3, &e));
    CHECK_EQ(e.level, static_cast<uint8_t>('D'));
    CHECK(std::strcmp(e.text, "debug line") == 0);
    phx_os_ctx_destroy(os);
    printf("  backend_sim phx_os_log recording: OK\n");
}

int main() {
    testBasicsAndSize();
    testWraparoundAndMonotonic();
    testTruncation();
    testNoHeapAllocation();
    testConcurrentReaderWriter();
    testBackendSimRecordsLog();
    printf("test_log_ring: OK\n");
    return 0;
}
