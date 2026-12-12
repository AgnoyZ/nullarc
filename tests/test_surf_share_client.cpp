//
//  test_surf_share_client.cpp — selector 23 client state machine, offline, against the fake kernel.
//
// The fake holds one service (registry + version table) and real per-connection state, so a test can model two
// clients of one surface: the exporter (who writes and arms) and the consumer (who imports and reads). What the
// client must get right is exactly what the kernel enforces again: never invent a ticket, never read another
// connection's version, release exactly once, and keep the old path on every failure.
//
#include "../tests/fake_surf_share.h"
#include "../src/uapi/phx_surf_share_client.h"
#include "../src/winsys/radv_r3n_winsys.h"
#include "../src/uapi/r3n_user_client.h"
#include <iostream>
#include <cassert>

using phx::share::Client;
using phx::share::Layout;
using phx::share::Result;

namespace {

constexpr uint32_t kSurface = 0x1234;
constexpr uint32_t kPlane = 0;

Layout layout1080p() {
    Layout l{};
    l.width = 1920;
    l.height = 1080;
    l.pitch = 1920 * 4;
    l.offset = 0;
    l.length = static_cast<uint64_t>(l.pitch) * l.height;
    l.format = PHXN_SS_FMT_BGRA8;
    return l;
}

phx::share::SurfaceDesc desc1080p() {
    phx::share::SurfaceDesc d{};
    d.surfaceID = kSurface;
    d.plane = kPlane;
    d.layout = layout1080p();
    return d;
}

void test_no_capability_keeps_old_path() {
    phxtest::FakeSurfShareWorld world;
    Client c;
    assert(!c.open(world.connect(/*capable=*/false)));   // open owns/deletes the transport on failure
    assert(!c.isOpen() && !c.capable());

    // Every op reports NoCapability rather than pretending, and no kernel call is ever made.
    uint64_t cookie = 7;
    uint32_t bo = 9;
    assert(c.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) ==
           Result::NoCapability);
    assert(cookie == 7 && bo == 9);   // untouched outputs: a caller's fallback sees its own state, not garbage
    assert(world.entryCount() == 0);
    std::cout << "[PASS] no capability: client stays closed, no op attempted, outputs untouched\n";
}

void test_import_cannot_exceed_the_grant() {
    phxtest::FakeSurfShareWorld world;
    Client exporter, importer;
    assert(exporter.open(world.connect()));
    assert(importer.open(world.connect()));
    // An entry that granted READ only: a consumer cannot turn it into a writable alias of the producer's plane.
    uint64_t cookie = 0;
    uint32_t bo = 0;
    assert(exporter.exportBacking(desc1080p(), PHXN_SS_PERM_READ, &cookie, &bo) == Result::Ok);
    uint32_t ibo = 0;
    assert(importer.importBacking(kSurface, kPlane, cookie, PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, nullptr, &ibo) ==
           Result::Refused);
    assert(importer.kernelStatus() == phxtest::kBadArgument);
    assert(importer.importBacking(kSurface, kPlane, cookie, PHXN_SS_PERM_READ, nullptr, &ibo) == Result::Ok);
    std::cout << "[PASS] a read-only export cannot be imported writable\n";
}

void test_gate_off_is_refused_in_band() {
    phxtest::FakeSurfShareWorld world;
    world.setGate(false);
    Client c;
    assert(c.open(world.connect(true)));

    uint64_t cookie = 0;
    uint32_t bo = 0;
    // Hello granted the capability (a compile-time attribute of the kext) but the runtime gate is off: EXPORT is
    // refused with Unsupported in band — a normal result, no retry and no fallback inside the client.
    assert(c.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) == Result::Refused);
    assert(c.kernelStatus() == phxtest::kUnsupported);
    assert(!cookie && !bo);
    std::cout << "[PASS] gate off: Refused(Unsupported) in band, nothing fabricated\n";
}

