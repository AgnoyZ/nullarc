//
//  test_surf_share_hello_decode.cpp — the PRODUCTION selector-0 Hello decode, offline.
//
// The live kernel packs `ABI version (low 16) | minor << 16 | granted capability bits` into scalarOutput[0].
// With debug.phx_surfshare=1 it grants PHXN_HELLO_F_SURFSHARE, so the real reply observed on hardware was
// 0xC0201 (version 1, minor 12, SURFSHARE bit 9). The old client compared the whole low 16 bits against 1 and
// therefore rejected that valid reply (0x0201 != 1). This test calls the same `decodeHelloReply` that both real
// transports (owning IokitTransport and borrowing BorrowedN48nTransport) use, and pins:
//   * the actual gate-on reply 0xC0201 and gate-off 0xC0001 decode as ABI 1 with the right capability;
//   * a genuinely wrong ABI/version is still rejected, including an unknown flag bit (fail closed);
//   * an empty/short reply and an I/O failure are rejected.
//
#include "../src/uapi/phx_surf_share_client.h"
#include <cassert>
#include <cstdint>
#include <iostream>

namespace {

// The exact wire values the kernel produces for ABI 1 / minor 12 / build 36.
constexpr uint64_t kHelloMinor12 = static_cast<uint64_t>(PHXN_ABI_MINOR) << 16;   // 0xC0000
constexpr uint64_t kGateOff = PHXN_ABI_VERSION | kHelloMinor12;                    // 0xC0001
constexpr uint64_t kSurfShareGranted = PHXN_ABI_VERSION | kHelloMinor12 | PHXN_HELLO_F_SURFSHARE;  // 0xC0201

void test_live_gate_on_reply() {
    bool capable = false;
    assert(phx::share::decodeHelloReply(true, 4, kSurfShareGranted, &capable));
    assert(capable);
    assert(kSurfShareGranted == 0xC0201ull);
    // Without the minor request the same grant is 0x0201; version 1 with the SURFSHARE bit, still valid.
    assert(phx::share::decodeHelloReply(true, 4, 0x0201ull, &capable));
    assert(capable);
    std::cout << "[PASS] live gate-on reply 0xC0201 decodes as ABI 1 with SURFSHARE\n";
}

void test_gate_off_reply() {
    bool capable = true;
    assert(phx::share::decodeHelloReply(true, 4, kGateOff, &capable));
    assert(!capable);
    assert(kGateOff == 0xC0001ull);
    // Base call (no minor requested) must also decode, with no capability.
    assert(phx::share::decodeHelloReply(true, 4, PHXN_ABI_VERSION, &capable));
    assert(!capable);
    // capableOut is optional.
    assert(phx::share::decodeHelloReply(true, 4, kGateOff, nullptr));
    std::cout << "[PASS] gate-off reply 0xC0001 decodes as ABI 1 without SURFSHARE\n";
}

void test_wrong_abi_is_rejected() {
    bool capable = true;
    assert(!phx::share::decodeHelloReply(true, 4, kGateOff + 1u, &capable));              // version 2
    assert(!phx::share::decodeHelloReply(true, 4, kSurfShareGranted & ~0xffull, &capable));  // version 0 + grant
    assert(!phx::share::decodeHelloReply(true, 4, 0x000C0A01ull, &capable));              // 10.1, not 1.x
    // An undefined flag in the version field is a different ABI to this client, never silently masked.
    assert(!phx::share::decodeHelloReply(true, 4, kGateOff | (1ull << 10), &capable));
    assert(!phx::share::decodeHelloReply(true, 4, 0, &capable));
    assert(capable);   // rejections leave the caller's output untouched
    std::cout << "[PASS] genuinely wrong ABI / unknown flag rejected\n";
}

void test_bad_reply_shape_is_rejected() {
    bool capable = true;
    assert(!phx::share::decodeHelloReply(true, 0, kSurfShareGranted, &capable));   // no scalar returned
    assert(!phx::share::decodeHelloReply(false, 4, kSurfShareGranted, &capable));  // I/O failure
    assert(!phx::share::decodeHelloReply(false, 0, 0, &capable));
    assert(capable);
    std::cout << "[PASS] short reply and I/O failure rejected\n";
}

}  // namespace

int main() {
    test_live_gate_on_reply();
    test_gate_off_reply();
    test_wrong_abi_is_rejected();
    test_bad_reply_shape_is_rejected();
    std::cout << "all Hello decode tests passed\n";
    return 0;
}
