//
//  test_surf_share_renegotiate.cpp — the plugin's runtime capability renegotiation, offline.
//
//  e730 showed the production shape: WindowServer's N48N connection was created while debug.phx_surfshare was 0,
//  so its Hello never carried PHXN_HELLO_F_SURFSHARE and no new connection is opened later. This drill drives the
//  REAL plugin entry points (nvmtl_surf_share_on / bind / import_host / grant) over the fake selector 23 and proves
//  the PLUGIN half of the runtime fix:
//    * a gate-off connection is RETAINED, and a later on() re-sends Hello on that SAME transport (no second
//      connection, no new client), turning the plugin's shared path usable when the fake gate flips;
//    * retries are rate-limited, and concurrent callers do not send parallel Hellos (one renegotiation total);
//    * while incapable, bind/export are never attempted and nothing is cached;
//    * a surface first seen under gate-off keeps an ordinary Host import (no grant) after the gate opens; only a
//      surface whose own texture creation runs after the capability grant is exported. Nothing reattaches the old
//      Host Bo as a Shared grant;
//    * a closed/replaced registration is not re-pointed by an in-flight Hello (the result is discarded);
//    * a replaced lifetime's close still waits for its own in-flight Hello, so IOServiceClose cannot overtake a
//      call on a port name that is about to be reused, and it leaves the replacement registration untouched.
//
//  Mesa's half is provider ABI v3 (mesa-patches-phoenix-work/0013): a gate-off HELLO is REGISTERED with its
//  per-context lifetime ordinal, and the host-import wrap predicate asks the provider for the live epoch and
//  SURFSHARE answer at the import point. The real ac_darwin_kext.c is driven by
//  src/amd/common/darwin/test/acd_kext_registration_test.c (in patch 0013), and tests/test_mesa_nominate_patch.py
//  pins the composed semantics. Together the two halves make a process that started gate-off publish NEW surfaces
//  after the same-connection renegotiation.
//
//  The kernel-side task/VMID checks and the real IOKit port are not modelled here; they are covered by the sealed
//  probe and hardware trials. This is CPU evidence for the state machine and for "no second connection".
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

extern phx::share::Transport *(*gPhxSsTransportFactory)();
extern "C" void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *, uint64_t, uint64_t, int *);
extern "C" uint64_t nvmtl_ss_connection(void);

namespace {

constexpr uint32_t kOldSurface = 0x1111;   // first wrapped while the gate was off
constexpr uint32_t kNewSurface = 0x2222;   // first wrapped after the capability grant
constexpr uint64_t kConn = 7;              // the fake io_connect_t the provider registered
constexpr uint64_t kRegistration = 17;     // RADV's per-context lifetime ordinal for that connection

phxtest::FakeSurfShareTransport *gNext = nullptr;
phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNext;
    gNext = nullptr;
    return t;
}

int importHost(void *, const void *, uint64_t) { return 0; }

