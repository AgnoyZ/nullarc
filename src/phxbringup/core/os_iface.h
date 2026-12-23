// SPDX-License-Identifier: MIT
// os_iface.h — the thin OS abstraction every part of phx_core talks to. C linkage, no IOKit, no XNU, no STL,
// no exceptions, no RTTI. Two backends implement it: backend_iokit.cpp (the real kext) and backend_sim.cpp
// (user space, compiled with ASan/UBSan/TSan). Nothing else under core/ may call an OS service directly.
//
// Contract rules (checked by tools/check_core_arch.py, gate G1):
//   * at most 20 phx_os_* functions (20 today, so the contract is CLOSED: a new primitive replaces one),
//     excluding phx_os_ctx_create / phx_os_ctx_destroy;
//   * nothing that can block (mem_alloc, mem_import, mem_free, sleep_us, mutex_sleep, timer_periodic) may be
//     called while the calling thread holds ANY phx_os_mutex: the sim backend records a violation (and by
//     default aborts) so a mistake is caught offline, not as a kernel panic;
//   * delay_us spins and is allowed under a mutex, for at most PHX_OS_MAX_DELAY_UNDER_LOCK_US.
//
// Lock ranks (the verified DAG of the live kext, blueprint §1.4). A thread may hold locks only in increasing
// rank, and the leaf ranks (Smu, Rlc) may not be held together with anything else or with each other:
//
//     Client(1) -> Gpu(2) -> Uma(3)
//     Gpu(2)   -> Telemetry(3)
//     Smu(leaf)     Rlc(leaf)      (independent of each other and of the three above)
//
// backend_sim asserts this on every lock; backend_iokit carries the rank for documentation and the shell.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- memory kinds -------------------------------------------------------------------------------------------
enum {
    PHX_OS_MEM_SYS_PAGES = 1,   // scattered system pages the GPU maps snooped (user BOs)
    PHX_OS_MEM_CONTIG    = 2,   // physically contiguous, address-masked (page-table chunks; small)
    PHX_OS_MEM_WC_ALIAS  = 3,   // transient write-combining map of a physical range (zero a UMA range, S4 copy);
                                 //   mem_alloc takes the PHYSICAL address in `align` (a mapping has no alignment)
    PHX_OS_MEM_WB_ALIAS  = 4,   // long-lived write-BACK cacheable map of a physical range (the VCN coherent arena);
                                 //   mem_alloc takes the PHYSICAL address in `align` (a mapping has no alignment).
                                 //   The map is cacheable host DRAM: a store is not GPU-visible until
                                 //   PHX_OS_CACHE_WB_INV over the written range, and a GPU store is not CPU-visible
                                 //   until PHX_OS_CACHE_FLUSH_LINE over the read range.
};
#define PHX_OS_CONTIG_MAX_BYTES   (64ull * 1024ull)    // one page-table chunk; never larger
#define PHX_OS_CONTIG_ADDR_MASK   0x0000FFFFFFFFF000ull   // the GPUVM physical-address mask (kPtAddrMask)
#define PHX_OS_PAGE_BYTES         4096ull

// ---- cache coherence ----------------------------------------------------------------------------------------
enum {
    PHX_OS_CACHE_FLUSH_LINE = 1,     // clflush over [kva, kva+bytes) in 64-byte steps, then mfence (flushBos, flushLine)
    PHX_OS_CACHE_WB_INV     = 2,     // write back + invalidate a range: clflush, mfence, sfence (zeroUmaRange fix, S4 restore)
    PHX_OS_CACHE_WC_DRAIN   = 3,     // ring submission drain: sfence, read-back at kva, HDP flush, mfence (gpuSubmit L936-945);
                                     //   `bytes` is ignored for this op
};

// ---- lock ranks ---------------------------------------------------------------------------------------------
typedef enum phx_os_lock_rank {
    PHX_OS_RANK_NONE         = 0,    // a mutex outside the DAG (backend-internal or shell-only)
    PHX_OS_RANK_CLIENT       = 1,
    PHX_OS_RANK_GPU          = 2,
    PHX_OS_RANK_UMA          = 3,
    PHX_OS_RANK_TELEMETRY    = 3,
    PHX_OS_RANK_SMU          = 8,    // leaf: must be the only lock held
    PHX_OS_RANK_RLC          = 9,    // leaf: must be the only lock held
} phx_os_lock_rank;

#define PHX_OS_MAX_DELAY_UNDER_LOCK_US   2000u

// ---- log levels ---------------------------------------------------------------------------------------------
enum { PHX_OS_LOG_ERROR = 0, PHX_OS_LOG_INFO = 1, PHX_OS_LOG_DEBUG = 2 };

