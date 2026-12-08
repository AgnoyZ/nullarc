//
//  phx_surf_share_c.cpp — extern "C" shim over phx::share::Client for the C/ObjC Metal plugin.
//
// One implementation (phx_surf_share_client.cpp) and one process-wide ticket record: the RADV winsys records the
// N48N submit it actually made and the plugin arms with phx_ss_last_submit(). The kernel still proves the ticket
// belongs to the calling connection, so a wrong/foreign sequence is refused there, not accepted here.
//
#include "phx_surf_share_c.h"
#include "phx_surf_share_client.h"

// The C header mirrors the permission bits; one build-time check keeps the mirror honest.
static_assert(PHX_SS_C_PERM_READ == PHXN_SS_PERM_READ, "PHX_SS_C_PERM_READ mirrors PHXN_SS_PERM_READ");
static_assert(PHX_SS_C_PERM_WRITE == PHXN_SS_PERM_WRITE, "PHX_SS_C_PERM_WRITE mirrors PHXN_SS_PERM_WRITE");

// Offline test seam: when set, phx_ss_open() uses this transport factory instead of the IOKit one. Production never
// sets it; tests link the same C shim against a fake selector-23 kernel without opening a real user client.
phx::share::Transport *(*gPhxSsTransportFactory)() = nullptr;

using phx::share::Client;
using phx::share::Layout;
using phx::share::Result;
using phx::share::SurfaceDesc;
using phx::share::Ticket;

// A C handle over the ONE process-wide C++ client. `client` is owned when `owns` is true (phx_ss_open / adoption
// of a borrowed io_connect_t); otherwise it aliases the RADV winsys's C++ Client (phx_ss_process_client), so the
// plugin and the submitter are literally the same connection -- there is no second process-global.
struct phx_ss_client {
    Client *client = nullptr;
    bool owns = false;       // true when this handle owns the Client (and its transport)
};

static phx_ss_client *gProcessClient;
static phx_ss_client gBorrowedProcessHandle;   // non-owning C view of the RADV winsys C++ client

// Per-(surface,plane) newest submit ticket. The global "newest submit" is NOT enough: a frame for surface A must
// never be fenced with the newest submit for surface B. The kernel still proves the ticket belongs to this
// connection, this plane and the backing held at submit time; this ring only avoids handing the plugin a ticket
// that belongs to another surface. Written on submit, read on publish.
namespace {
constexpr uint32_t kSurfaceTickets = 16;
struct SurfaceTicket {
    uint32_t surfaceID = 0, plane = 0;
    uint64_t seq = 0;
    uint32_t generation = 0;
};
SurfaceTicket gSurfaceTickets[kSurfaceTickets];
uint32_t gSurfaceTicketPos = 0;
} // namespace

namespace {
inline uint32_t st(Result r, const Client &c) {
    if (r == Result::Ok) return 0;
    if (r == Result::Refused) return static_cast<uint32_t>(c.kernelStatus());
    return static_cast<uint32_t>(r);
}
} // namespace

