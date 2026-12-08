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
uint64_t nvmtl_ss_epoch(void);
void nvmtl_ss_provider_clear_for_test(uint64_t connection, uint64_t registration);
void *nvmtl_ss_provider_adopt_for_test(uint64_t, int *);
extern void (*nvmtl_ss_test_after_validate)(uint64_t connection);
extern void (*nvmtl_ss_test_after_arm)(uint64_t connection);
}
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>

extern phx::share::Transport *(*gPhxSsTransportFactory)();

namespace phx_test_interpose {
void run_adopt_thread();
void join();
bool was_adopted();
void reset();
void set_provider_adopt(void *(*fn)(uint64_t, uint64_t, int *));
void prepare(phx_ss_client *client, uint64_t connection, void (*hook)(uint64_t));
}

namespace {

constexpr uint32_t kSurfaceA = 0x1234, kSurfaceB = 0x99AB;
phxtest::FakeSurfShareWorld *gWorld = nullptr;
phxtest::FakeSurfShareTransport *gNext = nullptr;
uint64_t gConn = 0;
struct MesaProvider {
    uint32_t version;
    void *(*adopt_connection)(uint64_t, uint64_t, int *);
    void (*clear_registration)(uint64_t, uint64_t);
    void (*note_submit)(uint64_t, uint32_t, uint32_t, uint32_t);
    uint64_t (*registration_epoch)(uint64_t, uint64_t);
    int (*authorized)(uint64_t, uint64_t);
};
static MesaProvider *gInstalled;
static MesaProvider *gProvider;
static void setProvider(const MesaProvider *p) { gInstalled = const_cast<MesaProvider *>(p); gProvider = gInstalled; }
static int available(void) { return 3; }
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
// The additive RADV v2 nomination ABI, modeled exactly like Mesa's state machine: ONE pending nomination (a newer
// publish supersedes it), consumable only by the publishing thread for the identical (pointer, size), and an
// answer keyed by token that reports what the import ACTUALLY wrapped. The test sets the outcome per import.
struct FakeNom {
    bool used = false;
    uint64_t token = 0;
    const void *ptr = nullptr;
    uint64_t size = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
    pthread_t thread{};
};
struct FakeAnswer {
    bool used = false;
    uint64_t token = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
    int wrapped = 0;
};
static pthread_mutex_t gNomLock = PTHREAD_MUTEX_INITIALIZER;
static FakeNom gNom;
static FakeAnswer gAnswers[16];
static unsigned gAnswerPos, gNomToken, gNomCalls, gClearCalls, gResultCalls;

static uint64_t nominateHostBoV2(const void *ptr, uint64_t size, uint32_t handle, uint64_t connection,
                                 uint64_t epoch) {
    if (!ptr || !size || !handle) return 0;
    pthread_mutex_lock(&gNomLock);
    const uint64_t token = ++gNomToken;
    gNom = FakeNom{true, token, ptr, size, handle, connection, epoch, pthread_self()};
    gNomCalls++;
    pthread_mutex_unlock(&gNomLock);
    return token;
}
static void clearHostBoV2(uint64_t token) {
    pthread_mutex_lock(&gNomLock);
    if (gNom.used && gNom.token == token) gNom = FakeNom{};
    gClearCalls++;
    pthread_mutex_unlock(&gNomLock);
}
static int hostImportResult(uint64_t token, uint32_t *handle, uint64_t *connection, uint64_t *epoch,
                            uint32_t *wrapped) {
    if (handle) *handle = 0;
    if (connection) *connection = 0;
    if (epoch) *epoch = 0;
    if (wrapped) *wrapped = 0;
    if (!token) return -1;
    pthread_mutex_lock(&gNomLock);
    gResultCalls++;
    for (auto &a : gAnswers) {
        if (!a.used || a.token != token) continue;
        if (handle) *handle = a.handle;
        if (connection) *connection = a.connection;
        if (epoch) *epoch = a.epoch;
        if (wrapped) *wrapped = (uint32_t)a.wrapped;
        a = FakeAnswer{};
        pthread_mutex_unlock(&gNomLock);
        return 0;
    }
    pthread_mutex_unlock(&gNomLock);
    return 1;   // no import consumed this token (superseded/withdrawn/never imported)
}

// The test's stand-in for acd_create_bo_from_user_mem: consumes the pending nomination on its FIRST call (as Mesa
// does before the allocation can fail) and records the configured outcome for that token.
enum NomOutcome { NOM_NONE, NOM_WRAP, NOM_FALLBACK, NOM_WRAP_OTHER_HANDLE, NOM_WRAP_OTHER_EPOCH,
                  NOM_WRAP_OTHER_CONNECTION };
struct FakeImport {
    int calls = 0, failFirst = 0;
    NomOutcome outcome = NOM_NONE;
    uint64_t token = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
};
static void answer(uint64_t token, uint32_t handle, uint64_t connection, uint64_t epoch, int wrapped) {
    pthread_mutex_lock(&gNomLock);
    FakeAnswer &a = gAnswers[gAnswerPos];
    gAnswerPos = (gAnswerPos + 1) % 16;
    a = FakeAnswer{true, token, handle, connection, epoch, wrapped};
    pthread_mutex_unlock(&gNomLock);
}
// Mesa wraps a given canonical BO once; a later import over the same pages finds the existing view and gets an
// ordinary Host Bo instead. Modeling that keeps "at most one owner per grant" true under concurrency.
struct FakeWrapped { bool used = false; const void *ptr = nullptr; uint64_t size = 0; uint32_t handle = 0; };
static FakeWrapped gWrapped;
static void resetNominationFakes() {
    pthread_mutex_lock(&gNomLock);
    gNom = FakeNom{};
    for (auto &a : gAnswers) a = FakeAnswer{};
    gAnswerPos = gNomToken = gNomCalls = gClearCalls = gResultCalls = 0;
    gWrapped = FakeWrapped{};
    pthread_mutex_unlock(&gNomLock);
}
static int standInImport(void *ctx, const void *base, uint64_t span) {
    auto *f = static_cast<FakeImport *>(ctx);
    f->calls++;
    if (f->calls == 1) {
        uint64_t token = 0;
        uint32_t handle = 0;
        uint64_t connection = 0, epoch = 0;
        pthread_mutex_lock(&gNomLock);
        if (gNom.used && gNom.ptr == base && gNom.size == span && pthread_equal(gNom.thread, pthread_self())) {
            token = gNom.token;
            handle = gNom.handle;
            connection = gNom.connection;
            epoch = gNom.epoch;
            gNom = FakeNom{};
        }
        pthread_mutex_unlock(&gNomLock);
        f->token = token;
        f->handle = handle;
        f->connection = connection;
        f->epoch = epoch;
        if (token) {
            if (f->outcome == NOM_WRAP) {
                pthread_mutex_lock(&gNomLock);
                if (gWrapped.used && gWrapped.ptr == base && gWrapped.size == span && gWrapped.handle == handle)
                    f->outcome = NOM_FALLBACK;   // duplicate view: Mesa reuses the existing wrapper
                else
                    gWrapped = FakeWrapped{true, base, span, handle};
                pthread_mutex_unlock(&gNomLock);
            }
            switch (f->outcome) {
            case NOM_NONE: break;
            case NOM_WRAP: answer(token, handle, connection, epoch, 1); break;
            case NOM_FALLBACK: answer(token, handle, connection, epoch, 0); break;
            case NOM_WRAP_OTHER_HANDLE: answer(token, handle + 1, connection, epoch, 1); break;
            case NOM_WRAP_OTHER_EPOCH: answer(token, handle, connection, epoch + 1, 1); break;
            case NOM_WRAP_OTHER_CONNECTION: answer(token, handle, connection + 1, epoch, 1); break;
            }
        }
    }
    if (f->calls == 1 && f->failFirst) return -1;
    return 0;
}
// The fake ICD handle is resolved by dlsym(); this override supplies the real exported symbols offline.
extern "C" void *dlsym(void *handle, const char *symbol) {
    (void)handle;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_available")) return (void *)&available;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_set_provider")) return (void *)&setProvider;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_declare_target")) return (void *)&declareTarget;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_clear_target")) return (void *)&clearTarget;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_submit_receipt")) return (void *)&submitReceipt;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_nominate_host_bo_v2")) return (void *)&nominateHostBoV2;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_clear_host_bo_v2")) return (void *)&clearHostBoV2;
    if (!std::strcmp(symbol, "radv_darwin_surf_share_host_import_result")) return (void *)&hostImportResult;
    return nullptr;
}

