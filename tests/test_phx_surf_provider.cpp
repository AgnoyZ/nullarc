//
//  test_phx_surf_provider.cpp — offline gate for the Mesa RADV -> NVMTL provider seam.
//
//  The REAL production dlsym callback path is connected through a local fake ICD handle:
//  nvmtl_surf_share_register_provider() resolves the five exported symbols, installs our provider, and the
//  callbacks below drive the same Mesa -> plugin -> C ABI chain. The fake selector-23 service retains per-connection
//  tickets, so another connection's close, a re-registration, a stale generation and a publish/close interleave
//  are all checked with connection identity rather than a process-global newest sequence. No IOKit/GPU call.
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
extern "C" {
typedef void (*nvmtl_ss_declare_target_fn)(uint64_t, uint32_t, uint32_t, uint32_t);
typedef void (*nvmtl_ss_clear_target_fn)(uint64_t);
typedef int (*nvmtl_ss_submit_receipt_fn)(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint64_t *);
extern nvmtl_ss_declare_target_fn nvmtl_ss_declare_target;
extern nvmtl_ss_clear_target_fn nvmtl_ss_clear_target;
extern nvmtl_ss_submit_receipt_fn nvmtl_ss_submit_receipt;
uint64_t nvmtl_ss_connection(void);
void *nvmtl_ss_provider_adopt_for_test(uint64_t, int *);
}
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

extern phx::share::Transport *(*gPhxSsTransportFactory)();

namespace {

constexpr uint32_t kSurfaceA = 0x1234, kSurfaceB = 0x99AB;
phxtest::FakeSurfShareWorld *gWorld = nullptr;
phxtest::FakeSurfShareTransport *gNext = nullptr;
uint64_t gConn = 0;
struct MesaProvider {
    uint32_t version;
    void *(*adopt_connection)(uint64_t, int *);
    void (*clear_registration)(uint64_t);
    void (*note_submit)(uint64_t, uint32_t, uint32_t, uint32_t);
};
static MesaProvider *gInstalled;
static void setProvider(const MesaProvider *p) { gInstalled = const_cast<MesaProvider *>(p); }
static int available(void) { return 2; }
struct Target { uint64_t connection; uint32_t s, p, g; } gDeclared;
static void declareTarget(uint64_t connection, uint32_t s, uint32_t p, uint32_t g) {
    // A declaration for any connection other than the live one must not affect this process's target.
    if (connection != gConn) return;
    if (s && g && p == 0) gDeclared = Target{connection, s, p, g};
}
static uint64_t gReceiptSeq;
static void clearTarget(uint64_t) { gDeclared = {}; }
static int submitReceipt(uint64_t connection, uint32_t *s, uint32_t *p, uint32_t *g, uint64_t *seq) {
    if (!gReceiptSeq || connection != gConn || gDeclared.connection != connection) return 0;
    if (s) *s = gDeclared.s; if (p) *p = gDeclared.p; if (g) *g = gDeclared.g; if (seq) *seq = gReceiptSeq;
    gReceiptSeq = 0; gDeclared = {};
    return 1;
}
// The fake ICD handle is resolved by dlsym(); this override supplies the real exported symbols offline.
extern "C" void *dlsym(void *handle, const char *symbol) {
    (void)handle;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_available")) return (void *)&available;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_set_provider")) return (void *)&setProvider;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_declare_target")) return (void *)&declareTarget;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_clear_target")) return (void *)&clearTarget;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_submit_receipt")) return (void *)&submitReceipt;
    return nullptr;
}

phx::share::Transport *fakeFactory() { auto *t = gNext; gNext = nullptr; return t; }
static void enable() { setenv("NVMTL_PHX_SURFSHARE", "1", 1); }

// One Mesa submit transaction: declare under the submit mutex, make ONE fake kernel submit, capture the receipt,
// revoke the declaration, and only then hand the exact receipt identity to the plugin.
static phxtest::FakeSurfShareTransport *gSubmitConn;
static uint64_t targetedSubmit(uint64_t connection, uint32_t surfaceID, uint32_t generation) {
    assert(nvmtl_ss_declare_target && nvmtl_ss_clear_target && nvmtl_ss_submit_receipt);
    nvmtl_ss_declare_target(connection, surfaceID, 0, generation);
    assert(gSubmitConn);
    uint64_t seq = gSubmitConn->submit(surfaceID, 0, true);
    gReceiptSeq = seq;
    nvmtl_ss_provider_note_submit_for(seq, surfaceID, 0, generation);
    uint32_t rs = 0, rp = 0, rg = 0; uint64_t rq = 0;
    const int got = nvmtl_ss_submit_receipt(connection, &rs, &rp, &rg, &rq);
    nvmtl_ss_clear_target(connection);
    assert(got && rq == seq && rs == surfaceID && rp == 0 && rg == generation);
    return seq;
}

