// SPDX-License-Identifier: MIT
// test_os_iface_sim.cpp — the sim backend itself (G2): FakeMMIO hooks + write log, the HDP-before-doorbell
// assert, the fake physical allocator (SYS_PAGES / CONTIG with the 40-bit mask and the 64 KiB cap), the mem_import
// registry, the leak tracker, the deterministic clock, the rate-capped log, the sysctl registry, the dirty-cache
// model (WC window + WB_INV publishes + close counts dirty lines), and the EFI map consuming copy.
#include <cerrno>
#include <pthread.h>
#include <string>
#include <vector>

#include "os_sim_harness.h"

using namespace phx;
using namespace phx::test;

static void testMmioAndWriteLog() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    phx_os_mmio_write(os, 0x10, 0x12345678);
    CHECK_EQ(phx_os_mmio_read(os, 0x10), 0x12345678u);
    // a hook on a register replaces its storage
    struct HookState { uint32_t v; int writes; } hs{7, 0};
    phx_os_sim_mmio_hook(os, 0x20, [](void *u) -> uint32_t { return static_cast<HookState *>(u)->v; },
                         [](void *u, uint32_t v) { static_cast<HookState *>(u)->v = v; static_cast<HookState *>(u)->writes++; }, &hs);
    phx_os_mmio_write(os, 0x20, 99);
    CHECK_EQ(hs.v, 99u); CHECK_EQ(hs.writes, 1);
    CHECK_EQ(phx_os_mmio_read(os, 0x20), 99u);
    CHECK_EQ(phx_os_sim_mmio_read_count(os, 0x20), 1u);
    // the write log drains in order
    uint32_t reg[8], val[8];
    CHECK_EQ(phx_os_sim_mmio_write_log(os, reg, val, 8), 2u);
    CHECK_EQ(reg[0], 0x10u); CHECK_EQ(val[0], 0x12345678u);
    CHECK_EQ(reg[1], 0x20u); CHECK_EQ(val[1], 99u);
    CHECK_EQ(phx_os_sim_mmio_write_log(os, reg, val, 8), 0u);   // drained
    uint32_t obj; uint64_t bytes;
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
}

static void testAllocator() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    phx_os_mem *a = nullptr, *b = nullptr, *c = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 8192, 4096, &a), 0);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_CONTIG, 4096, 4096, &b), 0);
    CHECK(a && b);
    struct phx_os_mem_info ia{}, ib{};
    CHECK_EQ(phx_os_mem_info(os, a, 0, &ia), 0);
    CHECK_EQ(phx_os_mem_info(os, b, 0, &ib), 0);
    CHECK_EQ(ia.bytes, 8192ull); CHECK_EQ(ia.kind, PHX_OS_MEM_SYS_PAGES);
    CHECK(ia.kva != nullptr);
    // CONTIG: physically contiguous under the GPUVM 40-bit physical mask, never larger than 64 KiB
    CHECK_EQ(ib.kind, PHX_OS_MEM_CONTIG);
    CHECK_EQ(ib.phys & ~PHX_OS_CONTIG_ADDR_MASK, 0ull);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_CONTIG, PHX_OS_CONTIG_MAX_BYTES + 4096, 4096, &c), 1);
    CHECK(c == nullptr);
    // SYS_PAGES memory is zeroed on allocation
    CHECK_EQ(static_cast<uint8_t *>(ia.kva)[0], 0u);
    CHECK_EQ(static_cast<uint8_t *>(ia.kva)[8191], 0u);
    // fault injection: the Nth allocation from now fails
    phx_os_sim_fail_next_alloc(os, 1);
    phx_os_mem *d = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 4096, 4096, &d), 1);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 4096, 4096, &d), 0);
    uint32_t obj; uint64_t bytes;
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 3u); CHECK_EQ(bytes, 8192ull + 4096 + 4096);
    phx_os_mem_free(os, a); phx_os_mem_free(os, b); phx_os_mem_free(os, d);
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
}

