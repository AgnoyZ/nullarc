// SPDX-License-Identifier: MIT
// test_surface_share.cpp — Phase A (cross-process surface backing) offline regression, ASan + UBSan.
//
// Models the two-process case with two BoTables (two clients, two owner ids, two GPUVM contexts) over ONE
// device-wide SurfaceShare and one fake GPU mapper. The claims pinned here:
//   * the layout contract is exact (plane/offset/length/format/pitch/dims, no overflow);
//   * two clients that present the same authorized key map the SAME phx_os_mem and the SAME physical page;
//   * a frame written once is visible to both, and neither path copies (pointer identity is asserted);
//   * the exporter's early exit does not free a backing another client still holds;
//   * the last reference (client, DCN/scanout, or both) frees it exactly once — no leak, no double free;
//   * duplicate/stale refs, stolen/tampered/stale cookies, wrong plane/permission and a different layout are
//     refused; a device epoch change revokes without yanking a holder;
//   * the tables are bounded (refs per backing, entries per device) and fail closed.
// The IOSurface authorization itself is a shell responsibility (IOSurfaceRoot lookup under the calling task) and
// is not faked as granted here: these tests exercise the registry that runs *after* that decision.
#include "os_sim_harness.h"

#include "phx_mm.h"
#include "mm/surface_share.h"

using namespace phx;
using namespace phx::test;

namespace {

struct FakeMap : mm::GpuMapper {
    phx_os_ctx *os = nullptr;
    bool ready = true;
    uint64_t retired = 0;
    struct Rec { uint32_t vmid; uint64_t va, off, size; phx_os_mem *mem; uint64_t phys; bool writable; bool shared; };
    Rec recs[128];
    uint32_t n = 0;
    uint32_t unmapped = 0;

    bool gpuReady() const override { return ready; }
    uint64_t gpuRetired() const override { return retired; }
    bool gpuBusy(uint64_t seq) const override { return ready && seq != 0 && retired < seq; }
    bool mapSys(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size) override {
        struct phx_os_mem_info info{};
        if (!m || phx_os_mem_info(os, m, off, &info) != 0) return false;
        if (n < 128) recs[n++] = Rec{vmid, va, off, size, m, info.phys, true, false};
        return true;
    }
    bool mapShared(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size,
                   bool writable) override {
        struct phx_os_mem_info info{};
        if (!m || phx_os_mem_info(os, m, off, &info) != 0) return false;
        if (n < 128) recs[n++] = Rec{vmid, va, off, size, m, info.phys, writable, true};
        return true;
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override { return false; }
    bool unmap(uint32_t, uint64_t, uint64_t) override { unmapped++; return true; }
    const Rec *at(uint64_t va) const {
        for (uint32_t i = 0; i < n; i++)
            if (recs[i].va == va) return &recs[i];
        return nullptr;
    }
};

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

// Deterministic entropy seam: the registry only requires a source that fills the buffer (and rejects an all-zero
// draw). A xorshift stream is enough to prove that two "boots" with identical geometry mint unrelated cookies;
// the fail-closed cases are covered by test_v2_security.cpp.
static uint64_t g_entropyState = 0x9E3779B97F4A7C15ull;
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

// 64x64 BGRA8, pitch 256 = 64*4, 4 pages.
mm::SurfaceLayout bgra64(uint32_t plane = 0) {
    mm::SurfaceLayout l{};
    l.format = static_cast<uint32_t>(mm::PixelFormat::Bgra8);
    l.width = 64; l.height = 64; l.pitch = 256;
    l.offset = 0; l.length = 16384; l.plane = plane;
    return l;
}

phx_os_mem *allocMem(phx_os_ctx *os, uint64_t bytes) {
    phx_os_mem *m = nullptr;
    CHECK(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, bytes, 4096, &m) == 0);
    CHECK(m);
    return m;
}

// The shell gives the registry the IOSurface object it resolved, one retained reference per operation. Here the
// "object" is a stable address and the callback counts how many references the registry gave back.
struct FakeSurface { uint32_t id; };
struct IdentityUser { uint32_t released = 0; };
void releaseIdentity(void *user, void *identity) {
    (void)identity;
    static_cast<IdentityUser *>(user)->released++;
}

void checkSimClean(phx_os_ctx *os) {
    uint32_t objs = 0; uint64_t bytes = 0;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
}

// ---- pure layout contract ------------------------------------------------------------------------------------
void testLayout() {
    CHECK(mm::validateLayout(bgra64()) == mm::LayoutError::None);

    mm::SurfaceLayout l = bgra64(16);
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadPlane);

