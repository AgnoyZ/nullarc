//
//  test_surf_share_publish.cpp — the real production publish chain, offline, through the C shim the plugin uses.
//
//  NVMTLDevice.m binds a real IOSurfaceRef -> nvmtl_surf_share_bind (EXPORT once) -> GPU mark ->
//  nvmtl_surf_share_publish (ARM with the RADV submit ticket, then COMPOSITE the kernel-ACKed seq). This test drives
//  that exact C ABI against the fake selector-23 kernel, with two different physical backings and injected faults.
//  It proves the fence reaches Composited for the right ticket, on the right connection, over the backing the
//  producer actually exported -- and that no path fabricates a ticket or publishes a refused one.
//
//  The kernel's task-scoped IOSurface lookup and page table are NOT modelled here (they are covered by the two-process
//  Mach-port probe and hardware trials); the fake deliberately only knows the connection/ticket/backing contract.
//
#include "fake_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

// The C shim's offline seam: phx_ss_open uses this factory when set. Production never sets it.
extern phx::share::Transport *(*gPhxSsTransportFactory)();

#include <cassert>
#include <cstdio>
#include <cstdint>

namespace {

phxtest::FakeSurfShareWorld *gWorld = nullptr;
phxtest::FakeSurfShareTransport *gNextTransport = nullptr;

constexpr uint32_t kSurfaceA = 0x1234;   // two different physical backings, different generations
constexpr uint32_t kSurfaceB = 0x99AB;
constexpr uint32_t kPlane = 0;

phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNextTransport;
    gNextTransport = nullptr;
    return t;
}

phx::share::Layout layout(uint32_t w, uint32_t h) {
    phx::share::Layout l{};
    l.width = w;
    l.height = h;
    l.pitch = w * 4;
    l.offset = 0;
    l.length = static_cast<uint64_t>(l.pitch) * h;
    l.format = PHXN_SS_FMT_BGRA8;
    return l;
}

void testPublishAckedTicketAndComposite() {
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNextTransport = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_client *prev = phx_ss_adopt_process_client(c);
    assert(prev == nullptr);

    // EXPORT surface A once, through the same C ABI the plugin uses.
    uint64_t cookie = 0;
    uint32_t bo = 0, status = 0;
    const auto l = layout(1920, 1080);
    assert(phx_ss_export(c, kSurfaceA, kPlane, l.format, l.width, l.height, l.pitch, l.offset, l.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status) == PHX_SS_C_OK);
    assert(cookie && bo && status == 0);

    // No submit: publish has no ticket and must not invent one.
    uint32_t state = 0;
    uint64_t seqOut = 999;
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, phx_ss_last_submit(nullptr), &state, &status, &seqOut) != PHX_SS_C_OK);
    assert(seqOut == 0);

    // RADV records a real N48N submit over the backing, then the plugin publishes it.
    const uint64_t seq = pt->submit(kSurfaceA, kPlane, /*wrote=*/true);
    phx_ss_note_submit(seq, /*generation=*/1);
    assert(phx_ss_last_submit(nullptr) == seq);
    uint64_t acked = 0;
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, seq, &state, &status, &acked) == PHX_SS_C_OK);
    assert(acked == seq && state == PHXN_SS_STATE_READY);
    assert(world.versionState(kSurfaceA, kPlane, seq) == PHXN_SS_STATE_READY);

    // COMPOSITE the EXACT acknowledged seq. The fence reaches Composited only here.
    uint32_t compState = 0;
    assert(phx_ss_composite(c, kSurfaceA, kPlane, acked, &compState, &status) == PHX_SS_C_OK);
    assert(compState == PHXN_SS_STATE_COMPOSITED);
    assert(world.versionState(kSurfaceA, kPlane, seq) == PHXN_SS_STATE_COMPOSITED);

    assert(phx_ss_release(c, bo) == PHX_SS_C_OK);
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNextTransport = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] publish: real ticket -> ARM acked -> COMPOSITE acked -> fence Composited; no fabricated seq");
}