void testGateOffThenRenegotiateOnSameConnection() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(/*capable=*/true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    assert(phx_ss_adopt_process_client(c) == nullptr);

    // Model the boot-time gate-off Hello: the connection exists, SURFSHARE is withheld.
    t->setCapable(false);
    assert(phx_ss_capable(c) == 0);
    nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable);
    assert(capable == 0);
    assert(nvmtl_ss_test_state() == 0);
    nvmtl_ss_test_set_retry_interval(1000000000ull);
    nvmtl_ss_test_reset_retry();

    // The old surface is wrapped while incapable: bind refuses before any selector-23 call is made.
    assert(nvmtl_surf_share_bind(kOldSurface, 0, 1, 1920, 1080, 1920 * 4, 1920ull * 1080 * 4) == -1);
    assert(world.entryCount() == 0);
    assert(nvmtl_surf_share_grant(kOldSurface, nullptr) == -1);

    // The old surface's host import stays an ordinary Host Bo; the failed nomination is reported honestly.
    nvmtl_ss_grant oldGrant;
    int ownsOld = 1;
    assert(nvmtl_surf_share_import_host(kOldSurface, (const void *)0x1000, 4096, importHost, nullptr,
                                        &oldGrant, &ownsOld) == 0);
    assert(oldGrant.bo == 0 && ownsOld == 0);

    // Rate limit: a second on() during the same window does not send another Hello.
    const int before = t->renegotiates();
    assert(nvmtl_surf_share_on() == 0);
    assert(t->renegotiates() == before);

    // Concurrent callers must not fan out Hello either. Block the first renegotiation and let N threads enter on().
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    t->setRenegotiateHook([&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    nvmtl_ss_test_reset_retry();
    const int callsBefore = t->renegotiates();
    std::vector<std::thread> threads;
    std::atomic<int> usable{0};
    for (int i = 0; i < 6; i++) threads.emplace_back([&] { if (nvmtl_surf_share_on() == 1) usable++; });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }
    // Give the other callers time to reach the retrying gate; only the first may have sent a Hello.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    assert(t->renegotiates() == callsBefore + 1);
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    for (auto &th : threads) th.join();
    t->setRenegotiateHook(nullptr);
    assert(t->renegotiates() == callsBefore + 1);
    assert(usable.load() == 0);   // gate still off

    // The runtime gate opens. The next on() renegotiates the SAME transport; no new connection/client is created.
    const int connsBefore = (int)world.connCount();
    const int opensBefore = t->opens();
    // Only the NEXT Hello answers differently; the client stays incapable until the renegotiation happens.
    t->setHelloCapable(true);
    nvmtl_ss_test_reset_retry();
    assert(nvmtl_surf_share_on() == 1);
    assert(nvmtl_ss_test_state() == 1);
    assert(t->renegotiates() == callsBefore + 2);
    assert(t->opens() == opensBefore);   // renegotiate is not a second open
    assert((int)world.connCount() == connsBefore);

    // The old surface was never exported and keeps no grant: it is NOT reattached as a Shared Bo.
    assert(nvmtl_surf_share_grant(kOldSurface, nullptr) == -1);
    assert(world.entryCount() == 0);

    // A surface whose texture is created after the grant binds and exports on the same connection.
    assert(nvmtl_surf_share_bind(kNewSurface, 0, 1, 1920, 1080, 1920 * 4, 1920ull * 1080 * 4) == 0);
    assert(world.entryCount() == 1);
    nvmtl_ss_grant newGrant;
    assert(nvmtl_surf_share_grant(kNewSurface, &newGrant) == 0);
    assert(newGrant.bo != 0 && newGrant.connection == kConn);

    // A later on() is a cheap cached read: no more Hello.
    const int renegBefore = t->renegotiates();
    assert(nvmtl_surf_share_on() == 1);
    assert(t->renegotiates() == renegBefore);

    nvmtl_surf_share_close();
    phx_ss_close(c);
    std::cout << "[PASS] gate-off connection retained; one same-connection Hello enables only new surfaces "
                 "(plugin half; Mesa registers the lifetime via provider v3)\n";
}

