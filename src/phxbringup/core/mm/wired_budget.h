// SPDX-License-Identifier: MIT
// wired_budget.h — the all-client wired-memory budget (faithful port of upstream PR #17, tools/upstream34_layout/
// apu_mem_budgets.py: gMemBytes / gMemPeak / gMemCapMb / memCharge / memUncharge / memRefused).
//
// Counted: every BO the kernel wires for a client (the IOBufferMemoryDescriptor behind a CPU-visible, high-pool
// or GTT BO) and a host import (the caller's pages, prepared). NOT counted: a BO backed by the high-UMA pool —
// its bytes come from the carve-out, not from wired system RAM (charging them would refuse BOs while the machine
// still has RAM). Charged when the BO is certain to be made (a handle was found), given back if the kernel
// allocation then fails, given back when the backing is released (a zombie stays charged: its memory is still
// wired). One instance per device, shared by every client's BoTable; lock-free, as the original.
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"
#include "../phx_atomic.h"

namespace phx {
namespace mm {

// Refusal counters, one per limit that said no, so a "VRAM full" in an app can be traced to the limit.
enum class Refusal : uint32_t {
    Vis = 0, Hi, Gtt, Cap, Handles, Maps, Pt, Alloc, Host,
    Count
};
static constexpr uint32_t kRefusalCount = static_cast<uint32_t>(Refusal::Count);

// Per-client pools (#17's values; the baseline's are half these, see Budgets in the shell).
static constexpr uint64_t kVisTotal  = 1024ull << 20;
static constexpr uint64_t kHiTotal   = 3072ull << 20;
static constexpr uint64_t kGttCap    = 2048ull << 20;
static constexpr uint64_t kGttMaxBo  = 512ull << 20;
static constexpr uint64_t kHostCap   = 4096ull << 20;
static constexpr uint64_t kHostMaxBo = 1024ull << 20;
static constexpr int      kDefaultCapMb = 6144;

class WiredBudget {
public:
    // os may be NULL (no logging). The log callback is used instead of phx_os_log when set, so the sim tests can
    // capture refusal lines without a ctx.
    typedef void (*LogFn)(void *user, const char *line);
    void init(phx_os_ctx *os, LogFn log = nullptr, void *logUser = nullptr) {
        os_ = os; logFn_ = log; logUser_ = logUser;
    }

    // Reserves size from the all-client total before anything is allocated; false (counted in Cap) when the cap
    // says no, in which case nothing is reserved. The bytes are taken first and given back if that passes the cap,
    // so two clients allocating at once cannot both be told yes against a total the other has not added to yet.
    bool charge(uint64_t size, bool isCompositor = false) {
        // The counters are int64: a size above INT64_MAX would become negative after the cast and turn the
        // reservation (and the later -bytes release) into wrap-around. Refuse it before touching the counters.
        if (size > static_cast<uint64_t>(INT64_MAX)) {
            refused(Refusal::Cap, "phx_mem_cap_mb", size);
            return false;
        }
        const int capMb = phx::atomic_load_i32(&capMb_);
        const int64_t bytes = static_cast<int64_t>(size);
        const int64_t now = phx::atomic_fetch_add_i64(&bytes_, bytes) + bytes;
        uint64_t effectiveCap = capMb > 0 ? (static_cast<uint64_t>(capMb) << 20) : 0;
        if (capMb > 0 && !isCompositor) {
            const int32_t reserveMb = phx::atomic_load_i32(&compositorReserveMb_);
            if (reserveMb > 0) {
                const uint64_t capBytes = static_cast<uint64_t>(capMb) << 20;
                const uint64_t reserveBytes = reserveMb >= capMb ? capBytes : static_cast<uint64_t>(reserveMb) << 20;
                effectiveCap = capBytes - reserveBytes;
            }
        }
        if (capMb > 0 && static_cast<uint64_t>(now) > effectiveCap) {
            phx::atomic_fetch_add_i64(&bytes_, -bytes);
            refused(Refusal::Cap, "phx_mem_cap_mb", size);
            return false;
        }
        for (int64_t peak = phx::atomic_load_i64(&peak_); now > peak; peak = phx::atomic_load_i64(&peak_))
            if (phx::atomic_cas_i64(&peak_, peak, now))
                break;
        return true;
    }

    // Gives reserved bytes back. A release is only ever paired with a charge, but a counter that could go below
    // zero would wrap to a huge unsigned total and refuse everything after: so it is held at zero, and logged.
    void uncharge(uint64_t size) {
        const int64_t bytes = static_cast<int64_t>(size);
        for (int64_t now = phx::atomic_fetch_add_i64(&bytes_, -bytes) - bytes; now < 0; now = phx::atomic_load_i64(&bytes_))
            if (phx::atomic_cas_i64(&bytes_, now, 0)) {
                if (phx::atomic_fetch_add_i32(&logged_, 1) < 32)
                    logf("phx_mem_bytes was %lld bytes below zero: a release had no charge", static_cast<long long>(-now));
                break;
            }
    }

    void refused(Refusal r, const char *why, uint64_t size) {
        phx::atomic_fetch_add_i32(&refusals_[static_cast<uint32_t>(r)], 1);
        // the first 32 are logged (externalMethod runs on the caller's thread in the kext; here no proc name)
        if (phx::atomic_fetch_add_i32(&logged_, 1) < 32)
            logf("%s refused %llu KiB (all clients have %lld MiB wired, cap %d MiB)", why,
                 static_cast<unsigned long long>(size >> 10),
                 static_cast<long long>(phx::atomic_load_i64(&bytes_) >> 20), phx::atomic_load_i32(&capMb_));
    }

    // debug.phx_mem_bytes / phx_mem_peak / phx_mem_cap_mb / phx_mem_ref_*
    int64_t bytes() const { return phx::atomic_load_i64(&bytes_); }
    int64_t peak()  const { return phx::atomic_load_i64(&peak_); }
    int32_t capMb() const { return phx::atomic_load_i32(&capMb_); }
    void   setCapMb(int32_t mb) { phx::atomic_store_i32(&capMb_, mb); }
    int32_t compositorReserveMb() const { return phx::atomic_load_i32(&compositorReserveMb_); }
    void setCompositorReserveMb(int32_t mb) { phx::atomic_store_i32(&compositorReserveMb_, mb < 0 ? 0 : mb); }
    int32_t refusals(Refusal r) const { return phx::atomic_load_i32(&refusals_[static_cast<uint32_t>(r)]); }

    // Fills defs[0..12) with the debug.phx_mem_* block (bytes, peak, cap_mb, ref_vis..ref_host): the shell
    // registers it with phx_os_sysctl_register. Returns the count written (12), or 0 when defs is too small.
    uint32_t fillSysctls(struct phx_os_sysctl_def *defs, uint32_t max);

private:
    void logf(const char *fmt, ...);
    phx_os_ctx *os_ = nullptr;
    LogFn       logFn_ = nullptr;
    void       *logUser_ = nullptr;
    int64_t     bytes_ = 0;
    int64_t     peak_ = 0;
    int32_t     capMb_ = kDefaultCapMb;
    int32_t     compositorReserveMb_ = 0;
    int32_t     logged_ = 0;
    int32_t     refusals_[kRefusalCount] = {};
};

} // namespace phx::mm
} // namespace phx
