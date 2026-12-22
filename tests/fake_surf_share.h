//
//  fake_surf_share.h — an offline stand-in for the kernel half of selector 23.
//
// One `FakeSurfShareWorld` is the service (registry + version table); `world.connect()` makes a connection whose
// state is per-connection exactly as the kext's is: its own Bo handle space, its own submit tickets, its own
// identity. That is what lets a test model two clients of the same surface without pretending they are one.
//
// The fake is not a second policy. It enforces the ONE contract that makes the shared path safe — ARM names a
// ticket THIS connection submitted, over THIS plane, in THIS VMID, while a writable shared backing was mapped —
// and refuses what the real kext refuses for reasons a host test can see (no capability, gate off, wrong version,
// unknown cookie, geometry drift, wrong ticket, wrong plane, duplicate composite, PRESENT). The kernel's
// IOSurface-object / page-table checks cannot be faked; those are covered by the two-process probe and the
// hardware trials, not here.
//
#pragma once
#include "../src/uapi/phx_surf_share_client.h"
#include <atomic>
#include <functional>
#include <map>
#include <vector>

namespace phxtest {

// The parts of phx::Status the fake distinguishes (values match src/phxbringup/core/phx_status.h).
enum : uint32_t {
    kOk = 0,
    kUnsupported = 2,
    kNoResources = 2,   // phx::Status::NoResources: the bounded-capacity EXPORT refusal
    kBadArgument = 3,
    kNotFound = 4,
    kStaleHandle = 9,
    kBusy = 6,   // phx::Status::Busy: the version-capacity refusal the ARM diagnostic explains
};

class FakeSurfShareWorld;

class FakeSurfShareTransport final : public phx::share::Transport {
public:
    FakeSurfShareTransport(FakeSurfShareWorld *world, bool capable);
    bool open() override { opened_ = true; opens_++; capable_.store(helloCapable_); return true; }
    // The borrowed-connection renegotiation: same transport, same fake connection, one more Hello. helloCapable_ is
    // what the kernel's live gate would answer on the NEXT Hello; capable_ is the last answer the client has seen.
    bool renegotiate() override {
        renegotiates_++;
        if (renegotiateHook_) renegotiateHook_();
        opened_ = true;
        capable_.store(helloCapable_);
        return true;
    }
    void close() override;
    bool capable() const override { return capable_.load(); }
    bool call(const phxn_surf_share &in, phxn_surf_share *out) override;

    // A real N48N submit this CONNECTION made, over `surfaceID`/`plane`, with a write or not.
    uint64_t submit(uint32_t surfaceID, uint32_t plane, bool wrote, uint32_t vmid = 1);
    uint64_t lastSeq() const { return lastSeq_; }
    int calls() const { return calls_; }
    int readyCalls() const { return readyCalls_; }
    int opens() const { return opens_; }
    int renegotiates() const { return renegotiates_; }
    int releaseCalls() const { return releaseCalls_; }
    int invalidReleases() const { return invalidReleases_; }
    size_t liveBoCount() const { return bos_.size(); }
    void setRenegotiateHook(std::function<void()> hook) { renegotiateHook_ = std::move(hook); }
    // Change what the connection's LAST Hello said (an already-answered capability), and what the next one says.
    void setCapable(bool c) { capable_.store(c); helloCapable_ = c; }
    // Change ONLY what the next Hello will say: the client keeps its previous answer until renegotiate().
    void setHelloCapable(bool c) { helloCapable_ = c; }
    // Fault injection: override the seq the kernel echoes in an ARM reply. 0 means no override (normal echo).
    // A non-zero value != the submitted seq models a broken/foreign ACK that a publisher must refuse, not follow.
    void setAckOverride(uint64_t seq) { ackOverride_ = seq; }
    // Fault injection: after the fake has validated this connection's ticket and writable binding (exactly where
    // the kext decides capacity), refuse ARM Busy and fill the reserved words with the counts a real refusal
    // returns. reason 0 disables it.
    void setArmBusy(uint32_t reason, uint32_t used, uint32_t pending, uint32_t slots) {
        armBusy_[0] = reason; armBusy_[1] = used; armBusy_[2] = pending; armBusy_[3] = slots;
    }
    // Fault injection: refuse the next EXPORT NoResources and fill the reply's reserved words with the counts a
    // real capacity refusal returns: [0] reason (1 share entry, 2 share ref, 3 BoTable BO), [1] occupancy, [2] cap,
    // [3] for reason 1, the live subset of [1] (used-live is the revoked-but-unreleased backlog). reason 0 disables.
    void setExportFail(uint32_t reason, uint32_t used, uint32_t cap, uint32_t live = 0) {
        exportFail_[0] = reason; exportFail_[1] = used; exportFail_[2] = cap; exportFail_[3] = live;
    }
    // Fault injection: run this hook inside EXPORT before the new BO is recorded, to model a registration switch
    // between the plugin's export call and its cache write.
    // Non-owning: the hook must remain alive until the next export or setExportHook(nullptr).
    void setExportHook(std::function<void()> hook) { exportHook_ = std::move(hook); }
    // Force the NEXT exported BO on this connection to be `next` (then continue from there). Two connections can
    // thus hand out the SAME numeric handle, modeling per-connection handle spaces that collide after a reopen.
    void setNextBo(uint32_t next) { lastBo_ = next - 1; }

private:
    struct Ticket { uint64_t seq = 0; uint32_t vmid = 1, surfaceID = 0, plane = 0; bool wrote = false; };
    struct Bo { uint64_t cookie = 0; uint32_t perm = 0; };