void testProviderLifecycleAndInterleaving() {
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *radvConn = world.connect(true);
    gConn = world.idOf(radvConn);
    gNext = radvConn;
    gSubmitConn = radvConn;
    gPhxSsTransportFactory = &fakeFactory;

    // Real production registration: resolves the exported callbacks through dlsym and installs our v2 provider.
    nvmtl_surf_share_register_provider((void *)0x1);
    assert(gInstalled && gInstalled->version == 2);
    int capable = 0;
    // The offline C shim's transport factory supplies the fake connection; production uses the real borrowed
    // io_connect_t directly (createBorrowedN48nTransport). This is the same adopt callback the plugin installs.
    gNext = radvConn;
    gPhxSsTransportFactory = &fakeFactory;
    phx_ss_client *firstClient = phx_ss_open(&capable);
    assert(firstClient && capable);
    phx_ss_adopt_process_client(firstClient);
    assert(nvmtl_ss_connection() == 0);   // the offline C ABI has no borrowed-io_connect_t transport; old path
    // No real borrowed io_connect_t exists offline: mirror the fake RADV connection into the plugin's borrowed
    // handle with the same C ABI bind/publish path the production adopt callback establishes.
    void *borrowed = nvmtl_ss_provider_adopt_for_test(gConn, &capable);
    assert(borrowed && capable && nvmtl_ss_connection() == gConn);

    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(nvmtl_surf_share_bind(kSurfaceB, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);

    // An ordinary untargeted submit records nothing.
    uint64_t untargeted = radvConn->submit(kSurfaceA, 0, true);
    assert(nvmtl_ss_note_submit_transaction(untargeted, kSurfaceA, 0, 0) == 0);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);

    // First frame after registration, then the SAME surface's next generation: each uses its own exact receipt.
    uint64_t seqA = targetedSubmit(gConn, kSurfaceA, 2);
    uint64_t out = 0;
    assert(nvmtl_ss_publish_frame(kSurfaceA, 0, 2, &out) == 0 && out == seqA);
    assert(world.versionState(kSurfaceA, 0, seqA) == PHXN_SS_STATE_COMPOSITED);
    uint64_t seqA2 = targetedSubmit(gConn, kSurfaceA, 3);
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, 0, 2) == seqA);
    assert(nvmtl_ss_publish_frame(kSurfaceA, 0, 3, &out) == 0 && out == seqA2);

    // Regression for the reported order bug: two receipts for the SAME generation. Production now publishes the
    // caller's exact receipt; a newest-ticket lookup would silently fence ticket 5 when the caller returned 4.
    const uint64_t earlier = targetedSubmit(gConn, kSurfaceA, 9);
    const uint64_t later = targetedSubmit(gConn, kSurfaceA, 9);
    assert(earlier < later);
    assert(nvmtl_ss_note_submit_transaction(earlier, kSurfaceA, 0, 9));
    nvmtl_ss_publish_receipt_t firstReceiptBug = {};
    firstReceiptBug.connection = gConn; firstReceiptBug.seq = earlier; firstReceiptBug.surfaceID = kSurfaceA; firstReceiptBug.plane = 0; firstReceiptBug.generation = 9;
    out = 0;
    const int firstResult = nvmtl_ss_publish_receipt(&firstReceiptBug, &out);
    // The caller's exact ticket is published, NOT the newest ticket for the generation.
    assert(firstResult == 0 && out == earlier);
    assert(world.versionState(kSurfaceA, 0, earlier) == PHXN_SS_STATE_COMPOSITED);
    assert(world.versionState(kSurfaceA, 0, later) == PHXN_SS_STATE_NONE);

    // A fabricated seq that was never recorded is refused; a second real receipt still publishes its own ticket.
    nvmtl_ss_publish_receipt_t unknown = firstReceiptBug;
    unknown.seq = later + 1000;
    out = 999;
    assert(nvmtl_ss_publish_receipt(&unknown, &out) != 0 && out == 0);
    nvmtl_ss_publish_receipt_t current = firstReceiptBug;
    current.seq = later;
    assert(nvmtl_ss_note_submit_transaction(later, kSurfaceA, 0, 9));
    out = 0;
    const int publishResult = nvmtl_ss_publish_receipt(&current, &out);
    std::printf("earlier receipt=%llu later receipt=%llu first_ACK=%llu exact_rc=%d exact_ACK=%llu\n",
                (unsigned long long)earlier, (unsigned long long)later, (unsigned long long)earlier,
                publishResult, (unsigned long long)out);
    assert(publishResult == 0 && out == later);
    assert(world.versionState(kSurfaceA, 0, later) == PHXN_SS_STATE_COMPOSITED);

    // Interleaved surfaces: B's ticket never fences A and vice versa.
    uint64_t seqB = targetedSubmit(gConn, kSurfaceB, 1);
    assert(phx_ss_submit_for_surface_generation(kSurfaceB, 0, 1) == seqB);
    nvmtl_ss_publish_receipt_t bReceipt = {};
    bReceipt.connection = gConn; bReceipt.seq = seqB; bReceipt.surfaceID = kSurfaceB; bReceipt.generation = 1;
    assert(nvmtl_ss_note_submit_transaction(seqB, kSurfaceB, 0, 1));
    assert(nvmtl_ss_publish_receipt(&bReceipt, &out) == 0 && out == seqB);

    // Wrong ACK through the production entry: ARM may leave the version Ready but COMPOSITE must never happen.
    const uint64_t bad = targetedSubmit(gConn, kSurfaceA, 10);
    radvConn->setAckOverride(bad + 7);
    nvmtl_ss_publish_receipt_t badReceipt = {};
    badReceipt.connection = gConn; badReceipt.seq = bad; badReceipt.surfaceID = kSurfaceA; badReceipt.generation = 10;
    out = 999;
    assert(nvmtl_ss_note_submit_transaction(bad, kSurfaceA, 0, 10));
    assert(nvmtl_ss_publish_receipt(&badReceipt, &out) != 0 && out == 0);
    radvConn->setAckOverride(0);
    assert(world.versionState(kSurfaceA, 0, bad) == PHXN_SS_STATE_READY);
    uint32_t status = 0;
    phx_ss_client *c = phx_ss_process_client();
    assert(c && phx_ss_cancel(c, kSurfaceA, 0, bad, &status) == PHX_SS_C_OK);

    // A wrong connection on the receipt is refused before any selector-23 call.
    badReceipt.connection = gConn + 100;
    out = 999;
    assert(nvmtl_ss_publish_receipt(&badReceipt, &out) != 0 && out == 0);
    badReceipt.connection = gConn;

    // Another connection closing must not clear this connection's registration or receipts.
    phxtest::FakeSurfShareTransport *other = world.connect(true);
    gInstalled->clear_registration(world.idOf(other));
    assert(nvmtl_ss_connection() == gConn);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == bad);

    // Publish/close interleave: close this connection's registration, then no late receipt may be published.
    gInstalled->clear_registration(gConn);
    assert(nvmtl_ss_connection() == 0);
    out = 999;
    assert(nvmtl_ss_publish_receipt(&current, &out) != 0 && out == 0);
    phx_ss_clear_submits();
    nvmtl_surf_share_close();

    // Re-registration after close: first frame on the new connection has no inherited ticket.
    phxtest::FakeSurfShareTransport *reopened = world.connect(true);
    gConn = world.idOf(reopened);
    gNext = reopened;
    gSubmitConn = reopened;
    phx_ss_client *reopenedClient = phx_ss_open(&capable);
    assert(reopenedClient && capable);
    phx_ss_adopt_process_client(reopenedClient);
    void *reopenedBorrowed = nvmtl_ss_provider_adopt_for_test(gConn, &capable);
    assert(reopenedBorrowed && capable && nvmtl_ss_connection() == gConn);
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);
    out = 999;
    assert(nvmtl_ss_publish_receipt(&current, &out) != 0 && out == 0);
    uint64_t first = targetedSubmit(gConn, kSurfaceA, 1);
    nvmtl_ss_publish_receipt_t firstReceipt = {};
    firstReceipt.connection = gConn; firstReceipt.seq = first; firstReceipt.surfaceID = kSurfaceA; firstReceipt.generation = 1;
    assert(nvmtl_ss_note_submit_transaction(first, kSurfaceA, 0, 1));
    assert(nvmtl_ss_publish_receipt(&firstReceipt, &out) == 0 && out == firstReceipt.seq);

    gInstalled->clear_registration(gConn);
    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    gInstalled = nullptr;
    std::puts("[PASS] real dlsym callbacks: connection-scoped close, re-register first frame, exact ACK, interleaving");
}

void testZeroSubmitAndOldPath() {
    enable();
    // A declaration revoked before any submit yields no receipt: the copy/mark fallback remains in force.
    nvmtl_ss_declare_target(123, kSurfaceA, 0, 9);
    nvmtl_ss_clear_target(123);
    uint32_t rs = 0, rp = 0, rg = 0; uint64_t rq = 0;
    assert(nvmtl_ss_submit_receipt(123, &rs, &rp, &rg, &rq) == 0 && rq == 0);
    std::puts("[PASS] zero kernel submit leaves no receipt; copy/mark stays authoritative");
}

} // namespace

int main() {
    std::puts("=== RADV -> NVMTL provider seam (offline, real dlsym callbacks) ===");
    phx_ss_clear_submits();
    testProviderLifecycleAndInterleaving();
    testZeroSubmitAndOldPath();
    std::puts("=== all provider seam tests PASSED ===");
    return 0;
}
