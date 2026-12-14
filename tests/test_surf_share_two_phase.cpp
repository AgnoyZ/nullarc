//
//  test_surf_share_two_phase.cpp — the bounded TWO-PHASE selector-23 entry for the next live round, offline.
//
//  e754 (build/e754-a6b1496-live) proved authorization + real GPU pixels from a standalone probe, but could not
//  prove the a6b1496 delta end-to-end because (a) the standalone probe's connection never submitted an N48N
//  ticket, and (b) a process whose connection was opened while debug.phx_surfshare was 0 never re-negotiated.
//  The next round must run ONE bounded producer through both phases WITHOUT a new connection or a WindowServer
//  restart:
//
//      Phase 0 (gate 0):  the real RADV/N48N connection is adopted and KEPT; its Hello withheld SURFSHARE. The
//                         negative control is recorded here: the old surface stays an ordinary Host BO, nothing is
//                         exported, no version exists, and no selector-23 mutating op succeeds.
//      (external)         the operator opens debug.phx_surfshare=1; the SAME process re-sends Hello on the SAME
//                         connection (no second IOServiceOpen, no launchd change, no WindowServer restart).
//      Phase 1 (gate 1):  the SAME producer creates a NEW IOSurface; it EXPORTs, a real submit ticket is bound to
//                         the writable shared backing, and production publish runs ARM(acked) -> READY -> COMPOSITE
//                         on that exact ticket. The old surface still keeps its Host BO.
//
//  This file drives the REAL plugin and the fake selector-23 kernel to pin that order and its preconditions on the
//  CPU: gate-off retention, one same-connection Hello, a new-surface export, the same-ticket ARM/READY/COMPOSITE,
//  and the old surface never reattached. It is a bounded, terminating drill (fixed loops, no threads).
//
//  What it does NOT prove (stated, not claimed): the non-EXEC GEM_VA MAP and the actual GPU submission belong to
//  the RADV/Mesa side (tests/test_mesa_shared_noexec.cpp pins the shared-vs-host MAP flags offline; the live run
//  must read the real GEM_VA flags 0x6 with bit 0x8 clear). The live standalone accept probe's exit 20 meaning is
//  unchanged: a connection that submitted no ticket still cannot ARM, and this drill does not make it able to.
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>

extern phx::share::Transport *(*gPhxSsTransportFactory)();
extern "C" void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *, uint64_t, uint64_t, int *);
extern "C" uint64_t nvmtl_ss_connection(void);

namespace {

constexpr uint32_t kOldSurface = 0x0E54;   // created while the gate was off (phase 0)
constexpr uint32_t kNewSurface = 0x0E55;   // created by the SAME producer after the gate opened (phase 1)
constexpr uint32_t kNewSurfaceA = 0x0E56;  // first fresh surface after the gate opens (inside/at the deadline)
constexpr uint32_t kNewSurfaceB = 0x0E57;  // second fresh surface on the same registration
constexpr uint64_t kConn = 0x51;
constexpr uint64_t kRegistration = 7;

/* A controllable monotonic clock for the throttle drill: the plugin reads it through nvmtl_ss_test_set_now()
 * instead of CLOCK_MONOTONIC, so the e779 timing (bind at 0, gate open 469 ms, new bind 479 ms) is exact and needs
 * no sleep. */
uint64_t gNowNs = 0;
uint64_t fakeNowNs() { return gNowNs; }
std::vector<std::string> gOnLines;
void captureOnLine(const char *line) {
    if (line) gOnLines.emplace_back(line);
}
bool sawOn(const std::string &needle) {
    for (const std::string &l : gOnLines)
        if (l.find(needle) != std::string::npos) return true;
    return false;
}

phxtest::FakeSurfShareTransport *gNext = nullptr;
phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNext;
    gNext = nullptr;
    return t;
}
int importHost(void *, const void *, uint64_t) { return 0; }

/* Capture the unified-log mirror for phase 1, so the drill proves the READY query runs on the captured ticket too
 * (READY is a read-only state lookup; it is emitted between ARM and COMPOSITE). */
int gSawArm, gSawReady, gSawComposite;
void captureMirror(const char *line) {
    if (!line) return;
    if (std::strstr(line, " op=arm ")) gSawArm++;
    if (std::strstr(line, " op=ready ")) gSawReady++;
    if (std::strstr(line, " op=composite ")) gSawComposite++;
}