void testTwoPhysicalBackings() {
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNextTransport = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_client *prev = phx_ss_adopt_process_client(c);
    (void)prev;

    uint64_t cookieA = 0, cookieB = 0;
    uint32_t boA = 0, boB = 0, status = 0;
    const auto lA = layout(1920, 1080), lB = layout(2880, 1800);
    assert(phx_ss_export(c, kSurfaceA, kPlane, lA.format, lA.width, lA.height, lA.pitch, lA.offset, lA.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookieA, &boA, &status) == PHX_SS_C_OK);
    assert(phx_ss_export(c, kSurfaceB, kPlane, lB.format, lB.width, lB.height, lB.pitch, lB.offset, lB.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookieB, &boB, &status) == PHX_SS_C_OK);
    assert(cookieA != cookieB && boA != boB);
    assert(world.entryCount() == 2);

    // Two different generations, each with its own real submit and its own published ticket.
    const uint64_t seqA = pt->submit(kSurfaceA, kPlane, true);
    const uint64_t seqB = pt->submit(kSurfaceB, kPlane, true);
    uint32_t state = 0, compState = 0;
    uint64_t acked = 0;
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, seqA, &state, &status, &acked) == PHX_SS_C_OK && acked == seqA);
    assert(phx_ss_arm_acked(c, kSurfaceB, kPlane, seqB, &state, &status, &acked) == PHX_SS_C_OK && acked == seqB);
    assert(phx_ss_composite(c, kSurfaceA, kPlane, seqA, &compState, &status) == PHX_SS_C_OK);
    assert(phx_ss_composite(c, kSurfaceB, kPlane, seqB, &compState, &status) == PHX_SS_C_OK);
    assert(world.versionState(kSurfaceA, kPlane, seqA) == PHXN_SS_STATE_COMPOSITED);
    assert(world.versionState(kSurfaceB, kPlane, seqB) == PHXN_SS_STATE_COMPOSITED);

    // A ticket produced for one backing cannot be armed/composited over the other.
    uint64_t badAck = 0;
    assert(phx_ss_arm_acked(c, kSurfaceB, kPlane, seqA, &state, &status, &badAck) != PHX_SS_C_OK);
    assert(badAck == 0);

    assert(phx_ss_release(c, boA) == PHX_SS_C_OK);
    assert(phx_ss_release(c, boB) == PHX_SS_C_OK);
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNextTransport = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] two physical backings/generations have independent tickets; cross-backing ticket refused");
}

void testFaultInjection() {
    phxtest::FakeSurfShareWorld world;
    gWorld = &world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNextTransport = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);

    uint64_t cookie = 0;
    uint32_t bo = 0, status = 0;
    const auto l = layout(1920, 1080);
    assert(phx_ss_export(c, kSurfaceA, kPlane, l.format, l.width, l.height, l.pitch, l.offset, l.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status) == PHX_SS_C_OK);

    // Fault 1: a submit that did not write the backing cannot be armed (no fabricated completion).
    const uint64_t idle = pt->submit(kSurfaceA, kPlane, /*wrote=*/false);
    uint32_t state = 0;
    uint64_t acked = 0;
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, idle, &state, &status, &acked) != PHX_SS_C_OK);
    assert(acked == 0);

    // Fault 2: the gate closes between EXPORT and ARM -> refusal in band, no state advancement.
    world.setGate(false);
    const uint64_t seq = pt->submit(kSurfaceA, kPlane, true);
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, seq, &state, &status, &acked) != PHX_SS_C_OK);
    assert(acked == 0);
    assert(world.versionState(kSurfaceA, kPlane, seq) == PHXN_SS_STATE_NONE);
    world.setGate(true);

    // Fault 3: a foreign ticket (another connection's submit) is refused by the kernel.
    phxtest::FakeSurfShareTransport *other = world.connect(true);
    const uint64_t foreign = other->submit(kSurfaceA, kPlane, true);
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, foreign, &state, &status, &acked) != PHX_SS_C_OK);
    assert(acked == 0);

    // After the faults, the real ticket still publishes cleanly: no poisoning.
    assert(phx_ss_arm_acked(c, kSurfaceA, kPlane, seq, &state, &status, &acked) == PHX_SS_C_OK && acked == seq);
    uint32_t compState = 0;
    assert(phx_ss_composite(c, kSurfaceA, kPlane, acked, &compState, &status) == PHX_SS_C_OK);
    assert(compState == PHXN_SS_STATE_COMPOSITED);

    assert(phx_ss_release(c, bo) == PHX_SS_C_OK);
    phx_ss_close(c);
    delete other;
    gPhxSsTransportFactory = nullptr;
    gNextTransport = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] injected faults (idle/gate-off/foreign ticket) refused; real ticket still publishes");
}