void test_producer_consumer_handoff() {
    phxtest::FakeSurfShareWorld world;
    auto *pt = world.connect();
    auto *ct = world.connect();

    Client producer, consumer;
    assert(producer.open(pt));
    assert(consumer.open(ct));

    uint64_t cookie = 0;
    uint32_t pbo = 0;
    assert(producer.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &pbo) ==
           Result::Ok);
    assert(cookie && pbo);
    assert(world.entryCount() == 1);

    // The consumer imports read-only. Asking for write is refused: a grant cannot exceed the entry's rights
    // (here the exporter granted read-write, so a read-only import is the narrower, valid request; see the
    // read-only entry case below for the refuse path).
    uint32_t cbo = 0;
    Layout got{};
    assert(consumer.importBacking(kSurface, kPlane, cookie, PHXN_SS_PERM_READ, &got, &cbo) == Result::Ok);
    assert(cbo && pbo);
    assert(cbo / 1000 != pbo / 1000);   // separate per-connection handle spaces (see the fake's constructor)
    assert(got.pitch == layout1080p().pitch && got.length == layout1080p().length && got.plane == kPlane);


    // ARM before any submit: refused. This is the "CPU-simulated sequence" case — no ticket exists yet, and
    // Ticket{0} (the connection's newest) has nothing to name.
    uint32_t state = 0;
    uint64_t armed = 0;
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{0, 0}, &state, &armed) == Result::Refused);
    assert(producer.kernelStatus() == phxtest::kStaleHandle);

    // The producer writes the shared backing with a real submit, then arms with that exact ticket.
    const uint64_t written = pt->submit(kSurface, kPlane, /*wrote=*/true);
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{written, 0}, &state, &armed) == Result::Ok);
    assert(armed == written && state == PHXN_SS_STATE_READY);
    assert(world.versionState(kSurface, kPlane, written) == PHXN_SS_STATE_READY);

    // The consumer reads the exact version it holds the backing for; a version it is not holding is not found.
    assert(consumer.ready(kSurface, kPlane, written, &state, nullptr) == Result::Ok);
    assert(state == PHXN_SS_STATE_READY);
    assert(consumer.ready(kSurface, kPlane, written + 1, &state, nullptr) == Result::Refused);
    assert(consumer.kernelStatus() == phxtest::kNotFound);

    // Only the producer's connection may say this version was consumed; the consumer's claim is refused.
    assert(consumer.composite(kSurface, kPlane, written, &state) == Result::Refused);
    assert(producer.composite(kSurface, kPlane, written, &state) == Result::Ok);
    assert(state == PHXN_SS_STATE_COMPOSITED);
    assert(producer.composite(kSurface, kPlane, written, &state) == Result::Refused);   // consumed already

    // Cancelling a version retires it; a second cancel is a normal refusal, not a crash.
    const uint64_t second = pt->submit(kSurface, kPlane, true);
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{second, 0}, &state, &armed) == Result::Ok);
    assert(producer.cancel(kSurface, kPlane, second) == Result::Ok);
    assert(world.versionState(kSurface, kPlane, second) == PHXN_SS_STATE_FAILED);
    assert(producer.cancel(kSurface, kPlane, second) == Result::Ok);   // idempotent at the service

    // Release is exactly once per handle and per connection.
    assert(consumer.release(cbo) == Result::Ok);
    assert(consumer.release(cbo) == Result::Refused);
    assert(producer.release(pbo) == Result::Ok);
    std::cout << "[PASS] export -> import(RO) -> submit -> arm -> ready -> composite; foreign claims refused\n";
}

void test_wrong_tickets_and_planes_are_refused() {
    phxtest::FakeSurfShareWorld world;
    auto *pt = world.connect();
    Client producer;
    assert(producer.open(pt));

    uint64_t cookie = 0;
    uint32_t bo = 0;
    assert(producer.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) == Result::Ok);

    // 1. A ticket this connection never submitted.
    uint32_t state = 0;
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{9999, 0}, &state, nullptr) == Result::Refused);
    assert(producer.kernelStatus() == phxtest::kStaleHandle);

    // 2. A real ticket of this connection, but over another plane.
    const uint64_t other = pt->submit(kSurface, 1, /*wrote=*/true);
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{other, 0}, &state, nullptr) == Result::Refused);

    // 3. A real ticket of this connection over this plane that did NOT write the backing (e.g. a query submit).
    const uint64_t idle = pt->submit(kSurface, kPlane, /*wrote=*/false);
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{idle, 0}, &state, nullptr) == Result::Refused);

    // 4. The real write ticket still arms: the earlier refusals did not poison the connection.
    const uint64_t written = pt->submit(kSurface, kPlane, /*wrote=*/true);
    uint64_t armed = 0;
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{written, 0}, &state, &armed) == Result::Ok);
    assert(armed == written);
    std::cout << "[PASS] unknown ticket / other plane / idle ticket refused; the real write ticket arms\n";
}