static void testImport() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    // the caller's pages: a plain buffer the "task" owns. The registry pins it; free unpins and counts.
    uint8_t *page = nullptr;
    CHECK_EQ(posix_memalign(reinterpret_cast<void **>(&page), 4096, 4096), 0);   // the ABI: a page-aligned host VA
    page[0] = 0xAB;
    // an unaligned import is refused
    phx_os_mem *bad = nullptr;
    CHECK_EQ(phx_os_mem_import(os, reinterpret_cast<uint64_t>(page) + 64, 4096, (void *)1, &bad), 1);
    phx_os_mem *m = nullptr;
    CHECK_EQ(phx_os_mem_import(os, reinterpret_cast<uint64_t>(page), 4096, (void *)1, &m), 0);
    CHECK(m);
    struct phx_os_mem_info info2{};
    CHECK_EQ(phx_os_mem_info(os, m, 0, &info2), 0);
    CHECK_EQ(info2.bytes, 4096ull);
    CHECK_EQ(info2.kva, nullptr);   // the kernel never reads a host import through a kernel VA
    uint32_t obj; uint64_t bytes;
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 1u);
    phx_os_mem_free(os, m);
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u);
    CHECK_EQ(page[0], 0xAB);   // untouched
    free(page);
    phx_os_ctx_destroy(os);
}

static void testClockAndLog() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    const uint64_t t0 = phx_os_time_ns(os);
    phx_os_sim_advance(os, 1500);
    CHECK_EQ(phx_os_time_ns(os), t0 + 1500);
    // sleep_us advances the fake clock deterministically
    phx_os_sleep_us(os, 2000);
    CHECK_EQ(phx_os_time_ns(os), t0 + 1500 + 2000 * 1000);
    // the log is rate-capped: beyond the cap the oldest line is overwritten and the drop counted
    for (int i = 0; i < 500; i++) phx_os_log(os, PHX_OS_LOG_INFO, "line %d", i);
    char dump[65536];
    const uint32_t n = phx_os_sim_log_dump(os, dump, sizeof(dump));
    CHECK(n > 0);
    std::string s(dump, n);
    CHECK(s.find("line 499") != std::string::npos);
    CHECK(s.find("line 0\n") == std::string::npos);   // overwritten: the ring keeps only the newest lines
    CHECK(phx_os_sim_log_dropped(os) > 0);
    phx_os_ctx_destroy(os);
}

static void testSysctlRegistry() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    static int v1 = 1; static int64_t v2 = 2;
    struct phx_os_sysctl_def defs[2] = {{"phx_one", 'i', &v1, "one"}, {"phx_two", 'q', &v2, "two"}};
    CHECK_EQ(phx_os_sysctl_register(os, defs, 2), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), 2u);
    // a duplicate name is refused and registers nothing
    struct phx_os_sysctl_def dup[1] = {{"phx_one", 'i', &v1, "again"}};
    CHECK_EQ(phx_os_sysctl_register(os, dup, 1), 1);
    CHECK_EQ(phx_os_sim_sysctl_count(os), 2u);
    phx_os_ctx_destroy(os);
}

static void testDirtyCacheModel() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.dirty_cache = 1; cfg.mmio_dwords = 0; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    const uint64_t kCarve = 0x200000000ull, kBytes = 64ull << 10;
    phx_os_sim_carveout_set(os, kCarve, kBytes);
    // the GPU sees zeros
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0u);
    // a WC window (page-sized, as zeroUmaRange insists): opening it marks every 64-byte line it covers dirty (a
    // WC mapping's stores sit in the lines until clflush), so the GPU does not see ANY of them until WB_INV.
    phx_os_mem *win = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &win), 0);
    CHECK_EQ(phx_os_sim_dirty_lines(os), 64u);
    // a non-page-sized window is refused, like zeroUmaRange refuses a non-page-multiple range
    phx_os_mem *odd = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 128, kCarve, &odd), 1);
    struct phx_os_mem_info wi{};
    CHECK_EQ(phx_os_mem_info(os, win, 0, &wi), 0);
    CHECK(wi.kva != nullptr);
    volatile uint8_t *va = static_cast<volatile uint8_t *>(wi.kva);
    va[0] = 0x5A; va[64] = 0x5B;
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0u);   // still hidden
    CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WB_INV, wi.kva, 4096), 0);
    CHECK_EQ(phx_os_sim_dirty_lines(os), 0u);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0x5Au);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[64], 0x5Bu);
    phx_os_mem_free(os, win);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 0u);   // it was flushed before close: the live fix
    // closing a window with lines still dirty counts them: the zeroUmaRange / S4-restore bug pattern
    phx_os_mem *win2 = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &win2), 0);
    struct phx_os_mem_info wi2{};
    CHECK_EQ(phx_os_mem_info(os, win2, 0, &wi2), 0);
    static_cast<volatile uint8_t *>(wi2.kva)[10] = 1;
    phx_os_mem_free(os, win2);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 64u);   // all 64 lines of the window were still dirty
    // a partial WB_INV leaves the rest dirty and visible to the GPU only after the fact
    phx_os_mem *win3 = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &win3), 0);
    struct phx_os_mem_info wi3{};
    CHECK_EQ(phx_os_mem_info(os, win3, 0, &wi3), 0);
    phx_os_cache_maint(os, PHX_OS_CACHE_WB_INV, wi3.kva, 128);
    phx_os_mem_free(os, win3);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 64u + 62u);
    // a WC_ALIAS over memory outside the carve-out is refused
    phx_os_mem *bad = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve + kBytes, &bad), 1);
    uint32_t obj; uint64_t bytes;
    phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u);
    phx_os_ctx_destroy(os);
}