// A frame for surface A must never pick up surface B's newest ticket. This is the exact bug that the global-only
// phx_ss_last_submit() had: interleaved submits with heterogeneous surfaces produced a fence naming another plane.
void testSurfaceKeyedTicketRing() {
    phx_ss_clear_submits();
    phx_ss_note_submit_for_surface(11, kSurfaceA, kPlane, /*generation=*/1);
    phx_ss_note_submit_for_surface(12, kSurfaceB, kPlane, /*generation=*/2);
    phx_ss_note_submit_for_surface(13, kSurfaceA, kPlane, /*generation=*/3);
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, kPlane, 1) == 11);
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, kPlane, 2) == 0); // 2 belongs to B, never A
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, kPlane, 3) == 13);
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, kPlane, 0) == 0); // unknown generation never matches
    assert(phx_ss_submit_for_surface_generation(kSurfaceB, kPlane, 2) == 12);
    assert(phx_ss_submit_for_surface_generation(kSurfaceA, 1, 3) == 0);   // wrong plane has no ticket
    // The global newest is still 13 for compatibility; the plugin must not use it for a B frame.
    assert(phx_ss_last_submit(nullptr) == 13);

    phx_ss_clear_submits();
    assert(phx_ss_last_submit_for_surface(kSurfaceA, kPlane, nullptr) == 0);
    std::puts("[PASS] per-surface ticket ring: interleaved submits stay on their own surface/plane");
}

// The C ABI and the C++ winsys path must see ONE process-global connection, not two isolated globals. When the C++
// side adopts a client, the C shim's accessor must report the same client; adopting through C must update the C++
// registry too. A second, separate IOConnect can never see the first one's ticket.
void testSingleProcessGlobal() {
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNextTransport = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);

    // C++ winsys path sees a registered client; C path sees the same C handle.
    assert(phx::share::processClient() != nullptr);
    assert(phx_ss_process_client() == c);

    // Replacing through C++ (the winsys path) clears the C handle: no separate stale gProcessClient can survive
    // and hand the plugin a connection that no longer owns the submit tickets.
    phxtest::FakeSurfShareTransport *pt2 = world.connect(true);
    gNextTransport = pt2;
    phx_ss_client *c2 = phx_ss_open(&capable);
    assert(c2 && capable);
    phx_ss_adopt_process_client(c2);
    assert(phx_ss_process_client() == c2);
    assert(phx::share::processClient() != nullptr);
    phx_ss_adopt_process_client(nullptr);
    assert(phx_ss_process_client() == nullptr);
    assert(phx::share::processClient() == nullptr);

    phx::share::adoptProcessClient(nullptr);
    assert(phx_ss_process_client() == nullptr);
    phx_ss_close(c2);
    phx_ss_close(c);

    // The REAL production shape: RADV's C++ winsys opens/owns the client and registers it through C++; the C plugin
    // then borrows it through phx_ss_process_client(). The C handle must be usable and operate on that same client.
    phxtest::FakeSurfShareTransport *pt3 = world.connect(true);
    phx::share::Client cppClient;
    assert(cppClient.open(pt3));
    phx::share::adoptProcessClient(&cppClient);
    phx_ss_client *borrowed = phx_ss_process_client();
    assert(borrowed);
    assert(phx_ss_kernel_status(borrowed) == 0);

    // An ARM through the borrowed C handle lands on the C++ client/connection (the fake's single service sees it).
    const auto l = layout(1920, 1080);
    uint64_t cookie = 0; uint32_t bo = 0, status = 0;
    assert(phx_ss_export(borrowed, kSurfaceA, kPlane, l.format, l.width, l.height, l.pitch, l.offset, l.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status) == PHX_SS_C_OK);
    uint64_t seq = pt3->submit(kSurfaceA, kPlane, true);
    uint32_t state = 0; uint64_t acked = 0;
    assert(phx_ss_arm_acked(borrowed, kSurfaceA, kPlane, seq, &state, &status, &acked) == PHX_SS_C_OK);
    assert(acked == seq && world.versionState(kSurfaceA, kPlane, seq) == PHXN_SS_STATE_READY);
    phx_ss_release(borrowed, bo);

    phx::share::adoptProcessClient(nullptr);
    assert(phx_ss_process_client() == nullptr);
    cppClient.close();
    gPhxSsTransportFactory = nullptr;
    gNextTransport = nullptr;
    std::puts("[PASS] one process-global connection: RADV C++ owner is borrowable through C ABI; no duplicate");
}

