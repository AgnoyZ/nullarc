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
#include <map>
#include <string>
#include <thread>
#include <vector>

extern phx::share::Transport *(*gPhxSsTransportFactory)();
extern "C" void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *, uint64_t, uint64_t, int *);
extern "C" void nvmtl_ss_test_refuse_new_surface(uint32_t, uint32_t, uint32_t, uint32_t);

namespace {

constexpr uint32_t kSurfaceA = 0x1234, kSurfaceB = 0x99AB;
phxtest::FakeSurfShareTransport *gNext = nullptr;
std::vector<std::string> g_mirrored;

void captureMirror(const char *line) {
    if (line) g_mirrored.emplace_back(line);
}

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

void testUnifiedEvidenceMirror() {
    // WindowServer's stdin/stdout/stderr are all /dev/null, so the stderr evidence channel is invisible for the
    // process whose shared publish matters most. The unified-log mirror must be DEFAULT OFF, activity-gated,
    // bounded, attributable to the connection lifetime and free of secrets, and must not change any result.
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    // Register one concrete (connection 0x51, registration 3) lifetime so every line can be attributed to it.
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, 0x51, 3, &capable);
    assert(adopted && capable);

    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, w, h, pitch, length) == 0);

    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_evidence(0);

    // Default (forced off) must mirror nothing and add no line to the budget.
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(0);
    g_mirrored.clear();
    uint64_t seq = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 1);
    uint64_t out = 0;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
    assert(world.versionState(kSurfaceA, 0, seq) == PHXN_SS_STATE_COMPOSITED);
    assert(g_mirrored.empty());
    assert(nvmtl_ss_test_unified_lines() == 0);

    // Enabled: the same publish mirrors the ordered ARM -> READY -> COMPOSITE chain, with pid/conn/epoch and
    // surface/seq/op/state/status, and never a cookie or an address.
    nvmtl_ss_test_set_unified(1);
    g_mirrored.clear();
    seq = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 2);
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
    assert(world.versionState(kSurfaceA, 0, seq) == PHXN_SS_STATE_COMPOSITED);   // identical result
    bool arm = false, ready = false, comp = false;
    char field[64];
    std::snprintf(field, sizeof field, " surface=%u ", kSurfaceA);
    for (const std::string &line : g_mirrored) {
        assert(line.find("phx surf-evidence: pid=") != std::string::npos);
        assert(line.find(" conn=81 ") != std::string::npos);     // 0x51; the registered lifetime, not a guess
        assert(line.find(" epoch=") != std::string::npos);
        assert(line.find(field) != std::string::npos);
        assert(line.find(" seq=") != std::string::npos);
        assert(line.find(" state=") != std::string::npos);
        assert(line.find(" status=") != std::string::npos);
        assert(line.find("cookie") == std::string::npos);
        assert(line.find("phys") == std::string::npos);
        if (line.find(" op=arm ") != std::string::npos) arm = true;
        if (line.find(" op=ready ") != std::string::npos) ready = true;
        if (line.find(" op=composite ") != std::string::npos) comp = true;
    }
    assert(arm && ready && comp);

    // Bounded: a stream of publishes cannot emit more than the fixed per-surface budget.
    for (uint32_t i = 0; i < 40; i++) {
        seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 3 + i);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
    }
    assert(nvmtl_ss_test_unified_lines() <= 32);
    // Budget exhaustion is OBSERVABLE: exactly one bounded marker for A, on the same unified channel, so a consumer
    // can tell "logging stopped by budget" from "this surface stopped publishing".
    assert(nvmtl_ss_test_unified_exhausted() == 1);
    bool sawMarker = false;
    for (const std::string &line : g_mirrored) {
        if (line.find(" op=evidence-budget state=exhausted ") != std::string::npos &&
            line.find(field) != std::string::npos) {
            assert(!sawMarker);                                   // bounded: never repeats
            assert(line.find(" conn=81 ") != std::string::npos);
            assert(line.find(" epoch=") != std::string::npos);
            assert(line.find(" lines=32") != std::string::npos);
            sawMarker = true;
        }
    }
    assert(sawMarker);
    // Further publishes of the same surface stay silent and do not emit a second marker.
    for (uint32_t i = 0; i < 8; i++) {
        seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 41 + i);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
    }
    assert(nvmtl_ss_test_unified_exhausted() == 1);

    // Per-surface budget: A's exhaustion cannot spend B's. B is bound on the SAME registration and still mirrors.
    assert(nvmtl_surf_share_bind(kSurfaceB, 0, 1, w, h, pitch, length) == 0);
    g_mirrored.clear();
    seq = pt->submit(kSurfaceB, 0, true);
    phx_ss_note_submit_for_surface(seq, kSurfaceB, 0, 90);
    assert(nvmtl_surf_share_publish(kSurfaceB, &out) == 0 && out == seq);
    assert(nvmtl_ss_test_unified_lines() > 32);
    bool sawB = false;
    char fieldB[64];
    std::snprintf(fieldB, sizeof fieldB, " surface=%u ", kSurfaceB);
    for (const std::string &line : g_mirrored) {
        if (line.find(fieldB) != std::string::npos) sawB = true;
    }
    assert(sawB);

    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] unified-log mirror: default off, conn/epoch-attributed ARM/READY/COMPOSITE, secret-free, <=32 lines");
}

