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

} // namespace

int main() {
    std::puts("=== surface publish chain tests (offline; real C ABI + fake selector 23) ===");
    phx_ss_clear_submits();
    testPublishAckedTicketAndComposite();
    phx_ss_clear_submits();
    testTwoPhysicalBackings();
    phx_ss_clear_submits();
    testFaultInjection();
    std::puts("=== all surface publish chain tests PASSED ===");
    return 0;
}