static void testHdpFlush() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    phx_os_sim_set_hdp_flush_dword(os, 0x1234);
    CHECK_EQ(phx_os_mmio_read(os, 0x1234), 0u);   // (plain storage: the dword is a FakeMMIO register)
    CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0), 0);
    CHECK_EQ(phx_os_sim_hdp_flush_count(os), 1u);
    uint32_t reg[4], val[4];
    const uint32_t n = phx_os_sim_mmio_write_log(os, reg, val, 4);
    CHECK_EQ(n, 1u); CHECK_EQ(reg[0], 0x1234u);
    CHECK_EQ(phx_os_sim_mmio_read_count(os, 0x0DE3), 1u);   // GRBM_STATUS read-back
    phx_os_ctx_destroy(os);
}

static void testHdpBeforeDoorbell() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 0;   // record, do not abort: this test asserts the violation IS recorded
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_doorbell_reg(os, 0x100);
    phx_os_sim_reset_violation(os);
    // a doorbell with no HDP flush since the previous one: counted + recorded
    phx_os_mmio_write(os, 0x100, 1);
    CHECK_EQ(phx_os_sim_doorbell_without_hdp(os), 1u);
    const phx_os_sim_violation *v = phx_os_sim_last_violation(os);
    CHECK(v && v->kind == 3);
    // the live gpuSubmit order: hdpFlush() then the doorbell -> clean
    phx_os_sim_reset_violation(os);
    CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0), 0);
    phx_os_mmio_write(os, 0x100, 2);
    CHECK_EQ(phx_os_sim_doorbell_without_hdp(os), 1u);
    CHECK(phx_os_sim_last_violation(os) == nullptr);
    // a second doorbell without a new flush is again a violation (the flush is consumed per doorbell)
    phx_os_mmio_write(os, 0x100, 3);
    CHECK_EQ(phx_os_sim_doorbell_without_hdp(os), 2u);
    phx_os_ctx_destroy(os);
}

static void testEfiMapConsumingCopy() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK_EQ(phx_os_bootargs_efi_map(os, nullptr, 0), 0u);   // none injected
    std::vector<phx_os_efi_desc> d(40);
    for (uint32_t i = 0; i < 40; i++) { d[i].physical = i * 4096ull; d[i].pages = 1; d[i].type = 0; d[i].map_physical = 0x1000; }
    phx_os_sim_set_efi_map(os, d.data(), 40);
    CHECK_EQ(phx_os_bootargs_efi_map(os, nullptr, 0), 40u);
    phx_os_efi_desc out[16];
    CHECK_EQ(phx_os_bootargs_efi_map(os, out, 16), 16u);
    CHECK_EQ(out[0].physical, 0ull);
    CHECK_EQ(phx_os_bootargs_efi_map(os, out, 16), 16u);
    CHECK_EQ(out[0].physical, 16u * 4096ull);   // the cursor advanced
    CHECK_EQ(phx_os_bootargs_efi_map(os, out, 16), 8u);
    CHECK_EQ(out[0].physical, 32u * 4096ull);
    CHECK_EQ(phx_os_bootargs_efi_map(os, out, 16), 0u);   // exhausted
    phx_os_bootargs_efi_map(os, nullptr, 0);                 // reset
    CHECK_EQ(phx_os_bootargs_efi_map(os, out, 16), 16u);
    CHECK_EQ(out[0].physical, 0ull);
    phx_os_ctx_destroy(os);
}