void test_a_version_is_bound_to_the_backing_not_the_id() {
    phxtest::FakeSurfShareWorld world;
    auto *pt = world.connect();
    auto *ct = world.connect();
    Client producer, consumer;
    assert(producer.open(pt));
    assert(consumer.open(ct));

    uint64_t cookie = 0;
    uint32_t pbo = 0;
    assert(producer.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &pbo) == Result::Ok);
    const uint64_t written = pt->submit(kSurface, kPlane, true);
    uint32_t state = 0;
    assert(producer.arm(kSurface, kPlane, phx::share::Ticket{written, 0}, &state, nullptr) == Result::Ok);
    assert(state == PHXN_SS_STATE_READY);

    // The consumer has not imported anything yet: naming the same surface ID and version is not enough to read it.
    assert(consumer.ready(kSurface, kPlane, written, &state, nullptr) == Result::Refused);
    assert(consumer.kernelStatus() == phxtest::kStaleHandle);
    // After importing, the same query succeeds: authority is the held backing, not the ID.
    uint32_t cbo = 0;
    assert(consumer.importBacking(kSurface, kPlane, cookie, PHXN_SS_PERM_READ, nullptr, &cbo) == Result::Ok);
    assert(consumer.ready(kSurface, kPlane, written, &state, nullptr) == Result::Ok);
    std::cout << "[PASS] READY is answered for the held backing, not for a matching surface ID\n";
}

void test_present_is_never_a_user_call() {
    phxtest::FakeSurfShareWorld world;
    Client c;
    assert(c.open(world.connect()));
    // The client has no present(); seq 0 is rejected before any call is made.
    assert(c.composite(kSurface, kPlane, 0, nullptr) == Result::BadArgument);

    // Speaking the op directly (only reachable by bypassing Client) is refused by the service.
    phxtest::FakeSurfShareTransport raw(&world, true);
    assert(raw.open());
    phxn_surf_share s{};
    s.version = PHXN_SURF_SHARE_VERSION;
    s.op = PHXN_SS_OP_PRESENT;
    s.surfaceID = kSurface;
    phxn_surf_share out{};
    assert(raw.call(s, &out));
    assert(out.status == phxtest::kUnsupported);
    std::cout << "[PASS] PRESENT is not reachable from the client API and is refused by the service\n";
}

void test_winsys_records_only_real_n48n_submits() {
    // A non-N48N transport (the R3N harness) must never mint a ticket: a simulated seqno that looked armable would
    // make the caller believe a version was fenced, and the kernel would refuse it anyway.
    phx::share::clearSubmitTickets();
    {
        rdna3::DeviceContext ctx = {};
        rdna3::R3nUserClient uc(&ctx);
        uint32_t out[4] = {};
        assert(uc.hello(R3N_ABI_VERSION, 0, out));
        rdna3::RadvR3nWinsys winsys(&uc, /*n48nTransport=*/false);
        assert(winsys.init());
        uint32_t ctxId = 0;
        assert(uc.ctx_create(ctxId));
        assert(winsys.submit_ib(ctxId, 0x20000000, 64, 0) > 0);
        assert(phx::share::lastSubmit().seq == 0);
    }
    {
        rdna3::DeviceContext ctx = {};
        rdna3::R3nUserClient uc(&ctx);
        uint32_t out[4] = {};
        assert(uc.hello(R3N_ABI_VERSION, 0, out));
        rdna3::RadvR3nWinsys winsys(&uc, /*n48nTransport=*/true);
        assert(winsys.init());
        uint32_t ctxId = 0;
        assert(uc.ctx_create(ctxId));
        const uint64_t s1 = winsys.submit_ib(ctxId, 0x20000000, 64, 0);
        const uint64_t s2 = winsys.submit_ib(ctxId, 0x20001000, 64, 0);
        assert(s1 && s2);
        assert(phx::share::lastSubmit().seq == s2);              // newest wins
        assert(winsys.share_arm(kSurface, kPlane, 0, nullptr, nullptr) == false);   // no share client open
        phx::share::clearSubmitTickets();
    }
    std::cout << "[PASS] only real N48N submits are recorded; ARM without a share client is refused\n";
}

