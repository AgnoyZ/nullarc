//
//  test_nvmtl_publish.cpp — the REAL plugin publish path (nvmtl_surf_share_publish), offline against fake selector 23.
//
//  Drives the exact production C entry the Metal GPU mark calls: bind (EXPORT once) -> note the per-surface submit
//  -> publish (ARM acked -> COMPOSITE acked). Proves it rejects an empty/mismatched ACK and never uses another
//  surface's newest ticket. The kernel's task-scoped IOSurface lookup remains a hardware/probe step.
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <thread>
#include <vector>

extern phx::share::Transport *(*gPhxSsTransportFactory)();

namespace {

constexpr uint32_t kSurfaceA = 0x1234, kSurfaceB = 0x99AB;
phxtest::FakeSurfShareTransport *gNext = nullptr;

phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNext;
    gNext = nullptr;
    return t;
}

static void enable() { setenv("NVMTL_PHX_SURFSHARE", "1", 1); }

void testPublishChainAndRefusals() {
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_client *prev = phx_ss_adopt_process_client(c);
    assert(prev == nullptr);

    const uint32_t w = 1920, h = 1080, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, w, h, pitch, length) == 0);   // format 1 = BGRA8
    assert(nvmtl_surf_share_bind(kSurfaceB, 0, 1, w, h, pitch, length) == 0);

    // No submit for A yet: publish must not use B's ticket or invent one.
    uint64_t seqB = pt->submit(kSurfaceB, 0, true);
    phx_ss_note_submit_for_surface(seqB, kSurfaceB, 0, /*generation=*/1);
    uint64_t out = 999;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0);
    assert(out == 0);
    assert(world.versionState(kSurfaceA, 0, seqB) == PHXN_SS_STATE_NONE);
    assert(world.versionState(kSurfaceB, 0, seqB) == PHXN_SS_STATE_NONE);  // A's publish never touched B's version

    // A real submit for A publishes A's exact ack.
    uint64_t seqA = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seqA, kSurfaceA, 0, /*generation=*/2);
    out = 0;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0);
    assert(out == seqA);
    assert(world.versionState(kSurfaceA, 0, seqA) == PHXN_SS_STATE_COMPOSITED);
    assert(world.versionState(kSurfaceB, 0, seqB) == PHXN_SS_STATE_NONE);   // interleaved B ticket not misattributed

    // Evidence is opt-in. Default/disabled: the same publish chain must make no READY query and add no state.
    nvmtl_ss_test_set_evidence(0);
    int readyBefore = pt->readyCalls();
    uint64_t seqAoff = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seqAoff, kSurfaceA, 0, 4);
    out = 0;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seqAoff);
    assert(pt->readyCalls() == readyBefore);

    // Enabled: exactly one read-only READY for the same captured client/sequence, between ARM and COMPOSITE.
    nvmtl_ss_test_set_evidence(1);
    uint64_t seqAev = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seqAev, kSurfaceA, 0, 5);
    out = 0;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seqAev);
    assert(pt->readyCalls() == readyBefore + 1);
    assert(world.versionState(kSurfaceA, 0, seqAev) == PHXN_SS_STATE_COMPOSITED);
    nvmtl_ss_test_set_evidence(0);

    // Mismatched ACK: publish refuses, version stays Ready, no COMPOSITE for the guessed seq.
    uint64_t seqA2 = pt->submit(kSurfaceA, 0, true);
    pt->setAckOverride(seqA2 + 100);
    phx_ss_note_submit_for_surface(seqA2, kSurfaceA, 0, 3);
    out = 999;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0);
    assert(out == 0);
    assert(world.versionState(kSurfaceA, 0, seqA2) == PHXN_SS_STATE_READY);   // armed but not composited
    // The same mismatch with evidence enabled is still refused and still does not query READY.
    nvmtl_ss_test_set_evidence(1);
    readyBefore = pt->readyCalls();
    uint64_t seqA3 = pt->submit(kSurfaceA, 0, true);
    pt->setAckOverride(seqA3 + 100);
    phx_ss_note_submit_for_surface(seqA3, kSurfaceA, 0, 6);
    out = 999;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0);
    assert(out == 0);
    assert(pt->readyCalls() == readyBefore);
    nvmtl_ss_test_set_evidence(0);
    pt->setAckOverride(0);

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] production publish: per-surface ticket, exact ACK, mismatch refused, no cross-surface fence");
    std::puts("[PASS] evidence is default-off; opt-in adds one READY, never changes a refusal");
}

void testEvidenceCacheRace() {
    // The evidence decision is read from adopt/bind/nominate without a common lock. One racing compare-exchange
    // must publish one value; every caller sees the same final state, never a torn/partly initialized cache.
    setenv("NVMTL_PHX_SS_EVIDENCE", "1", 1);
    nvmtl_ss_test_reset_evidence();
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++)
        threads.emplace_back([&bad]() {
            for (int j = 0; j < 2000; j++)
                if (nvmtl_ss_test_evidence_on() != 1) bad.fetch_add(1, std::memory_order_relaxed);
        });
    for (auto &thread : threads) thread.join();
    assert(bad.load() == 0);
    nvmtl_ss_test_set_evidence(0);
    std::puts("[PASS] evidence enable cache is race-free across concurrent readers");
}

} // namespace

int main() {
    std::puts("=== nvmtl production publish (offline, fake selector 23) ===");
    phx_ss_clear_submits();
    testPublishChainAndRefusals();
    testEvidenceCacheRace();
    std::puts("=== all nvmtl production publish tests PASSED ===");
    return 0;
}
