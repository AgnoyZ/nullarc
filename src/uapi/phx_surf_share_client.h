//
//  phx_surf_share_client.h — the userspace half of PhxBringup selector 23 (v1).
//
// Both native clients share this: RADV's Darwin winsys (src/winsys) and the NVMTLDriver Vulkan plugin
// (src/nmplugin). It speaks the versioned 96-byte struct from PhxNativeABI.h and nothing else; the transport is an
// interface so the same state machine is exercised offline against a fake kernel.
//
// Rules the callers must follow (the kernel enforces them again):
//   * EXPORT/IMPORT/ARM/COMPOSITE are only attempted when Hello advertised PHXN_HELLO_F_SURFSHARE. No capability
//     means the old path (selector 21 host import / per-process copy) stays in use, unchanged.
//   * ARM names a real scheduler ticket: the sequence the same process's N48N submit returned. The kernel refuses
//     a made-up/CPU-simulated sequence, a ticket from before the shared map, or one submitted in another VMID.
//   * PRESENT is not a user operation. It is refused; the display path reports the latch in-kernel.
//   * Every failure is a normal return value. Nothing here retries or falls back to a different backing silently.
//
// This file is transport-neutral C++ (no IOKit, no STL containers); the IOKit transport lives in the .cpp.
//
#pragma once
#include <stdint.h>
#include "../phxbringup/PhxNativeABI.h"

namespace phx {
namespace share {

// The client-visible result. `Kernel` carries the phx::Status value in band so a caller can distinguish
// "this kernel refuses sharing" (Unsupported/Stale) from an I/O failure.
enum class Result : int32_t {
    Ok = 0,
    NoCapability = -1,   // Hello did not grant SURFSHARE (gate off or an older kext): keep the old path
    Refused = -2,        // phx::Status != 0, see kernelStatus()
    BadArgument = -3,
    IoError = -4,
};

struct Layout {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;    // bytes per row
    uint32_t format = 0;   // PHXN_SS_FMT_*
    uint64_t offset = 0;
    uint64_t length = 0;
    uint32_t plane = 0;
};

struct SurfaceDesc {
    uint32_t surfaceID = 0;
    uint32_t plane = 0;
    Layout layout{};
};

struct Ticket {
    uint64_t seq = 0;
    uint32_t generation = 0;   // informational; the kernel binds the connection-side generation itself
    bool valid() const { return seq != 0; }
};

// The kernel call. A fake implements the same shape in tests; IokitTransport is the real one.
class Transport {
public:
    virtual ~Transport() {}
    // Opens PhxBringup 'N48N' and performs Hello asking for SURFSHARE. Returns true only when the capability is
    // granted. Called once by Client::open().
    virtual bool open() = 0;
    virtual void close() = 0;
    virtual bool capable() const = 0;
    // True only when the SAME Hello reply granted PHXN_HELLO_F_LIVEDIAG: reserved[3] on a reason=1 refusal is a
    // real live-entry count. An older kernel leaves the bit clear, and live=0 then means "not reported".
    virtual bool liveDiag() const { return false; }
    virtual bool call(const phxn_surf_share &in, phxn_surf_share *out) = 0;
    // Re-runs Hello on the transport's EXISTING connection (never opens or closes one). For a borrowed N48N
    // transport this is the one operation that can turn a gate-off boot connection into a capable one after the
    // runtime gate is opened. Returns true when a well-formed Hello reply was decoded (capable() may still be
    // false: the gate can still be off). The default refuses, so a transport that cannot renegotiate is treated as
    // "no capability" rather than silently opening a second connection.
    virtual bool renegotiate() { return false; }
};

class Client {
public:
    Client() = default;
    ~Client() { close(); }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Opens the transport and negotiates the capability. False (NoCapability semantics) leaves the client closed and
    // DELETES the transport (ownership passes in here either way); callers then take the old path. A transport must
    // therefore be heap-allocated (`new FakeTransport`, createIokitTransport()).
    bool open(Transport *transport);
    // Takes ownership of a transport and performs Hello, but KEEPS it even when SURFSHARE is withheld (gate off).
    // The client then reports capable() == false and every op stays NoCapability; callers may renegotiate() later on
    // the same connection. Used only for a borrowed connection the caller already owns.
    bool attach(Transport *transport);
    void close();
    bool isOpen() const { return transport_ != nullptr; }
    bool capable() const { return transport_ && transport_->capable(); }
    bool liveDiag() const { return transport_ && transport_->liveDiag(); }
    // Re-runs Hello on the existing connection. Returns true only when capable() is true afterwards. Never opens a
    // second connection and never changes the process registration/ticket ring by itself.
    bool renegotiate();