/* e779's exact timing, on a controllable clock: the gate-0 bind (t=0) spends the plugin's one Hello and records
 * retry_after=t+1 s; the gate opens at 469 ms; two fresh surfaces are wrapped at 479 ms and 999 ms (inside the
 * window) and are silently served by Host BOs; at exactly the recorded deadline the SAME registration re-sends
 * Hello, becomes capable, and only then can the new surface EXPORT/publish. Then two clear/re-adopt cycles prove
 * the grant, receipts and deadline die with the registration. */
void testCooldownWindowAndReadoption() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phx_ss_clear_submits();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(/*capable=*/true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);

    t->setCapable(false);   // RADV's live Hello answered while debug.phx_surfshare was 0
    assert(nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable) != nullptr);
    assert(capable == 0);
    const uint64_t adoptEpoch = nvmtl_ss_epoch();
    const int opensBefore = t->opens();
    const size_t connsBefore = world.connCount();

    nvmtl_ss_test_set_retry_interval(1000000000ull);
    nvmtl_ss_test_reset_retry();
    nvmtl_ss_test_set_now(&fakeNowNs);
    nvmtl_ss_test_set_unified_sink(&captureOnLine);
    nvmtl_ss_test_set_unified(1);
    gOnLines.clear();

    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t len = static_cast<uint64_t>(pitch) * h;

    // t=0: the gate-0 old surface's first bind is the one attempt the throttle allows. It answers gate-off and
    // records the absolute 1 s deadline the next bind will compare against.
    gNowNs = 0;
    assert(nvmtl_surf_share_bind(kOldSurface, 0, 1, w, h, pitch, len) == -1);
    assert(nvmtl_ss_test_state() == 0);
    assert(world.entryCount() == 0);
    assert(t->renegotiates() == 1);
    assert(sawOn("op=on-attempt result=0 reason=gate-off"));
    assert(sawOn("retry_after_ns=1000000000"));

    // t=469 ms: the controller opens the gate (exactly e779's gate_wait_ms). Both fresh surfaces arrive INSIDE the
    // still-running deadline; each must fall back before any selector-23 call and cache nothing.
    world.setGate(true);
    t->setHelloCapable(true);
    gNowNs = 469ull * 1000000ull;
    assert(nvmtl_surf_share_bind(kNewSurfaceA, 0, 1, w, h, pitch, len) == -1);
    gNowNs = 479ull * 1000000ull;
    assert(nvmtl_surf_share_bind(kNewSurfaceB, 0, 1, w, h, pitch, len) == -1);
    gNowNs = 999999999ull;
    assert(nvmtl_surf_share_bind(kNewSurfaceA, 0, 1, w, h, pitch, len) == -1);
    assert(world.entryCount() == 0);
    assert(nvmtl_ss_test_state() == 0);
    assert(t->renegotiates() == 1);                       // suppressed attempts send no Hello
    assert(sawOn("op=on-deferred reason=rate-limit retry_after_ns=1000000000 conn=81 reg=7"));

    // t=1 s exactly: the deadline has passed, so the SAME registration (no new open, no new connection) is
    // renegotiated; only now does the fresh surface export and become publishable.
    gNowNs = 1000000000ull;
    assert(nvmtl_surf_share_bind(kNewSurfaceA, 0, 1, w, h, pitch, len) == 0);
    assert(world.entryCount() == 1);
    assert(nvmtl_ss_test_state() == 1);
    assert(t->renegotiates() == 2);
    assert(t->opens() == opensBefore);
    assert(world.connCount() == connsBefore);
    assert(nvmtl_ss_connection() == kConn && nvmtl_ss_registration() == kRegistration);
    assert(nvmtl_ss_epoch() == adoptEpoch + 1);
    assert(sawOn("op=on-capable result=1"));
    {
        char want[96];
        std::snprintf(want, sizeof want, "op=on-capable result=1 conn=%llu reg=%llu epoch=%llu",
                      (unsigned long long)kConn, (unsigned long long)kRegistration,
                      (unsigned long long)(adoptEpoch + 1));
        assert(sawOn(want));
    }
    assert(nvmtl_surf_share_bind(kNewSurfaceB, 0, 1, w, h, pitch, len) == 0);
    assert(world.entryCount() == 2);
    assert(t->renegotiates() == 2);                       // a second surface on a capable registration: no Hello

    // The old surface is still an ordinary Host BO and is never reattached by the grant.
    assert(nvmtl_surf_share_grant(kOldSurface, nullptr) == -1);
    nvmtl_ss_grant oldGrant;
    int ownsOld = 1;
    assert(nvmtl_surf_share_import_host(kOldSurface, (const void *)0x1000, 4096, importHost, nullptr, &oldGrant,
                                        &ownsOld) == 0);
    assert(oldGrant.bo == 0 && ownsOld == 0);

    // Publish the exact ticket; a freshly bound surface with no ticket must still refuse.
    const uint64_t seq = t->submit(kNewSurfaceA, 0, /*wrote=*/true);
    phx_ss_note_submit_for_surface(seq, kNewSurfaceA, 0, /*generation=*/1);
    uint64_t out = 0;
    assert(nvmtl_surf_share_publish(kNewSurfaceA, &out) == 0 && out == seq);
    assert(world.versionState(kNewSurfaceA, 0, seq) == PHXN_SS_STATE_COMPOSITED);
    uint64_t none = 777;
    assert(nvmtl_surf_share_publish(kNewSurfaceB, &none) != 0 && none == 0);
    assert(world.versionState(kNewSurfaceB, 0, seq) == PHXN_SS_STATE_NONE);
    // A foreign cookie is refused, not silently imported.
    uint32_t bo = 0, status = 0;
    assert(phx_ss_import(c, kNewSurfaceA, 0, 0xDEADBEEF, PHX_SS_C_PERM_READ, &bo, nullptr, nullptr, &status) ==
           PHX_SS_C_REFUSED);

    // ---- clear/re-adopt cycle 1: the closed lifetime's grants and receipts die with it --------------------
    nvmtl_ss_test_clear_registration(kConn, kRegistration);
    assert(nvmtl_ss_test_state() == 0);
    assert(nvmtl_ss_connection() == 0);
    assert(nvmtl_surf_share_grant(kNewSurfaceA, nullptr) == -1);
    gOnLines.clear();
    assert(nvmtl_surf_share_bind(kNewSurfaceA, 0, 1, w, h, pitch, len) == -1);
    assert(sawOn("op=on-deferred reason=no-client"));

    phxtest::FakeSurfShareTransport *t2 = world.connect(/*capable=*/true);
    gNext = t2;
    int capable2 = 0;
    phx_ss_client *c2 = phx_ss_open(&capable2);
    assert(c2 && capable2);
    phx_ss_adopt_process_client(c2);
    t2->setCapable(false);
    assert(nvmtl_ss_provider_adopt_client_for_test(c2, kConn + 1, kRegistration + 1, &capable2) != nullptr);
    assert(capable2 == 0);
    const uint64_t epoch2 = nvmtl_ss_epoch();
    // The adopt reset the deadline: the next bind attempts immediately on the replacement lifetime.
    world.setGate(true);
    t2->setHelloCapable(true);
    gNowNs += 1;
    assert(nvmtl_surf_share_bind(kNewSurfaceA, 0, 1, w, h, pitch, len) == 0);
    assert(t2->renegotiates() == 1);
    assert(nvmtl_ss_connection() == kConn + 1 && nvmtl_ss_registration() == kRegistration + 1);
    assert(nvmtl_ss_epoch() == epoch2 + 1);
    // A late clear of the OLD lifetime must not touch the replacement (registration ordinal differs).
    nvmtl_ss_test_clear_registration(kConn + 1, kRegistration);
    assert(nvmtl_ss_connection() == kConn + 1 && nvmtl_ss_test_state() == 1);

    // ---- clear/re-adopt cycle 2: the same invariants on the next lifetime --------------------------------
    nvmtl_ss_test_clear_registration(kConn + 1, kRegistration + 1);
    assert(nvmtl_ss_connection() == 0);
    assert(nvmtl_surf_share_grant(kNewSurfaceA, nullptr) == -1);
    phxtest::FakeSurfShareTransport *t3 = world.connect(/*capable=*/true);
    gNext = t3;
    int capable3 = 0;
    phx_ss_client *c3 = phx_ss_open(&capable3);
    assert(c3 && capable3);
    phx_ss_adopt_process_client(c3);
    t3->setCapable(false);
    assert(nvmtl_ss_provider_adopt_client_for_test(c3, kConn + 2, kRegistration + 2, &capable3) != nullptr);
    assert(capable3 == 0);
    const uint64_t epoch3 = nvmtl_ss_epoch();
    world.setGate(true);
    t3->setHelloCapable(true);
    gNowNs += 1;
    assert(nvmtl_surf_share_bind(kNewSurfaceB, 0, 1, w, h, pitch, len) == 0);
    assert(t3->renegotiates() == 1);
    assert(nvmtl_ss_connection() == kConn + 2 && nvmtl_ss_registration() == kRegistration + 2);
    assert(nvmtl_ss_epoch() == epoch3 + 1);

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    phx_ss_close(c2);
    phx_ss_close(c3);
    nvmtl_ss_test_set_now(nullptr);
    nvmtl_ss_test_set_retry_interval(1000000000ull);
    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[cooldown] gate-off attempt at t=0; surfaces at 469/479/999 ms fall back silently; at t=1 s the SAME "
              "registration renegotiates and only then exports/publishes; two clear/re-adopt cycles keep the "
              "grant/epoch/deadline scoped to their own lifetime");
}

} // namespace

