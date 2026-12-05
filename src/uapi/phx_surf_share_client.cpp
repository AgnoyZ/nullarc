//
//  phx_surf_share_client.cpp — selector 23 client state machine + the IOKit 'N48N' transport.
//
// The shared/async increments are opt-in per call (debug.phx_surfshare). A client that was not granted
// PHXN_HELLO_F_SURFSHARE keeps its old path: no selector-23 call is attempted and no failure is retried here.
//
#include "phx_surf_share_client.h"
#include <atomic>
#include <string.h>

#if defined(__APPLE__)
#include <IOKit/IOKitLib.h>
#endif

namespace phx {
namespace share {

namespace {
constexpr uint32_t kTicketRing = 8;
struct TicketRing {
    uint64_t seq[kTicketRing]{};
    uint32_t gen[kTicketRing]{};
    uint32_t pos = 0;
};
TicketRing gTickets;   // written under an atomic position; readers tolerate a torn slot by re-reading seq/gen
} // namespace

void noteSubmit(uint64_t seq, uint32_t generation) {
    if (!seq) return;
    const uint32_t slot = __atomic_fetch_add(&gTickets.pos, 1u, __ATOMIC_RELAXED) % kTicketRing;
    __atomic_store_n(&gTickets.gen[slot], generation, __ATOMIC_RELAXED);
    __atomic_store_n(&gTickets.seq[slot], seq, __ATOMIC_RELEASE);
}

Ticket lastSubmit() {
    // Scan for the newest sequence rather than trusting one cursor: a concurrent recorder may have advanced pos
    // past us. The kernel still proves the ticket belongs to the calling connection.
    uint64_t best = 0;
    uint32_t gen = 0;
    for (uint32_t i = 0; i < kTicketRing; i++) {
        const uint64_t s = __atomic_load_n(&gTickets.seq[i], __ATOMIC_ACQUIRE);
        if (s > best) {
            best = s;
            gen = __atomic_load_n(&gTickets.gen[i], __ATOMIC_RELAXED);
        }
    }
    return Ticket{best, gen};
}

namespace {
Client *gProcessClient = nullptr;
}

void adoptProcessClient(Client *client) { gProcessClient = client; }
Client *processClient() { return gProcessClient; }

void clearSubmitTickets() {
    for (uint32_t i = 0; i < kTicketRing; i++) {
        __atomic_store_n(&gTickets.seq[i], 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&gTickets.gen[i], 0u, __ATOMIC_RELAXED);
    }
}

bool Client::open(Transport *transport) {
    close();
    if (!transport) return false;
    transport_ = transport;
    last_ = phxn_surf_share{};
    initialized_ = true;
    if (!transport_->open() || !transport_->capable()) {
        transport_->close();
        delete transport_;
        transport_ = nullptr;
        return false;
    }
    return true;
}

// The borrowed-connection variant: a gate-off Hello is not a failed connection. Keep the transport so the same
// connection can be asked again after the runtime gate opens; all ops still refuse while capable() is false.
bool Client::attach(Transport *transport) {
    close();
    if (!transport) return false;
    transport_ = transport;
    last_ = phxn_surf_share{};
    initialized_ = true;
    (void)transport_->open();
    return capable();
}

bool Client::renegotiate() {
    if (!transport_) return false;
    (void)transport_->renegotiate();
    return capable();
}

void Client::close() {
    if (transport_) {
        transport_->close();
        delete transport_;
        transport_ = nullptr;
    }
    initialized_ = false;
}

Result Client::callOp(uint32_t op, phxn_surf_share &s) {
    if (!transport_ || !transport_->capable()) return Result::NoCapability;
    s.version = PHXN_SURF_SHARE_VERSION;
    s.op = op;
    last_ = s;
    if (!transport_->call(s, &last_)) return Result::IoError;
    kernelStatus_ = static_cast<int32_t>(last_.status);
    return last_.status == 0u ? Result::Ok : Result::Refused;
}

Result Client::exportBacking(const SurfaceDesc &desc, uint32_t perm, uint64_t *cookieOut, uint32_t *boOut) {
    if (!transport_) return Result::NoCapability;   // not opened: no op is attempted, whatever the arguments
    if (!cookieOut || !boOut || !desc.surfaceID || !perm) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = desc.surfaceID;
    s.plane = desc.plane;
    s.format = desc.layout.format;
    s.width = desc.layout.width;
    s.height = desc.layout.height;
    s.pitch = desc.layout.pitch;
    s.offset = desc.layout.offset;
    s.length = desc.layout.length;
    s.flags = perm;
    const Result r = callOp(PHXN_SS_OP_EXPORT, s);
    if (r == Result::Ok) {
        *cookieOut = last_.cookie;
        *boOut = last_.bo_handle;
    }
    return r;
}

Result Client::importBacking(uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm,
                                     Layout *layoutOut, uint32_t *boOut) {
    if (!transport_) return Result::NoCapability;
    if (!cookie || !boOut || !surfaceID || !perm) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.cookie = cookie;
    s.flags = perm;
    const Result r = callOp(PHXN_SS_OP_IMPORT, s);
    if (r == Result::Ok) {
        *boOut = last_.bo_handle;
        if (layoutOut) {
            layoutOut->format = last_.format;
            layoutOut->width = last_.width;
            layoutOut->height = last_.height;
            layoutOut->pitch = last_.pitch;
            layoutOut->offset = last_.offset;
            layoutOut->length = last_.length;
            layoutOut->plane = plane;
        }
    }
    return r;
}

Result Client::release(uint32_t bo) {
    if (!transport_) return Result::NoCapability;
    if (!bo) return Result::BadArgument;
    phxn_surf_share s{};
    s.bo_handle = bo;
    return callOp(PHXN_SS_OP_RELEASE, s);
}

Result Client::arm(uint32_t surfaceID, uint32_t plane, const Ticket &ticket, uint32_t *stateOut,
                           uint64_t *seqOut) {
    if (!transport_) return Result::NoCapability;
    if (!surfaceID) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.seq = ticket.seq;
    const Result r = callOp(PHXN_SS_OP_ARM, s);
    if (r == Result::Ok) {
        if (stateOut) *stateOut = last_.state;
        if (seqOut) *seqOut = last_.seq;
    }
    return r;
}

Result Client::ready(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                             uint64_t *readySeqOut) {
    if (!transport_) return Result::NoCapability;
    if (!surfaceID) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.seq = seq;
    const Result r = callOp(PHXN_SS_OP_READY, s);
    if (r == Result::Ok) {
        if (stateOut) *stateOut = last_.state;
        if (readySeqOut) *readySeqOut = last_.seq;
    }
    return r;
}

Result Client::composite(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut) {
    if (!transport_) return Result::NoCapability;
    if (!surfaceID || !seq) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.seq = seq;
    const Result r = callOp(PHXN_SS_OP_COMPOSITE, s);
    if (r == Result::Ok && stateOut) *stateOut = last_.state;
    return r;
}

Result Client::cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    if (!transport_) return Result::NoCapability;
    if (!surfaceID || !seq) return Result::BadArgument;
    phxn_surf_share s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.seq = seq;
    return callOp(PHXN_SS_OP_CANCEL, s);
}

bool decodeHelloReply(bool callOk, uint32_t outCount, uint64_t reply, bool *capableOut) {
    if (!callOk || outCount < 1) return false;
    // scalarOutput[0] = ABI version (low 16) | minor << 16 | the capability bits the kernel actually GRANTED.
    // Only defined returned capability bits may be removed before the version check: masking more would hide a
    // genuinely wrong ABI, masking none (the old code) rejects a valid gate-on reply like 0xC0201.
    constexpr uint64_t kGrantedCapabilityBits = PHXN_HELLO_F_SURFSHARE;
    if ((reply & 0xffffu & ~kGrantedCapabilityBits) != PHXN_ABI_VERSION) return false;
    if (capableOut) *capableOut = (reply & PHXN_HELLO_F_SURFSHARE) != 0;
    return true;
}

// ---- the real N48N transport ------------------------------------------------------------------------------------
#if defined(__APPLE__)
namespace {
// Selector 23 is sent on the SAME io_connect_t that made the submit. Two transports share this wire logic:
//   * IokitTransport opens and owns its connection (offline probes / a caller with no other N48N client);
//   * BorrowedN48nTransport wraps the RADV winsys's already-open connection, never opens or closes it.
// Neither opens a second connection behind the caller's back: the borrow path is the production one.
bool n48nHello(io_connect_t conn, bool *capableOut) {
    uint64_t in[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE};
    uint64_t out[4] = {};
    uint32_t outCount = 4;
    const kern_return_t kr = IOConnectCallScalarMethod(conn, PHXN_SEL_HELLO, in, 2, out, &outCount);
    return decodeHelloReply(kr == KERN_SUCCESS, outCount, out[0], capableOut);
}

bool n48nCall(io_connect_t conn, const phxn_surf_share &in, phxn_surf_share *out) {
    if (!conn || !out) return false;
    size_t outSize = sizeof(*out);
    return IOConnectCallStructMethod(conn, PHXN_SEL_SURF_SHARE, &in, sizeof(in), out, &outSize) == KERN_SUCCESS &&
           outSize == sizeof(*out);
}

class IokitTransport final : public Transport {
public:
    bool open() override {
        if (!conn_) {
            io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
            if (!service) return false;
            const kern_return_t kr = IOServiceOpen(service, mach_task_self(), PHXN_UC_TYPE, &conn_);
            IOObjectRelease(service);
            if (kr != KERN_SUCCESS || !conn_) return false;
        }
        // open on an already-open transport re-negotiates Hello on THIS io_connect_t; it never opens a second one.
        bool capable = false;
        if (!n48nHello(conn_, &capable)) { close(); return false; }
        capable_.store(capable, std::memory_order_release);
        return true;
    }
    bool renegotiate() override {
        if (!conn_) return false;
        bool capable = false;
        if (!n48nHello(conn_, &capable)) { capable_.store(false, std::memory_order_release); return false; }
        capable_.store(capable, std::memory_order_release);
        return true;
    }
    void close() override {
        if (conn_) { IOServiceClose(conn_); conn_ = 0; }
        capable_.store(false, std::memory_order_release);
    }
    bool capable() const override { return capable_.load(std::memory_order_acquire); }
    bool call(const phxn_surf_share &in, phxn_surf_share *out) override { return n48nCall(conn_, in, out); }
private:
    io_connect_t conn_ = 0;
    // Read by the plugin's concurrent capability checks while a Hello may be in flight; a plain bool would be a
    // data race. Release/acquire pairs the published answer with the call that produced it.
    std::atomic<bool> capable_{false};
};

class BorrowedN48nTransport final : public Transport {
public:
    explicit BorrowedN48nTransport(io_connect_t conn) : conn_(conn) {}
    // The RADV winsys owns this connection; Client::close() must not close it.
    bool open() override {
        if (!conn_) return false;
        bool capable = false;
        const bool recognized = n48nHello(conn_, &capable);   // re-negotiate on the SAME connection; no IOServiceOpen
        capable_.store(capable, std::memory_order_release);
        recognized_.store(recognized, std::memory_order_release);
        return recognized;
    }
    bool renegotiate() override { return open(); }
    void close() override { capable_.store(false, std::memory_order_release); }   // never IOServiceClose: RADV does
    bool capable() const override { return capable_.load(std::memory_order_acquire); }
    // True when Hello was decoded for this connection, whether or not the gate granted SURFSHARE. A wrong/older
    // ABI or an I/O failure is not recognized: there is nothing to renegotiate later.
    bool recognized() const { return recognized_.load(std::memory_order_acquire); }
    bool call(const phxn_surf_share &in, phxn_surf_share *out) override { return n48nCall(conn_, in, out); }
private:
    io_connect_t conn_ = 0;
    std::atomic<bool> capable_{false};
    std::atomic<bool> recognized_{false};
};
} // namespace

Transport *createIokitTransport() { return new IokitTransport(); }

Transport *createBorrowedN48nTransport(uint64_t connection, uint32_t *capableOut) {
    if (capableOut) *capableOut = 0;
    if (!connection || connection > UINT32_MAX) return nullptr;
    auto *t = new BorrowedN48nTransport(static_cast<io_connect_t>(connection));
    t->open();   // Hello on the SAME connection; no IOServiceOpen
    if (!t->recognized()) { delete t; return nullptr; }   // no ABI / wrong ABI / dead port: nothing to retry
    if (capableOut) *capableOut = t->capable() ? 1 : 0;
    return t;
}
#else
Transport *createIokitTransport() { return nullptr; }
Transport *createBorrowedN48nTransport(uint64_t, uint32_t *) { return nullptr; }
#endif

} // namespace share
} // namespace phx