void testArmBusyDiagnosticMirror() {
    // A live ARM Busy must be attributable from the default-off channel: reason (per-surface quota vs global
    // table) and occupancy, without a handle, address or content. The kernel writes the counts into the reply's
    // reserved words; the plugin mirrors them and the refusal is otherwise unchanged (no COMPOSITE).
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, 0x51, 3, &capable);
    assert(adopted && capable);

    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, w, h, pitch, length) == 0);

    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_unified(1);
    g_mirrored.clear();
    const uint64_t seq = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 9);
    pt->setArmBusy(2, 64, 0, 64);            // global table full, no in-flight version for this key
    uint64_t out = 999;
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0);
    assert(out == 0);
    assert(world.versionState(kSurfaceA, 0, seq) == PHXN_SS_STATE_NONE);   // nothing armed/composited
    bool line = false;
    for (const std::string &l : g_mirrored) {
        if (l.find(" op=arm ") == std::string::npos) continue;
        line = true;
        assert(l.find(" reason=2 ") != std::string::npos);
        assert(l.find(" used=64 ") != std::string::npos);
        assert(l.find(" pending=0 ") != std::string::npos);
        assert(l.find(" slots=64") != std::string::npos);
        assert(l.find("cookie") == std::string::npos);
        assert(l.find("phys") == std::string::npos);
    }
    assert(line);
    pt->setArmBusy(0, 0, 0, 0);
    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] ARM Busy refusal mirrors reason/used/pending/slots; still refuses, never composites");
}

void testExportRefusalDiagnostic() {
    // EXPORT NoResources has three distinct bounds: the share-entry table, the per-backing share refcount, and the
    // per-client BoTable. The status word alone (2) cannot tell them apart, so the kernel fills the reply's
    // reserved words with reason/occupancy/cap; the 32-line evidence proves the plugin mirrors that and never a
    // cookie, handle, address or content. The refusal itself is unchanged (no BO, no entry).
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, 0x51, 3, &capable);
    assert(adopted && capable);

    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_unified(1);

    const struct { uint32_t reason, used, live, cap; const char *want; } cases[] = {
        {1, 64, 64, 64, " reason=1 used=64 live=64 livecap=0 cap=64 "},     // full of live backings
        {1, 64, 0,  64, " reason=1 used=64 live=0 livecap=0 cap=64 "},      // full, every entry revoked-but-held
        {2, 32, 0,  32, " reason=2 used=32 live=0 livecap=0 cap=32 "},      // this backing already holds kShareMaxRefs
        {3, 4095, 0, 4096, " reason=3 used=4095 live=0 livecap=0 cap=4096 "},  // BoTable kMaxBos
    };
    for (const auto &k : cases) {
        g_mirrored.clear();
        pt->setExportFail(k.reason, k.used, k.cap, k.live);
        assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, w, h, pitch, length) == -1);
        assert(world.entryCount() == 0);                 // nothing was exported
        bool line = false;
        for (const std::string &l : g_mirrored) {
            if (l.find(" op=export-refused ") == std::string::npos) continue;
            line = true;
            assert(l.find(k.want) != std::string::npos);
            assert(l.find("cookie") == std::string::npos);
            assert(l.find("phys") == std::string::npos);
        }
        assert(line);
    }
    pt->setExportFail(0, 0, 0);

    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] EXPORT NoResources mirrors entry/ref/BO reason with occupancy, no cookie/address");
}