int main() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phx_ss_clear_submits();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(/*capable=*/true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);

    // ---- Phase 0: gate off, same real connection retained ------------------------------------------------
    t->setCapable(false);                       // this connection's live Hello withheld SURFSHARE
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable);
    assert(adopted && capable == 0);            // registered lifetime, not capable yet
    const int opensPhase0 = t->opens();
    const uint64_t connsPhase0 = world.connCount();

    // Negative control: the old surface cannot bind/export, and its host import stays an ordinary Host BO.
    assert(nvmtl_surf_share_bind(kOldSurface, 0, 1, 1920, 1080, 1920 * 4, 1920ull * 1080 * 4) == -1);
    nvmtl_ss_grant oldGrant;
    int ownsOld = 1;
    assert(nvmtl_surf_share_import_host(kOldSurface, (const void *)0x1000, 4096, importHost, nullptr, &oldGrant,
                                        &ownsOld) == 0);
    assert(oldGrant.bo == 0 && ownsOld == 0);
    assert(world.entryCount() == 0);            // no export entry exists
    assert(nvmtl_surf_share_grant(kOldSurface, nullptr) == -1);
    std::puts("[gate 0] negative control: no export, old surface keeps an ordinary Host BO, no version");

    // ---- External gate open: the SAME connection re-sends Hello (no second open, no restart) -------------
    t->setHelloCapable(true);
    nvmtl_ss_test_reset_retry();
    assert(nvmtl_surf_share_on() == 1);
    assert(nvmtl_ss_test_state() == 1);
    assert(t->opens() == opensPhase0);          // renegotiate is not a new connection
    assert(world.connCount() == connsPhase0);   // and not a new client/registration
    std::puts("[gate 0->1] same connection renegotiated; opens and connection count unchanged");

    // ---- Phase 1: same producer creates a NEW surface and publishes on that exact ticket -----------------
    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t len = static_cast<uint64_t>(pitch) * h;
    assert(nvmtl_surf_share_bind(kNewSurface, 0, 1, w, h, pitch, len) == 0);
    assert(world.entryCount() == 1);
    nvmtl_ss_grant newGrant;
    assert(nvmtl_surf_share_grant(kNewSurface, &newGrant) == 0);
    assert(newGrant.bo != 0 && newGrant.connection == kConn);

    const uint64_t seq = t->submit(kNewSurface, 0, /*real=*/true);
    phx_ss_note_submit_for_surface(seq, kNewSurface, 0, /*generation=*/1);
    uint64_t out = 0;
    // Turn on the bounded unified channel for this publish so the READY query runs on the same captured client.
    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_unified(1);
    assert(nvmtl_surf_share_publish(kNewSurface, &out) == 0);
    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    assert(out == seq);                                                   // the ACKed ticket, not a guess
    assert(world.versionState(kNewSurface, 0, seq) == PHXN_SS_STATE_COMPOSITED);
    assert(gSawArm >= 1 && gSawReady >= 1 && gSawComposite >= 1);         // same-ticket ARM/READY/COMPOSITE
    std::puts("[gate 1] new surface exported; ARM acked the same ticket; READY/COMPOSITE reached on it");

    // The old surface is NOT reattached: it still keeps its Host BO and still has no grant/export.
    assert(nvmtl_surf_share_grant(kOldSurface, nullptr) == -1);
    assert(world.entryCount() == 1);            // only the new surface's entry
    std::puts("[gate 1] old surface keeps its Host BO; never reattached as a Shared grant");

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;

    testCooldownWindowAndReadoption();

    std::puts("[note] non-EXEC GEM_VA MAP is the Mesa/RADV leg (tests/test_mesa_shared_noexec.cpp); the live run "
              "reads flags 0x6 with 0x8 clear");
    std::puts("[note] the standalone accept probe's exit-20 meaning is unchanged: no submitted ticket, no ARM");
    std::puts("two-phase selector-23 entry: PASS");
    return 0;
}