phx::share::Transport *fakeFactory() { auto *t = gNext; gNext = nullptr; return t; }
static void enable() { setenv("NVMTL_PHX_SURFSHARE", "1", 1); }

// One Mesa submit transaction: declare under the submit mutex, make ONE fake kernel submit, capture the receipt,
// revoke the declaration, and only then hand the exact receipt identity to the plugin.
static phxtest::FakeSurfShareTransport *gSubmitConn;
static uint64_t targetedSubmitOn(phxtest::FakeSurfShareTransport *submitConn, uint64_t connection,
                                 uint32_t surfaceID, uint32_t generation) {
    assert(nvmtl_ss_declare_target && nvmtl_ss_clear_target && nvmtl_ss_submit_receipt);
    gConn = connection;
    gDeclared = {};
    gReceiptSeq = 0;
    nvmtl_ss_declare_target(connection, surfaceID, 0, generation);
    assert(submitConn);
    uint64_t seq = submitConn->submit(surfaceID, 0, true);
    gReceiptSeq = seq;
    nvmtl_ss_provider_note_submit_for(seq, surfaceID, 0, generation);
    uint32_t rs = 0, rp = 0, rg = 0; uint64_t rq = 0;
    const int got = nvmtl_ss_submit_receipt(connection, &rs, &rp, &rg, &rq);
    nvmtl_ss_clear_target(connection);
    assert(got && rq == seq && rs == surfaceID && rp == 0 && rg == generation);
    return seq;
}
static uint64_t targetedSubmit(uint64_t connection, uint32_t surfaceID, uint32_t generation) {
    return targetedSubmitOn(gSubmitConn, connection, surfaceID, generation);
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

    // Real production registration: resolves the exported callbacks through dlsym and installs our v3 provider.
    nvmtl_surf_share_register_provider((void *)0x1);
    assert(gProvider && gProvider->version == 3);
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
    firstReceiptBug.connection = gConn; firstReceiptBug.epoch = nvmtl_ss_epoch(); firstReceiptBug.seq = earlier; firstReceiptBug.surfaceID = kSurfaceA; firstReceiptBug.plane = 0; firstReceiptBug.generation = 9;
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
    bReceipt.connection = gConn; bReceipt.epoch = nvmtl_ss_epoch(); bReceipt.seq = seqB; bReceipt.surfaceID = kSurfaceB; bReceipt.generation = 1;
    assert(nvmtl_ss_note_submit_transaction(seqB, kSurfaceB, 0, 1));
    assert(nvmtl_ss_publish_receipt(&bReceipt, &out) == 0 && out == seqB);

    // Wrong ACK through the production entry: ARM may leave the version Ready but COMPOSITE must never happen.
    const uint64_t bad = targetedSubmit(gConn, kSurfaceA, 10);
    radvConn->setAckOverride(bad + 7);
    nvmtl_ss_publish_receipt_t badReceipt = {};
    badReceipt.connection = gConn; badReceipt.epoch = nvmtl_ss_epoch(); badReceipt.seq = bad; badReceipt.surfaceID = kSurfaceA; badReceipt.generation = 10;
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
    gInstalled->clear_registration(world.idOf(other), 0);
    assert(nvmtl_ss_connection() == gConn);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == bad);
    // The other connection's close left this surface binding on the live registration untouched.
    const int otherCloseCalls = radvConn->calls();
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(radvConn->calls() == otherCloseCalls);

    // Publish/close interleave: close this connection's registration, then no late receipt may be published.
    gInstalled->clear_registration(gConn, 0);
    assert(nvmtl_ss_connection() == 0);
    out = 999;
    assert(nvmtl_ss_publish_receipt(&current, &out) != 0 && out == 0);
    phx_ss_clear_submits();
    // Production has no caller that calls nvmtl_surf_share_close() here: Mesa acd_kext_destroy only invokes
    // clear_registration(connection) and then closes the owner. Exercise exactly that path.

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
    // The same IOSurface must re-export on the new registration. A successful bind with zero selector calls is the
    // stale-cache regression: it left the copied/marked frame referencing the closed connection's shared BO.
    const int beforeBind = reopened->calls();
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(reopened->calls() - beforeBind == 1);
    assert(phx_ss_last_submit_for_surface(kSurfaceA, 0, nullptr) == 0);
    out = 999;
    assert(nvmtl_ss_publish_receipt(&current, &out) != 0 && out == 0);
    uint64_t first = targetedSubmit(gConn, kSurfaceA, 1);
    nvmtl_ss_publish_receipt_t firstReceipt = {};
    firstReceipt.connection = gConn; firstReceipt.epoch = nvmtl_ss_epoch(); firstReceipt.seq = first; firstReceipt.surfaceID = kSurfaceA; firstReceipt.generation = 1;
    assert(nvmtl_ss_note_submit_transaction(first, kSurfaceA, 0, 1));
    assert(nvmtl_ss_publish_receipt(&firstReceipt, &out) == 0 && out == firstReceipt.seq);
    assert(world.versionState(kSurfaceA, 0, firstReceipt.seq) == PHXN_SS_STATE_COMPOSITED);

    // A stale release from the old registration must not delete the new connection's fresh binding.
    assert(nvmtl_surf_share_release(kSurfaceA) == 0);
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    const int afterFreshBind = reopened->calls();
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(reopened->calls() == afterFreshBind);   // cached on the live registration

    gInstalled->clear_registration(gConn, 0);
    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    gInstalled = nullptr;
    std::puts("[PASS] real dlsym callbacks: connection-scoped close, re-register first frame, exact ACK, interleaving");
}

