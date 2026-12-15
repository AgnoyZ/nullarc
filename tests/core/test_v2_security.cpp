// SPDX-License-Identifier: MIT
// test_v2_security.cpp -- the Item #48 v2 hardening regressions: CSPRNG surface cookies and overflow-safe BO
// accounting. CPU only (sim backend), ASan + UBSan.
//
// Pinned here:
//   * SurfaceShare::init fails closed with no entropy source, a failing source, or an all-zero draw;
//   * two boots with identical device geometry but different entropy mint unrelated cookies (the old seed was
//     fbPhys ^ fbSize >> 12 ^ 'PHSS', readable by every process);
//   * the 64-bit cookie keeps the historical slot/generation high half (wire/lookup compatibility) and a forged
//     tag is refused;
//   * BoTable rejects a rounding overflow (UINT64_MAX), a wrapped va+size, and a wrapped off+size;
//   * WiredBudget refuses a size above INT64_MAX without touching its counters.
#include <cstring>

#include "harness.h"
#include "mm/surface_share.h"
#include "ip/mes11_bootstrap.h"

using namespace phx;
using namespace phx::test;

namespace {

struct FakeSurface { uint32_t id; };
void releaseIdentity(void *, void *) {}

// ---- entropy seams -------------------------------------------------------------------------------------------
struct XorShift { uint64_t state; };
bool xsFill(void *ctx, void *buf, size_t len) {
    XorShift *s = static_cast<XorShift *>(ctx);
    if (!s || !buf || len == 0) return false;
    uint8_t *p = static_cast<uint8_t *>(buf);
    for (size_t i = 0; i < len; i++) {
        s->state ^= s->state << 13; s->state ^= s->state >> 7; s->state ^= s->state << 17;
        p[i] = static_cast<uint8_t>(s->state >> 24);
    }
    return true;
}
bool failFill(void *, void *, size_t) { return false; }
bool zeroFill(void *, void *buf, size_t len) { std::memset(buf, 0, len); return true; }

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

void testCsprngFailClosed(phx_os_ctx *os) {
    mm::SurfaceShare a, b, c;
    CHECK(a.init(os, nullptr, 0x1900, &releaseIdentity, nullptr, nullptr, nullptr) == Status::NotReady);
    CHECK(b.init(os, nullptr, 0x1900, &releaseIdentity, nullptr, failFill, nullptr) == Status::NotReady);
    CHECK(c.init(os, nullptr, 0x1900, &releaseIdentity, nullptr, zeroFill, nullptr) == Status::NotReady);
    a.destroy(); b.destroy(); c.destroy();
}

void testCrossBootUnpredictability(phx_os_ctx *os) {
    XorShift bootA{0x123456789ABCDEF0ull}, bootB{0x0FEDCBA987654321ull};
    mm::SurfaceShare a, b;
    CHECK(a.init(os, nullptr, 0x19001002ull, &releaseIdentity, nullptr, xsFill, &bootA) == Status::Ok);
    CHECK(b.init(os, nullptr, 0x19001002ull, &releaseIdentity, nullptr, xsFill, &bootB) == Status::Ok);
    CHECK(a.epoch() == 1);
    CHECK(b.epoch() == 1);

    FakeSurface surf{0x1111};
    phx_os_mem *ma = allocMem(os, bgra64().length);
    phx_os_mem *mb = allocMem(os, bgra64().length);
    mm::SharedRef ra{}, rb{};
    uint64_t ca = 0, cb = 0;
    phx_os_mem *canonA = nullptr, *canonB = nullptr;
    CHECK(a.exportBacking(0x1111, bgra64(), ma, mm::ShareRead | mm::ShareWrite, 1, &surf, &ra, &ca,
                          &canonA) == Status::Ok);
    CHECK(b.exportBacking(0x1111, bgra64(), mb, mm::ShareRead | mm::ShareWrite, 1, &surf, &rb, &cb,
                          &canonB) == Status::Ok);
    // Same geometry, same device id, different entropy: the cookies MUST differ and must not validate across boots.
    CHECK(ca != 0 && cb != 0);
    CHECK(ca != cb);
    CHECK(a.cookieValid(ca, nullptr, nullptr));
    CHECK(b.cookieValid(cb, nullptr, nullptr));
    CHECK(!b.cookieValid(ca, nullptr, nullptr));
    CHECK(!a.cookieValid(cb, nullptr, nullptr));

    // Wire compatibility: the high 32 bits still carry (generation << 8 | slot), so the historic parse recovers
    // exactly the reference the export returned.
    uint32_t slot = 0, gen = 0;
    CHECK(a.cookieValid(ca, &slot, &gen));
    CHECK_EQ(slot, ra.slot());
    CHECK_EQ(gen, ra.gen());
    CHECK_EQ(static_cast<uint32_t>(ca >> 32),
             ((ra.gen() & ((1u << mm::kShareGenBits) - 1u)) << mm::kShareSlotBits) |
                 (ra.slot() & ((1u << mm::kShareSlotBits) - 1u)));

    // A forged tag is refused; a cookie whose tag half was changed is not a valid token.
    CHECK(!a.cookieValid(ca ^ 1ull, nullptr, nullptr));
    CHECK(!a.cookieValid(ca ^ (1ull << 31), nullptr, nullptr));
    // A valid cookie survives the epoch-1 repeat check.
    CHECK(a.cookieValid(ca, nullptr, nullptr));

    CHECK(a.release(ra, 1) == Status::Ok);
    CHECK(b.release(rb, 1) == Status::Ok);
    a.destroy(); b.destroy();
}

void testBoTableOverflow(phx_os_ctx *) {
    SimDev dev;
    mm::BoTable *t = dev.newTable();

    // bo_size = UINT64_MAX used to round to 0 and reach the allocator/quota as a zero-byte BO.
    mm::BoHandle h{};
    uint64_t osz = 0; uint32_t od = 0, ob = 0;
    CHECK(t->create(mm::BoCreateIn{~0ull, 0, 2ull, 0}, &h, &osz, &od, &ob) == Status::BadArgument);
    CHECK(t->create(mm::BoCreateIn{~0ull - 4094ull, 0, 2ull, 0}, &h, &osz, &od, &ob) == Status::BadArgument);

    // A normal BO, then wrapped map ranges. off near UINT64_MAX must not pass "inside the BO".
    CHECK(t->create(mm::BoCreateIn{4096, 0, 2ull, 0}, &h, &osz, &od, &ob) == Status::Ok);
    const uint32_t uh = mm::toUserspace(h);
    CHECK(t->map(uh, 0x10000000ull, ~0ull - 4095ull, 4096, 0, mm::kVaOpMap) == Status::BadArgument);
    // va + size == 2^48 (one past the GPUVM limit) must not wrap the bound check. The canonical form of
    // 0x0000FFFFFFFFF000 is the negative canonical 0xFFFFFFFFFFFFF000 (top bits all ones), which passes vaCanonical.
    CHECK(t->map(uh, 0xFFFFFFFFFFFFF000ull, 0, 8192, 0, mm::kVaOpMap) == Status::BadArgument);
    CHECK(t->map(uh, 0x10000000ull, 0, 4096, 0, mm::kVaOpMap) == Status::Ok);
    CHECK(t->map(uh, 0x10000000ull, 0, 4096, 0, mm::kVaOpUnmap) == Status::Ok);

    t->closeAll();
    SimDev::deleteTable(t);
}

void testWiredBudgetInt64Guard(phx_os_ctx *os) {
    mm::WiredBudget b;
    b.init(os);
    CHECK_EQ(b.bytes(), 0ll);
    CHECK(!b.charge(~0ull));
    CHECK_EQ(b.bytes(), 0ll);
    CHECK_EQ(b.refusals(mm::Refusal::Cap), 1);
    CHECK(b.charge(4096));
    CHECK_EQ(b.bytes(), 4096ll);
    b.uncharge(4096);
    CHECK_EQ(b.bytes(), 0ll);
}

// ---- Item #77: the in-kernel boot bring-up's access contract --------------------------------------------------
// Selector 128 is root-only, one-shot and takes no address: a non-root caller, an unknown flag bit and a geometry
// the live registers could not have produced are refused before the first hardware write. The predicate is pure,
// so it is pinned here as well as in test_mes11_bootstrap.
struct CountingIo final : phx::ip::BootIo {
    uint32_t calls = 0;
    uint32_t rd(uint32_t) override { calls++; return 0; }
    void wr(uint32_t, uint32_t) override { calls++; }
    void vramWr(uint64_t, uint32_t) override { calls++; }
    uint32_t vramRd(uint64_t) override { calls++; return 0; }
    void doorbell(uint64_t, uint64_t) override { calls++; }
    void delayUs(uint32_t) override { calls++; }
    void sleepUs(uint32_t) override { calls++; }
};

void testBootBringupAccess() {
    using phx::ip::BootAccess;
    CHECK(phx::ip::bootAccess(false, false, 0) == BootAccess::NotRoot);
    CHECK(phx::ip::bootAccess(false, true, 0) == BootAccess::NotRoot);
    CHECK(phx::ip::bootAccess(true, true, 0) == BootAccess::AlreadyLatched);
    CHECK(phx::ip::bootAccess(true, false, 0x80000000u) == BootAccess::BadFlags);
    CHECK(phx::ip::bootAccess(true, false, phx::ip::kBootFlagUnhaltSdma) == BootAccess::Ok);

    CountingIo io;
    phx::ip::MesBootstrap m;
    phx::ip::BootGeometry live{};
    live.mcBase = 0x8000000000ull;
    live.fbPhys = 0x780000000ull;
    live.fbBytes = 0x100000000ull;
    live.apertureBytes = 0x10000000ull;
    CHECK(m.init(&io, phx::ip::MesBootstrap::derive(live)) == phx::Status::Ok);
    CHECK(m.bootstrap(0, false) == phx::Status::Unsupported);
    CHECK(m.bootstrap(0x40000000u, true) == phx::Status::BadArgument);
    CHECK_EQ(io.calls, 0u);   // neither refusal touched the seam
    CHECK(!m.latched());

    phx::ip::BootGeometry bad = phx::ip::MesBootstrap::derive(live);
    bad.mcBase = 0;
    phx::ip::MesBootstrap b;
    CHECK(b.init(&io, bad) == phx::Status::BadArgument);
    CHECK(b.bootstrap(0, true) == phx::Status::NotReady);
    CHECK_EQ(io.calls, 0u);
    CHECK(!b.latched());
}

} // namespace

int main() {
    struct phx_os_pci_info info{};
    info.vendor = 0x1002;
    info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);

    testCsprngFailClosed(os);
    testCrossBootUnpredictability(os);
    testWiredBudgetInt64Guard(os);
    phx_os_ctx_destroy(os);

    testBoTableOverflow(nullptr);   // SimDev owns its own context
    testBootBringupAccess();

    std::printf("v2 security: OK\n");
    return 0;
}