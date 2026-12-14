#pragma once

// Bounded, opt-in observation record for "which front replaced which, and when may the old pin go".
//
// The only safe release points in phxfb.cpp are:
//   * zcConfirmPresentedLocked(): the PENDING frame's own HUBP latch was just confirmed, so the frame being
//     replaced (the old front A) is no longer scanned and its pin may be returned; and
//   * zcReleasePinsAfterHomeLocked(): a confirmed HOME proved no slot frame is scanned.
//
// A latch on A itself proves nothing about A's release: A is still the front. What proves release is a DIFFERENT
// successor B whose own latch was confirmed (a "replace" event A -> B), or a terminal HOME. The userspace
// classifier (build/e873-p0-drill/tools/p0_verdict.py) enforces exactly that: a release that follows only A's own
// earlier latch is refused.
//
// This record is deliberately narrow:
//   * bounded: kCapacity entries, then the oldest is overwritten and `dropped` moves;
//   * opt-in: disabled by default; every mutator returns immediately while disabled;
//   * opaque: the only identity is a 32-bit observation id minted here. It is not a lease, a cookie, an address or
//     any other handle, no kernel API accepts it, and it grants no permission. The head (0-3) is recorded because
//     the release is per-head; leases, cookies and addresses are not fields of Event at all.
//
// The structure is shared with tools/phx_oldfront_dump.py; keep the layout in sync (little-endian, natural
// alignment): Header is 40 bytes, Event is 56 bytes, Dump is 40 + 56*kCapacity bytes.

#include <stdint.h>

namespace phx::zcobs {

static constexpr uint32_t kVersion = 1;
static constexpr uint32_t kCapacity = 64;

enum EventKind : uint32_t {
    kReplace = 1,   // a DIFFERENT successor's own latch was confirmed; oldObs -> newObs is now the front
    kRelease = 2,   // the old pin's release was attempted; `result` is the service answer
    kHome    = 3,   // a confirmed (terminal) or attempted HOME; releases may follow with via=home
};

enum EventResult : uint32_t {
    kOk = 0,
    kRefused = 1,
    kDeferred = 2,
    kUnknown = 3,
};

enum ReleaseVia : uint32_t {
    kViaNone = 0,
    kViaReplace = 1,
    kViaHome = 2,
};

struct Event {
    uint64_t seq;       // 1.., strictly increasing while the window is enabled
    uint64_t tick;      // mach_absolute_time() at the transition; order only, not wall time
    uint64_t request;   // HOME request id (0 for an implicit HOME), 0 otherwise
    uint32_t kind;      // EventKind
    uint32_t head;      // DCN head (0-3)
    uint32_t oldObs;    // opaque id of the old front; 0 = none/unknown
    uint32_t newObs;    // opaque id of the new front; 0 = none
    uint32_t result;    // EventResult
    uint32_t via;       // ReleaseVia
    uint32_t reason;    // phx::dcnzc::HomeReason for kHome, 0 otherwise
    uint32_t reserved;  // 0
};

struct Header {
    uint32_t version;
    uint32_t flags;     // bit 0: recording enabled at the moment of the dump
    uint32_t count;     // entries retained (<= kCapacity)
    uint32_t reserved;
    uint64_t session;   // per-start nonce; 0 = recorder never started
    uint64_t total;     // events recorded in this window (including overwritten ones)
    uint64_t dropped;   // total - count (bounded-ring overwrite count)
};

struct Dump {
    Header header;
    Event events[kCapacity];
};

class Recorder {
public:
    // A new framebuffer instance: new nonce, disabled, empty window.
    void reset(uint64_t session) {
        lock();
        session_ = session;
        enabled_ = 0;
        obs_ = 0;   // a new framebuffer instance starts a new opaque-id space; enable() must not (a front id
                    // minted while disabled would otherwise be reused while it is still the recorded old front)
        clearWindowLocked();
        unlock();
    }

    // Opt-in switch. Enabling starts a fresh window (the bounded ring cannot mix rounds). Disabling keeps the
    // collected window readable; it only stops further recording.
    void enable(bool on) {
        lock();
        if (on) clearWindowLocked();
        enabled_ = on ? 1u : 0u;
        unlock();
    }

    bool enabled() const { return __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) != 0; }
    uint64_t session() const { return session_; }
    uint64_t total() const { return total_; }
    uint64_t dropped() const { return dropped_; }