// Lifecycle boundary regression: switching registration between validation and ARM, or between ARM and COMPOSITE,
// must not use the replacement client for a receipt minted by the old connection. A fake selector-23 call count
// makes the prohibited call visible; the fake kernel itself refuses the foreign ticket.
static bool gSwitchAtValidate = false;
static phxtest::FakeSurfShareWorld *gSwitchWorld = nullptr;
static phxtest::FakeSurfShareTransport *gSwitchConn = nullptr;
static phx_ss_client *gSwitchPreopened;
static void switchRegistrationNow(uint64_t currentConnection) {
    nvmtl_ss_provider_clear_for_test(currentConnection, 0);
    phx_ss_adopt_process_client(gSwitchPreopened);
    gConn = gSwitchWorld->idOf(gSwitchConn);
    int capable = 0;
    assert(nvmtl_ss_provider_adopt_client_for_test(gSwitchPreopened, gConn, 0, &capable));
}
static void switchRegistration(uint64_t currentConnection) {
    if (gSwitchAtValidate) switchRegistrationNow(currentConnection);
}
static void switchRegistrationAtArm(uint64_t currentConnection) {
    if (!gSwitchAtValidate) switchRegistrationNow(currentConnection);
}

void testRegistrationBoundarySwitch() {
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *first = world.connect(true);
    phxtest::FakeSurfShareTransport *reopened = world.connect(true);
    uint64_t originalConn = world.idOf(first);
    uint64_t replacementConn = world.idOf(reopened);
    gWorld = &world;
    gSubmitConn = first;
    gNext = first;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *oldClient = phx_ss_open(&capable);
    assert(oldClient && capable);
    phx_ss_adopt_process_client(oldClient);
    assert(gProvider && gProvider->version == 3);
    void *borrowed = nvmtl_ss_provider_adopt_for_test(originalConn, &capable);
    assert(borrowed && capable && nvmtl_ss_connection() == originalConn);
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);

    gSwitchWorld = &world;
    gSwitchConn = reopened;
    gNext = reopened;
    gSwitchPreopened = phx_ss_open(&capable);
    assert(gSwitchPreopened && capable);
    gNext = first;
    const uint64_t seq = targetedSubmitOn(first, originalConn, kSurfaceA, 21);
    assert(nvmtl_ss_note_submit_transaction(seq, kSurfaceA, 0, 21));
    nvmtl_ss_publish_receipt_t receipt = {};
    receipt.connection = originalConn;
    receipt.epoch = nvmtl_ss_epoch();
    receipt.seq = seq;
    receipt.surfaceID = kSurfaceA;
    receipt.generation = 21;

    for (int boundary = 0; boundary < 2; ++boundary) {
        phxtest::FakeSurfShareTransport *conn = first;
        phxtest::FakeSurfShareTransport *replacement = reopened;
        gSubmitConn = conn;
        gNext = replacement;
        int before = conn->calls();
        int replacementBefore = replacement->calls();
        gSwitchAtValidate = boundary == 0;
        nvmtl_ss_test_after_validate = switchRegistration;
        nvmtl_ss_test_after_arm = switchRegistrationAtArm;
        uint64_t out = 999;
        const int rc = nvmtl_ss_publish_receipt(&receipt, &out);
        nvmtl_ss_test_after_validate = nullptr;
        nvmtl_ss_test_after_arm = nullptr;
        const int calls = conn->calls() - before;
        const int replacementCalls = replacement->calls() - replacementBefore;
        std::printf("boundary %d old=%llu replacement=%llu rc=%d old_calls=%d replacement_calls=%d\n", boundary,
                    (unsigned long long)originalConn, (unsigned long long)replacementConn, rc, calls,
                    replacementCalls);
        assert(rc != 0 && out == 0);
        // A registration switch invalidates the binding cache before either selector call. The old receipt is
        // refused with no selector call on the original or replacement connection; COMPOSITE never happens.
        assert(calls == 0);
        assert(replacementCalls == 0);
        assert(world.versionState(kSurfaceA, 0, seq) != PHXN_SS_STATE_COMPOSITED);

        // Reset for the next boundary on a fresh registration and a fresh exact receipt.
        gProvider->clear_registration(gConn, 0);
        phx_ss_clear_submits();
        gConn = originalConn;
        gSubmitConn = first;
        gNext = first;
        phx_ss_client *reset = phx_ss_open(&capable);
        assert(reset && capable);
        phx_ss_adopt_process_client(reset);
        assert(nvmtl_ss_provider_adopt_for_test(originalConn, &capable));
        const uint64_t next = targetedSubmitOn(first, originalConn, kSurfaceA, 22 + boundary);
        assert(nvmtl_ss_note_submit_transaction(next, kSurfaceA, 0, 22 + boundary));
        receipt.epoch = nvmtl_ss_epoch();
        receipt.seq = next;
        receipt.generation = 22 + boundary;
    }
    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    std::puts("[PASS] registration switch at validate->ARM and ARM->COMPOSITE cannot redirect a receipt");
}