void testInFlightHelloCannotAdoptAReplacementRegistration() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    t->setCapable(false);
    nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable);
    assert(capable == 0);
    nvmtl_ss_test_set_retry_interval(0);
    nvmtl_ss_test_reset_retry();

    std::mutex m;
    std::condition_variable cv;
    bool entered = false, release = false;
    t->setRenegotiateHook([&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    std::atomic<int> result{-1};
    std::thread th([&] { result = nvmtl_surf_share_on(); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }
    // A replacement lifetime reuses the SAME numeric io_connect_t while the first Hello is in flight. The reply
    // belongs to the old (connection 7, registration 17) lifetime: the post-check requires the same client,
    // connection and epoch, so it must not authorize the new registration (connection 7, registration 18).
    phxtest::FakeSurfShareTransport *t2 = world.connect(true);
    gNext = t2;
    int capable2 = 1;
    phx_ss_client *c2 = phx_ss_open(&capable2);
    assert(c2 && capable2);
    t2->setCapable(false);   // this lifetime's live Hello answer is gate-off
    assert(nvmtl_ss_provider_adopt_client_for_test(c2, kConn, kRegistration + 1, &capable2));
    assert(capable2 == 0);
    assert(nvmtl_ss_test_state() == 0);
    t->setHelloCapable(true);
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    th.join();
    t->setRenegotiateHook(nullptr);
    assert(result.load() == 0);
    assert(nvmtl_ss_test_state() == 0);   // the replacement (gate-off) lifetime stays unauthorized
    // The live registration is still the replacement: its identity was not overwritten by the stale reply.
    assert(nvmtl_ss_connection() == kConn && nvmtl_ss_registration() == kRegistration + 1);
    nvmtl_surf_share_close();
    phx_ss_close(c);
    phx_ss_close(c2);
    std::cout << "[PASS] in-flight Hello cannot authorize a replacement lifetime that reused the numeric connection\n";
}

// The owner's close (Mesa acd_kext_destroy -> clear_registration, before IOServiceClose) must not overtake the
// one in-flight same-connection Hello: the plugin waits for it, then clears. No IOServiceClose can race the call on
// a port name that is about to be reused, and no late reply survives the close.
// A replaced lifetime's close must still wait for that connection's in-flight Hello, even though a new lifetime
// (adopted meanwhile) now owns the plugin's registration. Otherwise IOServiceClose could close the port while the
// old Hello is still in it; a reused numeric port name would then route the call to the wrong connection.
void testOldLifetimeCloseWaitsAfterAReplacementAdopt() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    t->setCapable(false);
    nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable);
    assert(capable == 0);
    nvmtl_ss_test_set_retry_interval(0);
    nvmtl_ss_test_reset_retry();

    std::mutex m;
    std::condition_variable cv;
    bool entered = false, release = false;
    t->setRenegotiateHook([&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    std::thread hello([&] { (void)nvmtl_surf_share_on(); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }

    // A replacement lifetime (different connection, higher ordinal) is adopted while the old Hello is in flight.
    phxtest::FakeSurfShareTransport *t2 = world.connect(true);
    gNext = t2;
    int capable2 = 1;
    phx_ss_client *c2 = phx_ss_open(&capable2);
    assert(c2 && capable2);
    t2->setCapable(false);
    assert(nvmtl_ss_provider_adopt_client_for_test(c2, kConn + 1, kRegistration + 1, &capable2));
    assert(capable2 == 0);
    assert(nvmtl_ss_connection() == kConn + 1 && nvmtl_ss_registration() == kRegistration + 1);

    std::atomic<bool> clearDone{false};
    std::thread clearThread([&] {
        nvmtl_ss_test_clear_registration(kConn, kRegistration);   // the OLD lifetime being destroyed
        clearDone.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(!clearDone.load(std::memory_order_acquire));   // still waiting for the old connection's Hello

    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    hello.join();
    clearThread.join();
    t->setRenegotiateHook(nullptr);
    // The old clear is a no-op on the replacement registration.
    assert(nvmtl_ss_connection() == kConn + 1 && nvmtl_ss_registration() == kRegistration + 1);
    assert(nvmtl_ss_test_state() == 0);
    nvmtl_surf_share_close();
    phx_ss_close(c);
    phx_ss_close(c2);
    std::cout << "[PASS] a replaced lifetime's close waits for its own in-flight Hello and leaves the new one intact\n";
}

void testCloseWaitsForTheInFlightHello() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *t = world.connect(true);
    gNext = t;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    t->setCapable(false);
    nvmtl_ss_provider_adopt_client_for_test(c, kConn, kRegistration, &capable);
    assert(capable == 0);
    nvmtl_ss_test_set_retry_interval(0);
    nvmtl_ss_test_reset_retry();

    std::mutex m;
    std::condition_variable cv;
    bool entered = false, release = false;
    t->setRenegotiateHook([&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    std::atomic<int> onResult{-1};
    std::thread hello([&] { onResult = nvmtl_surf_share_on(); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }

    std::atomic<bool> closeDone{false};
    std::thread closeThread([&] {
        nvmtl_surf_share_close();
        closeDone.store(true, std::memory_order_release);
    });
    // The Hello is still inside the transport: close must be waiting, not clearing behind it.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(!closeDone.load(std::memory_order_acquire));
    assert(nvmtl_ss_test_state() == 0);

    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    hello.join();
    closeThread.join();
    t->setRenegotiateHook(nullptr);
    assert(closeDone.load(std::memory_order_acquire));
    assert(nvmtl_ss_test_state() == 0);
    assert(nvmtl_ss_registration() == 0);
    phx_ss_close(c);
    std::cout << "[PASS] close waits for the in-flight same-connection Hello before clearing\n";
}

}  // namespace

int main() {
    testGateOffThenRenegotiateOnSameConnection();
    testInFlightHelloCannotAdoptAReplacementRegistration();
    testOldLifetimeCloseWaitsAfterAReplacementAdopt();
    testCloseWaitsForTheInFlightHello();
    std::cout << "=== All capability-renegotiation drills PASSED ===\n";
    return 0;
}
