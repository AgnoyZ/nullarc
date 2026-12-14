// SPDX-License-Identifier: MIT
// test_surface_binding.cpp — the gap-2/3 regressions: a version is bound to the EXACT backing and the EXACT ticket
// that wrote it, and the display pin is bound to the exact registry entry and head.
//
// What this pins, and why each one is a bug the old code had:
//   * ARM needs the writable shared Bo to have been MAPPED IN THIS VMID when the named ticket was submitted.
//     A ticket minted before the import, over another plane, in another VMID, or after the grant was released
//     does not arm a version. (Old: ARM accepted any current-connection ticket plus any writable shared Bo.)
//   * READY is answered only for a version whose backingRef is the generation the caller HOLDS, not merely for a
//     matching surface id. (Old: an id match let a stale/foreign backing read another client's version.)
//   * stateChecked refuses a version bound to a different backing generation of the same surface.
//   * pinBacking keeps a live entry alive by reference and hands back its authoritative layout; a superseded
//     generation or a different IOSurface object is refused; backingMem resolves only while the pin is live.
// The DCN page comparison itself needs a real IOMemoryDescriptor and is exercised by the display tests; here the
// registry half (pin identity, layout, release accounting) is what is checked.
#include "os_sim_harness.h"

#include "phx_mm.h"
#include "mm/surface_share.h"
#include "sched/surface_ready.h"

using namespace phx;
using namespace phx::test;

namespace {

struct FakeMap : mm::GpuMapper {
    phx_os_ctx *os = nullptr;
    bool ready = true;
    uint64_t retired = ~0ull;
    struct Rec { uint32_t vmid; uint64_t va; phx_os_mem *mem; bool writable; };
    Rec recs[64];
    uint32_t n = 0;
    bool gpuReady() const override { return ready; }
    uint64_t gpuRetired() const override { return retired; }
    bool gpuBusy(uint64_t seq) const override { return ready && seq != 0 && retired < seq; }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override { return false; }
    bool mapShared(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t, uint64_t, bool writable) override {
        if (!m || n >= 64) return false;
        recs[n++] = Rec{vmid, va, m, writable};
        return true;
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override { return false; }
    bool unmap(uint32_t, uint64_t, uint64_t) override { return true; }
};

// The scheduler fence: results come from here, exactly as the core's SurfaceRetire does.
struct FakeRetire : sched::SurfaceRetire {
    uint64_t retired = ~0ull;
    uint32_t gen = 1;
    uint32_t generation() const override { return gen; }
    Status result(uint64_t seq, uint32_t g) const override {
        if (g != gen) return Status::StaleHandle;
        return retired >= seq ? Status::Ok : Status::Busy;
    }
};

// Deterministic entropy seam for the registry's CSPRNG key (the registry fails closed without a source).
static uint64_t g_entropyState = 0xD1B54A32D192ED03ull;
bool testEntropy(void *, void *buf, size_t len) {
    if (!buf || len == 0) return false;
    uint8_t *p = static_cast<uint8_t *>(buf);
    for (size_t i = 0; i < len; i++) {
        uint64_t x = g_entropyState;
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        g_entropyState = x;
        p[i] = static_cast<uint8_t>(x >> 24);
    }
    return true;
}

struct FakeSurface { uint32_t id; };
struct IdentityUser { uint32_t released = 0; };
void releaseIdentity(void *user, void *identity) {
    (void)identity;
    static_cast<IdentityUser *>(user)->released++;
}

phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.vendor = 0x1002;
    info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    return os;
}

mm::SurfaceLayout bgra64() {
    mm::SurfaceLayout l{};
    l.format = static_cast<uint32_t>(mm::PixelFormat::Bgra8);
    l.width = 64; l.height = 64; l.pitch = 256;
    l.offset = 0; l.length = 16384; l.plane = 0;
    return l;
}

phx_os_mem *allocMem(phx_os_ctx *os, uint64_t bytes) {
    phx_os_mem *m = nullptr;
    CHECK(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, bytes, 4096, &m) == 0);
    CHECK(m);
    return m;
}

void checkSimClean(phx_os_ctx *os) {
    uint32_t objs = 0; uint64_t bytes = 0;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
}