// A late completion must not re-note the old receipt into a replacement connection's ticket ring, even if the
// io_connect_t number is numerically reused. The epoch is part of receipt identity.
void testSameNumberReopenAndLateCompletion() {
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *old = world.connect(true);
    gWorld = &world;
    gSubmitConn = old;
    gNext = old;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *oldClient = phx_ss_open(&capable);
    assert(oldClient && capable);
    phx_ss_adopt_process_client(oldClient);
    const uint64_t reusedNumber = world.idOf(old);
    uint64_t originalEpoch = 0;
    void *borrowed = nvmtl_ss_provider_adopt_for_test(reusedNumber, &capable);
    assert(borrowed && capable);
    originalEpoch = nvmtl_ss_epoch();
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);

    const uint64_t staleSeq = targetedSubmitOn(old, reusedNumber, kSurfaceA, 31);
    assert(nvmtl_ss_note_submit_transaction(staleSeq, kSurfaceA, 0, 31));
    nvmtl_ss_publish_receipt_t stale = {};
    stale.connection = reusedNumber;
    stale.epoch = originalEpoch;
    stale.seq = staleSeq;
    stale.surfaceID = kSurfaceA;
    stale.generation = 31;

    // Reopen with the SAME numeric connection identity. A late publish of the old receipt must be refused and must
    // not have re-recorded its ticket in the replacement's ring.
    gProvider->clear_registration(reusedNumber, 0);
    phx_ss_clear_submits();
    phxtest::FakeSurfShareTransport *reopened = world.connect(true);
    gConn = world.idOf(reopened);
    gSubmitConn = reopened;
    gNext = reopened;
    phx_ss_client *newClient = phx_ss_open(&capable);
    assert(newClient && capable);
    phx_ss_adopt_process_client(newClient);
    assert(nvmtl_ss_provider_adopt_for_test(reusedNumber, &capable));
    assert(nvmtl_ss_epoch() != originalEpoch);
    assert(phx_ss_submit_recorded(staleSeq, kSurfaceA, 0, 31) == 0);
    uint64_t out = 999;
    assert(nvmtl_ss_publish_receipt(&stale, &out) != 0 && out == 0);
    assert(phx_ss_submit_recorded(staleSeq, kSurfaceA, 0, 31) == 0);
    assert(world.versionState(kSurfaceA, 0, staleSeq) == PHXN_SS_STATE_NONE);
    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    std::puts("[PASS] same-number reopen rejects late receipt and never re-notes its ticket");
}

// A second thread runs the real gProvider->adopt_connection callback. Its only substituted piece is the IOKit
// wrapper in the interposer, which mirrors production by installing the replacement process client before the real
// provider callback takes the plugin gate. The old receipt must still ARM/COMPOSITE on the original connection.
static void triggerConcurrentAdoptAfterValidation(uint64_t) { phx_test_interpose::run_adopt_thread(); }

// A registration switch between the plugin's export call and its cache write must not install a stale BO.
void testBindCacheGenerationSwitch() {
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    phxtest::FakeSurfShareTransport *replacement = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    // Use a DIFFERENT surface so the first one's cache entry cannot satisfy this bind.
    constexpr uint32_t kRaceSurface = 0x55AA;

    // Re-adopt on a different connection while the old surface's export is in flight.
    gNext = replacement;
    phx_ss_client *replacementClient = phx_ss_open(&capable);
    assert(replacementClient && capable);
    gNext = conn;
    const uint64_t replacementId = world.idOf(replacement);
    conn->setExportHook([replacement, replacementClient, replacementId] {
        int c = 0;
        gProvider->clear_registration(gConn, 0);
        gConn = replacementId;
        gNext = replacement;
        uint64_t saved = gConn;
        phx_ss_adopt_process_client(replacementClient);
        assert(nvmtl_ss_provider_adopt_for_test(saved, &c) == replacementClient && c);
        gConn = saved;
    });
    const int rc = nvmtl_surf_share_bind(kRaceSurface, 0, 1, 1920, 1080, 7680, 8294400ull);
    conn->setExportHook(nullptr);
    assert(rc == -1);
    assert(nvmtl_ss_connection() == replacementId);
    // The losing export did not overwrite the cache; a fresh bind on the new registration exports exactly once.
    const int before = replacement->calls();
    assert(nvmtl_surf_share_bind(kRaceSurface, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    assert(replacement->calls() - before == 1);
    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] registration switch during bind export leaves no stale cache entry");
}

void testConcurrentRealProviderAdopt() {
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareWorld *previousWorld = gWorld;
    phxtest::FakeSurfShareTransport *previousSubmitConn = gSubmitConn;
    phxtest::FakeSurfShareTransport *previousNext = gNext;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *original = world.connect(true);
    phxtest::FakeSurfShareTransport *replacement = world.connect(true);
    gConn = world.idOf(original);
    gSubmitConn = original;
    gNext = original;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *originalClient = phx_ss_open(&capable);
    assert(originalClient && capable);
    phx_ss_adopt_process_client(originalClient);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable) == originalClient && capable);
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);

    gNext = replacement;
    phx_ss_client *replacementClient = phx_ss_open(&capable);
    assert(replacementClient && capable);
    gNext = original;
    phx_test_interpose::set_provider_adopt(gProvider->adopt_connection);
    phx_test_interpose::prepare(replacementClient, world.idOf(replacement), triggerConcurrentAdoptAfterValidation);

    const uint64_t seq = targetedSubmitOn(original, gConn, kSurfaceA, 31);
    assert(nvmtl_ss_note_submit_transaction(seq, kSurfaceA, 0, 31));
    nvmtl_ss_publish_receipt_t receipt = {};
    receipt.connection = gConn;
    receipt.epoch = nvmtl_ss_epoch();
    receipt.seq = seq;
    receipt.surfaceID = kSurfaceA;
    receipt.generation = 31;

    const int originalBefore = original->calls();
    const int replacementBefore = replacement->calls();
    uint64_t out = 999;
    const int rc = nvmtl_ss_publish_receipt(&receipt, &out);
    phx_test_interpose::join();
    const int originalCalls = original->calls() - originalBefore;
    const int replacementCalls = replacement->calls() - replacementBefore;
    std::printf("concurrent adopt: old=%llu replacement=%llu rc=%d old_calls=%d replacement_calls=%d\n",
                (unsigned long long)gConn, (unsigned long long)world.idOf(replacement), rc, originalCalls,
                replacementCalls);
    assert(phx_test_interpose::was_adopted());
    assert(rc == 0 && out == seq);
    assert(originalCalls == 2 && replacementCalls == 0);
    assert(world.versionState(kSurfaceA, 0, seq) == PHXN_SS_STATE_COMPOSITED);
    assert(nvmtl_ss_connection() == world.idOf(replacement));

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = previousWorld;
    gSubmitConn = previousSubmitConn;
    gNext = previousNext;
    phx_test_interpose::reset();
    std::puts("[PASS] concurrent real provider adopt cannot redirect an in-flight receipt");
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