extern "C" {

phx_ss_client *phx_ss_open(int *capableOut) {
    if (capableOut) *capableOut = 0;
    phx::share::Transport *t = gPhxSsTransportFactory ? gPhxSsTransportFactory()
                                                      : phx::share::createIokitTransport();
    if (!t) return nullptr;
    auto *c = new phx_ss_client();
    c->client = new Client();
    c->owns = true;
    // Client::open() closes the transport itself when Hello withheld SURFSHARE (gate off, or an older kext); both
    // that and "no PhxBringup" mean the same thing to a caller: keep the old path.
    if (!c->client->open(t)) {
        delete c->client;
        delete c;
        return nullptr;
    }
    if (capableOut) *capableOut = 1;
    return c;
}

void phx_ss_close(phx_ss_client *c) {
    if (!c) return;
    if (gProcessClient == c) phx_ss_adopt_process_client(nullptr);
    // Nothing may be armed after this connection is gone; discard every recorded ticket before the close.
    phx_ss_clear_submits();
    if (c->owns) { c->client->close(); delete c->client; }   // a borrowed C++ client belongs to RADV
    delete c;
}

// ---- the ONE process-wide connection -------------------------------------------------------------------------------
// There is exactly one shared-surface connection per process. It is the N48N io_connect_t on which the RADV winsys
// made the submit (the kernel records tickets on that connection). Both the C ABI here and the C++ client use the
// SAME phx::share::processClient() registry; the C handle is a thin owner wrapper, never a second global.
phx_ss_client *phx_ss_adopt_process_client(phx_ss_client *c) {
    phx_ss_client *prev = gProcessClient;
    gProcessClient = c;
    phx::share::adoptProcessClient(c ? c->client : nullptr);
    // A registration change means a different submitting connection. Any ticket recorded before it belongs to the
    // old connection and must never be published through the new one (nor survive a close/reopen of the same name).
    phx_ss_clear_submits();
    return prev;
}

phx_ss_client *phx_ss_process_client(void) {
    // One C handle over the C++ process client, whether RADV registered it through C++ or this C ABI did. No second
    // global and no second io_connect_t: the plugin borrows the exact connection that made the submit tickets.
    phx::share::Client *cc = phx::share::processClient();
    if (!cc) { gProcessClient = nullptr; return nullptr; }
    if (gProcessClient && gProcessClient->client == cc) return gProcessClient;
    if (!gBorrowedProcessHandle.client) {
        gBorrowedProcessHandle.client = cc;
        gBorrowedProcessHandle.owns = false;
    } else {
        gBorrowedProcessHandle.client = cc;
    }
    gProcessClient = &gBorrowedProcessHandle;
    return gProcessClient;
}

// Production registration: wrap the RADV submitter's ALREADY-OPEN N48N connection. No second IOServiceOpen, no
// second process global. `connection` is an io_connect_t; the caller (RADV) owns it and must keep it alive until
// phx_ss_adopt_process_client(nullptr) is called and the connection is then closed by RADV.
#ifdef PHX_SS_REAL_ALIAS
#define phx_ss_adopt_n48n_connection phx_ss_adopt_n48n_connection_real
#endif
phx_ss_client *phx_ss_adopt_n48n_connection(uint64_t connection, int *capableOut) {
    if (capableOut) *capableOut = 0;
    uint32_t capable = 0;
    phx::share::Transport *t = phx::share::createBorrowedN48nTransport(connection, &capable);
    if (!t) return nullptr;   // null/dead connection or an older/foreign ABI: nothing safe to retry
    auto *c = new phx_ss_client();
    c->client = new Client();
    c->owns = true;
    // attach() keeps a gate-off Hello's transport: the SAME connection can be renegotiated after the runtime gate
    // opens. All ops still refuse while capable() is false, so the old path is unchanged until then.
    c->client->attach(t);
    // Tickets belong to the connection that submitted them. A new (or reopened) connection must not inherit any
    // per-surface ticket recorded by an earlier one, even if an io_connect_t name happens to be reused.
    phx_ss_clear_submits();
    phx_ss_adopt_process_client(c);
    if (capableOut) *capableOut = c->client->capable() ? 1 : 0;
    return c;
}

int phx_ss_renegotiate(phx_ss_client *c) {
    return (c && c->client->renegotiate()) ? 1 : 0;
}

int phx_ss_capable(const phx_ss_client *c) {
    return (c && c->client->capable()) ? 1 : 0;
}

/* 1 only when Hello on this client's connection GRANTED PHXN_HELLO_F_LIVEDIAG. The refusal line must print this
 * alongside live=: reserved[3]=0 without the grant is an old kernel's untouched zero, never a live-count of 0. */
int phx_ss_has_livediag(const phx_ss_client *c) {
    return (c && c->client->liveDiag()) ? 1 : 0;
}


int phx_ss_kernel_status(const phx_ss_client *c) { return c ? c->client->kernelStatus() : 0; }

int phx_ss_export(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width,
                  uint32_t height, uint32_t pitch, uint64_t offset, uint64_t length, uint32_t perm,
                  uint64_t *cookieOut, uint32_t *boOut, uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    SurfaceDesc d{};
    d.surfaceID = surfaceID;
    d.plane = plane;
    d.layout.format = format;
    d.layout.width = width;
    d.layout.height = height;
    d.layout.pitch = pitch;
    d.layout.offset = offset;
    d.layout.length = length;
    const Result r = c->client->exportBacking(d, perm, cookieOut, boOut);
    if (statusOut) *statusOut = st(r, *c->client);
    return static_cast<int>(r);
}

int phx_ss_import(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm,
                  uint32_t *boOut, uint32_t *pitchOut, uint64_t *lengthOut, uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    Layout l{};
    const Result r = c->client->importBacking(surfaceID, plane, cookie, perm, &l, boOut);
    if (r == Result::Ok) {
        if (pitchOut) *pitchOut = l.pitch;
        if (lengthOut) *lengthOut = l.length;
    }
    if (statusOut) *statusOut = st(r, *c->client);
    return static_cast<int>(r);
}

int phx_ss_release(phx_ss_client *c, uint32_t bo) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    return static_cast<int>(c->client->release(bo));
}

int phx_ss_arm(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
               uint32_t *statusOut) {
    return phx_ss_arm_acked(c, surfaceID, plane, seq, stateOut, statusOut, nullptr);
}