    l = bgra64(); l.format = 99;
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadFormat);

    l = bgra64(); l.width = 0;
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadDims);
    l = bgra64(); l.height = 20000;
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadDims);

    l = bgra64(); l.pitch = 200;              // < 64*4
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadPitch);
    l = bgra64(); l.pitch = 250;              // not 64-aligned
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadPitch);

    l = bgra64(); l.offset = 512;             // not page aligned
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadOffset);

    l = bgra64(); l.length = 16000;           // < pitch*height, not page aligned
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadLength);
    l = bgra64(); l.length = 8192;            // page aligned but < 4 rows worth
    CHECK(mm::validateLayout(l) == mm::LayoutError::BadLength);

    l = bgra64(); l.offset = (4ull << 30) - 4096; l.length = 16384;
    CHECK(mm::validateLayout(l) == mm::LayoutError::Overflow);

    // equality is exact on every field
    mm::SurfaceLayout a = bgra64(), b = bgra64();
    CHECK(mm::layoutEqual(a, b));
    b.pitch = 512;
    CHECK(!mm::layoutEqual(a, b));
    b = bgra64(); b.plane = 1;
    CHECK(!mm::layoutEqual(a, b));
}

// ---- export / import / join / permissions --------------------------------------------------------------------
void testExportImport() {
    phx_os_ctx *os = makeOs();
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);

    FakeSurface surf{0x1111};
    const uint64_t len = bgra64().length;
    phx_os_mem *mem = allocMem(os, len);
    mm::SharedRef r1{};
    uint64_t c1 = 0;
    phx_os_mem *canon1 = nullptr;
    CHECK(sh.exportBacking(0x1111, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 100, &surf, &r1, &c1,
                           &canon1) == Status::Ok);
    CHECK(r1.valid());
    CHECK(canon1 == mem);          // the new entry's own backing is the canonical one
    CHECK(sh.cookieValid(c1, nullptr, nullptr));

    // A second export (a second client's own lookup of the same IOSurface) joins. The registry hands back the
    // FIRST export's backing -- the one it holds -- and releases both redundant objects the join made obsolete.
    // The real EXPORT path must hand `canon2` to createShared; handing `mem2` would be a use-after-free.
    phx_os_mem *mem2 = allocMem(os, len);
    mm::SharedRef r2{};
    uint64_t c2 = 0;
    phx_os_mem *canon2 = nullptr;
    CHECK(sh.exportBacking(0x1111, bgra64(), mem2, mm::ShareRead | mm::ShareWrite, 101, &surf, &r2, &c2,
                           &canon2) == Status::Ok);
    CHECK_EQ(r2.raw, r1.raw);
    CHECK_EQ(c2, c1);
    CHECK(canon2 == mem);          // NOT mem2: the join's duplicate died inside the registry
    CHECK_EQ(sh.stats().live, 1u);
    CHECK_EQ(ids.released, 1u);    // the join's redundant surface reference was given back
    // the canonical object is still alive and resolvable (the duplicate was the one freed)
    struct phx_os_mem_info ci{};
    CHECK(phx_os_mem_info(os, canon2, 0, &ci) == 0);

    // a different layout on the same key is refused (the first exporter's geometry is authoritative)
    phx_os_mem *mem3 = allocMem(os, len);
    mm::SurfaceLayout other = bgra64(); other.pitch = 512; other.length = 32768;
    mm::SharedRef bad{}; uint64_t badCookie = 0; phx_os_mem *badCanon = nullptr;
    CHECK(sh.exportBacking(0x1111, other, mem3, mm::ShareRead, 102, &surf, &bad, &badCookie, &badCanon) ==
          Status::BadArgument);
    phx_os_mem_free(os, mem3);   // the caller keeps it on failure
    CHECK(sh.stats().refusedLayout >= 1);

    // the same id resolving to a DIFFERENT IOSurface object never joins the old entry
    FakeSurface impostor{0x1111};
    phx_os_mem *mem5 = allocMem(os, len);
    mm::SharedRef r5{}; uint64_t c5 = 0; phx_os_mem *canon5 = nullptr;
    CHECK(sh.exportBacking(0x1111, bgra64(), mem5, mm::ShareRead, 102, &impostor, &r5, &c5, &canon5) ==
          Status::BadArgument);
    phx_os_mem_free(os, mem5);
    CHECK(sh.stats().refusedIdentity >= 1);

    // permissions: a read-only grant refuses a write importer
    FakeSurface surf2{0x2222};
    phx_os_mem *mem4 = allocMem(os, len);
    mm::SharedRef r4{}; uint64_t c4 = 0; phx_os_mem *canon4 = nullptr;
    CHECK(sh.exportBacking(0x2222, bgra64(), mem4, mm::ShareRead, 103, &surf2, &r4, &c4, &canon4) == Status::Ok);
    mm::SharedRef ir{}; phx_os_mem *im = nullptr; mm::SurfaceLayout il{};
    CHECK(sh.importBacking(c4, 0x2222, 0, mm::ShareRead | mm::ShareWrite, 104, &surf2, &ir, &im, &il) ==
          Status::BadArgument);
    CHECK(sh.stats().refusedPerm >= 1);

    // wrong key via a valid cookie
    CHECK(sh.importBacking(c4, 0x3333, 0, mm::ShareRead, 104, &surf2, &ir, &im, &il) == Status::BadArgument);
    CHECK(sh.importBacking(c4, 0x2222, 1, mm::ShareRead, 104, &surf2, &ir, &im, &il) == Status::BadArgument);
    // a different object for the right key is refused
    CHECK(sh.importBacking(c4, 0x2222, 0, mm::ShareRead, 104, &impostor, &ir, &im, &il) == Status::BadArgument);
    CHECK(sh.stats().refusedIdentity >= 2);

    // tampered cookie
    CHECK(sh.importBacking(c4 ^ 1u, 0x2222, 0, mm::ShareRead, 104, &surf2, &ir, &im, &il) == Status::StaleHandle);

    // a valid import returns the SAME backing and layout
    CHECK(sh.importBacking(c4, 0x2222, 0, mm::ShareRead, 104, &surf2, &ir, &im, &il) == Status::Ok);
    CHECK(im == mem4);
    CHECK(mm::layoutEqual(il, bgra64()));

    // release every reference; each backing is freed exactly once at the end
    CHECK(sh.release(r1, 100) == Status::Ok);
    CHECK(sh.release(r2, 101) == Status::Ok);
    CHECK(sh.release(ir, 104) == Status::Ok);
    CHECK(sh.release(r4, 103) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().freed, 2u);
    CHECK_EQ(ids.released, 3u);    // join + both entries
    // a stale reference is refused, never double-freed
    CHECK(sh.release(r1, 100) == Status::StaleHandle);

    sh.destroy();
    phx_os_ctx_destroy(os);
}