void testRefusalEvidenceSurvivesFullSurfaceBuckets() {
    // The per-surface evidence budget is 64 buckets. A refusal of a surface that never got a bucket must still be
    // emitted: it is the highest-value line exactly when the table is full. The refusal channel is keyed by the
    // registration lifetime, not by surface, so filling all 64 surface buckets cannot hide it.
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, 0x61, 4, &capable);
    assert(adopted && capable);

    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_unified(1);
    for (uint32_t i = 0; i < 64; i++) {   // one successful export per surface fills all 64 unified buckets
        assert(nvmtl_surf_share_bind(0x2000u + i, 0, 1, w, h, pitch, length) == 0);
    }
    assert(world.entryCount() == 64);

    g_mirrored.clear();
    nvmtl_ss_test_refuse_new_surface(0xF00D, 64, 0, 64);   // a surface with no bucket, table full
    bool line = false;
    for (const std::string &l : g_mirrored) {
        if (l.find(" op=export-refused surface=61453 ") == std::string::npos) continue;
        line = true;
        assert(l.find(" reason=1 used=64 live=0 livecap=1 cap=64 ") != std::string::npos);
        assert(l.find("cookie") == std::string::npos);
        assert(l.find("phys") == std::string::npos);
    }
    assert(line);

    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] a refusal for a surface with no bucket is still emitted when all 64 buckets are full");
}

} // namespace

uint64_t g_evidence_now_ns;
static uint64_t evidenceNow() { return g_evidence_now_ns; }

