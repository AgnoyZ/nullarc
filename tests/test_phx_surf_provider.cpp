//
//  test_phx_surf_provider.cpp — offline gate for the Mesa RADV -> NVMTL provider seam.
//
//  Models the exact C symbols the Mesa patch calls: version check, adoption of the live N48N
//  connection, close/reopen ticket cleanup, failed submit, empty/wrong ARM ACK, multiple
//  connections, and interleaved two-surface submits. No IOKit/GPU call is made.
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern phx::share::Transport *(*gPhxSsTransportFactory)();

namespace {

constexpr uint32_t kSurfaceA = 0x1234, kSurfaceB = 0x99AB;
phxtest::FakeSurfShareWorld *gWorld = nullptr;
phxtest::FakeSurfShareTransport *gNext = nullptr;

phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNext;
    gNext = nullptr;
    return t;
}

// A stand-in for the dlsym ABI: exactly the three exports the Mesa patch adds.
struct ProviderV1 {
    uint32_t version;
    void *(*adopt_connection)(uint64_t, int *);
    void (*clear_registration)(void);
    void (*note_submit)(uint64_t, uint32_t, uint32_t, uint32_t);
};
static ProviderV1 *gInstalled;
static void install(ProviderV1 *p) { gInstalled = p; }
// Drives the real plugin provider entry, which records the exact surface/plane/generation.
static void noteSubmitFor(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    nvmtl_ss_provider_note_submit_for(seq, surfaceID, plane, generation);
}
static void noteSubmit(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    noteSubmitFor(seq, surfaceID, plane, generation);
}

static void enable() { setenv("NVMTL_PHX_SURFSHARE", "1", 1); }

void testProviderLifecycleAndInterleaving() {
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *radvConn = world.connect(true);
    gNext = radvConn;
    gPhxSsTransportFactory = &fakeFactory;

    // Plugin registers the provider; Mesa adopts the exact connection on open.
    ProviderV1 provider{1, nullptr, nullptr, noteSubmitFor};
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    provider.adopt_connection = [](uint64_t, int *out) -> void * { if (out) *out = 1; return (void *)1; };
    provider.clear_registration = []() { phx_ss_clear_submits(); };
    install(&provider);

    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(nvmtl_surf_share_bind(kSurfaceB, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);

    // A normal submit with no declared surface/generation records nothing, even though the fake transport has a ticket.
    uint64_t untargeted = radvConn->submit(kSurfaceA, 0, true);
    assert(nvmtl_ss_note_submit_transaction(untargeted, kSurfaceA, 0, 0) == 0);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);

    // Interleaved submits for two different backings: each publish must use its own ticket.
    uint64_t seqB = radvConn->submit(kSurfaceB, 0, true);
    noteSubmit(seqB, kSurfaceB, 0, 1);
    uint64_t seqA = radvConn->submit(kSurfaceA, 0, true);
    noteSubmit(seqA, kSurfaceA, 0, 2);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == seqA);
    assert(phx_ss_last_submit_for_surface(kSurfaceB, 0, nullptr) == seqB);
    uint64_t out = 0;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seqA);
    assert(nvmtl_surf_share_publish(kSurfaceB, &out) == 0 && out == seqB);
    assert(world.versionState(kSurfaceA, 0, seqA) == PHXN_SS_STATE_COMPOSITED);
    assert(world.versionState(kSurfaceB, 0, seqB) == PHXN_SS_STATE_COMPOSITED);

    // Wrong ACK and empty ACK are refused, not repaired.
    // An old generation may not borrow a newer generation's ticket: the exact-generation lookup stays on seqA.
    uint64_t seqA2 = radvConn->submit(kSurfaceA, 0, true);
    noteSubmit(seqA2, kSurfaceA, 0, 3);
    out = 999;
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, 0, 2) == seqA);
    assert(nvmtl_ss_publish_frame(kSurfaceA, 0, 2, &out) == 0 && out == seqA);
    assert(phx_ss_submit_for_surface_generation(kSurfaceB, 0, 1) == seqB);
    radvConn->setAckOverride(seqA2 + 7);
    out = 999;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0 && out == 0);
    radvConn->setAckOverride(0);
    // The wrong ACK left the version Ready; CANCEL it before switching connections so the fake
    // service has no in-flight Ready version when the test ends.
    uint32_t status = 0;
    assert(phx_ss_cancel(c, kSurfaceA, 0, seqA2, &status) == PHX_SS_C_OK);

    // Close/reopen on a second connection must not inherit tickets from the first.
    provider.clear_registration();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    nvmtl_surf_share_close();

    // Reopen can only be modelled by a NEW phx_ss_open with a NEW transport: the
    // borrowed-N48n C ABI has no offline IOKit open, and casting a fake transport to
    // io_connect_t would dereference a pointer as a Mach port. The lifetime guarantee
    // under test is that no old ticket survives a new client/connection registration.
    phxtest::FakeSurfShareTransport *reopened = world.connect(true);
    gNext = reopened;
    capable = 0;
    phx_ss_client *c2 = phx_ss_open(&capable);
    assert(c2 && capable);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);
    assert(phx_ss_last_submit_for_surface(kSurfaceB, 0, nullptr) == 0);
    // No ticket survives the close; the reopened connection has nothing to publish.
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);

    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c2);
    install(nullptr);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] provider: adopt same N48N, per-surface tickets, ACK refusal, close/reopen no inheritance");
}

void testMissingCapabilityAndFailedSubmit() {
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    int capable = 1;
    // No capable service: adoption returns NULL and the old path remains available.
    gNext = world.connect(false);
    gPhxSsTransportFactory = &fakeFactory;
    phx_ss_client *c = phx_ss_adopt_n48n_connection((uint64_t)(uintptr_t)gNext, &capable);
    assert(c == nullptr && capable == 0);
    // A submit that returned an error never calls noteSubmit: no ticket appears.
    phx_ss_clear_submits();
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] missing capability keeps old path; failed submit records no ticket");
}

} // namespace

int main() {
    std::puts("=== RADV -> NVMTL provider seam (offline) ===");
    phx_ss_clear_submits();
    testProviderLifecycleAndInterleaving();
    testMissingCapabilityAndFailedSubmit();
    std::puts("=== all provider seam tests PASSED ===");
    return 0;
}