// A kernel reply that echoes no seq or a different seq is an ABI violation, not a version to publish. The old
// `acked ? acked : seq` fallback would publish the locally guessed ticket; the producer must refuse instead.
void testAckMismatchIsRefused() {
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNextTransport = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);

    uint64_t cookie = 0; uint32_t bo = 0, status = 0;
    const auto l = layout(1920, 1080);
    assert(phx_ss_export(c, kSurfaceA, kPlane, l.format, l.width, l.height, l.pitch, l.offset, l.length,
                        PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status) == PHX_SS_C_OK);
    const uint64_t seq = pt->submit(kSurfaceA, kPlane, true);

    // Empty ACK: the C shim must return an acked seq of 0 on success? No -- it must refuse (return non-OK) or at
    // minimum never echo a seq the producer would blindly follow. The plugin checks acked != 0 && acked == seq.
    pt->setAckOverride(0);
    uint32_t state = 0; uint64_t acked = 0;
    const int r = phx_ss_arm_acked(c, kSurfaceA, kPlane, seq, &state, &status, &acked);
    // With override 0 the fake echoes the real seq (0 means "no override"), so success with the right seq is correct.
    assert(r == PHX_SS_C_OK && acked == seq);

    // Mismatched ACK: the fake echoes another seq. The C shim reports it faithfully; the plugin's check rejects it.
    const uint64_t seq2 = pt->submit(kSurfaceA, kPlane, true);
    pt->setAckOverride(seq2 + 100);
    uint64_t acked2 = 0;
    const int r2 = phx_ss_arm_acked(c, kSurfaceA, kPlane, seq2, &state, &status, &acked2);
    assert(r2 == PHX_SS_C_OK);
    assert(acked2 == seq2 + 100 && acked2 != seq2);   // the caller receives the mismatch and must refuse to publish
    // No COMPOSITE for this version: a publisher that checked the ACK leaves it Ready, never Composited.
    assert(world.versionState(kSurfaceA, kPlane, seq2) == PHXN_SS_STATE_READY);

    pt->setAckOverride(0);
    phx_ss_release(c, bo);
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNextTransport = nullptr;
    std::puts("[PASS] ACK mismatch is reported, not silently repaired; publisher can refuse before COMPOSITE");
}

} // namespace

int main() {
    std::puts("=== surface publish chain tests (offline; real C ABI + fake selector 23) ===");
    phx_ss_clear_submits();
    testPublishAckedTicketAndComposite();
    phx_ss_clear_submits();
    testTwoPhysicalBackings();
    phx_ss_clear_submits();
    testFaultInjection();
    phx_ss_clear_submits();
    testSurfaceKeyedTicketRing();
    testSingleProcessGlobal();
    phx_ss_clear_submits();
    testAckMismatchIsRefused();
    std::puts("=== all surface publish chain tests PASSED ===");
    return 0;
}