int phx_ss_arm_acked(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                     uint32_t *statusOut, uint64_t *seqOut) {
    if (seqOut) *seqOut = 0;
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    uint64_t acked = 0;
    const Result r = c->client->arm(surfaceID, plane, Ticket{seq, 0}, stateOut, &acked);
    if (statusOut) *statusOut = st(r, *c->client);
    // ARM must echo the exact ticket it bound. An empty or different ACK is an ABI/transport violation: it is not a
    // version to publish, and the caller must not COMPOSITE a guessed sequence. Refuse here for every caller, not
    // only in the plugin.
    if (r == Result::Ok && !acked) return PHX_SS_C_REFUSED;
    if (r == Result::Ok && seqOut) *seqOut = acked;
    return static_cast<int>(r);
}

int phx_ss_ready(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                 uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client->ready(surfaceID, plane, seq, stateOut, nullptr);
    if (statusOut) *statusOut = st(r, *c->client);
    return static_cast<int>(r);
}

int phx_ss_composite(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                     uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client->composite(surfaceID, plane, seq, stateOut);
    if (statusOut) *statusOut = st(r, *c->client);
    return static_cast<int>(r);
}

int phx_ss_cancel(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client->cancel(surfaceID, plane, seq);
    if (statusOut) *statusOut = st(r, *c->client);
    return static_cast<int>(r);
}

uint32_t phx_ss_last_reserved(const phx_ss_client *c, unsigned index) {
    if (!c || !c->client || index >= 4) return 0;
    return c->client->lastReply().reserved[index];
}

void phx_ss_note_submit(uint64_t seq, uint32_t generation) { phx::share::noteSubmit(seq, generation); }

// Record the newest submit for THIS surface/plane. A producer must use this, not phx_ss_last_submit(), so a frame
// for one backing is never fenced with another surface's submit ticket.
void phx_ss_note_submit_for_surface(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    if (!seq || !surfaceID) return;
    phx::share::noteSubmit(seq, generation);   // keep the global record for compatibility/tests
    const uint32_t slot = __atomic_fetch_add(&gSurfaceTicketPos, 1u, __ATOMIC_RELAXED) % kSurfaceTickets;
    gSurfaceTickets[slot].surfaceID = surfaceID;
    gSurfaceTickets[slot].plane = plane;
    gSurfaceTickets[slot].generation = generation;
    __atomic_store_n(&gSurfaceTickets[slot].seq, seq, __ATOMIC_RELEASE);
}

uint64_t phx_ss_last_submit(uint32_t *generationOut) {
    const Ticket t = phx::share::lastSubmit();
    if (generationOut) *generationOut = t.generation;
    return t.seq;
}

uint64_t phx_ss_last_submit_for_surface(uint32_t surfaceID, uint32_t plane, uint32_t *generationOut) {
    uint64_t best = 0;
    uint32_t gen = 0;
    for (uint32_t i = 0; i < kSurfaceTickets; ++i) {
        const uint64_t s = __atomic_load_n(&gSurfaceTickets[i].seq, __ATOMIC_ACQUIRE);
        if (s > best && gSurfaceTickets[i].surfaceID == surfaceID && gSurfaceTickets[i].plane == plane) {
            best = s;
            gen = gSurfaceTickets[i].generation;
        }
    }
    if (generationOut) *generationOut = gen;
    return best;
}

uint64_t phx_ss_submit_for_surface_generation(uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    uint64_t best = 0;
    // Generation 0 means "no registry generation was supplied": never let that match the default zero in an
    // unwritten ring slot and turn an unknown backing into a fenced frame.
    if (!surfaceID || !generation) return 0;
    for (uint32_t i = 0; i < kSurfaceTickets; ++i) {
        const uint64_t s = __atomic_load_n(&gSurfaceTickets[i].seq, __ATOMIC_ACQUIRE);
        if (s > best && gSurfaceTickets[i].surfaceID == surfaceID && gSurfaceTickets[i].plane == plane &&
            gSurfaceTickets[i].generation == generation)
            best = s;
    }
    return best;
}

#ifdef PHX_SS_REAL_ALIAS
// Test seam: the provider test interposes phx_ss_submit_recorded() and the IOKit adopt factory to drive a concurrent
// adopt after validation. The real implementations are renamed at compile time so the interposers remain callable.
#define phx_ss_submit_recorded phx_ss_submit_recorded_real
#endif
int phx_ss_submit_recorded(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    if (!seq || !surfaceID || !generation) return 0;
    for (uint32_t i = 0; i < kSurfaceTickets; ++i) {
        if (__atomic_load_n(&gSurfaceTickets[i].seq, __ATOMIC_ACQUIRE) == seq &&
            gSurfaceTickets[i].surfaceID == surfaceID && gSurfaceTickets[i].plane == plane &&
            gSurfaceTickets[i].generation == generation)
            return 1;
    }
    return 0;
}

void phx_ss_clear_submits(void) {
    phx::share::clearSubmitTickets();
    for (uint32_t i = 0; i < kSurfaceTickets; ++i) {
        __atomic_store_n(&gSurfaceTickets[i].seq, 0ull, __ATOMIC_RELEASE);
        gSurfaceTickets[i] = SurfaceTicket{};
    }
}

} // extern "C"
