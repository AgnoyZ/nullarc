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
    struct Rec { uint32_t vmid; uint64_t va, off, size; phx_os_mem *mem; uint64_t phys; };
    Rec recs[128];
    uint32_t n = 0;
    uint32_t unmapped = 0;

    bool gpuReady() const override { return ready; }
    uint64_t gpuRetired() const override { return retired; }
    bool gpuBusy(uint64_t seq) const override { return ready && seq != 0 && retired < seq; }
    bool mapSys(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size) override {
        struct phx_os_mem_info info{};
        if (!m || phx_os_mem_info(os, m, off, &info) != 0) return false;
        if (n < 128) recs[n++] = Rec{vmid, va, off, size, m, info.phys};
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
    CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);

    const uint64_t len = bgra64().length;
    phx_os_mem *mem = allocMem(os, len);
    mm::SharedRef r1{};
    uint64_t c1 = 0;
    CHECK(sh.exportBacking(0x1111, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 100, &r1, &c1) == Status::Ok);
    CHECK(r1.valid());
    CHECK(sh.cookieValid(c1, nullptr, nullptr));

    // a repeated export with the same layout joins; the redundant mem is freed by the registry
    phx_os_mem *mem2 = allocMem(os, len);
    mm::SharedRef r2{};
    uint64_t c2 = 0;
    CHECK(sh.exportBacking(0x1111, bgra64(), mem2, mm::ShareRead | mm::ShareWrite, 101, &r2, &c2) == Status::Ok);
    CHECK_EQ(r2.raw, r1.raw);
    CHECK_EQ(c2, c1);
    CHECK_EQ(sh.stats().live, 1u);

    // a different layout on the same key is refused (the first exporter's geometry is authoritative)
    phx_os_mem *mem3 = allocMem(os, len);
    mm::SurfaceLayout other = bgra64(); other.pitch = 512; other.length = 32768;
    mm::SharedRef bad{}; uint64_t badCookie = 0;
    CHECK(sh.exportBacking(0x1111, other, mem3, mm::ShareRead, 102, &bad, &badCookie) == Status::BadArgument);
    phx_os_mem_free(os, mem3);   // the caller keeps it on failure
    CHECK(sh.stats().refusedLayout >= 1);

    // permissions: a read-only grant refuses a write importer
    phx_os_mem *mem4 = allocMem(os, len);
    mm::SharedRef r4{}; uint64_t c4 = 0;
    CHECK(sh.exportBacking(0x2222, bgra64(), mem4, mm::ShareRead, 103, &r4, &c4) == Status::Ok);
    mm::SharedRef ir{}; phx_os_mem *im = nullptr; mm::SurfaceLayout il{};
    CHECK(sh.importBacking(c4, 0x2222, 0, mm::ShareRead | mm::ShareWrite, 104, &ir, &im, &il) ==
          Status::BadArgument);
    CHECK(sh.stats().refusedPerm >= 1);

    // wrong key via a valid cookie
    CHECK(sh.importBacking(c4, 0x3333, 0, mm::ShareRead, 104, &ir, &im, &il) == Status::BadArgument);
    CHECK(sh.importBacking(c4, 0x2222, 1, mm::ShareRead, 104, &ir, &im, &il) == Status::BadArgument);

    // tampered cookie
    CHECK(sh.importBacking(c4 ^ 1u, 0x2222, 0, mm::ShareRead, 104, &ir, &im, &il) == Status::StaleHandle);

    // a valid import returns the SAME backing and layout
    CHECK(sh.importBacking(c4, 0x2222, 0, mm::ShareRead, 104, &ir, &im, &il) == Status::Ok);
    CHECK(im == mem4);
    CHECK(mm::layoutEqual(il, bgra64()));

    // release every reference; the backing is freed exactly once at the end
    CHECK(sh.release(r1, 100) == Status::Ok);
    CHECK(sh.release(r2, 101) == Status::Ok);
    CHECK(sh.release(ir, 104) == Status::Ok);
    CHECK(sh.release(r4, 103) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().freed, 2u);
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
    CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);

    mm::BoTable a, b;
    CHECK(a.init(os, 0xA, nullptr, nullptr, &gpu, 1, mm::Budgets{}, nullptr, &sh) == Status::Ok);
    CHECK(b.init(os, 0xB, nullptr, nullptr, &gpu, 2, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    const mm::SurfaceLayout L = bgra64();
    phx_os_mem *mem = allocMem(os, L.length);
    struct phx_os_mem_info mi{};
    CHECK(phx_os_mem_info(os, mem, 0, &mi) == 0);
    uint8_t *kva = static_cast<uint8_t *>(mi.kva);
    CHECK(kva);

    // producer
    mm::SharedRef ra{}; uint64_t cookie = 0;
    CHECK(sh.exportBacking(0x4242, L, mem, mm::ShareRead | mm::ShareWrite, 200, &ra, &cookie) == Status::Ok);
    mm::BoHandle ha{};
    CHECK(a.createShared(ra, mem, L.length, &ha) == Status::Ok);
    CHECK_EQ(a.stats().sharedBos, 1u);
    const uint64_t vaA = 0x100000;
    CHECK(a.map(mm::toUserspace(ha), vaA, 0, L.length, 0, mm::kVaOpMap) == Status::Ok);

    // consumer imports and maps into its own context at a different VA
    mm::SharedRef rb{}; phx_os_mem *memB = nullptr; mm::SurfaceLayout lb{};
    CHECK(sh.importBacking(cookie, 0x4242, 0, mm::ShareRead, 300, &rb, &memB, &lb) == Status::Ok);
    CHECK(memB == mem);
    mm::BoHandle hb{};
    CHECK(b.createShared(rb, memB, lb.length, &hb) == Status::Ok);
    const uint64_t vaB = 0x900000;
    CHECK(b.map(mm::toUserspace(hb), vaB, 0, lb.length, 0, mm::kVaOpMap) == Status::Ok);

    // same object, same physical page, each in its own VMID
    const FakeMap::Rec *ra_rec = gpu.at(vaA);
    const FakeMap::Rec *rb_rec = gpu.at(vaB);
    CHECK(ra_rec && rb_rec);
    CHECK(ra_rec->mem == mem);
    CHECK(rb_rec->mem == mem);
    CHECK_EQ(ra_rec->phys, rb_rec->phys);
    CHECK_EQ(ra_rec->vmid, 1u);
    CHECK_EQ(rb_rec->vmid, 2u);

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
    CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);
    mm::BoTable a;
    CHECK(a.init(os, 0xA, nullptr, nullptr, &gpu, 1, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    phx_os_mem *mem = allocMem(os, bgra64().length);
    mm::SharedRef ra{}; uint64_t cookie = 0;
    CHECK(sh.exportBacking(0x5151, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &ra, &cookie) == Status::Ok);
    mm::BoHandle h{};
    CHECK(a.createShared(ra, mem, bgra64().length, &h) == Status::Ok);

    // the display path takes its own reference (the analogue of nvKms holding the memory)
    mm::SharedRef scan{}; phx_os_mem *sm = nullptr; mm::SurfaceLayout sl{};
    CHECK(sh.importBacking(cookie, 0x5151, 0, mm::ShareRead, 2, &scan, &sm, &sl) == Status::Ok);

    a.closeAll();                       // both clients gone, DCN still scanning out
    CHECK_EQ(sh.stats().live, 1u);
    CHECK(sh.lookup(0x5151, 0, nullptr, nullptr, nullptr, nullptr) == true);
    CHECK(sh.release(scan, 2) == Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);

    a.destroy(); sh.destroy(); checkSimClean(os); phx_os_ctx_destroy(os);
}

// ---- epoch change (reset / S4): old cookies and refs are stale for new work, holders drain ----------------
void testInvalidate() {
    phx_os_ctx *os = makeOs();
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);
    phx_os_mem *mem = allocMem(os, bgra64().length);
    mm::SharedRef r{}; uint64_t cookie = 0;
    CHECK(sh.exportBacking(0x6060, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &r, &cookie) == Status::Ok);
    CHECK(sh.cookieValid(cookie, nullptr, nullptr));

    const uint64_t nextEpoch = sh.epoch() + 1;
    CHECK(sh.invalidate(nextEpoch) == Status::Ok);
    CHECK(!sh.cookieValid(cookie, nullptr, nullptr));   // old cookie no longer parses
    mm::SharedRef ir{}; phx_os_mem *im = nullptr; mm::SurfaceLayout il{};
    CHECK(sh.importBacking(cookie, 0x6060, 0, mm::ShareRead, 2, &ir, &im, &il) == Status::StaleHandle);

    mm::SharedRef lr{}; mm::SurfaceLayout lo{}; mm::ShareState st = mm::ShareState::Empty;
    CHECK(!sh.lookup(0x6060, 0, &lr, &lo, nullptr, &st));
    CHECK(st == mm::ShareState::Revoked);

    // a new export after the epoch change works in a fresh slot; the old holder can still release
    phx_os_mem *mem2 = allocMem(os, bgra64().length);
    mm::SharedRef r2{}; uint64_t c2 = 0;
    CHECK(sh.exportBacking(0x6060, bgra64(), mem2, mm::ShareRead, 3, &r2, &c2) == Status::Ok);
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
        CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);
        phx_os_mem *mem = allocMem(os, bgra64().length);
        mm::SharedRef first{}; uint64_t cookie = 0;
        CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead | mm::ShareWrite, 1, &first, &cookie) ==
              Status::Ok);
        // the same backing can be joined up to kShareMaxRefs; the next join is refused, not evicted
        mm::SharedRef refs[mm::kShareMaxRefs];
        uint32_t got = 1;
        refs[0] = first;
        for (uint32_t i = 1; i < mm::kShareMaxRefs; i++) {
            mm::SharedRef r{}; uint64_t c = 0;
            CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead, 1, &r, &c) == Status::Ok);
            CHECK_EQ(r.raw, first.raw);
            refs[got++] = r;
        }
        mm::SharedRef extra{}; uint64_t ce = 0;
        CHECK(sh.exportBacking(0x7000, bgra64(), mem, mm::ShareRead, 1, &extra, &ce) == Status::NoResources);
        for (uint32_t i = 0; i < got; i++) CHECK(sh.release(refs[i], 1) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        sh.destroy();
    }
    {
        // entries per device: 64 distinct planes, the 65th is refused
        mm::SurfaceShare sh;
        CHECK(sh.init(os, nullptr, 0x19001002ull) == Status::Ok);
        phx_os_mem *mems[mm::kShareMaxEntries + 1];
        mm::SharedRef refs[mm::kShareMaxEntries + 1];
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) {
            mems[i] = allocMem(os, bgra64().length);
            uint64_t c = 0;
            CHECK(sh.exportBacking(0x8000 + i, bgra64(), mems[i], mm::ShareRead, 1, &refs[i], &c) == Status::Ok);
        }
        mems[mm::kShareMaxEntries] = allocMem(os, bgra64().length);
        mm::SharedRef over{}; uint64_t co = 0;
        CHECK(sh.exportBacking(0x8999, bgra64(), mems[mm::kShareMaxEntries], mm::ShareRead, 1, &over, &co) ==
              Status::NoResources);
        phx_os_mem_free(os, mems[mm::kShareMaxEntries]);
        for (uint32_t i = 0; i < mm::kShareMaxEntries; i++) CHECK(sh.release(refs[i], 1) == Status::Ok);
        CHECK_EQ(sh.stats().live, 0u);
        sh.destroy();
    }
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
    printf("test_surface_share: OK\n");
    return 0;
}
