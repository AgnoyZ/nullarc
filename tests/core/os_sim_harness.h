// SPDX-License-Identifier: MIT
// os_sim_harness.h — the bottom layer of the tests/core harness: the assertions and nothing of core/mm. It is
// what the OS-contract test (test_os_iface_sim) builds on, so that test compiles against the contract and its
// simulator backend alone. harness.h includes it and adds the device (FakeGpu, SimDev) the core/mm tests use.
//
// Userspace-only (ASan/UBSan/TSan, libc++ allowed): tests may use std::, core/ may not.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "os_iface.h"
#include "os_iface_sim.h"

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    std::exit(1); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) { \
    fprintf(stderr, "CHECK FAILED %s:%d: %s == %s  (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
            (long long)_a, (long long)_b); std::exit(1); } } while (0)

namespace phx {
namespace test {

} // namespace phx::test
} // namespace phx