// ---- two clients, one backing, one frame ---------------------------------------------------------------------
void testTwoClients() {
    phx_os_ctx *os = makeOs();
    FakeMap gpu; gpu.os = os;
    mm::SurfaceShare sh;
    IdentityUser ids;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);

    mm::BoTable a, b;
    CHECK(a.init(os, 0xA, nullptr, nullptr, &gpu, 1, mm::Budgets{}, nullptr, &sh) == Status::Ok);
    CHECK(b.init(os, 0xB, nullptr, nullptr, &gpu, 2, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    const mm::SurfaceLayout L = bgra64();
    FakeSurface surf{0x4242};
    phx_os_mem *mem = allocMem(os, L.length);
    struct phx_os_mem_info mi{};
    CHECK(phx_os_mem_info(os, mem, 0, &mi) == 0);
    uint8_t *kva = static_cast<uint8_t *>(mi.kva);
    CHECK(kva);

    // producer
    mm::SharedRef ra{}; uint64_t cookie = 0; phx_os_mem *canonA = nullptr;
    CHECK(sh.exportBacking(0x4242, L, mem, mm::ShareRead | mm::ShareWrite, 200, &surf, &ra, &cookie, &canonA) ==
          Status::Ok);
    CHECK(canonA == mem);
    mm::BoHandle ha{};
    CHECK(a.createShared(ra, canonA, L.length, mm::ShareRead | mm::ShareWrite, 0x4242, 0, &ha) == Status::Ok);
    CHECK_EQ(a.stats().sharedBos, 1u);
    const uint64_t vaA = 0x100000;
    CHECK(a.map(mm::toUserspace(ha), vaA, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);

    // consumer imports and maps into its own context at a different VA
    mm::SharedRef rb{}; phx_os_mem *memB = nullptr; mm::SurfaceLayout lb{};
    CHECK(sh.importBacking(cookie, 0x4242, 0, mm::ShareRead, 300, &surf, &rb, &memB, &lb) == Status::Ok);
    CHECK(memB == mem);
    mm::BoHandle hb{};
    CHECK(b.createShared(rb, memB, lb.length, mm::ShareRead, 0x4242, 0, &hb) == Status::Ok);
    const uint64_t vaB = 0x900000;
    CHECK(b.map(mm::toUserspace(hb), vaB, 0, lb.length, 0, mm::kVaOpMap) == Status::Ok);

    // same object, same physical page, each in its own VMID; the read-only importer's PTE is read-only, the
    // producer's is writable, and neither is executable
    const FakeMap::Rec *ra_rec = gpu.at(vaA);
    const FakeMap::Rec *rb_rec = gpu.at(vaB);
    CHECK(ra_rec && rb_rec);
    CHECK(ra_rec->mem == mem);
    CHECK(rb_rec->mem == mem);
    CHECK_EQ(ra_rec->phys, rb_rec->phys);
    CHECK_EQ(ra_rec->vmid, 1u);
    CHECK_EQ(rb_rec->vmid, 2u);
    CHECK(ra_rec->shared && rb_rec->shared);
    CHECK(ra_rec->writable);
    CHECK(!rb_rec->writable);

    // a shared plane is data: an executable mapping is refused, and so is the ordinary BOFREE path
    CHECK(b.map(mm::toUserspace(hb), 0xA00000, 0, lb.length, mm::kVmPageExecutable, mm::kVaOpMap) ==
          Status::Unsupported);
    CHECK(b.free(mm::toUserspace(hb), 0) == Status::Unsupported);
    CHECK_EQ(b.stats().sharedBos, 1u);

    // the selector-23 release path is the one that may drop it
    CHECK_EQ(a.holdsSharedSurface(0x4242, 0, mm::ShareRead, nullptr), true);
    CHECK_EQ(b.holdsSharedSurface(0x4242, 0, mm::ShareRead, nullptr), true);
    CHECK_EQ(b.holdsSharedSurface(0x4242, 0, mm::ShareWrite, nullptr), false);
    CHECK_EQ(a.holdsSharedSurface(0x4243, 0, mm::ShareRead, nullptr), false);

    // one frame written once is visible to both mappings (no copy: both resolve the same object/page)
    for (uint32_t i = 0; i < 64; i++) kva[i] = static_cast<uint8_t>(i * 3 + 1);
    CHECK_EQ(kva[0], static_cast<uint8_t>(1));
    CHECK_EQ(kva[63], static_cast<uint8_t>(63 * 3 + 1));
    struct phx_os_mem_info ib{};
    CHECK(phx_os_mem_info(os, rb_rec->mem, rb_rec->off, &ib) == 0);
    CHECK_EQ(ib.phys, ra_rec->phys);

    // the producer exits first: its Bo's release (closeAll) must not free what B still maps
    a.closeAll();
    CHECK_EQ(a.stats().liveBos, 0u);
    CHECK_EQ(sh.stats().live, 1u);         // B still holds one reference
    CHECK_EQ(kva[10], static_cast<uint8_t>(31));   // still readable: backing alive
    CHECK(b.stats().sharedBos == 1u);

    // ... and the last client's release frees it exactly once
    b.closeAll();
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().freed, 1u);

    a.destroy(); b.destroy(); sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- a DCN/scanout reference keeps the backing after both clients let go -------------------------------------
void testScanoutRef() {
    phx_os_ctx *os = makeOs();
    FakeMap gpu; gpu.os = os;
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull, nullptr, nullptr, testEntropy, nullptr) == Status::Ok);
    mm::BoTable a;
    CHECK(a.init(os, 0xA, nullptr, nullptr, &gpu, 1, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    FakeSurface surf{0x5151};
    phx_os_mem *mem = allocMem(os, bgra64().length);
    mm::SharedRef ra{}; uint64_t cookie = 0; phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(0x5151, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &surf, &ra, &cookie,
                           &canon) == Status::Ok);
    mm::BoHandle h{};
    CHECK(a.createShared(ra, canon, bgra64().length, mm::ShareRead | mm::ShareWrite, 0x5151, 0, &h) ==
          Status::Ok);

    // the display path takes its own reference (the analogue of nvKms holding the memory)
    mm::SharedRef scan{}; phx_os_mem *sm = nullptr; mm::SurfaceLayout sl{};
    CHECK(sh.importBacking(cookie, 0x5151, 0, mm::ShareRead, 2, &surf, &scan, &sm, &sl) == Status::Ok);

    a.closeAll();                       // both clients gone, DCN still scanning out
    CHECK_EQ(sh.stats().live, 1u);
    mm::ShareState st = mm::ShareState::Empty;
    CHECK(sh.lookup(0x5151, 0, &surf, nullptr, nullptr, nullptr, &st) == true);
    CHECK(st == mm::ShareState::Live);
    CHECK(sh.lookup(0x5151, 0, nullptr, nullptr, nullptr, nullptr, nullptr) == true);
    CHECK(sh.release(scan, 2) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);

    a.destroy(); sh.destroy(); checkSimClean(os); phx_os_ctx_destroy(os);
}

// ---- epoch change (reset / S4): old cookies and refs are stale for new work, holders drain ----------------
void testInvalidate() {
    phx_os_ctx *os = makeOs();
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull, nullptr, nullptr, testEntropy, nullptr) == Status::Ok);
    FakeSurface surf{0x6060};
    phx_os_mem *mem = allocMem(os, bgra64().length);
    mm::SharedRef r{}; uint64_t cookie = 0; phx_os_mem *canon = nullptr;
    CHECK(sh.exportBacking(0x6060, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &surf, &r, &cookie,
                           &canon) == Status::Ok);
    CHECK(sh.cookieValid(cookie, nullptr, nullptr));

    const uint64_t nextEpoch = sh.epoch() + 1;
    CHECK(sh.invalidate(nextEpoch) == Status::Ok);
    CHECK(!sh.cookieValid(cookie, nullptr, nullptr));   // old cookie no longer parses
    mm::SharedRef ir{}; phx_os_mem *im = nullptr; mm::SurfaceLayout il{};
    CHECK(sh.importBacking(cookie, 0x6060, 0, mm::ShareRead, 2, &surf, &ir, &im, &il) == Status::StaleHandle);

    mm::SharedRef lr{}; mm::SurfaceLayout lo{}; mm::ShareState st = mm::ShareState::Empty;
    CHECK(!sh.lookup(0x6060, 0, &surf, &lr, &lo, nullptr, &st));
    CHECK(st == mm::ShareState::Revoked);
    // the same id resolved to a new object is not the revoked entry
    FakeSurface surfNew{0x6060};
    CHECK(!sh.lookup(0x6060, 0, &surfNew, &lr, &lo, nullptr, &st));
    CHECK(st == mm::ShareState::Empty);

    // a new export after the epoch change works in a fresh slot; the old holder can still release
    phx_os_mem *mem2 = allocMem(os, bgra64().length);
    mm::SharedRef r2{}; uint64_t c2 = 0; phx_os_mem *canon2 = nullptr;
    CHECK(sh.exportBacking(0x6060, bgra64(), mem2, mm::ShareRead, 3, &surfNew, &r2, &c2, &canon2) == Status::Ok);
    CHECK(c2 != cookie);
    CHECK(sh.release(r, 1) == Status::Ok);
    CHECK_EQ(sh.stats().revoked, 0u);
    CHECK_EQ(sh.stats().live, 1u);
    CHECK(sh.release(r2, 3) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);

    // non-monotonic epoch is refused
    CHECK(sh.invalidate(nextEpoch) == Status::BadArgument);

    sh.destroy(); checkSimClean(os); phx_os_ctx_destroy(os);
}