    // A correlation token only. Minted per confirmed front; never accepted by a release/retain API.
    uint32_t mintObs() { return __atomic_add_fetch(&obs_, 1u, __ATOMIC_RELAXED); }

    void replace(uint32_t head, uint32_t oldObs, uint32_t newObs, uint64_t tick) {
        append(kReplace, head, oldObs, newObs, kOk, kViaNone, 0, 0, tick);
    }
    void release(uint32_t head, uint32_t oldObs, uint32_t newObs, uint32_t via, bool ok,
                 uint64_t request, uint32_t reason, uint64_t tick) {
        append(kRelease, head, oldObs, newObs, ok ? kOk : kRefused, via, request, reason, tick);
    }
    void home(uint32_t head, uint32_t obs, uint64_t request, uint32_t reason, bool terminal, uint64_t tick) {
        append(kHome, head, obs, 0, terminal ? kOk : kUnknown, kViaNone, request, reason, tick);
    }

    // Copies one coherent window. Returns false if a writer held the record at the instant of the read; the caller
    // (the sysctl handler) reports a busy read instead of a torn one.
    bool snapshot(Dump *out) const {
        if (!out) return false;
        Recorder *self = const_cast<Recorder *>(this);
        if (!self->tryLock()) return false;
        out->header.version = kVersion;
        out->header.flags = enabled_ ? 1u : 0u;
        out->header.count = retained_;
        out->header.reserved = 0;
        out->header.session = session_;
        out->header.total = total_;
        out->header.dropped = dropped_;
        const uint32_t start = (next_ + kCapacity - retained_) % kCapacity;
        for (uint32_t i = 0; i < retained_; ++i) out->events[i] = events_[(start + i) % kCapacity];
        for (uint32_t i = retained_; i < kCapacity; ++i) zeroEvent(out->events[i]);
        self->unlock();
        return true;
    }

private:
    static void zeroEvent(Event &e) {
        e.seq = 0; e.tick = 0; e.request = 0; e.kind = 0; e.head = 0;
        e.oldObs = 0; e.newObs = 0; e.result = 0; e.via = 0; e.reason = 0; e.reserved = 0;
    }

    void clearWindowLocked() {
        seq_ = 0; total_ = 0; dropped_ = 0; retained_ = 0; next_ = 0;
        for (uint32_t i = 0; i < kCapacity; ++i) zeroEvent(events_[i]);
    }

    void append(uint32_t kind, uint32_t head, uint32_t oldObs, uint32_t newObs, uint32_t result,
                uint32_t via, uint64_t request, uint32_t reason, uint64_t tick) {
        if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return;
        lock();
        if (enabled_) {
            Event &e = events_[next_];
            e.seq = ++seq_;
            e.tick = tick;
            e.request = request;
            e.kind = kind;
            e.head = head;
            e.oldObs = oldObs;
            e.newObs = newObs;
            e.result = result;
            e.via = via;
            e.reason = reason;
            e.reserved = 0;
            next_ = (next_ + 1u) % kCapacity;
            total_++;
            if (retained_ < kCapacity) retained_++;
            else dropped_++;
        }
        unlock();
    }

    bool tryLock() { return !__atomic_test_and_set(&lock_, __ATOMIC_ACQUIRE); }
    void lock() { while (!tryLock()) { } }
    void unlock() { __atomic_clear(&lock_, __ATOMIC_RELEASE); }

    mutable volatile uint8_t lock_ = 0;
    volatile uint32_t enabled_ = 0;
    uint64_t session_ = 0;
    uint64_t seq_ = 0;
    uint64_t total_ = 0;
    uint64_t dropped_ = 0;
    uint32_t next_ = 0;
    uint32_t retained_ = 0;
    uint32_t obs_ = 0;
    Event events_[kCapacity] = {};
};

// Per-start nonce. mach_absolute_time alone can repeat across boots, so the registry entry id and the instance
// address are mixed in; the userspace side additionally binds the dump to kern.bootsessionuuid.
inline uint64_t sessionFrom(uint64_t bootTick, uint64_t registryId, uint64_t salt) {
    uint64_t x = bootTick ^ (registryId * 0x9e3779b97f4a7c15ull) ^ salt;
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x ? x : 1ull;
}

}  // namespace phx::zcobs
