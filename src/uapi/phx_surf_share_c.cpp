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

struct phx_ss_client {
    Client client;
};

static phx_ss_client *gProcessClient;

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
    // Client::open() closes the transport itself when Hello withheld SURFSHARE (gate off, or an older kext); both
    // that and "no PhxBringup" mean the same thing to a caller: keep the old path.
    if (!c->client.open(t)) {
        delete c;
        return nullptr;
    }
    if (capableOut) *capableOut = 1;
    return c;
}

void phx_ss_close(phx_ss_client *c) {
    if (!c) return;
    if (gProcessClient == c) phx_ss_adopt_process_client(nullptr);
    c->client.close();
    delete c;
}

// The registry keeps the C handle so no pointer is reinterpreted between the two types.
phx_ss_client *phx_ss_adopt_process_client(phx_ss_client *c) {
    phx_ss_client *prev = gProcessClient;
    gProcessClient = c;
    phx::share::adoptProcessClient(c ? &c->client : nullptr);
    return prev;
}

phx_ss_client *phx_ss_process_client(void) { return gProcessClient; }

int phx_ss_kernel_status(const phx_ss_client *c) { return c ? c->client.kernelStatus() : 0; }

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
    const Result r = c->client.exportBacking(d, perm, cookieOut, boOut);
    if (statusOut) *statusOut = st(r, c->client);
    return static_cast<int>(r);
}

int phx_ss_import(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm,
                  uint32_t *boOut, uint32_t *pitchOut, uint64_t *lengthOut, uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    Layout l{};
    const Result r = c->client.importBacking(surfaceID, plane, cookie, perm, &l, boOut);
    if (r == Result::Ok) {
        if (pitchOut) *pitchOut = l.pitch;
        if (lengthOut) *lengthOut = l.length;
    }
    if (statusOut) *statusOut = st(r, c->client);
    return static_cast<int>(r);
}

int phx_ss_release(phx_ss_client *c, uint32_t bo) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    return static_cast<int>(c->client.release(bo));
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
    const Result r = c->client.arm(surfaceID, plane, Ticket{seq, 0}, stateOut, &acked);
    if (statusOut) *statusOut = st(r, c->client);
    if (r == Result::Ok && seqOut) *seqOut = acked;
    return static_cast<int>(r);
}

int phx_ss_ready(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                 uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client.ready(surfaceID, plane, seq, stateOut, nullptr);
    if (statusOut) *statusOut = st(r, c->client);
    return static_cast<int>(r);
}

int phx_ss_composite(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                     uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client.composite(surfaceID, plane, seq, stateOut);
    if (statusOut) *statusOut = st(r, c->client);
    return static_cast<int>(r);
}

int phx_ss_cancel(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *statusOut) {
    if (!c) return PHX_SS_C_NO_CAPABILITY;
    const Result r = c->client.cancel(surfaceID, plane, seq);
    if (statusOut) *statusOut = st(r, c->client);
    return static_cast<int>(r);
}

void phx_ss_note_submit(uint64_t seq, uint32_t generation) { phx::share::noteSubmit(seq, generation); }

uint64_t phx_ss_last_submit(uint32_t *generationOut) {
    const Ticket t = phx::share::lastSubmit();
    if (generationOut) *generationOut = t.generation;
    return t.seq;
}

void phx_ss_clear_submits(void) { phx::share::clearSubmitTickets(); }

} // extern "C"