// A REAL release of the old binding, then a reopen and a fresh bind, must complete a first frame on the NEW
// registration. The old grant's retirement may neither drop the new cache entry nor let the old receipt publish.
void testReleaseThenReopenFirstFrame() {
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *old = world.connect(true);
    const uint64_t oldId = world.idOf(old);
    gConn = oldId;
    gSubmitConn = old;
    gNext = old;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *oldClient = phx_ss_open(&capable);
    assert(oldClient && capable);
    phx_ss_adopt_process_client(oldClient);
    assert(nvmtl_ss_provider_adopt_for_test(oldId, &capable));
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    nvmtl_ss_grant first;
    assert(nvmtl_surf_share_grant(kSurfaceA, &first) == 0 && first.bo && first.surfaceID == kSurfaceA);
    assert(first.connection == gConn && first.epoch == nvmtl_ss_epoch());

    const uint64_t oldSeq = targetedSubmitOn(old, oldId, kSurfaceA, 51);
    assert(nvmtl_ss_note_submit_transaction(oldSeq, kSurfaceA, 0, 51));
    nvmtl_ss_publish_receipt_t oldReceipt = {};
    oldReceipt.connection = oldId;
    oldReceipt.epoch = nvmtl_ss_epoch();
    oldReceipt.seq = oldSeq;
    oldReceipt.surfaceID = kSurfaceA;
    oldReceipt.generation = 51;
    uint64_t out = 999;
    assert(nvmtl_ss_publish_receipt(&oldReceipt, &out) == 0 && out == oldSeq);
    assert(world.versionState(kSurfaceA, 0, oldSeq) == PHXN_SS_STATE_COMPOSITED);

    // The real RELEASE path retires exactly the grant that produced this frame.
    assert(nvmtl_surf_share_release(kSurfaceA) == 0);
    nvmtl_ss_grant gone = {1, 1, 1, 1};
    assert(nvmtl_surf_share_grant(kSurfaceA, &gone) == -1 && gone.bo == 0);
    out = 999;
    assert(nvmtl_ss_publish_receipt(&oldReceipt, &out) != 0 && out == 0);

    // Reopen the SAME surface on a new registration and complete its first frame.
    gProvider->clear_registration(oldId, 0);
    phx_ss_clear_submits();
    phxtest::FakeSurfShareTransport *fresh = world.connect(true);
    const uint64_t freshId = world.idOf(fresh);
    gConn = freshId;
    gSubmitConn = fresh;
    gNext = fresh;
    phx_ss_client *freshClient = phx_ss_open(&capable);
    assert(freshClient && capable);
    phx_ss_adopt_process_client(freshClient);
    assert(nvmtl_ss_provider_adopt_for_test(freshId, &capable));
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    nvmtl_ss_grant freshGrant;
    assert(nvmtl_surf_share_grant(kSurfaceA, &freshGrant) == 0 && freshGrant.bo && freshGrant.bo != first.bo);
    assert(freshGrant.connection == freshId && freshGrant.epoch == nvmtl_ss_epoch() &&
           freshGrant.epoch != first.epoch);
    // A buffer from the dead registration must not RELEASE its old handle on the replacement connection (per-
    // connection handle spaces can reuse the number): no selector call, and the live binding is untouched.
    const int freshBefore = fresh->calls();
    assert(nvmtl_surf_share_retire_grant(&first) == -1);
    assert(fresh->calls() == freshBefore);
    nvmtl_ss_grant still;
    assert(nvmtl_surf_share_grant(kSurfaceA, &still) == 0 && still.bo == freshGrant.bo &&
           still.connection == freshId);

    const uint64_t freshSeq = targetedSubmitOn(fresh, freshId, kSurfaceA, 52);
    assert(nvmtl_ss_note_submit_transaction(freshSeq, kSurfaceA, 0, 52));
    nvmtl_ss_publish_receipt_t freshReceipt = {};
    freshReceipt.connection = freshId;
    freshReceipt.epoch = nvmtl_ss_epoch();
    freshReceipt.seq = freshSeq;
    freshReceipt.surfaceID = kSurfaceA;
    freshReceipt.generation = 52;
    out = 999;
    assert(nvmtl_ss_publish_receipt(&freshReceipt, &out) == 0 && out == freshSeq);
    assert(world.versionState(kSurfaceA, 0, freshSeq) == PHXN_SS_STATE_COMPOSITED);
    // The old registration's receipt is still stale; only the exact new one published.
    out = 999;
    assert(nvmtl_ss_publish_receipt(&oldReceipt, &out) != 0 && out == 0);
    assert(world.versionState(kSurfaceA, 0, oldSeq) == PHXN_SS_STATE_COMPOSITED);

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] real old release -> reopen -> new bind completes a first frame; old receipt stays stale");
}