    const Ticket *ticket(uint64_t seq) const {
        for (const auto &t : tickets_) if (t.seq == seq) return &t;
        return nullptr;
    }
    FakeSurfShareWorld *world_ = nullptr;
    std::atomic<bool> capable_{true};
    bool helloCapable_ = true;
    bool opened_ = false;
    uint64_t lastSeq_ = 0;
    uint64_t ackOverride_ = 0;
    uint32_t armBusy_[4] = {0, 0, 0, 0};
    uint32_t exportFail_[4] = {0, 0, 0, 0};
    std::function<void()> exportHook_;
    uint32_t lastBo_ = 0;
    int calls_ = 0;
    int readyCalls_ = 0;
    int opens_ = 0;
    int renegotiates_ = 0;
    int releaseCalls_ = 0;
    int invalidReleases_ = 0;
    std::function<void()> renegotiateHook_;
    std::map<uint32_t, Bo> bos_;
    std::vector<Ticket> tickets_;
};

// The service.
class FakeSurfShareWorld {
public:
    struct Entry {
        uint32_t surfaceID = 0, plane = 0, perm = 0;
        uint64_t ownerConn = 0, cookie = 0;
        uint32_t liveRefs = 0;
        phxn_surf_share layout{};
    };

    FakeSurfShareTransport *connect(bool capable = true) {
        auto *t = new FakeSurfShareTransport(this, capable);
        conns_.push_back(t);
        return t;
    }
    void setGate(bool g) { gate_ = g; }
    bool gate() const { return gate_; }
    // Opt-in capacity enforcement mirroring phx::mm::kShareMaxEntries (0 = unbounded, historical default).
    void setMaxLiveEntries(size_t cap) { maxLiveEntries_ = cap; }
    size_t maxLiveEntries() const { return maxLiveEntries_; }
    size_t liveEntryCount() const {
        size_t n = 0;
        for (const auto &kv : entries_) if (kv.second.liveRefs > 0) n++;
        return n;
    }

    // Per-entry state read by the tests.
    uint32_t versionState(uint32_t surfaceID, uint32_t plane, uint64_t seq) const {
        auto it = versions_.find(Key(surfaceID, plane, seq));
        return it == versions_.end() ? PHXN_SS_STATE_NONE : it->second;
    }
    size_t entryCount() const { return entries_.size(); }
    size_t connCount() const { return conns_.size(); }

    // ---- called by a connection --------------------------------------------------------------------------------
    uint64_t addEntry(FakeSurfShareTransport *conn, const phxn_surf_share &in) {
        Entry e;
        e.surfaceID = in.surfaceID;
        e.plane = in.plane;
        e.perm = in.flags;
        e.ownerConn = idOf(conn);
        e.cookie = ++lastCookie_;
        e.liveRefs = 1;
        e.layout = in;
        entries_[e.cookie] = e;
        return e.cookie;
    }
    void retainEntry(uint64_t cookie) {
        auto it = entries_.find(cookie);
        if (it != entries_.end()) it->second.liveRefs++;
    }
    void releaseEntry(uint64_t cookie) {
        auto it = entries_.find(cookie);
        if (it != entries_.end() && it->second.liveRefs > 0) it->second.liveRefs--;
    }
    const Entry *entry(uint64_t cookie) const {
        auto it = entries_.find(cookie);
        return it == entries_.end() ? nullptr : &it->second;
    }
    bool boIs(uint64_t cookie, uint32_t surfaceID, uint32_t plane) const {
        const Entry *e = entry(cookie);
        return e && e->surfaceID == surfaceID && e->plane == plane;
    }
    uint64_t idOf(const FakeSurfShareTransport *conn) {
        for (size_t i = 0; i < conns_.size(); i++) if (conns_[i] == conn) return i + 1;
        return 0;
    }
    // `owner` is the connection that produced the version: only it may claim the composite or cancel it.
    void setVersion(uint32_t s, uint32_t p, uint64_t seq, uint32_t st, uint64_t owner = 0) {
        versions_[Key(s, p, seq)] = st;
        if (owner) owners_[Key(s, p, seq)] = owner;
    }
    uint64_t versionOwner(uint32_t s, uint32_t p, uint64_t seq) const {
        auto it = owners_.find(Key(s, p, seq));
        return it == owners_.end() ? 0 : it->second;
    }

