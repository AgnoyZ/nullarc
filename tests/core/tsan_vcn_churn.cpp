// SPDX-License-Identifier: MIT
// tsan_vcn_churn.cpp — one Device, six connections, six decode threads plus a stats reader, under ThreadSanitizer.
// Each thread owns one connection and one context: submit a short burst, wait for the newest sequence, release and
// re-create, forever until the iteration budget runs out. Concurrency that must be safe: the device-wide sequence
// and fence counters, the shared kernel ring (serialized by the submit lock), the power reference count across
// create/release from different connections, and lock-free getters against lock-held mutation. TSan must report 0
// races; afterwards every connection is closed and the device must be back to 0 contexts, 0 power references and
// powered down.
#include <atomic>
#include <thread>
#include <vector>

#include "os_sim_harness.h"

#include "vcn/vcn_device.h"

using namespace phx;

// The shell resolves the client VA to an MC address before the Device; every admitted submit here carries one.
constexpr uint64_t kIbMc = 0x0000000080000000ull;

namespace {

constexpr int kConns = 6;
constexpr int kLoops = 3000;

struct FakeBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    std::atomic<uint32_t> ups{0}, downs{0}, kicks{0}, programs{0};
    // The engine consumes each 64-dword packet as it is kicked, so the read pointer tracks the Device's write pointer
    // (both reset to 0 whenever the block boots).
    std::atomic<uint32_t> rptr{0};

    Status powerUp() override {
        ups.fetch_add(1, std::memory_order_relaxed);
        rptr.store(0, std::memory_order_relaxed);
        return Status::Ok;
    }
    Status powerDown() override {
        downs.fetch_add(1, std::memory_order_relaxed);
        rptr.store(0, std::memory_order_relaxed);
        return Status::Ok;
    }
    Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fd) override {
        *kva = ring;
        *dw = 1024;
        *mc = 0x8000000000ull;
        *va = 0x900000ull;
        *fd = 1024;
        return Status::Ok;
    }
    Status kick(uint64_t) override {
        kicks.fetch_add(1, std::memory_order_release);
        rptr.fetch_add(64, std::memory_order_relaxed);
        return Status::Ok;
    }
    Status ringRptr(uint32_t *out) override {
        *out = rptr.load(std::memory_order_relaxed);
        return Status::Ok;
    }
    Status programVmid(uint32_t, uint64_t) override {
        programs.fetch_add(1, std::memory_order_relaxed);
        return Status::Ok;
    }
    // Every accepted submission is kicked exactly once, so the fired count is the newest completed sequence.
    uint32_t fenceValue() override { return kicks.load(std::memory_order_acquire); }
};

phxn_vcn_ctx_in ctxIn() {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = 0x68766331u;
    in.coded_width = 320;
    in.coded_height = 240;
    in.bit_depth = 8;
    in.dpb_slots = 2;
    in.flags = PHXN_VCN_F_GPUVM;
    return in;
}

phxn_vcn_submit_in submitIn(uint32_t handle, uint64_t slot) {
    phxn_vcn_submit_in in{};
    in.handle = handle;
    in.ib_dwords = 16;
    in.ib_va = 0x20000 + (slot & 0xFF) * 0x100;
    in.timeout_ms = 1000;
    return in;
}

} // namespace

int main() {
    struct phx_os_pci_info info{};
    info.bar5_len = 1u << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.mmio_dwords = 4096;
    phx_os_sim_configure(os, &cfg);

    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x81000000ull, 403600);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> submits{0}, waits{0}, creations{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kConns; t++) {
        threads.emplace_back([&, t] {
            const uint32_t conn = static_cast<uint32_t>(t + 1);
            vcn::CtxInfo ci{};
            ci.vmid = static_cast<uint32_t>(8 + (t & 7));
            ci.pageTableBase = 0x100000ull + (uint64_t(t) << 16);
            ci.pid = static_cast<uint32_t>(5000 + t);
            for (int i = 0; i < kLoops; i++) {
                uint32_t h = 0;
                phxn_vcn_ctx_out co{};
                const Status cs = dev.create(conn, ctxIn(), ci, false, false, &h, &co);
                CHECK(cs == Status::Ok);
                creations.fetch_add(1, std::memory_order_relaxed);
                uint32_t last = 0;
                for (uint32_t k = 0; k < 4; k++) {
                    phxn_vcn_submit_out so{};
                    Status s = dev.submit(conn, submitIn(h, uint64_t(i) * 4 + k), true, true, kIbMc, &so);
                    while (s == Status::Busy) {   // never expected with 4 in flight, but a Busy is a legal refusal
                        phxn_vcn_wait_in wi{};
                        wi.handle = h;
                        wi.fence_seq = last;
                        wi.timeout_ms = 1000;
                        phxn_vcn_wait_out wo{};
                        CHECK(dev.wait(conn, wi, true, &wo) == Status::Ok);
                        s = dev.submit(conn, submitIn(h, uint64_t(i) * 4 + k), true, true, kIbMc, &so);
                    }
                    CHECK(s == Status::Ok);
                    last = so.fence_seq;
                    submits.fetch_add(1, std::memory_order_relaxed);
                }
                phxn_vcn_wait_in wi{};
                wi.handle = h;
                wi.fence_seq = last;
                wi.timeout_ms = 1000;
                phxn_vcn_wait_out wo{};
                CHECK(dev.wait(conn, wi, true, &wo) == Status::Ok);
                CHECK_EQ(wo.state, 0u);
                waits.fetch_add(1, std::memory_order_relaxed);
                phxn_vcn_stats_out st{};
                dev.stats(conn, h, &st);
                CHECK_EQ(st.decodes, 4ull);
                CHECK(dev.release(conn, h) == Status::Ok);
            }
            dev.clientClose(conn);
        });
    }

    // Lock-free getters and the device-wide stats race the decode threads for the whole run.
    std::thread reader([&] {
        uint64_t last = 0;
        while (!stop.load(std::memory_order_acquire)) {
            phxn_vcn_stats_out st{};
            dev.stats(0, 0, &st);
            const uint64_t d = dev.decodes();
            CHECK(d >= last);   // monotonic under concurrent mutation
            last = d;
            (void)dev.errors();
            (void)dev.ctxActive();
            (void)dev.powerRef();
            CHECK(dev.powerRef() <= uint64_t(kConns + 1));
        }
    });

    for (auto &th : threads) th.join();
    stop.store(true, std::memory_order_release);
    reader.join();

    CHECK_EQ(dev.ctxActive(), 0u);
    CHECK_EQ(dev.powerRef(), 0u);
    CHECK(!dev.powered());
    CHECK_EQ(dev.errors(), 0ull);
    CHECK_EQ(dev.resets(), 0u);
    CHECK_EQ(dev.decodes(), submits.load(std::memory_order_relaxed));
    CHECK_EQ(waits.load(std::memory_order_relaxed), uint64_t(kConns) * kLoops);
    CHECK(creations.load(std::memory_order_relaxed) == uint64_t(kConns) * kLoops);
    // The block is shared: it booted at least once and every boot was matched by a stop once all contexts were gone.
    CHECK(be.ups.load(std::memory_order_relaxed) >= 1u);
    CHECK_EQ(be.ups.load(std::memory_order_relaxed), be.downs.load(std::memory_order_relaxed));

    dev.destroy();
    phx_os_ctx_destroy(os);
    printf("tsan_vcn_churn: OK (%llu submits across %d connections)\n", (unsigned long long)submits.load(), kConns);
    return 0;
}