// Two different surfaces race for the ONE free cache slot. The winner must keep its binding, the loser must not
// overwrite it, and the loser's exported grant must be retired rather than cached.
void testSlotContentionKeepsWinner() {
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));

    constexpr uint32_t kLoser = 0x6A01, kWinner = 0x6A02;
    static bool fired = false;
    fired = false;
    // Runs inside the loser's EXPORT, before its cache write: the winner takes the same (still free) slot.
    conn->setExportHook([] {
        if (fired) return;
        fired = true;
        assert(nvmtl_surf_share_bind(kWinner, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    });
    const int rc = nvmtl_surf_share_bind(kLoser, 0, 1, 1920, 1080, 7680, 8294400ull);
    conn->setExportHook(nullptr);
    assert(fired);
    assert(rc == -1);

    nvmtl_ss_grant bo = {1, 1, 1, 1};
    assert(nvmtl_surf_share_grant(kWinner, &bo) == 0 && bo.bo);
    bo = (nvmtl_ss_grant){1, 1, 1, 1};
    assert(nvmtl_surf_share_grant(kLoser, &bo) == -1 && bo.bo == 0);
    assert(world.entryCount() == 2);   // both exports reached the service; only the winner is cached

    // The winner's binding still publishes; the uncached loser cannot.
    const uint64_t winSeq = targetedSubmitOn(conn, gConn, kWinner, 61);
    assert(nvmtl_ss_note_submit_transaction(winSeq, kWinner, 0, 61));
    nvmtl_ss_publish_receipt_t win = {};
    win.connection = gConn; win.epoch = nvmtl_ss_epoch(); win.seq = winSeq;
    win.surfaceID = kWinner; win.generation = 61;
    uint64_t out = 999;
    assert(nvmtl_ss_publish_receipt(&win, &out) == 0 && out == winSeq);
    const uint64_t loseSeq = targetedSubmitOn(conn, gConn, kLoser, 62);
    assert(nvmtl_ss_note_submit_transaction(loseSeq, kLoser, 0, 62));
    nvmtl_ss_publish_receipt_t lose = win;
    lose.seq = loseSeq; lose.surfaceID = kLoser; lose.generation = 62;
    out = 999;
    assert(nvmtl_ss_publish_receipt(&lose, &out) != 0 && out == 0);

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] a different surface cannot take a live binding slot; the loser is retired, not cached");
}

// The host import is nominated with the canonical grant, but ONLY the import result may grant ownership. This
// fixture drives every outcome Mesa can report through the same plugin seam: no ABI, no grant, an unconsumed
// nomination, an ordinary Host Bo fallback, a wrap of a different handle/connection/epoch, and the exact wrap.
static void testImportOutcomeDecidesOwnership() {
    resetNominationFakes();
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));

    constexpr uint32_t kSurf = 0x7C01;
    const void *base = (const void *)0x10000;
    constexpr uint64_t kSpan = 0x20000;
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    nvmtl_ss_grant live;
    assert(nvmtl_surf_share_grant(kSurf, &live) == 0 && live.bo);

    // (1) An older ICD exports no v2 nomination ABI: the ordinary import still runs, nothing is nominated or owned.
    nvmtl_ss_test_set_nominate_available(0);
    {
        FakeImport f;
        f.outcome = NOM_WRAP;
        nvmtl_ss_grant g = {1, 1, 1, 1};
        int owns = 1;
        const unsigned nominateBefore = gNomCalls, clearBefore = gClearCalls;
        assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f, &g, &owns) == 0);
        assert(f.calls == 1 && !f.token);
        assert(gNomCalls == nominateBefore && gClearCalls == clearBefore);
        assert(!owns);
        assert(g.bo == 0 && g.surfaceID == 0 && g.connection == 0 && g.epoch == 0);   // no result: no ownership
    }
    nvmtl_ss_test_set_nominate_available(1);

    // (2) An unbound surface cannot nominate: the import is the ordinary Host Bo path and owns nothing.
    {
        FakeImport f;
        f.outcome = NOM_WRAP;
        nvmtl_ss_grant g = {1, 1, 1, 1};
        int owns = 1;
        const unsigned nominateBefore = gNomCalls;
        assert(nvmtl_surf_share_import_host(0x7CFF, base, kSpan, standInImport, &f, &g, &owns) == 0);
        assert(f.calls == 1 && !f.token && gNomCalls == nominateBefore && !owns && g.bo == 0);
    }

    // For the remaining outcomes the nomination IS published; the answer decides ownership.
    struct Case { NomOutcome outcome; bool owns; const char *what; };
    const Case cases[] = {
        {NOM_NONE, false, "unconsumed nomination (duplicate view already wraps the canonical BO)"},
        {NOM_FALLBACK, false, "ordinary Host Bo fallback"},
        {NOM_WRAP_OTHER_HANDLE, false, "wrapped a different kext handle"},
        {NOM_WRAP_OTHER_EPOCH, false, "wrapped the same number on an earlier epoch"},
        {NOM_WRAP_OTHER_CONNECTION, false, "wrapped the same number on another connection"},
        {NOM_WRAP, true, "exact wrap of the live grant"},
    };
    for (const Case &c : cases) {
        FakeImport f;
        f.outcome = c.outcome;
        nvmtl_ss_grant g;
        int owns = -1;
        const unsigned nominateBefore = gNomCalls, clearBefore = gClearCalls, resultBefore = gResultCalls;
        assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f, &g, &owns) == 0);
        assert(f.calls == 1 && f.token);
        assert(gNomCalls == nominateBefore + 1 && gClearCalls == clearBefore + 1 && gResultCalls == resultBefore + 1);
        assert(g.bo == live.bo && g.surfaceID == kSurf && g.connection == gConn);   // the nominated identity
        assert(owns == (c.owns ? 1 : 0));
        if (c.owns) {
            assert(nvmtl_surf_share_claim_grant(&g, f.token) == -1);   // result consumed once; never re-claimable
            assert(nvmtl_surf_share_retire_grant(&g) == 0);           // the owner may retire it
            nvmtl_ss_grant now = {1, 1, 1, 1};
            assert(nvmtl_surf_share_grant(kSurf, &now) == -1 && now.bo == 0);
            assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
            assert(nvmtl_surf_share_grant(kSurf, &live) == 0 && live.bo);
        } else {
            // A fallback buffer was never given ownership, so the live binding must be untouched.
            assert(nvmtl_surf_share_claim_grant(&g, f.token) == -1);   // result consumed once; never re-claimable
            nvmtl_ss_grant now;
            assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == live.bo);
        }
        std::printf("[INFO] import outcome handled: %s -> owns=%d\n", c.what, owns);
    }

    // (7) The nominated attempt fails; the retry runs WITHOUT a nomination and can never own the grant.
    {
        FakeImport f;
        f.outcome = NOM_WRAP;
        f.failFirst = 1;
        nvmtl_ss_grant g = {1, 1, 1, 1};
        int owns = 1;
        const unsigned nominateBefore = gNomCalls;
        assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f, &g, &owns) == 0);
        assert(f.calls == 2 && f.token && gNomCalls == nominateBefore + 1);
        assert(g.bo == live.bo && owns == 0);
        nvmtl_ss_grant now;
        assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == live.bo);   // retry never retired it
        assert(nvmtl_surf_share_retire_grant(&g) == 0);
    }

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] ownership follows the RADV import result, never ssBo; every fallback leaves the grant alive");
}