namespace {

uint64_t seqOf(const std::string &line) {
    const std::string key = " seq=";
    size_t p = line.find(key);
    return p == std::string::npos ? 0 : std::strtoull(line.c_str() + p + key.size(), nullptr, 10);
}

void testTimeSampledEvidence() {
    // A sustained 30 fps producer spends the 32-line per-surface budget in ~0.35 s, long before any measured window.
    // Time sampling records ONE COMPLETE ARM/READY/COMPOSITE group per interval instead, bounded per lifetime. This
    // is the production answer to "the normal workload necessarily exhausts the line budget": every sampled seq is a
    // real generation that other events also name, and a group is never recorded partially.
    enable();
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    void *adopted = nvmtl_ss_provider_adopt_client_for_test(c, 0x71, 5, &capable);
    assert(adopted && capable);
    const uint32_t w = 64, h = 64, pitch = w * 4;
    const uint64_t length = static_cast<uint64_t>(pitch) * h;
    assert(nvmtl_surf_share_bind(kSurfaceA, 0, 1, w, h, pitch, length) == 0);

    nvmtl_ss_test_set_unified_sink(&captureMirror);
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_now(&evidenceNow);
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1000);
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    uint64_t out = 0;
    for (int i = 0; i < 300; i++) {           // 10 s at 30 fps
        uint64_t seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 1);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
        g_evidence_now_ns += 33333333ull;
    }
    assert(nvmtl_ss_test_sample_lines() > 0);
    assert(nvmtl_ss_test_sample_lines() % 3 == 0);            // only complete groups
    const unsigned groups = nvmtl_ss_test_sample_lines() / 3;
    assert(groups >= 9 && groups <= 11);                      // ~1 group per sampled second, not 300
    assert(nvmtl_ss_test_unified_lines() == 0);               // the legacy 32-line budget was not used
    std::map<uint64_t, unsigned> ops;
    for (const std::string &l : g_mirrored) {
        if (l.find(" op=arm ") != std::string::npos) ops[seqOf(l)] |= 1;
        if (l.find(" op=ready ") != std::string::npos) ops[seqOf(l)] |= 2;
        if (l.find(" op=composite ") != std::string::npos) ops[seqOf(l)] |= 4;
    }
    assert(ops.size() == groups);
    for (const auto &kv : ops) assert(kv.second == 7);        // every recorded seq has all three ops

    // Production budget formula: what the configured interval can spend in one rolling hour (one group of slack).
    // It is a function of the interval, not a fixed lifetime cap. Checked with no override in place.
    nvmtl_ss_test_reset_unified();
    assert(nvmtl_ss_test_sample_budget(0) == 3u);                       // no interval: the minimal group
    assert(nvmtl_ss_test_sample_budget(1000) == 3u * 3601u);            // 1 s  -> 10,803 lines
    assert(nvmtl_ss_test_sample_budget(500) == 3u * 7201u);             // 500 ms -> 21,603 lines
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1000);
    nvmtl_ss_test_set_now(&evidenceNow);

    // A duplicate publish of an already-composited seq: the kernel's ARM is idempotent (still Ok, state stays
    // Composited) and the second COMPOSITE is NotReady. The old sampler spent its cap marker on the duplicate's ARM
    // and printed `lines=256` with three lines spent. Now the extra sampled lines are dropped silently and only the
    // real failure line goes to the legacy channel; the recorded group stays complete and no marker appears.
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    uint64_t dupSeq = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(dupSeq, kSurfaceA, 0, 3);
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == dupSeq);
    assert(world.versionState(kSurfaceA, 0, dupSeq) == PHXN_SS_STATE_COMPOSITED);
    assert(nvmtl_ss_test_sample_lines() == 3);
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) != 0);          // same last seq: ARM Ok, COMPOSITE refused
    assert(world.versionState(kSurfaceA, 0, dupSeq) == PHXN_SS_STATE_COMPOSITED);
    assert(nvmtl_ss_test_sample_lines() == 3);                        // not one extra sampled line
    assert(nvmtl_ss_test_sample_markers() == 0);                      // the duplicate is NOT budget exhaustion
    assert(nvmtl_ss_test_unified_lines() == 1);                       // only the real composite failure line
    unsigned dupArm = 0, dupComposite = 0, dupFail = 0;
    for (const std::string &l : g_mirrored) {
        if (seqOf(l) != dupSeq) continue;
        if (l.find(" op=arm ") != std::string::npos) dupArm++;
        if (l.find(" op=composite ") != std::string::npos) {
            dupComposite++;
            if (l.find(" result=0 ") == std::string::npos) dupFail++;
        }
    }
    assert(dupArm == 1 && dupComposite == 2 && dupFail == 1);        // one sampled ARM, one success + one failure

    // Long run across many simulated hours: the window is rolling, so a healthy producer keeps complete groups and
    // never emits a marker. Window shortened to 10 s only to keep the simulation small; the interval is unchanged.
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1000);
    nvmtl_ss_test_set_sample_window_ns(10ull * 1000000000ull);       // budget = 3 * (10 + 1) = 33 lines/window
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    for (int i = 0; i < 60; i++) {                                   // 60 simulated seconds = 6 windows
        uint64_t seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 4);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
        g_evidence_now_ns += 1000000000ull;
    }
    assert(nvmtl_ss_test_sample_lines() == 60 * 3);                   // every interval produced a complete group
    assert(nvmtl_ss_test_sample_markers() == 0);                      // age alone is not exhaustion
    {
        std::map<uint64_t, unsigned> all;
        for (const std::string &l : g_mirrored) {
            if (l.find(" op=evidence-budget ") != std::string::npos) { assert(false); }
            if (l.find(" op=arm ") != std::string::npos) all[seqOf(l)] |= 1;
            if (l.find(" op=ready ") != std::string::npos) all[seqOf(l)] |= 2;
            if (l.find(" op=composite ") != std::string::npos) all[seqOf(l)] |= 4;
        }
        assert(all.size() == 60);
        for (const auto &kv : all) assert(kv.second == 7);
    }

    // Past the point the OLD lifetime cap failed: at a 1 s interval 256 lines was ~85 sampled groups (~85 s), after
    // which an A2 window 200 s into the WindowServer lifetime had no chain and reported UNKNOWN by budget (e873).
    // The same 200 simulated seconds now record 200 complete groups (600 lines) in the one-hour window, no marker.
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1000);                              // production window (one hour), production budget
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    for (int i = 0; i < 200; i++) {
        uint64_t seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 7);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
        g_evidence_now_ns += 1000000000ull;
    }
    assert(nvmtl_ss_test_sample_lines() == 200 * 3);                // 600 lines, twice the old lifetime cap
    assert(nvmtl_ss_test_sample_markers() == 0);
    {
        std::map<uint64_t, unsigned> all;
        for (const std::string &l : g_mirrored) {
            if (l.find(" op=evidence-budget ") != std::string::npos) { assert(false); }
            if (l.find(" op=arm ") != std::string::npos) all[seqOf(l)] |= 1;
            if (l.find(" op=ready ") != std::string::npos) all[seqOf(l)] |= 2;
            if (l.find(" op=composite ") != std::string::npos) all[seqOf(l)] |= 4;
        }
        assert(all.size() == 200);
        for (const auto &kv : all) assert(kv.second == 7);
    }

    // A true per-window overflow (budget forced to one group, 1 ms interval): exactly one marker reporting the
    // real budget, and the next window admits again. This is the only condition under which a marker may appear.
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1);
    nvmtl_ss_test_set_sample_budget(3u);
    nvmtl_ss_test_set_sample_window_ns(1ull * 1000000000ull);
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    uint64_t seqW1 = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seqW1, kSurfaceA, 0, 5);
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seqW1);
    assert(nvmtl_ss_test_sample_lines() == 3);
    for (int i = 0; i < 20; i++) {                                   // overflow in this window: one marker, no lines
        uint64_t seq = pt->submit(kSurfaceA, 0, true);
        phx_ss_note_submit_for_surface(seq, kSurfaceA, 0, 5);
        assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seq);
        g_evidence_now_ns += 10000000ull;
    }
    assert(nvmtl_ss_test_sample_lines() == 3);
    assert(nvmtl_ss_test_sample_markers() == 1);
    g_evidence_now_ns += 1000000000ull;                              // the window has fully elapsed
    uint64_t seqW2 = pt->submit(kSurfaceA, 0, true);
    phx_ss_note_submit_for_surface(seqW2, kSurfaceA, 0, 5);
    assert(nvmtl_surf_share_publish(kSurfaceA, &out) == 0 && out == seqW2);
    assert(nvmtl_ss_test_sample_lines() == 6);                       // the new window admits a fresh complete group
    assert(nvmtl_ss_test_sample_markers() == 1);                     // still exactly one marker
    {
        unsigned markers = 0;
        for (const std::string &l : g_mirrored) {
            if (l.find(" op=evidence-budget state=exhausted ") == std::string::npos) continue;
            assert(l.find(" sampled=1") != std::string::npos);
            assert(l.find(" lines=3 ") != std::string::npos);        // the real budget, not a fixed 256
            markers++;
        }
        assert(markers == 1);
    }

    // Dense small surfaces (this machine's shape: many surfaces, small shared tiles): each surface has its own
    // bucket and its own window, every interval yields a complete group per surface, and there is no marker.
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(1);
    const uint32_t kDense = 8;
    for (uint32_t i = 0; i < kDense; i++)
        assert(nvmtl_surf_share_bind(0x300 + i, 0, 1, 32, 32, 32 * 4, 32ull * 32 * 4) == 0);
    g_mirrored.clear();
    g_evidence_now_ns = 1000000000ull;
    const int denseFrames = 40;
    for (int f = 0; f < denseFrames; f++) {
        for (uint32_t i = 0; i < kDense; i++) {
            const uint32_t s = 0x300 + i;
            uint64_t seq = pt->submit(s, 0, true);
            phx_ss_note_submit_for_surface(seq, s, 0, 6);
            assert(nvmtl_surf_share_publish(s, &out) == 0 && out == seq);
        }
        g_evidence_now_ns += 10000000ull;
    }
    assert(nvmtl_ss_test_sample_lines() == (unsigned)(kDense * denseFrames * 3));
    assert(nvmtl_ss_test_sample_markers() == 0);
    {
        std::map<std::pair<uint32_t, uint64_t>, unsigned> per;
        for (const std::string &l : g_mirrored) {
            if (l.find(" op=evidence-budget ") != std::string::npos) { assert(false); }
            const std::string key = " surface=";
            size_t p = l.find(key);
            if (p == std::string::npos) continue;
            uint32_t s = (uint32_t)std::strtoul(l.c_str() + p + key.size(), nullptr, 10);
            if (l.find(" op=arm ") != std::string::npos) per[{s, seqOf(l)}] |= 1;
            if (l.find(" op=ready ") != std::string::npos) per[{s, seqOf(l)}] |= 2;
            if (l.find(" op=composite ") != std::string::npos) per[{s, seqOf(l)}] |= 4;
        }
        assert(per.size() == (size_t)(kDense * denseFrames));
        for (const auto &kv : per) assert(kv.second == 7);
    }

    nvmtl_ss_test_set_now(nullptr);
    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
    std::puts("[PASS] time-sampled unified evidence: rolling-window budget, complete groups over hours, duplicate "
              "and dense-surface cases, one truthful marker");
}

} // namespace

int main() {
    std::puts("=== nvmtl production publish (offline, fake selector 23) ===");
    // Deterministic offline default: the live machine commonly exports NVMTL_PHX_SS_SAMPLE_MS=1000 into every
    // process that starts from the console shell, and the plugin reads it once. Tests must not inherit that ambient
    // setting; each sampling test forces its own interval through the fixture seam below.
    unsetenv("NVMTL_PHX_SS_SAMPLE_MS");
    phx_ss_clear_submits();
    testPublishChainAndRefusals();
    testEvidenceCacheRace();
    testUnifiedEvidenceMirror();
    testArmBusyDiagnosticMirror();
    testExportRefusalDiagnostic();
    testRefusalEvidenceSurvivesFullSurfaceBuckets();
    testTimeSampledEvidence();
    std::puts("=== all nvmtl production publish tests PASSED ===");
    return 0;
}