void test_winsys_share_facade() {
    rdna3::DeviceContext ctx = {};
    rdna3::R3nUserClient uc(&ctx);
    uint32_t out[4] = {};
    assert(uc.hello(R3N_ABI_VERSION, 0, out));
    rdna3::RadvR3nWinsys winsys(&uc, /*n48nTransport=*/true);
    assert(winsys.init());

    assert(!winsys.share_available());
    winsys.share_close();   // closing a never-opened facade is a no-op

    phxtest::FakeSurfShareWorld world;
    assert(winsys.share_open(world.connect()));
    assert(winsys.share_available());
    assert(winsys.share_open(new phxtest::FakeSurfShareTransport(&world, true)));   // idempotent: keeps the first

    rdna3::RadvSharedSurface s{};
    assert(winsys.share_export(kSurface, kPlane, layout1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &s));
    assert(s.valid() && s.cookie && s.surfaceID == kSurface);

    // ARM with no recorded submit at all: refused locally, before any kernel call. Then with an explicit seq the
    // kernel does not know: the service's own refusal comes back, unchanged, through the facade.
    uint64_t seq = 0;
    uint32_t state = 0;
    phx::share::clearSubmitTickets();
    assert(!winsys.share_arm(kSurface, kPlane, 0, &seq, &state));
    assert(!winsys.share_arm(kSurface, kPlane, 777777, &seq, &state));
    assert(winsys.share_status() == phxtest::kStaleHandle);

    assert(winsys.share_release(s));
    assert(!s.valid());
    assert(!winsys.share_release(s));   // exactly once

    winsys.share_close();
    assert(!winsys.share_available());
    std::cout << "[PASS] winsys facade: open/export/arm-refusal/release/close; no double release\n";
}

} // namespace

// A connection that was connected while the gate was off must be reusable after the gate opens: the same transport
// is asked again, no second connection is created, and nothing is fabricated while it is still incapable.
void test_renegotiate_keeps_the_same_connection() {
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(/*capable=*/false);
    Client c;
    assert(!c.attach(t));              // attach takes ownership and KEEPS a gate-off connection
    assert(c.isOpen() && !c.capable());
    assert(t->opens() == 1);

    uint64_t cookie = 7;
    uint32_t bo = 9;
    assert(c.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) ==
           Result::NoCapability);
    assert(cookie == 7 && bo == 9);
    assert(world.entryCount() == 0 && world.connCount() == 1);

    // The runtime gate opens: Hello on the SAME connection now grants SURFSHARE. No IOCreateOpen happened.
    t->setCapable(true);
    assert(c.renegotiate());
    assert(c.capable());
    assert(t->opens() == 1 && t->renegotiates() == 1);
    assert(world.connCount() == 1);
    assert(c.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) == Result::Ok);
    assert(cookie && bo);
    assert(world.entryCount() == 1);

    // Gate closes again: the next Hello withholds the capability and every op returns to NoCapability.
    t->setCapable(false);
    assert(!c.renegotiate());
    assert(!c.capable());
    assert(t->renegotiates() == 2);
    assert(c.exportBacking(desc1080p(), PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE, &cookie, &bo) ==
           Result::NoCapability);
    c.close();   // owns and deletes the fake transport
    std::cout << "[PASS] renegotiate reuses one connection; capability is re-read, never assumed\n";
}

void test_renegotiate_without_a_transport_is_refused() {
    Client c;
    assert(!c.renegotiate());
    assert(!c.capable());
    std::cout << "[PASS] renegotiate without a connection reports no capability\n";
}

int main() {
    std::cout << "=== Running selector 23 client tests (offline, fake kernel) ===\n";
    test_no_capability_keeps_old_path();
    test_renegotiate_keeps_the_same_connection();
    test_renegotiate_without_a_transport_is_refused();
    test_gate_off_is_refused_in_band();
    test_import_cannot_exceed_the_grant();
    test_producer_consumer_handoff();
    test_wrong_tickets_and_planes_are_refused();
    test_a_version_is_bound_to_the_backing_not_the_id();
    test_present_is_never_a_user_call();
    test_winsys_records_only_real_n48n_submits();
    test_winsys_share_facade();
    std::cout << "=== All selector 23 client tests PASSED ===\n";
    return 0;
}