// Duplicate views of one canonical BO: the first import wraps and owns the grant; a second import over the same
// pages falls back to an ordinary Host Bo and owns nothing. Destroying the fallback first must leave the owner's
// grant intact, and destroying the owner retires exactly once -- in either order.
static void testDuplicateViewDestroyOrder() {
    resetNominationFakes();
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));

    constexpr uint32_t kSurf = 0x7D01;
    const void *base = (const void *)0x30000;
    constexpr uint64_t kSpan = 0x8000;
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1280, 720, 5120, 3686400ull) == 0);

    auto importOne = [&](NomOutcome outcome, bool *owned, nvmtl_ss_grant *grant) {
        FakeImport f;
        f.outcome = outcome;
        int owns = -1;
        assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f, grant, &owns) == 0);
        *owned = owns == 1;
    };

    nvmtl_ss_grant owner, dup;
    bool ownerOwns = false, dupOwns = true;
    importOne(NOM_WRAP, &ownerOwns, &owner);
    importOne(NOM_FALLBACK, &dupOwns, &dup);
    assert(ownerOwns && !dupOwns && owner.bo && dup.bo == owner.bo);

    // Duplicate view destroyed first: it owns nothing, so the owner's grant stays live.
    const int callsAfter = conn->calls();
    nvmtl_ss_grant now;
    assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == owner.bo);
    assert(conn->calls() == callsAfter);
    // Owner destroyed second: exactly one RELEASE, and the binding is gone.
    assert(nvmtl_surf_share_retire_grant(&owner) == 0);
    assert(nvmtl_surf_share_grant(kSurf, &now) == -1 && now.bo == 0);
    // The duplicate's stale grant identity can no longer release anything.
    assert(nvmtl_surf_share_retire_grant(&dup) == -1);

    // Opposite order: owner first retires; the surviving duplicate's destroy is a no-op (it was never owned).
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1280, 720, 5120, 3686400ull) == 0);
    importOne(NOM_WRAP, &ownerOwns, &owner);
    importOne(NOM_FALLBACK, &dupOwns, &dup);
    assert(ownerOwns && !dupOwns);
    assert(nvmtl_surf_share_retire_grant(&owner) == 0);
    assert(nvmtl_surf_share_grant(kSurf, &now) == -1);
    assert(nvmtl_surf_share_retire_grant(&dup) == -1);
    // rebind the same pages: the service hands out a fresh grant rather than resurrecting the retired number
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1280, 720, 5120, 3686400ull) == 0);
    assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo);

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] duplicate views destroy in either order without orphaning or double-releasing the grant");
}

// After a reopen the replacement connection can hand out the SAME numeric kext handle. A buffer from the dead
// registration must not RELEASE that number on the new connection; the new grant must survive until its own owner
// retires it. This is the collision the old bare-handle API could not tell apart.
static void testSameNumberNewGrantSurvivesOldRetire() {
    resetNominationFakes();
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *old = world.connect(true);
    old->setNextBo(4242);
    const uint64_t oldId = world.idOf(old);
    gConn = oldId;
    gSubmitConn = old;
    gNext = old;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *oldClient = phx_ss_open(&capable);
    assert(oldClient && capable);
    phx_ss_adopt_process_client(oldClient);
    assert(nvmtl_ss_provider_adopt_for_test(oldId, &capable));
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    nvmtl_ss_grant oldGrant;
    assert(nvmtl_surf_share_grant(kSurfaceA, &oldGrant) == 0 && oldGrant.bo == 4242 && oldGrant.connection == oldId);
    const uint64_t oldEpoch = oldGrant.epoch;

    gProvider->clear_registration(oldId, 0);
    phx_ss_clear_submits();
    phxtest::FakeSurfShareTransport *fresh = world.connect(true);
    fresh->setNextBo(4242);   // per-connection handle space: the same number names a DIFFERENT grant
    const uint64_t freshId = world.idOf(fresh);
    gConn = freshId;
    gSubmitConn = fresh;
    gNext = fresh;
    phx_ss_client *freshClient = phx_ss_open(&capable);
    assert(freshClient && capable);
    phx_ss_adopt_process_client(freshClient);
    assert(nvmtl_ss_provider_adopt_for_test(freshId, &capable));
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    nvmtl_ss_grant freshGrant;
    assert(nvmtl_surf_share_grant(kSurfaceA, &freshGrant) == 0 && freshGrant.bo == oldGrant.bo);   // same number
    assert(freshGrant.connection == freshId && freshGrant.epoch == nvmtl_ss_epoch() && freshGrant.epoch != oldEpoch);

    // The old buffer is destroyed while the new binding uses the same number.
    const int freshCallsBefore = fresh->calls();
    assert(nvmtl_surf_share_retire_grant(&oldGrant) == -1);
    assert(fresh->calls() == freshCallsBefore);   // the dead registration never touches the new selector
    nvmtl_ss_grant now;
    assert(nvmtl_surf_share_grant(kSurfaceA, &now) == 0 && now.bo == freshGrant.bo &&
           now.connection == freshId && now.epoch == freshGrant.epoch);

    // The new owner CAN retire it, and only then does the number go away.
    assert(nvmtl_surf_share_retire_grant(&freshGrant) == 0);
    assert(fresh->calls() == freshCallsBefore + 1);
    assert(nvmtl_surf_share_grant(kSurfaceA, &now) == -1 && now.bo == 0);

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] an old buffer never releases a same-numbered grant on the reopened connection");
}