    static uint64_t Key(uint32_t s, uint32_t p, uint64_t q) {
        return (static_cast<uint64_t>(s) << 40) | (static_cast<uint64_t>(p) << 32) | q;
    }

private:
    bool gate_ = true;
    size_t maxLiveEntries_ = 0;
    uint64_t lastCookie_ = 0x5000;
    std::map<uint64_t, Entry> entries_;
    std::map<uint64_t, uint32_t> versions_;
    std::map<uint64_t, uint64_t> owners_;
    std::vector<FakeSurfShareTransport *> conns_;
};

// ---- FakeSurfShareTransport ------------------------------------------------------------------------------------

inline FakeSurfShareTransport::FakeSurfShareTransport(FakeSurfShareWorld *world, bool capable)
    : world_(world), capable_(capable), helloCapable_(capable) {
    // Each connection has its OWN handle space, as the kext's per-user-client table does. Starting them apart
    // makes a test catch the mistake of using one connection's handle on another, which would still "work" if
    // every connection counted from 1.
    lastBo_ = world_ ? static_cast<uint32_t>(world_->connCount()) * 1000u : 0u;
}

inline void FakeSurfShareTransport::close() {
    opened_ = false;
    if (world_) {
        for (const auto &kv : bos_) world_->releaseEntry(kv.second.cookie);
    }
    bos_.clear();
}

inline uint64_t FakeSurfShareTransport::submit(uint32_t surfaceID, uint32_t plane, bool wrote, uint32_t vmid) {
    Ticket t;
    t.seq = ++lastSeq_;
    t.vmid = vmid;
    t.surfaceID = surfaceID;
    t.plane = plane;
    t.wrote = wrote;
    tickets_.push_back(t);
    return t.seq;
}

inline bool FakeSurfShareTransport::call(const phxn_surf_share &in, phxn_surf_share *out) {
    if (!opened_ || !world_) return false;
    calls_++;
    phxn_surf_share r = in;
    r.bo_handle = 0;
    r.cookie = 0;
    r.seq = 0;
    r.state = PHXN_SS_STATE_NONE;
    r.status = kBadArgument;
    if (in.version != PHXN_SURF_SHARE_VERSION) { *out = r; return true; }

    switch (in.op) {
    case PHXN_SS_OP_EXPORT: {
        if (!world_->gate()) { r.status = kUnsupported; break; }
        if (!in.surfaceID || !in.flags || !in.pitch || !in.length) break;
        if (exportFail_[0]) {
            r.status = kNoResources;
            for (unsigned i = 0; i < 4; i++) r.reserved[i] = exportFail_[i];
            break;
        }
        if (world_->maxLiveEntries() && world_->liveEntryCount() >= world_->maxLiveEntries()) {
            const uint32_t live = static_cast<uint32_t>(world_->liveEntryCount());
            const uint32_t cap = static_cast<uint32_t>(world_->maxLiveEntries());
            r.status = kNoResources;
            r.reserved[0] = 1;
            r.reserved[1] = live;
            r.reserved[2] = cap;
            r.reserved[3] = live;
            break;
        }
        if (exportHook_) exportHook_();
        r.cookie = world_->addEntry(this, in);
        r.bo_handle = ++lastBo_;
        bos_[r.bo_handle] = Bo{r.cookie, PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE};
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_IMPORT: {
        if (!world_->gate()) { r.status = kUnsupported; break; }
        const FakeSurfShareWorld::Entry *e = world_->entry(in.cookie);
        if (!e) { r.status = kNotFound; break; }
        if (in.surfaceID != e->surfaceID || in.plane != e->plane) break;
        if (in.flags & ~e->perm) break;
        if ((in.pitch && in.pitch != e->layout.pitch) || (in.length && in.length != e->layout.length) ||
            (in.format && in.format != e->layout.format) || (in.width && in.width != e->layout.width) ||
            (in.height && in.height != e->layout.height))
            break;
        r.bo_handle = ++lastBo_;
        bos_[r.bo_handle] = Bo{in.cookie, in.flags};
        world_->retainEntry(in.cookie);
        r.pitch = e->layout.pitch;
        r.length = e->layout.length;
        r.offset = e->layout.offset;
        r.format = e->layout.format;
        r.width = e->layout.width;
        r.height = e->layout.height;
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_RELEASE: {
        releaseCalls_++;
        auto it = bos_.find(in.bo_handle);
        if (it == bos_.end()) {
            invalidReleases_++;
            break;
        }
        world_->releaseEntry(it->second.cookie);
        bos_.erase(it);
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_ARM: {
        if (!world_->gate()) { r.status = kUnsupported; break; }
        // seq 0 means "this connection's newest submission", exactly as the kext reads it.
        const uint64_t seq = in.seq ? in.seq : lastSeq_;
        const Ticket *t = ticket(seq);
        if (!t || t->surfaceID != in.surfaceID || t->plane != in.plane) { r.status = kStaleHandle; break; }
        if (!t->wrote) { r.status = kStaleHandle; break; }
        const Bo *w = nullptr;
        uint32_t wbo = 0, wperm = 0;
        for (const auto &kv : bos_) {
            if ((kv.second.perm & PHXN_SS_PERM_WRITE) && world_->boIs(kv.second.cookie, in.surfaceID, in.plane)) {
                w = &kv.second; wbo = kv.first; wperm = kv.second.perm;
                break;
            }
        }
        if (!w || !(wperm & PHXN_SS_PERM_WRITE) || !wbo) { r.status = kBadArgument; break; }
        if (armBusy_[0]) {
            r.status = kBusy;
            for (unsigned i = 0; i < 4; i++) r.reserved[i] = armBusy_[i];
            break;
        }
        // The kernel's ARM is idempotent ONLY for the SAME binding: `SurfaceReady::arm` returns Ok for a duplicate
        // seq without touching its state, so an already-Composited version stays Composited and a second COMPOSITE
        // of it is refused (`composited()` accepts only state=Ready).  A version owned by a DIFFERENT connection is
        // not the same binding (the real kext refuses it), so the simplified fake re-arms it for that new owner.
        const uint32_t prior = world_->versionState(in.surfaceID, in.plane, seq);
        const bool sameBinding = prior != PHXN_SS_STATE_NONE && world_->versionOwner(in.surfaceID, in.plane, seq) == world_->idOf(this);
        if (sameBinding) {
            r.state = prior;
        } else {
            world_->setVersion(in.surfaceID, in.plane, seq, PHXN_SS_STATE_READY, world_->idOf(this));
            r.state = PHXN_SS_STATE_READY;
        }
        r.seq = ackOverride_ ? ackOverride_ : seq;
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_READY: {
        readyCalls_++;
        if (!world_->versionState(in.surfaceID, in.plane, in.seq)) { r.status = kNotFound; break; }
        bool holds = false;
        for (const auto &kv : bos_)
            if (world_->boIs(kv.second.cookie, in.surfaceID, in.plane)) { holds = true; break; }
        if (!holds) { r.status = kStaleHandle; break; }
        r.seq = in.seq;
        r.state = world_->versionState(in.surfaceID, in.plane, in.seq);
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_COMPOSITE: {
        if (!world_->gate()) { r.status = kUnsupported; break; }
        if (world_->versionState(in.surfaceID, in.plane, in.seq) != PHXN_SS_STATE_READY) {
            r.status = kNotFound;
            break;
        }
        // Only the connection that armed the version may say its frame was consumed.
        if (world_->versionOwner(in.surfaceID, in.plane, in.seq) != world_->idOf(this)) {
            r.status = kStaleHandle;
            break;
        }
        world_->setVersion(in.surfaceID, in.plane, in.seq, PHXN_SS_STATE_COMPOSITED,
                           world_->versionOwner(in.surfaceID, in.plane, in.seq));
        r.state = PHXN_SS_STATE_COMPOSITED;
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_CANCEL: {
        if (!world_->versionState(in.surfaceID, in.plane, in.seq)) { r.status = kNotFound; break; }
        if (world_->versionOwner(in.surfaceID, in.plane, in.seq) != world_->idOf(this)) {
            r.status = kStaleHandle;
            break;
        }
        world_->setVersion(in.surfaceID, in.plane, in.seq, PHXN_SS_STATE_FAILED);
        r.status = kOk;
        break;
    }
    case PHXN_SS_OP_PRESENT:
        r.status = kUnsupported;   // never a user call: the display path reports the latch
        break;
    default:
        break;
    }
    *out = r;
    return true;
}

} // namespace phxtest
