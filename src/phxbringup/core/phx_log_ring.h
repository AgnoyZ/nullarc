// SPDX-License-Identifier: MIT
// phx_log_ring.h — a bounded, allocation-free, lock-free static log ring (64 slots x 192 B = 12 KiB BSS).
//
// Item 268 (Part A): on this macOS the EFI-injected PhxBringup image's IOLog / os_log lines are dropped by the
// kernel's unified-log sender resolution (OSKext::kextForAddress / __os_trace_addr_in_text_segment), so the kext
// keeps its own copy of every formatted phx[E/I/D] line. This header is pure C++17 over the compiler's __atomic_*
// builtins (no libc, no STL, no allocation, no mutex): usable by backend_iokit.cpp, backend_sim.cpp and offline
// tests alike. The backend owns one static Ring instance (BSS, never stack).
//
// Layout: one slot is 192 bytes: a 64-bit seqlock version, 176 bytes of NUL-padded text (22 x 8-byte words), a
// level byte and 7 bytes of padding. 64 slots are 12 KiB of static storage. Sequence numbers are 1-based and
// monotonic. A slot's version is 0 when never written, even (= seq << 1) when published, and odd while a writer
// owns it. Readers retry a bounded number of times on an in-progress write or a newer sequence, and never read a
// torn entry.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct phx_log_ring_entry {
    uint64_t seq;          /* 1-based monotonic sequence number */
    uint8_t  level;        /* 'E', 'I' or 'D' */
    uint8_t  reserved[7];  /* zero */
    char     text[176];    /* NUL-terminated, truncated to 175 characters */
};

struct phx_log_ring_info {
    uint64_t last_seq;     /* newest sequence number claimed (0 = empty) */
    uint64_t first_seq;    /* oldest sequence number still retained (0 = empty) */
    uint32_t count;        /* retained entries (<= capacity) */
    uint32_t capacity;     /* kSlots (64) */
};

/* Backend-provided read-only accessors over the process-wide static ring (backend_iokit.cpp / backend_sim.cpp).
 * phx_log_ring_get_info fills *out and returns 1 (0 when out is NULL).
 * phx_log_ring_read copies the retained entry with sequence number `seq` and returns 1, or 0 when evicted/absent. */
int phx_log_ring_get_info(struct phx_log_ring_info *out);
int phx_log_ring_read(uint64_t seq, struct phx_log_ring_entry *out);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace phx {
namespace logring {

static constexpr uint32_t kSlots     = 64;
static constexpr uint32_t kTextBytes = 176;
static constexpr uint32_t kSlotBytes = 192;
static constexpr uint32_t kTextWords = kTextBytes / 8;   /* 22 */

struct Slot {
    uint64_t version;               /* seqlock: 0 empty, even = seq << 1, odd = writer active */
    uint64_t text[kTextWords];      /* 176 bytes of text, NUL padded */
    uint8_t  level;
    uint8_t  pad[7];
};

class Ring {
public:
    // Records one formatted line. Bounded and allocation-free: text is truncated to kTextBytes - 1 characters and
    // NUL terminated. Safe from any thread (per-slot CAS + seqlock; no mutex, no allocation).
    void write(char level, const char *text) {
        const uint64_t seq = __atomic_fetch_add(&nextSeq_, 1ull, __ATOMIC_RELAXED) + 1ull;
        Slot &s = slots_[(seq - 1ull) & (kSlots - 1u)];
        // Claim the slot: bump the published even version to odd. A concurrent writer for the same slot (64
        // sequence numbers away) waits here; the critical section is a handful of stores.
        uint64_t v = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
        for (;;) {
            if (!(v & 1ull)) {
                if (__atomic_compare_exchange_n(&s.version, &v, v + 1ull, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    break;
            } else {
                v = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
            }
        }
        uint64_t words[kTextWords] = {};
        if (text) {
            for (uint32_t i = 0; i + 1u < kTextBytes; i++) {
                const char ch = text[i];
                if (!ch) break;
                words[i >> 3] |= static_cast<uint64_t>(static_cast<uint8_t>(ch)) << ((i & 7u) * 8u);
            }
        }
        for (uint32_t i = 0; i < kTextWords; i++)
            __atomic_store_n(&s.text[i], words[i], __ATOMIC_RELAXED);
        __atomic_store_n(&s.level, static_cast<uint8_t>(level), __ATOMIC_RELAXED);
        __atomic_store_n(&s.version, seq << 1, __ATOMIC_RELEASE);
    }

    // Reads one retained entry by its sequence number. Returns true only when the slot still holds `seq` and the
    // text was read without observing a concurrent writer; false when evicted, not yet published, or torn.
    bool readEntry(uint64_t seq, phx_log_ring_entry *out) const {
        if (!out || seq == 0) return false;
        const Slot &s = slots_[(seq - 1ull) & (kSlots - 1u)];
        for (uint32_t attempt = 0; attempt < 8u; attempt++) {
            const uint64_t v1 = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
            if (v1 & 1ull) continue;                          // a writer owns the slot: retry
            if (v1 == 0 || (v1 >> 1) != seq) return false;    // empty, or a newer entry replaced it
            uint64_t words[kTextWords];
            for (uint32_t i = 0; i < kTextWords; i++)
                words[i] = __atomic_load_n(&s.text[i], __ATOMIC_RELAXED);
            const uint8_t lvl = __atomic_load_n(&s.level, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint64_t v2 = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
            if (v1 != v2) continue;                           // overwritten while reading: retry
            out->seq = seq;
            out->level = lvl;
            for (uint32_t i = 0; i < 7u; i++) out->reserved[i] = 0;
            for (uint32_t i = 0; i < kTextBytes; i++) {
                const uint8_t b = static_cast<uint8_t>((words[i >> 3] >> ((i & 7u) * 8u)) & 0xFFu);
                out->text[i] = static_cast<char>(b);
            }
            out->text[kTextBytes - 1u] = 0;
            return true;
        }
        return false;
    }

    phx_log_ring_info info() const {
        phx_log_ring_info i{};
        i.capacity = kSlots;
        const uint64_t next = __atomic_load_n(&nextSeq_, __ATOMIC_ACQUIRE);
        if (!next) return i;
        i.last_seq = next;
        i.first_seq = next > kSlots ? next - kSlots + 1ull : 1ull;
        i.count = next < kSlots ? static_cast<uint32_t>(next) : kSlots;
        return i;
    }

private:
    Slot slots_[kSlots];
    uint64_t nextSeq_;
};
static_assert(sizeof(Slot) == kSlotBytes, "log ring slot must be 192 bytes (64 slots = 12 KiB)");
static_assert(sizeof(phx_log_ring_entry) == kSlotBytes, "ABI entry must match the slot size");
static_assert(sizeof(Ring) == kSlots * kSlotBytes + sizeof(uint64_t), "ring is 12 KiB BSS + one 64-bit counter");

} // namespace logring
} // namespace phx
#endif // __cplusplus