// Two threads importing over the same pages: nominations are single-slot and thread-affine, so at most one import
// can own the grant, a superseded one falls back, and the loser's stale grant can never retire the winner's.
static void testConcurrentImportOwnership() {
    resetNominationFakes();
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));

    constexpr uint32_t kSurf = 0x7E01;
    const void *base = (const void *)0x50000;
    constexpr uint64_t kSpan = 0x4000;
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1024, 1024, 4096, 4194304ull) == 0);

    for (int round = 0; round < 50; round++) {
        nvmtl_ss_grant g[2];
        int owns[2] = {-1, -1};
        FakeImport f[2];
        f[0].outcome = NOM_WRAP;
        f[1].outcome = NOM_WRAP;   // both WANT the wrap; the single-slot state machine decides
        std::thread t0([&] {
            assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f[0], &g[0], &owns[0]) == 0);
        });
        std::thread t1([&] {
            assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f[1], &g[1], &owns[1]) == 0);
        });
        t0.join();
        t1.join();
        assert(owns[0] == 0 || owns[0] == 1);
        assert(owns[1] == 0 || owns[1] == 1);
        assert(owns[0] + owns[1] <= 1);   // the canonical entry has exactly one owner
        int winner = owns[0] ? 0 : (owns[1] ? 1 : -1);
        nvmtl_ss_grant live;
        const bool bound = nvmtl_surf_share_grant(kSurf, &live) == 0;
        if (winner >= 0) {
            assert(bound && g[winner].bo == live.bo);
            // The losing buffer's identity (if any) cannot retire the winner's grant.
            const int loser = 1 - winner;
            if (g[loser].bo) {
                nvmtl_ss_grant stale = g[loser];
                if (stale.bo == live.bo) stale.epoch ^= 1;
                assert(nvmtl_surf_share_retire_grant(&stale) == -1);
                assert(nvmtl_surf_share_grant(kSurf, &live) == 0 && live.bo == g[winner].bo);
            }
            assert(nvmtl_surf_share_retire_grant(&g[winner]) == 0);
        } else {
            assert(bound);   // nobody owned it, but the live binding was never dropped
        }
        // Whatever survived (one owner retired by its own buffer, or the unowned binding) is retired before the
        // next round, which then binds a fresh export with a new grant identity.
        nvmtl_ss_grant live2;
        if (nvmtl_surf_share_grant(kSurf, &live2) == 0) assert(nvmtl_surf_share_retire_grant(&live2) == 0);
        assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1024, 1024, 4096, 4194304ull) == 0);
    }

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] concurrent imports yield at most one grant owner; the loser cannot retire it");
}

// Two NVMTLTexture wrappers can wrap the SAME canonical grant inside one (connection, epoch): a device-cache
// eviction or a racing wrapper creation makes both imports report the wrap, so both own it. Retiring one wrapper
// must only drop its own reference; only the LAST owner may clear the slot and issue the single RELEASE. This is
// the same grant-shared case the earlier duplicate-view test cannot produce (there Mesa reuses the wrapper and the
// second import owns nothing).
static void testSharedGrantTwoOwners() {
    resetNominationFakes();
    enable();
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    gConn = world.idOf(conn);
    gNext = conn;
    gSubmitConn = conn;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *client = phx_ss_open(&capable);
    assert(client && capable);
    phx_ss_adopt_process_client(client);
    assert(nvmtl_ss_provider_adopt_for_test(gConn, &capable));

    constexpr uint32_t kSurf = 0x7F01;
    const void *base = (const void *)0x60000;
    constexpr uint64_t kSpan = 0x4000;
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1024, 1024, 4096, 4194304ull) == 0);

    auto importOwner = [&](nvmtl_ss_grant *grant) {
        FakeImport f;
        f.outcome = NOM_WRAP;
        int owns = -1;
        assert(nvmtl_surf_share_import_host(kSurf, base, kSpan, standInImport, &f, grant, &owns) == 0);
        assert(owns == 1 && grant->bo);
    };

    // The fake memoizes "this canonical BO is already wrapped"; clear it so the second independent wrapper also
    // reports the exact wrap. Production has no such memo: each wrapper's import really can wrap the grant.
    nvmtl_ss_grant a, b;
    importOwner(&a);
    gWrapped = FakeWrapped{};
    importOwner(&b);
    assert(a.bo == b.bo && a.surfaceID == kSurf && b.surfaceID == kSurf);

    nvmtl_ss_grant now;
    assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == a.bo);
    const int callsBefore = conn->calls();
    // First destroy: only this wrapper's reference goes; the binding and its RELEASE stay for the survivor.
    assert(nvmtl_surf_share_retire_grant(&a) == 0);
    assert(conn->calls() == callsBefore);
    assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == a.bo);
    // Last destroy: exactly one RELEASE, and the binding is gone.
    assert(nvmtl_surf_share_retire_grant(&b) == 0);
    assert(conn->calls() == callsBefore + 1);
    assert(nvmtl_surf_share_grant(kSurf, &now) == -1 && now.bo == 0);

    // The opposite destroy order is equivalent.
    assert(nvmtl_surf_share_bind(kSurf, 0, 1, 1024, 1024, 4096, 4194304ull) == 0);
    importOwner(&a);
    gWrapped = FakeWrapped{};
    importOwner(&b);
    assert(nvmtl_surf_share_retire_grant(&b) == 0);
    assert(nvmtl_surf_share_grant(kSurf, &now) == 0 && now.bo == a.bo);
    assert(nvmtl_surf_share_retire_grant(&a) == 0);
    assert(nvmtl_surf_share_grant(kSurf, &now) == -1);

    phx_ss_clear_submits();
    nvmtl_surf_share_close();
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] two wrappers of one grant retire in either order; exactly one RELEASE");
}

} // namespace

int main() {
    std::puts("=== RADV -> NVMTL provider seam (offline, real dlsym callbacks) ===");
    phx_ss_clear_submits();
    testProviderLifecycleAndInterleaving();
    testRegistrationBoundarySwitch();
    testSameNumberReopenAndLateCompletion();
    testZeroSubmitAndOldPath();
    testConcurrentRealProviderAdopt();
    testBindCacheGenerationSwitch();
    testReleaseThenReopenFirstFrame();
    testSlotContentionKeepsWinner();
    testImportOutcomeDecidesOwnership();
    testDuplicateViewDestroyOrder();
    testSharedGrantTwoOwners();
    testSameNumberNewGrantSurvivesOldRetire();
    testConcurrentImportOwnership();
    std::puts("=== all provider seam tests PASSED ===");
    return 0;
}