// ---- bounded tables ------------------------------------------------------------------------------------------
void testBounds() {
    phx_os_ctx *os = makeOs();
    {
        mm::SurfaceShare sh;
        CHECK(sh.init(os, nullptr, 0x19001002ull, nullptr, nullptr, testEntropy, nullptr) == Status::Ok);
        FakeSurface surf{0x7000};
        phx_os_mem *mem = allocMem(os, bgra64().length);
        mm::SharedRef first{}; uint64_t cookie = 0; phx_os_mem *canon = nullptr;
        CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &surf, &first, &cookie,
                               &canon) == Status::Ok);
        // the same backing can be joined up to kShareMaxRefs; the next join is refused, not evicted
        mm::SharedRef refs[mm::kShareMaxRefs];
        uint32_t got = 1;
        refs[0] = first;
        for (uint32_t i = 1; i < mm::kShareMaxRefs; i++) {
            mm::SharedRef r{}; uint64_t c = 0; phx_os_mem *cn = nullptr;
            CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead, 1, &surf, &r, &c, &cn) == Status::Ok);
            CHECK_EQ(r.raw, first.raw);
            CHECK(cn == mem);
            refs[got++] = r;
        }
        mm::SharedRef extra{}; uint64_t ce = 0; phx_os_mem *cx = nullptr;
        uint32_t lim = 0, limUsed = 0;
        CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead, 1, &surf, &extra, &ce, &cx, &lim, &limUsed) ==
              Status::NoResources);
        CHECK_EQ(lim, 2u);                          // the target backing's reference bound
        CHECK_EQ(limUsed, mm::kShareMaxRefs);       // its occupancy, not a global ref total
        for (uint32_t i = 0; i < got; i++) CHECK(sh.release(refs[i], 1) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        sh.destroy();
    }
    {
        // entries per device: 64 distinct planes, the 65th is refused
        mm::SurfaceShare sh;
        CHECK(sh.init(os, nullptr, 0x19001002ull, nullptr, nullptr, testEntropy, nullptr) == Status::Ok);
        phx_os_mem *mems[mm::kShareMaxEntries + 1];
        mm::SharedRef refs[mm::kShareMaxEntries + 1];
        FakeSurface surfs[mm::kShareMaxEntries + 1];
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) {
            mems[i] = allocMem(os, bgra64().length);
            surfs[i].id = 0x8000 + i;
            uint64_t c = 0; phx_os_mem *cn = nullptr;
            CHECK(sh.exportBacking(0x8000 + i, bgra64(), mems[i], mm::ShareRead, 1, &surfs[i], &refs[i], &c, &cn) ==
                  Status::Ok);
        }
        mems[mm::kShareMaxEntries] = allocMem(os, bgra64().length);
        surfs[mm::kShareMaxEntries].id = 0x8999;
        mm::SharedRef over{}; uint64_t co = 0; phx_os_mem *cx = nullptr;
        uint32_t lim = 0, limUsed = 0;
        CHECK(sh.exportBacking(0x8999, bgra64(), mems[mm::kShareMaxEntries], mm::ShareRead, 1,
                               &surfs[mm::kShareMaxEntries], &over, &co, &cx, &lim, &limUsed) ==
              Status::NoResources);
        CHECK_EQ(lim, 1u);                          // the share-entry table bound
        CHECK_EQ(limUsed, mm::kShareMaxEntries);    // its occupancy
        phx_os_mem_free(os, mems[mm::kShareMaxEntries]);
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) CHECK(sh.release(refs[i], 1) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        sh.destroy();
    }
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- an entry-table refusal reports live vs revoked, so a full table is attributable --------------------------
// usedCount_ includes entries a generation change revoked while a holder still references them. The refusal must
// therefore report how many of the 64 are LIVE: a table that is full of live backings and one that is full of
// stale references look identical in `used` alone, and only the second is evidence of a release that is missing.
void testEntryRefusalLiveVsRevoked() {
    phx_os_ctx *os = makeOs();
    {
        mm::SurfaceShare sh;
        CHECK(sh.init(os, nullptr, 0x19001003ull, nullptr, nullptr, testEntropy, nullptr) == Status::Ok);
        phx_os_mem *mems[mm::kShareMaxEntries + 1];
        mm::SharedRef refs[mm::kShareMaxEntries + 1];
        FakeSurface surfs[mm::kShareMaxEntries + 1];
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) {
            mems[i] = allocMem(os, bgra64().length);
            surfs[i].id = 0x9000 + i;
            uint64_t c = 0; phx_os_mem *cn = nullptr;
            CHECK(sh.exportBacking(0x9000 + i, bgra64(), mems[i], mm::ShareRead, 1, &surfs[i], &refs[i], &c, &cn) ==
                  Status::Ok);
        }
        uint32_t lim = 0, limUsed = 0, live = 0xFFFFu;
        mems[mm::kShareMaxEntries] = allocMem(os, bgra64().length);
        surfs[mm::kShareMaxEntries].id = 0x9FFF;
        mm::SharedRef over{}; uint64_t co = 0; phx_os_mem *cx = nullptr;
        CHECK(sh.exportBacking(0x9FFF, bgra64(), mems[mm::kShareMaxEntries], mm::ShareRead, 1,
                               &surfs[mm::kShareMaxEntries], &over, &co, &cx, &lim, &limUsed, &live) ==
              Status::NoResources);
        CHECK_EQ(lim, 1u);
        CHECK_EQ(limUsed, mm::kShareMaxEntries);   // all 64 entry slots are used
        CHECK_EQ(live, mm::kShareMaxEntries);      // and all of them are live backings: a legitimately full table

        // A device generation change revokes every entry but frees none: used stays 64, live drops to 0. The same
        // refusal now reports the stale-reference backlog (used - live = 64), which is the missing-release signal.
        CHECK(sh.invalidate(2) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        CHECK_EQ(sh.stats().revoked, mm::kShareMaxEntries);
        lim = limUsed = 0; live = 0xFFFFu;
        over = mm::SharedRef{}; co = 0; cx = nullptr;
        CHECK(sh.exportBacking(0x9FFF, bgra64(), mems[mm::kShareMaxEntries], mm::ShareRead, 1,
                               &surfs[mm::kShareMaxEntries], &over, &co, &cx, &lim, &limUsed, &live) ==
              Status::NoResources);
        CHECK_EQ(lim, 1u);
        CHECK_EQ(limUsed, mm::kShareMaxEntries);
        CHECK_EQ(live, 0u);                        // every used entry is revoked and still held

        phx_os_mem_free(os, mems[mm::kShareMaxEntries]);
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) CHECK(sh.release(refs[i], 1) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        CHECK_EQ(sh.stats().revoked, 0u);

        // Mixed table: 32 live backings exported, then revoked by a generation change; 16 of those stale
        // references are released, and 48 fresh exports fill the table. used == 64, live == 48, stale == 16.
        const uint32_t kLive = 32, kDropped = 16, kFresh = mm::kShareMaxEntries - (kLive - kDropped);
        phx_os_mem *lm[kLive];
        FakeSurface ls[kLive];
        mm::SharedRef lr[kLive];
        for (uint32_t i = 0; i < kLive; i++) {
            lm[i] = allocMem(os, bgra64().length);
            ls[i].id = 0xA100u + i;
            uint64_t c = 0; phx_os_mem *cn = nullptr;
            CHECK(sh.exportBacking(0xA100u + i, bgra64(), lm[i], mm::ShareRead, 1, &ls[i], &lr[i], &c, &cn) ==
                  Status::Ok);
        }
        CHECK(sh.invalidate(3) == Status::Ok);
        for (uint32_t i = 0; i < kDropped; i++) CHECK(sh.release(lr[i], 1) == Status::Ok);
        for (uint32_t i = 0; i < kFresh; i++) {
            phx_os_mem *m = allocMem(os, bgra64().length);
            FakeSurface s{0xC000u + i};
            mm::SharedRef r{}; uint64_t c = 0; phx_os_mem *cn = nullptr;
            CHECK(sh.exportBacking(0xC000u + i, bgra64(), m, mm::ShareRead, 1, &s, &r, &c, &cn) == Status::Ok);
        }
        lim = limUsed = 0; live = 0xFFFFu;
        mm::SharedRef over2{}; uint64_t co2 = 0; phx_os_mem *cx2 = nullptr;
        FakeSurface sOver{0xCFFF};
        phx_os_mem *mOver = allocMem(os, bgra64().length);
        CHECK(sh.exportBacking(0xCFFF, bgra64(), mOver, mm::ShareRead, 1, &sOver, &over2, &co2, &cx2,
                               &lim, &limUsed, &live) == Status::NoResources);
        CHECK_EQ(lim, 1u);
        CHECK_EQ(limUsed, mm::kShareMaxEntries);
        CHECK_EQ(live, mm::kShareMaxEntries - (kLive - kDropped));   // 48 live, 16 revoked-but-held
        phx_os_mem_free(os, mOver);

        for (uint32_t i = kDropped; i < kLive; i++) CHECK(sh.release(lr[i], 1) == Status::Ok);
        sh.destroy();
    }
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

// ---- service stop with a holder that did not drain: destroy frees every backing and identity -------------------
void testDestroyDrains() {
    phx_os_ctx *os = makeOs();
    IdentityUser ids;
    {
        mm::SurfaceShare sh;
        CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);
        FakeSurface s1{0x9001}, s2{0x9002};
        phx_os_mem *m1 = allocMem(os, bgra64().length);
        phx_os_mem *m2 = allocMem(os, bgra64().length);
        mm::SharedRef r1{}, r2{}; uint64_t c1 = 0, c2 = 0; phx_os_mem *cn = nullptr;
        CHECK(sh.exportBacking(0x9001, bgra64(), m1, mm::ShareRead, 1, &s1, &r1, &c1, &cn) == Status::Ok);
        CHECK(sh.exportBacking(0x9002, bgra64(), m2, mm::ShareRead, 2, &s2, &r2, &c2, &cn) == Status::Ok);
        CHECK_EQ(sh.stats().live, 2u);
        sh.destroy();   // no release() ran: the registry must still return both mems and both identities
    }
    CHECK_EQ(ids.released, 2u);
    checkSimClean(os);   // both backings were freed exactly once
    phx_os_ctx_destroy(os);
}