// ---- ARM: the ticket must have been submitted while the exact grant was mapped ---------------------------------
void testArmNeedsTheBinding() {
    phx_os_ctx *os = makeOs();
    FakeMap gpu; gpu.os = os;
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);

    mm::BoTable t;
    CHECK(t.init(os, 0xA, nullptr, nullptr, &gpu, 3 /*vmid 3*/, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    FakeSurface surf{0x7001};
    const mm::SurfaceLayout L = bgra64();
    phx_os_mem *mem = allocMem(os, L.length);
    mm::SharedRef ref{};
    uint64_t cookie = 0;
    phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(0x7001, L, mem, mm::ShareRead | mm::ShareWrite, 50, &surf, &ref, &cookie, &canon) ==
          Status::Ok);

    mm::BoHandle h{};
    CHECK(t.createShared(ref, canon, L.length, mm::ShareRead | mm::ShareWrite, 0x7001, 0, &h) == Status::Ok);

    // A writable shared Bo exists but has NO map: a submit now does not bind it (nothing can write it).
    t.noteSubmitShared(11, 3);
    CHECK_EQ(t.sharedWriteBinding(11, 0x7001, 0, ref, 3), false);

    // Map it, then submit: now the (ticket, VMID, grant) triple is recorded.
    CHECK(t.map(mm::toUserspace(h), 0x100000, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);
    t.noteSubmitShared(12, 3);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7001, 0, ref, 3), true);

    // Every component of the binding is required: a different seq, VMID, plane, surface or backing generation.
    CHECK_EQ(t.sharedWriteBinding(13, 0x7001, 0, ref, 3), false);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7001, 0, ref, 4), false);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7001, 1, ref, 3), false);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7002, 0, ref, 3), false);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7001, 0, mm::makeSharedRef(ref.slot(), ref.gen() + 1), 3), false);

    // UNMAP kills the binding: a submit after the PTE is gone must not arm what the PTE used to cover.
    CHECK(t.map(mm::toUserspace(h), 0x100000, 0, L.length, 0, mm::kVaOpUnmap) == Status::Ok);
    CHECK_EQ(t.sharedWriteBinding(12, 0x7001, 0, ref, 3), false);

    // Re-map and submit again: a new binding, the old seq still refused.
    CHECK(t.map(mm::toUserspace(h), 0x100000, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);
    t.noteSubmitShared(14, 3);
    CHECK_EQ(t.sharedWriteBinding(14, 0x7001, 0, ref, 3), true);

    // Releasing the grant kills every binding over it.
    CHECK(t.releaseShared(mm::toUserspace(h), 14) == Status::Ok);
    CHECK_EQ(t.sharedWriteBinding(14, 0x7001, 0, ref, 3), false);

    sh.release(ref, 50);
    CHECK_EQ(sh.stats().live, 0u);
    t.destroy(); sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- a read-only grant is not a write: it neither binds a ticket nor arms a version ------------------------------
void testReadOnlyGrantCannotArm() {
    phx_os_ctx *os = makeOs();
    FakeMap gpu; gpu.os = os;
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);
    mm::BoTable t;
    CHECK(t.init(os, 0xB, nullptr, nullptr, &gpu, 3, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    FakeSurface surf{0xB001};
    const mm::SurfaceLayout L = bgra64();
    phx_os_mem *mem = allocMem(os, L.length);
    mm::SharedRef ro{};
    uint64_t cookie = 0;
    phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(0xB001, L, mem, mm::ShareRead, 70, &surf, &ro, &cookie, &canon) == Status::Ok);

    mm::BoHandle h{};
    CHECK(t.createShared(ro, canon, L.length, mm::ShareRead, 0xB001, 0, &h) == Status::Ok);
    CHECK(t.map(mm::toUserspace(h), 0x200000, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);
    // The read-only plane is mapped, but a submit over it binds nothing: no write can have happened through it.
    t.noteSubmitShared(21, 3);
    CHECK_EQ(t.sharedWriteBinding(21, 0xB001, 0, ro, 3), false);
    // And the grant itself is not a write grant, so the ARM-side "holds a writable grant" question is false.
    mm::SharedRef held{};
    CHECK_EQ(t.holdsSharedSurface(0xB001, 0, mm::ShareWrite, &held), false);
    CHECK_EQ(t.holdsSharedSurface(0xB001, 0, mm::ShareRead, &held), true);

    // The grant owned the export's reference: releasing it frees the entry, and the exporter's own later release
    // is a stale handle rather than a second free.
    CHECK(t.releaseShared(mm::toUserspace(h), 22) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK(sh.release(ro, 70) == Status::StaleHandle);
    t.destroy(); sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- READY/stateChecked are answered for the held backing generation, not for a matching id ---------------------
void testReadyNeedsTheHeldBacking() {
    phx_os_ctx *os = makeOs();
    FakeRetire retire;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &retire, 100000000ull) == Status::Ok);

    const uint32_t heldA = mm::makeSharedRef(3, 1).raw;
    const uint32_t heldB = mm::makeSharedRef(3, 2).raw;   // same slot, superseded generation
    CHECK(sr.arm(0x9001, 0, 21, 7, heldA, 1, 0) == Status::Ok);

    sched::SurfState st = sched::SurfState::None;
    // the holder of the armed backing reads its own version
    CHECK(sr.stateChecked(0x9001, 0, 21, heldA, &st) == Status::Ok && st == sched::SurfState::Ready);
    // a caller holding the superseded generation is refused even though the id/seq match
    CHECK(sr.stateChecked(0x9001, 0, 21, heldB, &st) == Status::StaleHandle);
    // and a version that does not exist at all is refused too, never defaulted to None/Ok
    CHECK(sr.stateChecked(0x9001, 0, 22, heldA, &st) == Status::StaleHandle);
    // no held ref at all is a bad argument: "any backing" is not a question READY may ask
    CHECK(sr.stateChecked(0x9001, 0, 21, 0, &st) == Status::BadArgument);

    // newest(Ready) + backingOf is the other half of READY's "no seq given" form: it names a version only when
    // its backing is the caller's.
    uint64_t newest = 0;
    uint32_t bound = 0;
    CHECK(sr.newest(0x9001, 0, sched::SurfState::Ready, &newest, &st));
    CHECK_EQ(newest, 21ull);
    CHECK(sr.backingOf(0x9001, 0, newest, &bound));
    CHECK_EQ(bound, heldA);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

// ---- the display pin: reference-held canonical backing, exact layout, exact identity -----------------------------
void testPinHoldsTheCanonicalBacking() {
    phx_os_ctx *os = makeOs();
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);

    FakeSurface surf{0xA001};
    const mm::SurfaceLayout L = bgra64();
    phx_os_mem *mem = allocMem(os, L.length);
    mm::SharedRef ref{};
    uint64_t cookie = 0;
    phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(0xA001, L, mem, mm::ShareRead | mm::ShareWrite, 60, &surf, &ref, &cookie, &canon) ==
          Status::Ok);

    // A pin keeps the entry alive by reference and hands back its AUTHORITATIVE layout (the display builds its
    // page table from this, not from its own descriptor).
    mm::SharedRef pin{};
    mm::SurfaceLayout got{};
    CHECK(sh.pinBacking(0xA001, 0, &surf, &pin, &got) == Status::Ok);
    CHECK_EQ(pin.raw, ref.raw);
    CHECK(mm::layoutEqual(got, L));
    CHECK(sh.backingMem(pin) == canon);
    CHECK_EQ(sh.stats().live, 1u);

    // A different IOSurface object is refused: the pin is by object, so a reissued id cannot pin the old backing.
    FakeSurface impostor{0xA001};
    mm::SharedRef bad{};
    CHECK(sh.pinBacking(0xA001, 0, &impostor, &bad, nullptr) == Status::StaleHandle);
    CHECK(!bad.valid());
    // A plane that is not shared is refused.
    CHECK(sh.pinBacking(0xA001, 1, &surf, &bad, nullptr) == Status::StaleHandle);

    // The pin is a real reference: the exporter releasing its grant does not free the backing under the display.
    CHECK(sh.release(ref, 60) == Status::Ok);
    CHECK_EQ(sh.stats().live, 1u);
    CHECK(sh.backingMem(pin) == canon);
    // The pin's own release is the last one and frees it exactly once.
    CHECK(sh.release(pin, 61) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().freed, 1u);
    // A stale pin resolves to nothing; it never aliases the next entry to reuse the slot.
    CHECK(sh.backingMem(pin) == nullptr);

    // A re-export of the same id makes a NEW entry; the old pin still resolves to nothing and the new pin does not
    // match the old backing generation.
    phx_os_mem *mem2 = allocMem(os, L.length);
    mm::SharedRef ref2{}; uint64_t c2 = 0; phx_os_mem *canon2 = nullptr;
    CHECK(sh.exportBacking(0xA001, L, mem2, mm::ShareRead, 62, &surf, &ref2, &c2, &canon2) == Status::Ok);
    mm::SharedRef pin2{};
    CHECK(sh.pinBacking(0xA001, 0, &surf, &pin2, nullptr) == Status::Ok);
    CHECK_EQ(pin2.raw, ref2.raw);
    CHECK(pin2.raw != pin.raw);
    CHECK(sh.backingMem(pin) == nullptr);
    CHECK(sh.backingMem(pin2) == canon2);
    CHECK(sh.release(pin2, 63) == Status::Ok);
    CHECK(sh.release(ref2, 63) == Status::Ok);

    sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- two grants over the SAME canonical pages: only the grant that was MAPPED at submit time binds ------------
// The exporter's grant and an importer's grant are two Bo objects holding two references to ONE canonical backing
// (identical pages, same entry reference). A submit binds only while a writable grant is actually mapped in the
// submitting VMID; a live but unmapped twin over the same pages does not keep the binding alive.
void testSamePagesTwoBackings() {
    phx_os_ctx *os = makeOs();
    FakeMap gpu; gpu.os = os;
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);
    mm::BoTable t;
    CHECK(t.init(os, 0xC, nullptr, nullptr, &gpu, 3, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    const uint32_t sid = 0xD001;
    FakeSurface surf{sid};
    const mm::SurfaceLayout L = bgra64();
    phx_os_mem *mem = allocMem(os, L.length);
    mm::SharedRef exp{};
    uint64_t cookie = 0;
    phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(sid, L, mem, mm::ShareRead | mm::ShareWrite, 80, &surf, &exp, &cookie, &canon) ==
          Status::Ok);
    mm::SharedRef imp{};
    phx_os_mem *impMem = nullptr;
    mm::SurfaceLayout impLayout{};
    CHECK(sh.importBacking(cookie, sid, 0, mm::ShareRead | mm::ShareWrite, 81, &surf, &imp, &impMem, &impLayout) ==
          Status::Ok);
    CHECK_EQ(imp.raw, exp.raw);   // one entry, two references
    CHECK(impMem == canon);       // the importer's twin grant is over the SAME pages
    CHECK_EQ(sh.stats().refs, 2u);

    mm::BoHandle he{};
    CHECK(t.createShared(exp, canon, L.length, mm::ShareRead | mm::ShareWrite, sid, 0, &he) == Status::Ok);
    mm::BoHandle hi{};
    CHECK(t.createShared(imp, impMem, L.length, mm::ShareRead | mm::ShareWrite, sid, 0, &hi) == Status::Ok);

    // Neither grant is mapped yet: a submit binds nothing.
    t.noteSubmitShared(41, 3);
    CHECK_EQ(t.sharedWriteBinding(41, sid, 0, exp, 3), false);

    // Map ONLY the exporter's Bo. It binds.
    CHECK(t.map(mm::toUserspace(he), 0x300000, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);
    t.noteSubmitShared(42, 3);
    CHECK_EQ(t.sharedWriteBinding(42, sid, 0, exp, 3), true);

    // Hand the mapping to the importer's twin: the old submit does not carry over, the new one binds.
    CHECK(t.map(mm::toUserspace(he), 0x300000, 0, L.length, 0, mm::kVaOpUnmap) == Status::Ok);
    CHECK(t.map(mm::toUserspace(hi), 0x300000, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);
    t.noteSubmitShared(43, 3);
    CHECK_EQ(t.sharedWriteBinding(42, sid, 0, exp, 3), false);
    CHECK_EQ(t.sharedWriteBinding(43, sid, 0, exp, 3), true);

    // Release the MAPPED grant: the binding dies even though the other grant over the same pages is still live.
    CHECK(t.releaseShared(mm::toUserspace(hi), 44) == Status::Ok);
    CHECK_EQ(t.sharedWriteBinding(43, sid, 0, exp, 3), false);
    CHECK(t.releaseShared(mm::toUserspace(he), 45) == Status::Ok);
    // Both Bo releases consumed the two references; the two registry references are now stale.
    CHECK(sh.release(exp, 80) == Status::StaleHandle);
    CHECK(sh.release(imp, 81) == Status::StaleHandle);
    CHECK_EQ(sh.stats().live, 0u);
    t.destroy(); sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- publication is ordered and one-shot: a completed version cannot be published again ------------------------
// ARM binds the exact ticket; COMPOSITE consumes exactly that Ready version once, only for its own producer, and
// only in sequence order. After a newer composite or a present, the stale version stays refused.
void testPostCompletionPublication() {
    phx_os_ctx *os = makeOs();
    FakeRetire retire;
    retire.retired = 1000;   // both tickets below already finished
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &retire, 100000000ull) == Status::Ok);

    const uint32_t sid = 0x9101;
    const uint32_t heldA = mm::makeSharedRef(5, 1).raw;
    const uint32_t heldB = mm::makeSharedRef(5, 2).raw;   // superseded generation of the same slot

    // Bad bindings are refused before a version exists: wrong ticket generation, no backing, no producer.
    CHECK(sr.arm(sid, 0, 51, 7, heldA, 2, 0) == Status::StaleHandle);
    CHECK(sr.arm(sid, 0, 51, 7, 0, 1, 0) == Status::BadArgument);
    CHECK(sr.arm(sid, 0, 51, 0, heldA, 1, 0) == Status::BadArgument);

    CHECK(sr.arm(sid, 0, 51, 7, heldA, 1, 0) == Status::Ok);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateChecked(sid, 0, 51, heldA, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.stateChecked(sid, 0, 51, heldB, &st) == Status::StaleHandle);   // wrong backing generation

    // Only the producing connection may consume it.
    CHECK(sr.composited(sid, 0, 51, 8, 0) == Status::BadArgument);
    CHECK(sr.composited(sid, 0, 51, 7, 0) == Status::Ok);
    st = sched::SurfState::None;
    CHECK(sr.stateChecked(sid, 0, 51, heldA, &st) == Status::Ok && st == sched::SurfState::Composited);
    // Post-completion republication is refused, not idempotent.
    CHECK(sr.composited(sid, 0, 51, 7, 0) == Status::NotReady);

    // A newer version may publish, but not one older than the newest composite.
    CHECK(sr.arm(sid, 0, 52, 7, heldA, 1, 0) == Status::Ok);
    CHECK(sr.composited(sid, 0, 51, 7, 0) == Status::NotReady);
    CHECK(sr.composited(sid, 0, 52, 7, 0) == Status::Ok);

    // Presented needs real latch evidence and only follows the newest composite.
    CHECK(sr.presentLatched(sid, 0, 51, 1, 1, 0) == Status::BadArgument);   // not the newest composite
    CHECK(sr.presentLatched(sid, 0, 52, 1, 0, 0) == Status::BadArgument);   // a VBL arrival is not a latch token
    CHECK(sr.presentLatched(sid, 0, 52, 1, 0xACE1, 0) == Status::Ok);
    st = sched::SurfState::None;
    CHECK(sr.stateChecked(sid, 0, 52, heldA, &st) == Status::Ok && st == sched::SurfState::Presented);
    // Nothing may re-publish a Presented version.
    CHECK(sr.composited(sid, 0, 52, 7, 0) == Status::NotReady);
    // The present recycled the older frame; only the Presented record is left, and only it may be retired.
    CHECK(sr.retire(sid, 0, 51) == Status::StaleHandle);
    CHECK(sr.retire(sid, 0, 52) == Status::Ok);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

} // namespace

int main() {
    testArmNeedsTheBinding();
    testReadyNeedsTheHeldBacking();
    testPinHoldsTheCanonicalBacking();
    testReadOnlyGrantCannotArm();
    testSamePagesTwoBackings();
    testPostCompletionPublication();
    return 0;
}