// ---- opaque types -------------------------------------------------------------------------------------------
typedef struct phx_os_ctx     phx_os_ctx;
typedef struct phx_os_mem     phx_os_mem;
typedef struct phx_os_mutex   phx_os_mutex;

// ---- kernel entropy hook -----------------------------------------------------------------------------------
// Fills `buf` with `len` bytes from the platform CSPRNG and returns true only after a full fill. This is a
// callback, not a phx_os_* primitive: gate G1 (tools/check_core_arch.py R4) closes the contract at 20 names, so
// entropy is injected by the shell (read_random in PhxBringupService.cpp) and by host tests through
// SurfaceShare::init(). Keeping it a function pointer also lets a test prove fail-closed behaviour with a
// source that cannot fill (and never requires a live CSPRNG for a deterministic test).
typedef bool (*phx_random_bytes_fn)(void *ctx, void *buf, size_t len);

// ---- context -----------------------------------------------------------------------------------------------
struct phx_os_pci_info {
    uint16_t vendor, device, revision, subsys_v, subsys_d;
    uint64_t bar0_phys, bar0_len;     // framebuffer aperture
    uint64_t bar2_len;                // doorbells
    uint64_t bar5_len;                // MMIO (dwords = bar5_len / 4)
};
#define PHX_OS_STATIC_ASSERT_SIZE(type, bytes) \
    static_assert(sizeof(type) == (bytes), #type " must be " #bytes " bytes: it crosses a layer boundary")
PHX_OS_STATIC_ASSERT_SIZE(struct phx_os_pci_info, 48);

// One typed EFI memory-map descriptor as the kernel's boot_args carries it (x86_64, 40 bytes): the fields
// phx::uma::classifyBootMap reads, plus the map's own physical address so the copy is self-describing. Delivered
// as VALUES: the raw PE_state.bootArgs pointer never leaves the backend, so core/ sees no kernel struct (§4.1).
struct phx_os_efi_desc {
    uint64_t physical;     // byte address
    uint64_t pages;        // count of 4 KiB pages
    uint32_t type;         // EFI memory type (0 = conventional, 7 = reserved ...)
    uint64_t attributes;      // EFI memory attributes (the runtime bit is bit 63)
    uint64_t map_physical;    // the map's own physical address (boot_args +1032), repeated in every descriptor so
                              // the copy alone satisfies classifyBootMap's mapAddress == mapPhysicalBase check
};
PHX_OS_STATIC_ASSERT_SIZE(struct phx_os_efi_desc, 40);   // = sizeof(EFI_MEMORY_DESCRIPTOR), the image it rebuilds

// ---- sysctl / timer -----------------------------------------------------------------------------------------
struct phx_os_sysctl_def {
    const char *name;      // "phx_uma_vram" (the "debug." prefix is the backend's)
    int         type;      // 'i' int32, 'q' int64
    void       *var;       // the variable the sysctl reads/writes
    const char *desc;
    // PHX_OS_SYSCTL_RD or 0 (read-write). Appended after the first four fields WITH a default member initializer, so
    // every existing aggregate initialiser ({name, type, var, desc}) stays valid and -Wmissing-field-initializers
    // stays quiet; the live kext's read-only counters (phx_hang_kills, phx_uma_vram_bytes, ...) must not accept a
    // write, and everything the tuning scripts write must. (This header is C++-only: it already uses static_assert.)
    uint32_t    flags = 0;
};
#define PHX_OS_SYSCTL_TYPE_INT   'i'
#define PHX_OS_SYSCTL_TYPE_QUAD  'q'
#define PHX_OS_SYSCTL_RD         0x1u    // read-only (CTLFLAG_RD); 0 = read-write (CTLFLAG_RW)

typedef void (*phx_os_timer_fn)(void *arg);

// =============================================================================================================
//  1-2  MMIO (BAR5, dword indexed)
// =============================================================================================================
// The aperture length in dwords is pci_info.bar5_len / 4, fixed at ctx creation: the shell validates register
// indices against it before calling, as readRegs()/writeReg() do today against mmio->getLength().
uint32_t phx_os_mmio_read (phx_os_ctx *ctx, uint32_t reg_dword);
void      phx_os_mmio_write(phx_os_ctx *ctx, uint32_t reg_dword, uint32_t value);

// =============================================================================================================
//  4-7  DMA-capable memory (alloc, free, info, import)
// =============================================================================================================
int  phx_os_mem_alloc  (phx_os_ctx *ctx, int kind, uint64_t bytes, uint64_t align, phx_os_mem **out);
void phx_os_mem_free   (phx_os_ctx *ctx, phx_os_mem *mem);
struct phx_os_mem_info {
    uint64_t bytes;        // the allocation's size
    uint64_t phys;         // the physical address of the page containing `offset` (SYS_PAGES may be scattered)
    void    *kva;          // the kernel's mapping, or NULL for host imports (WC_ALIAS: the write-combining map)
    int      kind;
};
PHX_OS_STATIC_ASSERT_SIZE(struct phx_os_mem_info, 32);
// Inspects a memory object at a byte offset. Any output pointer may be NULL to skip it.
int  phx_os_mem_info   (phx_os_ctx *ctx, const phx_os_mem *mem, uint64_t offset, struct phx_os_mem_info *out);
int  phx_os_mem_import (phx_os_ctx *ctx, uint64_t user_va, uint64_t bytes, void *task, phx_os_mem **out);

// =============================================================================================================
//  8-9  cache coherence (the exact instruction sequences the live kext uses): one primitive, three operations
// =============================================================================================================
int  phx_os_cache_maint(phx_os_ctx *ctx, int op, const void *kva, uint64_t bytes);
//   The backend owns the HDP-flush dword the live kext discovers at start (phx-hdp-flush-dword): WC_DRAIN writes
//   it and reads GRBM_STATUS (dword 0x0DE3) back, exactly as hdpFlush() does.
//   FLUSH_LINE and WB_INV are RANGED: bytes == 0 is an ERROR (non-zero return), because it issues no clflush at
//   all and used to be a silent success -- the live 6CDF4F65 RC1 (0 clflush for a 64 MiB page-table map).

// =============================================================================================================
//  10-14  mutex + condition (one primitive set; the sleep/wake pair is the condvar)
// =============================================================================================================
phx_os_mutex *phx_os_mutex_alloc(phx_os_ctx *ctx, const char *name, int rank);
void      phx_os_mutex_lock   (phx_os_mutex *m);
void      phx_os_mutex_unlock (phx_os_mutex *m);
// Sleeps on `event` while holding m; returns 0 when woken, 1 on timeout (timeout_ns = 0 waits forever).
int       phx_os_mutex_sleep  (phx_os_mutex *m, void *event, uint64_t timeout_ns);
void      phx_os_mutex_wake   (phx_os_mutex *m, void *event);
void      phx_os_mutex_free   (phx_os_mutex *m);

// =============================================================================================================
//  15-16  time
// =============================================================================================================
uint64_t phx_os_time_ns (phx_os_ctx *ctx);       // monotonic nanoseconds
void     phx_os_sleep_us(phx_os_ctx *ctx, uint32_t us);   // yields; never under a mutex
void     phx_os_delay_us(phx_os_ctx *ctx, uint32_t us);   // spins; allowed under a mutex <= PHX_OS_MAX_DELAY_UNDER_LOCK_US

// =============================================================================================================
//  17-18  bounded logging and sysctl registration
// =============================================================================================================
void phx_os_log(phx_os_ctx *ctx, int level, const char *fmt, ...);
int  phx_os_sysctl_register(phx_os_ctx *ctx, const struct phx_os_sysctl_def *defs, uint32_t count);

// =============================================================================================================
//  19  periodic timer (thread_call in the kernel; a pthread in the sim)
// =============================================================================================================
// Creates a periodic timer (*timer_out), or, with timer_out == NULL and fn == NULL, cancels `arg` (a timer previously
// returned) and waits for a firing callback to finish: the thread_call_cancel_wait contract.
int  phx_os_timer_periodic(phx_os_ctx *ctx, uint32_t period_ms, phx_os_timer_fn fn, void *arg, void **timer_out);

// =============================================================================================================
//  20  boot-args EFI memory map (blueprint §4.1): copies the typed descriptors out of PE_state.bootArgs.
//      The bytes are a COPY: no pointer into kernel boot structures is handed out. Consuming copy: each call
//      copies the next <= max descriptors and advances a cursor, so a caller with a small stack buffer drains a
//      512-entry map in chunks; out == NULL resets the cursor and returns the total count (0 = unavailable).
// =============================================================================================================
uint32_t phx_os_bootargs_efi_map(phx_os_ctx *ctx, struct phx_os_efi_desc *out, uint32_t max);

// ---- context lifecycle (not counted against the primitive budget) ------------------------------------------
phx_os_ctx *phx_os_ctx_create(const struct phx_os_pci_info *info);
void        phx_os_ctx_destroy(phx_os_ctx *ctx);

// ---- sim-only controls (implemented by backend_sim.cpp; the kext backend has no such knobs) -----------------
#ifdef PHX_OS_SIM
struct phx_os_sim_config {
    int  dirty_cache;          // 1: model 64-byte dirty lines in front of WC windows (reproduces zeroUmaRange class)
    int  strict_lock_order;    // 1: abort on a rank violation or a blocking call under a mutex (default 1)
    int  log_to_stderr;        // 1: also print log lines
    uint64_t mmio_dwords;      // FakeMMIO size in dwords (default 64 Ki = 256 KiB)
    uint64_t efi_map_count;    // descriptors injected as the boot-args map (0 = unavailable)
    // 1: PHX_OS_MEM_SYS_PAGES pages report non-contiguous physical addresses (page i is spread by an extra i*4 KiB
    // stride), so a test can prove a scatter-gather mapper resolves each page through phx_os_mem_info instead of
    // assuming a contiguous run. 0 keeps the historical contiguous model.
    int      sys_page_scatter;
};
void phx_os_sim_configure(phx_os_ctx *ctx, const struct phx_os_sim_config *cfg);
void phx_os_sim_mmio_hook(phx_os_ctx *ctx, uint32_t reg, uint32_t (*read)(void *), void (*write)(void *, uint32_t), void *user);
void phx_os_sim_advance(phx_os_ctx *ctx, uint64_t ns);      // move the fake clock explicitly
uint64_t phx_os_sim_mmio_write_log(phx_os_ctx *ctx, uint32_t *reg, uint32_t *val, uint32_t max); // drain the write log
uint32_t phx_os_sim_mmio_read_count(phx_os_ctx *ctx, uint32_t reg);
uint32_t phx_os_sim_hdp_flush_count(phx_os_ctx *ctx);
// Cache-maintenance accounting (the RC1 gate): every PHX_OS_CACHE_FLUSH_LINE / PHX_OS_CACHE_WB_INV call is
// counted with its byte length, and a zero-byte range is REFUSED and counted. was_flushed() answers whether
// some recorded call covered [kva, kva+bytes) (a 64-entry ring), so a test can prove a page-table chunk was
// flushed as a range and not left to a silent 0-byte loop.
struct phx_os_sim_cache_counters {
    uint64_t flush_line_calls, flush_line_bytes, flush_line_zero_refused;
    uint64_t wb_inv_calls, wb_inv_bytes, wb_inv_zero_refused;
};
void phx_os_sim_cache_stats(phx_os_ctx *ctx, struct phx_os_sim_cache_counters *out);
void phx_os_sim_cache_reset(phx_os_ctx *ctx);
int  phx_os_sim_cache_was_flushed(phx_os_ctx *ctx, const void *kva, uint64_t bytes);
// The violation recorder: when strict_lock_order is 0, the first violation is described here instead of aborting.
struct phx_os_sim_violation { int kind; int outer_rank; int inner_rank; const char *blocking_call; };
// kind: 1 rank inversion, 2 blocking call under a mutex, 3 doorbell written without an HDP flush first
const struct phx_os_sim_violation *phx_os_sim_last_violation(phx_os_ctx *ctx);
// Simulated GPU reads of the carve-out (see the WC window below): they honour the dirty-cache model.
void        phx_os_sim_carveout_set(phx_os_ctx *ctx, uint64_t carve_phys, uint64_t bytes);   // install a carve-out
const uint8_t *phx_os_sim_carveout_gpu_view(phx_os_ctx *ctx);   // what the GPU would read (dirty lines hidden)
void        phx_os_sim_carveout_gpu_write(phx_os_ctx *ctx, uint64_t offset, const uint8_t *src, uint64_t n);
// Leak tracker: objects/bytes still allocated under this ctx (must be 0/0 at destroy).
void        phx_os_sim_leaks(phx_os_ctx *ctx, uint32_t *objects, uint64_t *bytes);
// The registered sysctl table as the sim recorded it (type 'i'/'q', PHX_OS_SYSCTL_RD flag): lets an offline test
// check a table's exact types and read-only claims against the live kext's names.
int         phx_os_sim_sysctl_type (phx_os_ctx *ctx, uint32_t index);
uint32_t    phx_os_sim_sysctl_flags(phx_os_ctx *ctx, uint32_t index);
// Allocation fault injection: the Nth mem_alloc from now fails (0 = off).
void        phx_os_sim_fail_next_alloc(phx_os_ctx *ctx, uint32_t n);
// Item 268: the Nth phx_os_mem_info from now fails (0 = off), and a hook run after a successful SYS_PAGES /
// CONTIG allocation (no lock held), used by the BoTable "kernel map" and "pool race" refusal-accounting tests.
void        phx_os_sim_fail_next_info(phx_os_ctx *ctx, uint32_t n);
void        phx_os_sim_mem_alloc_hook(phx_os_ctx *ctx, void (*fn)(void *), void *user);
void        phx_os_sim_timer_pause(phx_os_ctx *ctx, void *timer);  // stop firing without freeing
#endif

#ifdef __cplusplus
}
#endif