// ---- liveSnapshot: per-life identity, completeness, and wrap-proof slot reuse ----------------------------------
void testLiveSnapshot() {
    phx_os_ctx *os = makeOs();
    IdentityUser ids;
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull, &releaseIdentity, &ids, testEntropy, nullptr) == Status::Ok);
    FakeSurface s1{0xA001}, s2{0xA002}, s3{0xA001};
    const uint64_t len = bgra64().length;
    mm::SharedRef r1{}, r2{};
    uint64_t c1 = 0, c2 = 0;
    phx_os_mem *cn = nullptr;
    phx_os_mem *m1 = allocMem(os, len), *m2 = allocMem(os, len);
    CHECK(sh.exportBacking(0xA001, bgra64(), m1, mm::ShareRead | mm::ShareWrite, 1, &s1, &r1, &c1, &cn) == Status::Ok);
    CHECK(sh.exportBacking(0xA002, bgra64(), m2, mm::ShareRead | mm::ShareWrite, 2, &s2, &r2, &c2, &cn) == Status::Ok);

    uint64_t lives[8];
    bool complete = false;
    uint64_t life1 = 0;
    uint32_t n = sh.liveSnapshot(r1.raw, lives, 8, &complete, &life1);
    CHECK_EQ(n, 2u);
    CHECK(complete);
    CHECK(life1 != 0);                                               // the requester's own life is resolved
    CHECK(lives[0] != 0 && lives[1] != 0 && lives[0] != lives[1]);   // per-life identities, distinct
    CHECK(life1 == lives[0] || life1 == lives[1]);

    // A raw that names no live entry yields query life 0 (never a guess).
    uint64_t none = 123;
    CHECK_EQ(sh.liveSnapshot(0xDEADBEEFu, lives, 8, &complete, &none), 2u);
    CHECK_EQ(none, 0u);

    // A short buffer is explicitly NOT complete: absence from it must never be read as proof.
    uint64_t oneLife = 0;
    bool oneComplete = true;
    CHECK_EQ(sh.liveSnapshot(0, &oneLife, 1, &oneComplete, nullptr), 1u);
    CHECK(!oneComplete);

    // Free entry 1 and re-export the same key: the slot may be reused, but the life is NEW and larger, so a wrapped
    // 12-bit SharedRef generation can never alias the dead life.
    CHECK(sh.release(r1, 1) == Status::Ok);
    phx_os_mem *m3 = allocMem(os, len);
    mm::SharedRef r3{};
    uint64_t c3 = 0;
    CHECK(sh.exportBacking(0xA001, bgra64(), m3, mm::ShareRead | mm::ShareWrite, 1, &s3, &r3, &c3, &cn) == Status::Ok);
    uint64_t life3 = 0;
    n = sh.liveSnapshot(r3.raw, lives, 8, &complete, &life3);
    CHECK_EQ(n, 2u);
    CHECK(complete);
    CHECK(life3 > life1);   // a fresh life, never the old identity, even when the slot is reused

    // invalidate excludes revoked entries from the LIVE sample (they are still held, but not Live). Zero live
    // entries with complete == true is valid evidence, distinct from "no sample".
    CHECK(sh.invalidate(2) == Status::Ok);
    bool emptyComplete = false;
    CHECK_EQ(sh.liveSnapshot(0, lives, 8, &emptyComplete, nullptr), 0u);
    CHECK(emptyComplete);

    CHECK(sh.release(r2, 2) == Status::Ok);
    CHECK(sh.release(r3, 1) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    sh.destroy();
    checkSimClean(os);
    phx_os_ctx_destroy(os);
}

} // namespace

int main() {
    testLayout();
    testExportImport();
    testTwoClients();
    testScanoutRef();
    testInvalidate();
    testBounds();
    testEntryRefusalLiveVsRevoked();
    testLiveSnapshot();
    testDestroyDrains();
    printf("test_surface_share: OK\n");
    return 0;
}