    Result exportBacking(const SurfaceDesc &desc, uint32_t perm, uint64_t *cookieOut, uint32_t *boOut);
    Result importBacking(uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm, Layout *layoutOut,
                         uint32_t *boOut);
    Result release(uint32_t bo);
    // `ticket` must be a real submit sequence (0 = "the connection's newest", only for a caller that just
    // submitted and needs the kernel to name it). `stateOut` is PHXN_SS_STATE_*.
    Result arm(uint32_t surfaceID, uint32_t plane, const Ticket &ticket, uint32_t *stateOut, uint64_t *seqOut);
    // A consumer asks about the version bound to the backing IT holds. `heldBacking` is the cookie/ref the
    // import returned? v1 has no user-visible ref; pass 0 and the kernel checks the calling connection's grant.
    Result ready(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut, uint64_t *readySeqOut);
    Result composite(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut);
    Result cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq);

    int32_t kernelStatus() const { return kernelStatus_; }
    const phxn_surf_share &lastReply() const { return last_; }

private:
    Result callOp(uint32_t op, phxn_surf_share &s);
    Transport *transport_ = nullptr;
    int32_t kernelStatus_ = 0;
    phxn_surf_share last_{};   // value-initialised C struct (see init)
    bool initialized_ = false;
};

// ---- process-wide submit tickets -------------------------------------------------------------------------------
// The RADV winsys records every successful N48N submit here (and the kernel independently binds the ticket to that
// connection). The NVMTL plugin, which submits through the same process's RADV, arms with the newest recorded
// ticket. This is NOT authority by itself: the kernel re-checks that the calling connection submitted the seq.
void noteSubmit(uint64_t seq, uint32_t generation = 0);
Ticket lastSubmit();
void clearSubmitTickets();

// ---- the process's ONE shared-surface connection -------------------------------------------------------------
// Selector 23 binds a ticket to the CONNECTION that submitted it, and an ARM naming another connection's ticket is
// refused by the kernel. The plugin and RADV therefore must share one N48N connection for shared surfaces: the
// winsys owns it (it is the side that submits), registers it here, and any other client in the process borrows it.
// adoptProcessClient(nullptr) clears it. Registration is not authorization: the kernel still decides.
void adoptProcessClient(Client *client);
Client *processClient();

// ---- Hello reply decode ----------------------------------------------------------------------------------------
// Selector 0 returns `ABI version | minor << 16 | granted capability bits` in scalarOutput[0]. The low 16 bits are
// therefore NOT a bare version: with `debug.phx_surfshare=1` the kernel grants PHXN_HELLO_F_SURFSHARE (bit 9), so a
// correct reply is 0xC0201 (version 1, minor 12), while gate-off is 0xC0001. Only the defined, granted capability
// bits are stripped before the version comparison; any other bit left in the version field is a real ABI mismatch.
// This is the single decode used by BOTH the owning (IokitTransport) and borrowing (BorrowedN48nTransport) paths.
// Returns false for an I/O failure, an empty/short reply, or a genuinely wrong ABI. `capableOut` (optional)
// receives the SURFSHARE grant; `liveDiagOut` (optional) receives the LIVEDIAG grant, which is the only proof that a
// reason=1 refusal's reserved[3] is a real live-entry count rather than an untouched zero.
bool decodeHelloReply(bool callOk, uint32_t outCount, uint64_t reply, bool *capableOut = nullptr,
                      bool *liveDiagOut = nullptr);

// ---- production: adopt the RADV submitter's N48N connection ---------------------------------------------------
// The kernel records every successful Scheduler::submit on the io_connect_t that made it (recentTicket() in
// PhxNativeClient). A client that opens its own IOServiceOpen("PhxBringup", ..., 'N48N') connection can negotiate
// the SURFSHARE capability, but ARM naming a ticket from the RADV connection is always refused: that connection
// never saw the submit. In production the RADV/Darwin winsys therefore hands its ALREADY-OPEN io_connect_t here;
// the borrowed transport sends selector 23 on that same connection and never opens or closes a second one.
//
// `conn` is owned by the caller (RADV) and stays valid until that caller closes it; the borrowed transport does NOT
// IOServiceClose it. A connection with a well-formed Hello reply yields a transport even when SURFSHARE is withheld
// (`capableOut` = 0), so the caller can renegotiate after the runtime gate opens on that SAME connection. Null means
// the connection is invalid, did not answer, or answered a different/older ABI; such a connection is never retried.
// On true the caller must keep the connection alive for as long as any shared-surface client exists, and must clear
// it (adoptProcessClient(nullptr) -> phx_ss_adopt_process_client(NULL)) before closing it.
// Only available on Apple; returns null elsewhere. The caller owns the returned client (pass it to
// adoptProcessClient to register it); close that registration before closing the underlying io_connect_t.
Transport *createBorrowedN48nTransport(uint64_t connection, uint32_t *capableOut = nullptr);


// The real N48N transport. Returns null on a host without IOKit or when PhxBringup is not present.
Transport *createIokitTransport();

} // namespace share
} // namespace phx