// Stage 10F: PHX_OS_MEM_WB_ALIAS, the VCN arena's long-lived write-back mapping. It is a CPU mapping of GPU-visible
// memory, so the SAME dirty-cache model applies as for WC_ALIAS: an upload is not GPU-visible until WB_INV, and a
// readback must clflush (write back + invalidate) before the load or it returns the pre-window snapshot.
static void testWbAliasDirtyModel() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.dirty_cache = 1; cfg.mmio_dwords = 0; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    const uint64_t kCarve = 0x400000000ull, kBytes = 64ull << 10;
    phx_os_sim_carveout_set(os, kCarve, kBytes);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0u);

    // (1) an upload with NO WB_INV leaves every covered line dirty and the GPU still reads the old bytes.
    phx_os_mem *win = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WB_ALIAS, 4096, kCarve, &win), 0);
    CHECK_EQ(phx_os_sim_dirty_lines(os), 64u);   // opening a WB window marks its lines dirty, like a WC window
    struct phx_os_mem_info wi{};
    CHECK_EQ(phx_os_mem_info(os, win, 0, &wi), 0);
    CHECK(wi.kva != nullptr);
    CHECK_EQ(wi.phys, kCarve);                   // kind-aware: the range's physical base
    volatile uint8_t *va = static_cast<volatile uint8_t *>(wi.kva);
    va[0] = 0xA5; va[4095] = 0x5A;
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0u);       // still hidden
    phx_os_mem_free(os, win);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 64u);     // the missing publish is caught

    // (2) upload WITH WB_INV: zero dirty lines, every byte GPU-visible, a clean close.
    phx_os_sim_reset_wc_closed_dirty_lines(os);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WB_ALIAS, 4096, kCarve, &win), 0);
    CHECK_EQ(phx_os_mem_info(os, win, 0, &wi), 0);
    va = static_cast<volatile uint8_t *>(wi.kva);
    va[0] = 0x11; va[64] = 0x22; va[4095] = 0x33;
    CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WB_INV, wi.kva, 4096), 0);
    CHECK_EQ(phx_os_sim_dirty_lines(os), 0u);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0x11u);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[64], 0x22u);
    CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[4095], 0x33u);

    // (3) readback: the GPU writes into the arena AFTER the long-lived window was opened. A plain load still sees
    // the snapshot; FLUSH_LINE (clflush: write back + invalidate) makes the next load fetch the GPU's bytes.
    const uint8_t gpu[8] = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    phx_os_sim_carveout_gpu_write(os, 128, gpu, sizeof(gpu));
    CHECK_EQ(static_cast<uint8_t>(va[128]), 0u);             // stale snapshot, as a cached load would be
    CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, static_cast<uint8_t *>(wi.kva) + 128, sizeof(gpu)), 0);
    CHECK_EQ(static_cast<uint8_t>(va[128]), 0xDEu);         // fresh, now that the line was invalidated
    CHECK_EQ(static_cast<uint8_t>(va[131]), 0xEFu);
    CHECK_EQ(static_cast<uint8_t>(va[132]), 1u);
    phx_os_mem_free(os, win);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 0u);

    // (4) the same range checks as WC_ALIAS: page multiples only, and only inside the carve-out.
    phx_os_mem *odd = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WB_ALIAS, 128, kCarve, &odd), 1);
    phx_os_mem *bad = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WB_ALIAS, 4096, kCarve + kBytes, &bad), 1);
    // mem_info reports the page containing a non-zero offset for this contiguous kind.
    phx_os_mem *win2 = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WB_ALIAS, 8192, kCarve, &win2), 0);
    struct phx_os_mem_info wi2{};
    CHECK_EQ(phx_os_mem_info(os, win2, 4096, &wi2), 0);
    CHECK_EQ(wi2.phys, kCarve + 4096);
    phx_os_mem_free(os, win2);
    uint32_t obj; uint64_t bytes;
    phx_os_sim_leaks(os, &obj, &bytes);
    CHECK_EQ(obj, 0u);
    phx_os_ctx_destroy(os);
}

int main() {
    testMmioAndWriteLog();
    testAllocator();
    testImport();
    testClockAndLog();
    testSysctlRegistry();
    testDirtyCacheModel();
    testWbAliasDirtyModel();
    testHdpFlush();
    testHdpBeforeDoorbell();
    testEfiMapConsumingCopy();
    printf("test_os_iface_sim: OK\n");
    return 0;
}
