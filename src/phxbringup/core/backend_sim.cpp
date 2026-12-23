// SPDX-License-Identifier: MIT
// backend_sim.cpp — the user-space backend of os_iface. Compiled into the tests with
// -fsanitize=address,undefined (and -fsanitize=thread for the churn suites). Everything the kext backend asks of
// XNU is modelled here so phx_core runs unmodified: a FakeMMIO aperture with per-register hooks and a write log,
// a fake physical allocator with an exact leak counter, a simulated UMA carve-out with a 64-byte dirty-cache line
// model, a deterministic fake clock, pthread mutex/cond pairs the TSan runtime sees, a per-thread lock stack that
// enforces the verified lock DAG and the "no blocking call under a mutex" rule, a timer thread, a rate-capped log,
// and an injectable EFI boot-args map.
//
// No IOKit. Only POSIX threads. Nothing here is ever linked into a kext.
#include "os_iface.h"
#include "os_iface_sim.h"
#include "phx_log_ring.h"

#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct Dirty { bool dirty; };

namespace {

constexpr int      kMaxLockDepth = 8;
constexpr uint32_t kMemMagic     = 0x5048584Du;     // 'PHXM'
constexpr uint64_t kPhysBase     = 0x100000000ull;  // fake physical space starts at 4 GiB
constexpr uint32_t kLogCap       = 256;
constexpr uint32_t kWLogCap      = 65536;
constexpr uint32_t kSysctlCap    = 256;   // mirrors backend_iokit.cpp kMaxSysctlOids (KI-11)
constexpr uint64_t kCacheLine    = 64;

struct LockStack { int depth; int ranks[kMaxLockDepth]; };
thread_local LockStack t_stack;

struct Hook   { uint32_t (*read)(void *); void (*write)(void *, uint32_t); void *user; };
struct WLog   { uint32_t reg, val; };
struct Sysctl { char name[64]; int type; uint32_t flags; };

} // namespace

struct SimTimer;

struct phx_os_mem {
    uint32_t magic;
    int      kind;
    uint64_t bytes;
    uint64_t align;
    uint64_t phys;
    uint8_t *kva;            // NULL for host imports
    void    *task;
    uint64_t user_va;
    bool     imported;
    bool     wc_readonly;     // a WC_ALIAS window the caller will only READ through (S4 save): no dirty lines
    uint64_t wc_off;          // the window's offset in the carve-out
};

struct phx_os_mutex {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    int             rank;
    char            name[32];
    phx_os_ctx     *ctx;
    uint32_t        waiters;
    phx_os_mutex   *next;
};

struct SimTimer {
    pthread_t       thread;
    pthread_mutex_t lock;
    pthread_cond_t  cv;
    int             stop, pause, fired;
    uint32_t        period_ms;
    phx_os_timer_fn fn;
    void           *arg;
    phx_os_ctx     *ctx;
    SimTimer        *next;
};

struct FlushRec { const void *kva; uint64_t bytes; };

struct phx_os_ctx {
    struct phx_os_pci_info    info;
    struct phx_os_sim_config  cfg;
    // MMIO
    uint32_t *mmio;  uint64_t mmio_dwords;  Hook *hooks;  uint32_t *read_count;
    WLog     *wlog;  uint32_t wlog_head, wlog_count;
    uint32_t  hdp_flush_dword, hdp_flush_count, doorbell_without_hdp;
    uint32_t  hdp_since_doorbell;   // 1 once a WC_DRAIN / HDP flush ran since the last doorbell write
    // cache-maintenance accounting (RC1: a 0-byte FLUSH_LINE/WB_INV executed no clflush at all and must fail)
    uint64_t  flush_line_calls, flush_line_bytes, flush_line_zero_refused;
    uint64_t  wb_inv_calls, wb_inv_bytes, wb_inv_zero_refused;
    struct FlushRec flush_rec[64];
    uint32_t  flush_rec_head;
    volatile uint32_t *ringBase;    // the fake ring the WC_DRAIN read-back touches (phx_os_sim_set_ring)
    volatile uint32_t  ringDummy;
    uint8_t  *doorbell;             // per-register "this is a doorbell" (the shell declares BAR2's indexes)
    // clock
    uint64_t  now_ns;
    // carve-out + dirty cache model
    uint8_t  *carve_host;     // what CPU stores land in
    uint8_t  *carve_gpu;      // what the GPU reads: dirty lines hidden until written back
    ::Dirty *dirty;   // one per 64-byte line
    uint64_t  carve_phys, carve_bytes;
    uint64_t  wc_off, wc_bytes;   // the last WC window opened
    uint32_t  dirty_lines_live, wc_windows_open, wc_windows_total, wc_closed_dirty_lines;
    // allocator + leak tracker (atomics: allocations race across test threads)
    uint64_t  next_phys;
    int64_t   live_objects, live_bytes, peak_objects, peak_bytes;
    uint32_t  fail_alloc_after;   // guarded by ctx_lock
    uint32_t  fail_info_after;    // guarded by ctx_lock (Item 268: deterministic "kernel map" refusal test)
    void    (*alloc_hook)(void *);  // Item 268: test-only hook after a successful SYS_PAGES/CONTIG alloc
    void     *alloc_hook_user;
    // sysctl registry
    Sysctl   *sysctls;  uint32_t nsysctl;
    // EFI map
    struct phx_os_efi_desc *efi;  uint32_t efi_count;  uint32_t efi_cursor;
    // violations
    struct phx_os_sim_violation violation;  int violation_seen;
    // log
    char    (*log_lines)[160];  uint32_t log_head, log_count, log_dropped;
    // registries
    phx_os_mutex *mutexes;  uint32_t nmutex;
    SimTimer *timers;
    pthread_mutex_t ctx_lock;
};

namespace {

// ---- the two lock-contract checks -------------------------------------------------------------------------------
// kind 1: rank inversion (inner <= outer, or a leaf held with anything else); kind 2: blocking call under a lock.
void violate(phx_os_ctx *c, int kind, int outer, int inner, const char *call) {
    if (!c->violation_seen) { c->violation_seen = 1; c->violation.kind = kind; c->violation.outer_rank = outer; c->violation.inner_rank = inner; c->violation.blocking_call = call; }
    if (c->cfg.strict_lock_order) {
        fprintf(stderr, "phx_os_sim: CONTRACT VIOLATION: %s (outer rank %d, inner rank %d%s%s)\n",
                kind == 1 ? "lock rank inversion" : kind == 2 ? "blocking call under a mutex"
                                                             : "doorbell written without an HDP flush first",
                outer, inner, kind == 2 ? ", call " : "", kind == 2 ? call : "");
        fflush(stderr);
        abort();
    }
}

bool leaf(int rank) { return rank == PHX_OS_RANK_SMU || rank == PHX_OS_RANK_RLC; }

bool checkLock(phx_os_ctx *c, int rank) {
    if (t_stack.depth == 0) return true;
    const int outer = t_stack.ranks[t_stack.depth - 1];
    bool ok;
    if (leaf(rank) || leaf(outer) || rank == PHX_OS_RANK_NONE || outer == PHX_OS_RANK_NONE)
        ok = false;                                           // leaves and unranked locks are held alone
    else if (rank == PHX_OS_RANK_UMA && outer == PHX_OS_RANK_UMA)
        ok = true;                                            // re-entrant? no: but same-rank never nests in core
    else
        ok = rank > outer;                                    // strict increase: Client < Gpu < Uma/Telemetry
    // Gpu -> Telemetry and Gpu -> Uma are both 2 -> 3; Uma and Telemetry never nest (checked by callers).
    if (!ok) violate(c, 1, outer, rank, "lock");
    return ok;
}

bool checkBlocking(phx_os_ctx *c, const char *what) {
    if (t_stack.depth == 0) return true;
    violate(c, 2, t_stack.ranks[t_stack.depth - 1], 0, what);
    return false;
}

// ---- the dirty-cache model --------------------------------------------------------------------------------------
// A CPU store through a WC window lands in carve_host and marks the line dirty. The GPU's view is carve_gpu; a
// dirty line is "still in the CPU cache" so the GPU must NOT see the new bytes: gpu_view keeps the OLD bytes of
// dirty lines. wb_inv copies dirty lines into carve_gpu and clears them. That is exactly the zeroUmaRange failure:
// bzero through a WC mapping, no clflush, GPU reads stale (or the eviction later overwrites what the GPU wrote).
void markDirty(phx_os_ctx *c, uint64_t off, uint64_t n) {
    if (!c->cfg.dirty_cache || !c->dirty) return;
    const uint64_t lo = off & ~(kCacheLine - 1), hi = (off + n + kCacheLine - 1) & ~(kCacheLine - 1);
    for (uint64_t l = lo; l < hi; l += kCacheLine) {
        ::Dirty &d = c->dirty[l / kCacheLine];
        if (!d.dirty) { d.dirty = true; c->dirty_lines_live++; memcpy(c->carve_host + l, c->carve_gpu + l, kCacheLine); }
    }
}

void wbInv(phx_os_ctx *c, uint64_t off, uint64_t n) {
    if (!c->dirty) return;
    const uint64_t lo = off & ~(kCacheLine - 1), hi = (off + n + kCacheLine - 1) & ~(kCacheLine - 1);
    for (uint64_t l = lo; l < hi; l += kCacheLine) {
        ::Dirty &d = c->dirty[l / kCacheLine];
        if (d.dirty) { memcpy(c->carve_gpu + l, c->carve_host + l, kCacheLine); d.dirty = false; c->dirty_lines_live--; }
    }
}

void publishClean(phx_os_ctx *c) {   // dirty_cache off: the GPU sees every store at once
    if (!c->cfg.dirty_cache && c->carve_gpu) memcpy(c->carve_gpu, c->carve_host, c->carve_bytes);
}

struct TimerRun { phx_os_ctx *c; SimTimer *t; };
void *timerMain(void *p) {
    TimerRun *r = (TimerRun *)p;  SimTimer *t = r->t;  free(r);
    pthread_mutex_lock(&t->lock);
    for (;;) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_nsec += (long)t->period_ms * 1000000L; ts.tv_sec += ts.tv_nsec / 1000000000L; ts.tv_nsec %= 1000000000L;
        int rc = pthread_cond_timedwait(&t->cv, &t->lock, &ts);
        if (t->stop) break;
        if (rc == ETIMEDOUT && !t->pause) { pthread_mutex_unlock(&t->lock); t->fn(t->arg); __atomic_fetch_add(&t->fired, 1, __ATOMIC_ACQ_REL); pthread_mutex_lock(&t->lock); }
    }
    pthread_mutex_unlock(&t->lock);
    return nullptr;
}

} // namespace

// =====================================================================================================
//  context
// =====================================================================================================
extern "C" phx_os_ctx *phx_os_ctx_create(const struct phx_os_pci_info *info) {
    phx_os_ctx *c = (phx_os_ctx *)calloc(1, sizeof(*c));
    if (!c) return nullptr;
    phx_os_pci_info zero{}; c->info = info ? *info : zero;
    c->cfg.dirty_cache = 0; c->cfg.strict_lock_order = 1; c->cfg.log_to_stderr = 0;
    c->cfg.mmio_dwords = 64u << 10; c->cfg.efi_map_count = 0; c->cfg.sys_page_scatter = 0;
    c->mmio_dwords = c->cfg.mmio_dwords;
    c->mmio = (uint32_t *)calloc(c->mmio_dwords, sizeof(uint32_t));
    c->hooks = (Hook *)calloc(c->mmio_dwords, sizeof(Hook));
    c->read_count = (uint32_t *)calloc(c->mmio_dwords, sizeof(uint32_t));
    c->wlog = (WLog *)calloc(kWLogCap, sizeof(WLog));
    c->log_lines = (char (*)[160])calloc(kLogCap, sizeof(*c->log_lines));
    c->sysctls = (Sysctl *)calloc(kSysctlCap, sizeof(Sysctl));
    c->hdp_flush_dword = 0xE4Du;   // NBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL: the live kext's dword on the 780M
    c->now_ns = 1000000000ull;     // start at 1 s so 0 is never a plausible timestamp
    pthread_mutex_init(&c->ctx_lock, nullptr);
    if (!c->mmio || !c->hooks || !c->read_count || !c->wlog || !c->log_lines || !c->sysctls) { phx_os_ctx_destroy(c); return nullptr; }
    return c;
}

extern "C" void phx_os_ctx_destroy(phx_os_ctx *c) {
    if (!c) return;
    if (c->timers) { fprintf(stderr, "phx_os_sim: ctx destroyed with a live timer\n"); abort(); }
    if (c->live_objects) {
        fprintf(stderr, "phx_os_sim: ctx destroyed with %lld leaked objects (%lld bytes)\n", (long long)c->live_objects, (long long)c->live_bytes);
        abort();
    }
    if (c->nmutex) { fprintf(stderr, "phx_os_sim: ctx destroyed with %u live mutexes\n", c->nmutex); abort(); }
    pthread_mutex_destroy(&c->ctx_lock);
    free(c->mmio); free(c->hooks); free(c->read_count); free(c->wlog); free(c->log_lines); free(c->sysctls);
    free(c->carve_host); free(c->carve_gpu); free(c->dirty); free(c->efi); free(c->doorbell); free(c);
}

extern "C" void phx_os_sim_configure(phx_os_ctx *c, const struct phx_os_sim_config *cfg) {
    if (!c || !cfg) return;
    struct phx_os_sim_config m = c->cfg;
    if (cfg->mmio_dwords) m.mmio_dwords = cfg->mmio_dwords;
    m.efi_map_count = cfg->efi_map_count;
    m.sys_page_scatter = cfg->sys_page_scatter;
    m.dirty_cache = cfg->dirty_cache; m.strict_lock_order = cfg->strict_lock_order; m.log_to_stderr = cfg->log_to_stderr;
    c->cfg = m;
    // The FakeMMIO is sized at ctx_create; a configure() that names a larger BAR5 (the kext's is 16 MiB of dwords,
    // and kRegIpDiscoveryVersion sits at 0x16a00) grows it before any hook or access: contents are kept.
    if (m.mmio_dwords != c->mmio_dwords) {
        uint32_t *mmio = (uint32_t *)calloc(m.mmio_dwords, sizeof(uint32_t));
        Hook *hooks = (Hook *)calloc(m.mmio_dwords, sizeof(Hook));
        uint32_t *reads = (uint32_t *)calloc(m.mmio_dwords, sizeof(uint32_t));
        if (!mmio || !hooks || !reads) { free(mmio); free(hooks); free(reads); return; }
        const uint64_t keep = c->mmio_dwords < m.mmio_dwords ? c->mmio_dwords : m.mmio_dwords;
        memcpy(mmio, c->mmio, keep * sizeof(uint32_t));
        memcpy(hooks, c->hooks, keep * sizeof(Hook));
        memcpy(reads, c->read_count, keep * sizeof(uint32_t));
        free(c->mmio); free(c->hooks); free(c->read_count);
        c->mmio = mmio; c->hooks = hooks; c->read_count = reads; c->mmio_dwords = m.mmio_dwords;
    }
}

// =====================================================================================================
//  1-2 MMIO
// =====================================================================================================
extern "C" uint32_t phx_os_mmio_read(phx_os_ctx *c, uint32_t reg) {
    if (reg >= c->mmio_dwords) { fprintf(stderr, "phx_os_sim: MMIO read out of aperture: %u\n", reg); abort(); }
    __atomic_fetch_add(&c->read_count[reg], 1, __ATOMIC_RELAXED);
    Hook &h = c->hooks[reg];
    if (h.read) return h.read(h.user);
    // a register is atomic to its accessors on hardware (a plain writel / readl): the model's array is too, so that
    // two threads flushing HDP at once is what it is on the device, not a data race in the model
    return __atomic_load_n(&c->mmio[reg], __ATOMIC_RELAXED);
}

extern "C" void phx_os_mmio_write(phx_os_ctx *c, uint32_t reg, uint32_t val) {
    if (reg >= c->mmio_dwords) { fprintf(stderr, "phx_os_sim: MMIO write out of aperture: %u\n", reg); abort(); }
    Hook &h = c->hooks[reg];
    if (h.write) h.write(h.user, val); else __atomic_store_n(&c->mmio[reg], val, __ATOMIC_RELAXED);
    // the HDP-before-doorbell assert: a doorbell needs a WC_DRAIN (hdpFlush) since the previous doorbell
    if (reg < c->mmio_dwords && c->doorbell && c->doorbell[reg]) {
        const uint32_t flushed = __atomic_exchange_n(&c->hdp_since_doorbell, (uint32_t)0, __ATOMIC_ACQ_REL);
        if (!flushed) {
            __atomic_fetch_add(&c->doorbell_without_hdp, 1, __ATOMIC_ACQ_REL);
            violate(c, 3, 0, 0, "doorbell");
        }
    }
    pthread_mutex_lock(&c->ctx_lock);
    if (c->wlog_count < kWLogCap) { c->wlog[(c->wlog_head + c->wlog_count) % kWLogCap] = {reg, val}; c->wlog_count++; }
    pthread_mutex_unlock(&c->ctx_lock);
    if (reg == c->hdp_flush_dword) { __atomic_fetch_add(&c->hdp_flush_count, 1, __ATOMIC_ACQ_REL); __atomic_store_n(&c->hdp_since_doorbell, 1u, __ATOMIC_RELEASE); }
}

extern "C" void phx_os_sim_set_ring(phx_os_ctx *c, volatile uint32_t *ringBase) { c->ringBase = ringBase; }
extern "C" void phx_os_sim_doorbell_reg(phx_os_ctx *c, uint32_t reg) {
    if (reg >= c->mmio_dwords) return;
    pthread_mutex_lock(&c->ctx_lock);
    if (!c->doorbell) c->doorbell = (uint8_t *)calloc(c->mmio_dwords, 1);
    if (c->doorbell) c->doorbell[reg] = 1;
    pthread_mutex_unlock(&c->ctx_lock);
}
extern "C" uint32_t phx_os_sim_doorbell_without_hdp(phx_os_ctx *c) { return __atomic_load_n(&c->doorbell_without_hdp, __ATOMIC_ACQUIRE); }

extern "C" void phx_os_sim_mmio_hook(phx_os_ctx *c, uint32_t reg, uint32_t (*read)(void *), void (*write)(void *, uint32_t), void *user) {
    if (reg < c->mmio_dwords) c->hooks[reg] = {read, write, user};
}

extern "C" uint64_t phx_os_sim_mmio_write_log(phx_os_ctx *c, uint32_t *reg, uint32_t *val, uint32_t max) {
    pthread_mutex_lock(&c->ctx_lock);
    uint32_t n = c->wlog_count < max ? c->wlog_count : max;
    for (uint32_t i = 0; i < n; i++) { reg[i] = c->wlog[(c->wlog_head + i) % kWLogCap].reg; val[i] = c->wlog[(c->wlog_head + i) % kWLogCap].val; }
    c->wlog_head = (c->wlog_head + n) % kWLogCap; c->wlog_count -= n;
    pthread_mutex_unlock(&c->ctx_lock);
    return n;
}

extern "C" uint32_t phx_os_sim_mmio_read_count(phx_os_ctx *c, uint32_t reg) { return reg < c->mmio_dwords ? c->read_count[reg] : 0; }
extern "C" uint32_t phx_os_sim_hdp_flush_count(phx_os_ctx *c) { return c->hdp_flush_count; }

extern "C" void phx_os_sim_cache_stats(phx_os_ctx *c, struct phx_os_sim_cache_counters *out) {
    if (!c || !out) return;
    out->flush_line_calls = __atomic_load_n(&c->flush_line_calls, __ATOMIC_ACQUIRE);
    out->flush_line_bytes = __atomic_load_n(&c->flush_line_bytes, __ATOMIC_ACQUIRE);
    out->flush_line_zero_refused = __atomic_load_n(&c->flush_line_zero_refused, __ATOMIC_ACQUIRE);
    out->wb_inv_calls = __atomic_load_n(&c->wb_inv_calls, __ATOMIC_ACQUIRE);
    out->wb_inv_bytes = __atomic_load_n(&c->wb_inv_bytes, __ATOMIC_ACQUIRE);
    out->wb_inv_zero_refused = __atomic_load_n(&c->wb_inv_zero_refused, __ATOMIC_ACQUIRE);
}

extern "C" void phx_os_sim_cache_reset(phx_os_ctx *c) {
    if (!c) return;
    __atomic_store_n(&c->flush_line_calls, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&c->flush_line_bytes, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&c->flush_line_zero_refused, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&c->wb_inv_calls, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&c->wb_inv_bytes, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&c->wb_inv_zero_refused, 0ull, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->ctx_lock);
    memset(c->flush_rec, 0, sizeof(c->flush_rec));
    c->flush_rec_head = 0;
    pthread_mutex_unlock(&c->ctx_lock);
}

extern "C" int phx_os_sim_cache_was_flushed(phx_os_ctx *c, const void *kva, uint64_t bytes) {
    if (!c || !kva || !bytes) return 0;
    const uintptr_t lo = reinterpret_cast<uintptr_t>(kva), hi = lo + bytes;
    int hit = 0;
    pthread_mutex_lock(&c->ctx_lock);
    for (uint32_t i = 0; i < 64; i++) {
        const FlushRec &r = c->flush_rec[i];
        if (!r.kva || !r.bytes) continue;
        const uintptr_t rlo = reinterpret_cast<uintptr_t>(r.kva), rhi = rlo + r.bytes;
        if (rlo <= lo && hi <= rhi) { hit = 1; break; }
    }
    pthread_mutex_unlock(&c->ctx_lock);
    return hit;
}

// =====================================================================================================
//  4-7 memory (alloc, free, info, import). All of them block in the kernel, so all are forbidden under a lock.
// =====================================================================================================
extern "C" int phx_os_mem_alloc(phx_os_ctx *c, int kind, uint64_t bytes, uint64_t align, phx_os_mem **out) {
    if (!checkBlocking(c, "mem_alloc")) return 1;
    if (!out || !bytes) return 1;
    *out = nullptr;
    if (kind == PHX_OS_MEM_WC_ALIAS || kind == PHX_OS_MEM_WB_ALIAS) {
        // the live zeroUmaRange / umaCopyRange mapping (WC) and the VCN coherent arena mapping (WB): a window over
        // the carve-out at physical address `align` (page aligned). Both are CPU mappings of GPU-visible memory, so
        // the same dirty-cache model applies for as long as the object lives: a store marks its line dirty and the
        // GPU does not see it until WB_INV, exactly as a cacheable (WB) or buffered (WC) store behaves.
        if (!c->carve_host || (align & (PHX_OS_PAGE_BYTES - 1)) || (bytes & (PHX_OS_PAGE_BYTES - 1))) return 1;
        if (align < c->carve_phys || align - c->carve_phys + bytes > c->carve_bytes) return 1;
        uint8_t *kva = phx_os_sim_wc_window(c, align - c->carve_phys, bytes);
        if (!kva) return 1;
        phx_os_mem *m = (phx_os_mem *)calloc(1, sizeof(*m));
        if (!m) { phx_os_sim_wc_window_close(c, kva, bytes); return 1; }
        m->magic = kMemMagic; m->kind = kind; m->bytes = bytes; m->kva = kva; m->phys = align;
        m->wc_off = align - c->carve_phys;
        __atomic_fetch_add(&c->live_objects, 1, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&c->live_bytes, (int64_t)bytes, __ATOMIC_ACQ_REL);
        *out = m;
        return 0;
    }
    if (kind != PHX_OS_MEM_SYS_PAGES && kind != PHX_OS_MEM_CONTIG) return 1;
    if (kind == PHX_OS_MEM_CONTIG && (bytes > PHX_OS_CONTIG_MAX_BYTES || align < PHX_OS_PAGE_BYTES || (align & (align - 1)))) return 1;
    pthread_mutex_lock(&c->ctx_lock);
    if (c->fail_alloc_after) {
        c->fail_alloc_after--;
        if (c->fail_alloc_after == 0) { pthread_mutex_unlock(&c->ctx_lock); return 1; }   // the Nth alloc from now
    }
    pthread_mutex_unlock(&c->ctx_lock);
    const uint64_t a = align ? align : PHX_OS_PAGE_BYTES;
    void *p = aligned_alloc(a, (bytes + a - 1) & ~(a - 1));
    if (!p) return 1;
    phx_os_mem *m = (phx_os_mem *)calloc(1, sizeof(*m));
    if (!m) { free(p); return 1; }
    memset(p, 0, bytes);
    m->magic = kMemMagic; m->kind = kind; m->bytes = bytes; m->align = a; m->kva = (uint8_t *)p;
    uint64_t phys = __atomic_fetch_add(&c->next_phys, (bytes + a - 1) & ~(a - 1), __ATOMIC_ACQ_REL) + kPhysBase;
    if (kind == PHX_OS_MEM_CONTIG) phys &= PHX_OS_CONTIG_ADDR_MASK;   // the GPUVM physical mask, as inTaskWithPhysicalMask
    m->phys = phys;
    const int64_t o = __atomic_fetch_add(&c->live_objects, 1, __ATOMIC_ACQ_REL) + 1;
    const int64_t b = __atomic_fetch_add(&c->live_bytes, (int64_t)bytes, __ATOMIC_ACQ_REL) + (int64_t)bytes;
    if (o > __atomic_load_n(&c->peak_objects, __ATOMIC_ACQUIRE)) __atomic_store_n(&c->peak_objects, o, __ATOMIC_RELEASE);
    if (b > __atomic_load_n(&c->peak_bytes, __ATOMIC_ACQUIRE))     __atomic_store_n(&c->peak_bytes, b, __ATOMIC_RELEASE);
    *out = m;
    pthread_mutex_lock(&c->ctx_lock);
    void (*hook)(void *) = c->alloc_hook;
    void *hookUser = c->alloc_hook_user;
    pthread_mutex_unlock(&c->ctx_lock);
    if (hook) hook(hookUser);
    return 0;
}

extern "C" void phx_os_mem_free(phx_os_ctx *c, phx_os_mem *m) {
    if (!checkBlocking(c, "mem_free")) return;
    if (!m) return;
    if (m->magic != kMemMagic) { fprintf(stderr, "phx_os_sim: mem_free of a foreign or already-freed object (%.8x)\n", m->magic); abort(); }
    m->magic = 0;   // a second free of this object is caught by the check above
    if (m->kind == PHX_OS_MEM_WC_ALIAS || m->kind == PHX_OS_MEM_WB_ALIAS) {
        if (m->wc_readonly) {   // never stored to: unmark its lines (they hold a snapshot equal to memory)
            pthread_mutex_lock(&c->ctx_lock);
            if (c->dirty) for (uint64_t l = m->wc_off & ~(kCacheLine - 1); l < m->wc_off + m->bytes; l += kCacheLine) {
                ::Dirty &d = c->dirty[l / kCacheLine];
                if (d.dirty) { d.dirty = false; if (c->dirty_lines_live) c->dirty_lines_live--; }
            }
            if (c->wc_windows_open) c->wc_windows_open--;
            pthread_mutex_unlock(&c->ctx_lock);
        } else {
            phx_os_sim_wc_window_close(c, m->kva, m->bytes);   // the mapping goes away
        }
    }
    else free(m->kva);
    __atomic_fetch_sub(&c->live_objects, 1, __ATOMIC_ACQ_REL);
    __atomic_fetch_sub(&c->live_bytes, (int64_t)m->bytes, __ATOMIC_ACQ_REL);
    free(m);
}

extern "C" int phx_os_mem_info(phx_os_ctx *c, const phx_os_mem *m, uint64_t offset, struct phx_os_mem_info *out) {
    if (!m || m->magic != kMemMagic || offset >= m->bytes) return 1;
    if (c) {
        pthread_mutex_lock(&c->ctx_lock);
        int fail = 0;
        if (c->fail_info_after) {
            c->fail_info_after--;
            if (c->fail_info_after == 0) fail = 1;
        }
        pthread_mutex_unlock(&c->ctx_lock);
        if (fail) return 1;
    }
    if (out) {
        out->bytes = m->bytes; out->kind = m->kind; out->kva = m->kva;
        const uint64_t off = offset & ~(PHX_OS_PAGE_BYTES - 1);
        if (m->imported) {
            out->phys = kPhysBase + ((m->user_va + off) & 0xFFFFFFFFFFFFF000ull);
        } else if (c && c->cfg.sys_page_scatter && m->kind == PHX_OS_MEM_SYS_PAGES) {
            // Scatter-gather model: page i sits one extra page above a contiguous run, so consecutive pages are not
            // adjacent. A mapper that assumes contiguity produces the wrong PTE and the test catches it.
            out->phys = m->phys + off + (off / PHX_OS_PAGE_BYTES) * PHX_OS_PAGE_BYTES;
        } else {
            out->phys = m->phys + off;
        }
    }
    return 0;
}

extern "C" int phx_os_mem_import(phx_os_ctx *c, uint64_t user_va, uint64_t bytes, void *task, phx_os_mem **out) {
    if (!checkBlocking(c, "mem_import")) return 1;
    if (!out || !user_va || !bytes || (user_va & 4095) || (bytes & 4095) || !task) return 1;
    *out = nullptr;
    phx_os_mem *m = (phx_os_mem *)calloc(1, sizeof(*m));
    if (!m) return 1;
    m->magic = kMemMagic; m->kind = PHX_OS_MEM_SYS_PAGES; m->bytes = bytes; m->imported = true; m->user_va = user_va; m->task = task;
    __atomic_fetch_add(&c->live_objects, 1, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&c->live_bytes, (int64_t)bytes, __ATOMIC_ACQ_REL);
    *out = m;
    return 0;
}

// =====================================================================================================
//  8-9 cache maintenance: three operations over one primitive
// =====================================================================================================
extern "C" int phx_os_cache_maint(phx_os_ctx *c, int op, const void *kva, uint64_t bytes) {
    if (op != PHX_OS_CACHE_WC_DRAIN && !kva) return 1;   // WC_DRAIN is a hdpFlush(): it names no range
    const bool ranged = op == PHX_OS_CACHE_FLUSH_LINE || op == PHX_OS_CACHE_WB_INV;
    if (ranged && bytes == 0) {
        // Fail-closed: a 0-byte flush executed no clflush at all, yet used to return success. On live 6CDF4F65
        // that is exactly RC1: phx_os_cache_maint(os, FLUSH_LINE, p + o, 0) in a per-line loop left every page
        // table dirty, so the GPU walked a stale root. Refuse it and count it so a test can prove the core never
        // asks for one.
        uint64_t *n = op == PHX_OS_CACHE_FLUSH_LINE ? &c->flush_line_zero_refused : &c->wb_inv_zero_refused;
        __atomic_fetch_add(n, 1, __ATOMIC_ACQ_REL);
        return 1;
    }
    switch (op) {
    case PHX_OS_CACHE_FLUSH_LINE:
    case PHX_OS_CACHE_WB_INV: {
        // Real instructions, so the model is exercised on the same addresses the kext would touch. In the sim the
        // address is either a carve-out WC window (the dirty model applies) or an ordinary buffer (no-op).
        const uintptr_t lo = reinterpret_cast<uintptr_t>(kva) & ~(uintptr_t)(kCacheLine - 1);
        const uintptr_t hi = reinterpret_cast<uintptr_t>(kva) + bytes;
        pthread_mutex_lock(&c->ctx_lock);
        // the last 64 flush ranges: phx_os_sim_cache_was_flushed() proves a page-table chunk went out as a range
        FlushRec &rec = c->flush_rec[c->flush_rec_head % 64];
        rec.kva = kva; rec.bytes = bytes; c->flush_rec_head++;
        if (c->carve_host && lo >= reinterpret_cast<uintptr_t>(c->carve_host) && hi <= reinterpret_cast<uintptr_t>(c->carve_host) + c->carve_bytes) {
            wbInv(c, lo - reinterpret_cast<uintptr_t>(c->carve_host), bytes);
            if (op == PHX_OS_CACHE_FLUSH_LINE && c->dirty) {
                // clflush also INVALIDATES: the next load of a line reloads it from memory (carve_gpu). That is what
                // makes a readback through a long-lived WB mapping see bytes the GPU wrote after the window opened.
                const uint64_t base = lo - reinterpret_cast<uintptr_t>(c->carve_host);
                for (uint64_t l = base; l < base + bytes; l += kCacheLine)
                    memcpy(c->carve_host + l, c->carve_gpu + l, kCacheLine);
            }
        }
        pthread_mutex_unlock(&c->ctx_lock);
        if (op == PHX_OS_CACHE_FLUSH_LINE) {
            __atomic_fetch_add(&c->flush_line_calls, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->flush_line_bytes, bytes, __ATOMIC_ACQ_REL);
        } else {
            __atomic_fetch_add(&c->wb_inv_calls, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->wb_inv_bytes, bytes, __ATOMIC_ACQ_REL);
        }
        for (uintptr_t p = lo; p < hi; p += kCacheLine) __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
        if (op == PHX_OS_CACHE_WB_INV) __asm__ __volatile__("sfence" ::: "memory");
        return 0;
    }
    case PHX_OS_CACHE_WC_DRAIN: {
        // gpuSubmit L936-945: sfence; read back the ring base; HDP flush; (caller writes wb); sfence; read; HDP; mfence.
        // The HDP flush is an MMIO write to the dword the kext discovered at start.
        __asm__ __volatile__("sfence" ::: "memory");
        // the read-back of the ring base: the backend's own ring (phx_os_sim_set_ring), as the kext reads back
        // its ringBase; the kva argument names no range for this op
        (void)*reinterpret_cast<const volatile uint32_t *>(c->ringBase ? c->ringBase : &c->ringDummy);
        phx_os_mmio_write(c, c->hdp_flush_dword, 0);
        (void)phx_os_mmio_read(c, 0x0DE3);   // GRBM_STATUS read-back barrier, as hdpFlush()
        __asm__ __volatile__("mfence" ::: "memory");
        return 0;
    }
    default:
        return 1;
    }
}

// =====================================================================================================
//  carve-out model (sim only): the CPU writes through a WC window; the GPU reads carve_gpu
// =====================================================================================================
extern "C" void phx_os_sim_carveout_set(phx_os_ctx *c, uint64_t carve_phys, uint64_t bytes) {
    pthread_mutex_lock(&c->ctx_lock);
    free(c->carve_host); free(c->carve_gpu); free(c->dirty);
    c->carve_bytes = bytes; c->carve_phys = carve_phys;
    c->carve_host = (uint8_t *)calloc(bytes, 1);
    c->carve_gpu  = (uint8_t *)calloc(bytes, 1);
    c->dirty = (Dirty *)calloc(bytes / kCacheLine, sizeof(Dirty));
    c->dirty_lines_live = 0;
    pthread_mutex_unlock(&c->ctx_lock);
}

extern "C" const uint8_t *phx_os_sim_carveout_gpu_view(phx_os_ctx *c) {
    pthread_mutex_lock(&c->ctx_lock);
    if (!c->cfg.dirty_cache && c->carve_gpu) memcpy(c->carve_gpu, c->carve_host, c->carve_bytes);
    pthread_mutex_unlock(&c->ctx_lock);
    return c->carve_gpu;
}

extern "C" void phx_os_sim_carveout_gpu_write(phx_os_ctx *c, uint64_t offset, const uint8_t *src, uint64_t n) {
    pthread_mutex_lock(&c->ctx_lock);
    if (!c->carve_gpu || offset + n > c->carve_bytes) { pthread_mutex_unlock(&c->ctx_lock); return; }
    // the GPU writes into memory; a dirty CPU line in front of it would later overwrite this on eviction: that
    // corruption is what the dirty model shows when the test reads back after an "eviction" (wbInv of a dirty line)
    memcpy(c->carve_gpu + offset, src, n);
    if (!c->cfg.dirty_cache) {
        // snooped model: memory is one thing, the host view IS the GPU view
        memcpy(c->carve_host + offset, src, n);
    } else {
        for (uint64_t l = offset & ~(kCacheLine - 1); l < offset + n; l += kCacheLine)
            if (c->dirty[l / kCacheLine].dirty) memcpy(c->carve_host + l, c->carve_gpu + l, kCacheLine);   // keep the dirty copy: the eviction wins
    }
    pthread_mutex_unlock(&c->ctx_lock);
}

// A WC window on the carve-out: the host view pointer. While it is open the covered lines are DIRTY in the CPU
// cache model (a store into a WC mapping sits in the line until clflush), so the GPU does not see them until
// phx_os_cache_maint(WB_INV) is run over that range. Opening marks, WB_INV publishes, closing unmarks nothing:
// a window closed over lines still dirty leaves them dirty (exactly the zeroUmaRange bug). With dirty_cache off
// every store is visible at once (the snooped behaviour).
extern "C" uint8_t *phx_os_sim_wc_window(phx_os_ctx *c, uint64_t offset, uint64_t bytes) {
    if (!c->carve_host || offset + bytes > c->carve_bytes) return nullptr;
    pthread_mutex_lock(&c->ctx_lock);
    c->wc_windows_open++; c->wc_windows_total++;
    c->wc_off = offset; c->wc_bytes = bytes;
    pthread_mutex_unlock(&c->ctx_lock);
    // snapshot what the GPU currently has, so lines the window leaves dirty keep showing the OLD bytes
    markDirty(c, offset, bytes);
    return c->carve_host + offset;
}

extern "C" void phx_os_sim_wc_window_close(phx_os_ctx *c, const void *kva, uint64_t bytes) {
    if (!c->carve_host || !kva) return;
    publishClean(c);
    const uint64_t off = reinterpret_cast<uintptr_t>(kva) - reinterpret_cast<uintptr_t>(c->carve_host);
    pthread_mutex_lock(&c->ctx_lock);
    // lines still dirty at close are the zeroUmaRange / S4-restore bug pattern: count them, the tests assert on it
    for (uint64_t l = off & ~(kCacheLine - 1); l < off + bytes; l += kCacheLine)
        if (c->dirty && c->dirty[l / kCacheLine].dirty) c->wc_closed_dirty_lines++;
    if (c->wc_windows_open) c->wc_windows_open--;
    pthread_mutex_unlock(&c->ctx_lock);
}

// =====================================================================================================
//  10-14 mutex + condvar. pthread, so TSan sees every acquire/release and every wait/wake.
// =====================================================================================================
extern "C" phx_os_mutex *phx_os_mutex_alloc(phx_os_ctx *c, const char *name, int rank) {
    phx_os_mutex *m = (phx_os_mutex *)calloc(1, sizeof(*m));
    if (!m) return nullptr;
    pthread_mutex_init(&m->m, nullptr);
    pthread_cond_init(&m->cv, nullptr);
    m->rank = rank; m->ctx = c;
    snprintf(m->name, sizeof(m->name), "%s", name ? name : "?");
    pthread_mutex_lock(&c->ctx_lock);
    m->next = c->mutexes; c->mutexes = m; c->nmutex++;
    pthread_mutex_unlock(&c->ctx_lock);
    return m;
}

extern "C" void phx_os_mutex_lock(phx_os_mutex *m) {
    checkLock(m->ctx, m->rank);   // the check happens on the caller's stack BEFORE the lock is taken
    pthread_mutex_lock(&m->m);
    if (t_stack.depth < kMaxLockDepth) { t_stack.ranks[t_stack.depth] = m->rank; t_stack.depth++; }
}

extern "C" void phx_os_mutex_unlock(phx_os_mutex *m) {
    if (t_stack.depth > 0) t_stack.depth--;   // pop whatever this thread pushed last (LIFO by construction)
    pthread_mutex_unlock(&m->m);
}

extern "C" int phx_os_mutex_sleep(phx_os_mutex *m, void *event, uint64_t timeout_ns) {
    (void)event;   // one condvar per mutex, as IOLockSleep: events on the same lock are indistinguishable
    // Sleeping while holding a lock is the POINT of this call (it releases m while waiting), so it is not a
    // "blocking call under a mutex" violation: the lock that sleeps is the one being waited on.
    __atomic_fetch_add(&m->waiters, 1, __ATOMIC_ACQ_REL);
    int rc = 0;
    if (timeout_ns == 0) {
        while (pthread_cond_wait(&m->cv, &m->m) == 0) { /* signalled */ break; }
    } else {
        // A RELATIVE timeout on purpose: macOS's pthread_cond_timedwait takes an absolute CLOCK_REALTIME deadline,
        // and the deadline this used to build came from clock_gettime(CLOCK_MONOTONIC) -- an uptime in the past
        // compared with 2026, so every timed wait answered ETIMEDOUT at once. Nothing in the core used a timeout
        // until the PM gate's drain did; pthread_cond_timedwait_relative_np is the macOS interface for it.
        struct timespec rel;
        rel.tv_sec = (time_t)(timeout_ns / 1000000000ull);
        rel.tv_nsec = (long)(timeout_ns % 1000000000ull);
        rc = pthread_cond_timedwait_relative_np(&m->cv, &m->m, &rel) == ETIMEDOUT ? 1 : 0;
    }
    __atomic_fetch_sub(&m->waiters, 1, __ATOMIC_ACQ_REL);
    return rc;
}

extern "C" void phx_os_mutex_wake(phx_os_mutex *m, void *event) {
    (void)event;
    pthread_cond_broadcast(&m->cv);
}

extern "C" void phx_os_mutex_free(phx_os_mutex *m) {
    if (!m) return;
    pthread_cond_destroy(&m->cv);
    pthread_mutex_destroy(&m->m);
    phx_os_ctx *c = m->ctx;
    pthread_mutex_lock(&c->ctx_lock);
    phx_os_mutex **p = &c->mutexes;
    while (*p && *p != m) p = &(*p)->next;
    if (*p) { *p = m->next; c->nmutex--; }
    pthread_mutex_unlock(&c->ctx_lock);
    free(m);
}

// =====================================================================================================
//  15-16 time
// =====================================================================================================
extern "C" uint64_t phx_os_time_ns(phx_os_ctx *c) { return __atomic_load_n(&c->now_ns, __ATOMIC_ACQUIRE); }

extern "C" void phx_os_sleep_us(phx_os_ctx *c, uint32_t us) {
    checkBlocking(c, "sleep_us");
    const uint64_t step = (uint64_t)us * 1000ull;
    __atomic_fetch_add(&c->now_ns, step, __ATOMIC_ACQ_REL);
    // Step mode: the fake clock advances deterministically; the thread yields so other threads interleave.
    struct timespec ts = {0, 200000L};   // 200 us real
    nanosleep(&ts, nullptr);
}

extern "C" void phx_os_delay_us(phx_os_ctx *c, uint32_t us) {
    // A spin over the under-lock cap while a mutex is held is a contract violation (recorded / abort in strict
    // mode, like the others); with no lock held a long spin is merely wasteful, so it is only counted.
    if (us > PHX_OS_MAX_DELAY_UNDER_LOCK_US) {
        if (t_stack.depth > 0) violate(c, 2, t_stack.ranks[t_stack.depth - 1], 0, "delay_us");
        else phx_os_log(c, PHX_OS_LOG_DEBUG, "delay_us(%u) over the under-lock cap with no lock held", us);
    }
    __atomic_fetch_add(&c->now_ns, (uint64_t)us * 1000ull, __ATOMIC_ACQ_REL);
}

extern "C" void phx_os_sim_advance(phx_os_ctx *c, uint64_t ns) { __atomic_fetch_add(&c->now_ns, ns, __ATOMIC_ACQ_REL); }

// =====================================================================================================
//  17-18 bounded log and sysctl registry
// =====================================================================================================
// Item 268: the static 12 KiB ring mirrors the kext backend's (phx_log_ring.h); the sim records every formatted
// line here too so offline tests can exercise the exact recording path and the read-only accessors.
static phx::logring::Ring g_phxLogRing;

extern "C" void phx_os_log(phx_os_ctx *c, int level, const char *fmt, ...) {
    char buf[160];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    const char levelChar = level == PHX_OS_LOG_ERROR ? 'E' : level == PHX_OS_LOG_INFO ? 'I' : 'D';
    g_phxLogRing.write(levelChar, buf);
    pthread_mutex_lock(&c->ctx_lock);
    if (c->log_count < kLogCap) {
        snprintf(c->log_lines[(c->log_head + c->log_count) % kLogCap], sizeof(c->log_lines[0]), "[%c] %s",
                 levelChar, buf);
        c->log_count++;
    } else {
        c->log_dropped++;   // the ring is full: the oldest line is overwritten (bounded, rate-capped by design)
        c->log_head = (c->log_head + 1) % kLogCap; c->log_count--;
        snprintf(c->log_lines[(c->log_head + c->log_count) % kLogCap], sizeof(c->log_lines[0]), "[c] %s", buf);
        c->log_count++;
    }
    const int stderr_too = c->cfg.log_to_stderr;
    pthread_mutex_unlock(&c->ctx_lock);
    if (stderr_too) { fprintf(stderr, "phx_os_sim: %s\n", buf); }
}

extern "C" int phx_log_ring_get_info(struct phx_log_ring_info *out) {
    if (!out) return 0;
    const phx_log_ring_info i = g_phxLogRing.info();
    out->last_seq = i.last_seq;
    out->first_seq = i.first_seq;
    out->count = i.count;
    out->capacity = i.capacity;
    return 1;
}
extern "C" int phx_log_ring_read(uint64_t seq, struct phx_log_ring_entry *out) {
    return g_phxLogRing.readEntry(seq, out) ? 1 : 0;
}

extern "C" int phx_os_sysctl_register(phx_os_ctx *c, const struct phx_os_sysctl_def *defs, uint32_t count) {
    if (!defs) return count ? 1 : 0;
    pthread_mutex_lock(&c->ctx_lock);
    int rc = 0;
    // WHOLE TABLE OR NOTHING, the way the kext backend checks capacity first: a table that does not fit, or that
    // names the same sysctl twice, must not leave half of itself registered.
    if (count > kSysctlCap || c->nsysctl + count > kSysctlCap) rc = 1;
    for (uint32_t i = 0; i < count && rc == 0; i++) {
        if (!defs[i].name || !defs[i].var) { rc = 1; break; }
        for (uint32_t j = 0; j < c->nsysctl; j++)
            if (strncmp(c->sysctls[j].name, defs[i].name, sizeof(c->sysctls[j].name)) == 0) rc = 1;
        for (uint32_t j = 0; j < i; j++)
            if (defs[j].name && strcmp(defs[j].name, defs[i].name) == 0) rc = 1;
    }
    for (uint32_t i = 0; i < count && rc == 0; i++) {
        Sysctl &s = c->sysctls[c->nsysctl++];
        snprintf(s.name, sizeof(s.name), "%s", defs[i].name);
        s.type = defs[i].type;
        s.flags = defs[i].flags;   // PHX_OS_SYSCTL_RD: the sim keeps it so a table's read-only claim is testable
    }
    pthread_mutex_unlock(&c->ctx_lock);
    return rc;
}

extern "C" uint32_t phx_os_sim_sysctl_count(phx_os_ctx *c) { return c->nsysctl; }
extern "C" int phx_os_sim_sysctl_type(phx_os_ctx *c, uint32_t i) { return i < c->nsysctl ? c->sysctls[i].type : 0; }
extern "C" uint32_t phx_os_sim_sysctl_flags(phx_os_ctx *c, uint32_t i) { return i < c->nsysctl ? c->sysctls[i].flags : 0; }

// =====================================================================================================
//  19 periodic timer: a pthread with the thread_call contract (cancel waits for a firing callback)
// =====================================================================================================
extern "C" int phx_os_timer_periodic(phx_os_ctx *c, uint32_t period_ms, phx_os_timer_fn fn, void *arg, void **timer_out) {
    if (timer_out == nullptr && fn == nullptr) {
        // cancel: find by arg, stop, join (cancel_wait), unlink
        SimTimer *t = (SimTimer *)arg;
        pthread_mutex_lock(&t->lock); t->stop = 1; pthread_cond_broadcast(&t->cv); pthread_mutex_unlock(&t->lock);
        pthread_join(t->thread, nullptr);
        pthread_mutex_lock(&c->ctx_lock);
        SimTimer **p = &c->timers; while (*p && *p != t) p = &(*p)->next; if (*p) *p = t->next;
        pthread_mutex_unlock(&c->ctx_lock);
        pthread_cond_destroy(&t->cv); pthread_mutex_destroy(&t->lock); free(t);
        return 0;
    }
    if (!fn || !timer_out || !period_ms) return 1;
    *timer_out = nullptr;
    SimTimer *t = (SimTimer *)calloc(1, sizeof(*t));
    if (!t) return 1;
    t->period_ms = period_ms; t->fn = fn; t->arg = arg; t->ctx = c;
    pthread_mutex_init(&t->lock, nullptr); pthread_cond_init(&t->cv, nullptr);
    TimerRun *r = (TimerRun *)malloc(sizeof(*r)); r->c = c; r->t = t;
    if (pthread_create(&t->thread, nullptr, timerMain, r) != 0) { free(r); free(t); return 1; }
    pthread_mutex_lock(&c->ctx_lock); t->next = c->timers; c->timers = t; pthread_mutex_unlock(&c->ctx_lock);
    *timer_out = t;
    return 0;
}

extern "C" void phx_os_sim_timer_pause(phx_os_ctx *c, void *timer) {
    (void)c; SimTimer *t = (SimTimer *)timer; if (!t) return;
    pthread_mutex_lock(&t->lock); t->pause = 1; pthread_mutex_unlock(&t->lock);
}

extern "C" uint32_t phx_os_sim_timer_fired(phx_os_ctx *c, void *timer) { (void)c; return timer ? __atomic_load_n(&((SimTimer *)timer)->fired, __ATOMIC_ACQUIRE) : 0; }

// =====================================================================================================
//  20 boot-args EFI memory map: a typed COPY, never a pointer into kernel structures
// =====================================================================================================
// Consuming copy: each call copies the next <= max descriptors and advances the cursor; out == NULL resets the
// cursor and returns the total count (the same contract as the kext backend).
extern "C" uint32_t phx_os_bootargs_efi_map(phx_os_ctx *c, struct phx_os_efi_desc *out, uint32_t max) {
    if (!c->efi) return 0;
    if (!out) { c->efi_cursor = 0; return c->efi_count; }
    uint32_t from = c->efi_cursor;
    if (from > c->efi_count) from = c->efi_count;
    const uint32_t n = c->efi_count - from < max ? c->efi_count - from : max;
    for (uint32_t i = 0; i < n; i++) out[i] = c->efi[from + i];
    c->efi_cursor = from + n;
    return n;
}

extern "C" void phx_os_sim_set_efi_map(phx_os_ctx *c, const struct phx_os_efi_desc *descs, uint32_t count) {
    pthread_mutex_lock(&c->ctx_lock);
    free(c->efi);
    c->efi_cursor = 0;
    c->efi = count ? (struct phx_os_efi_desc *)calloc(count, sizeof(*descs)) : nullptr;
    if (c->efi) memcpy(c->efi, descs, count * sizeof(*descs));
    c->efi_count = c->efi ? count : 0;
    pthread_mutex_unlock(&c->ctx_lock);
}

// =====================================================================================================
//  leak tracker, fault injection, violation accessor
// =====================================================================================================
extern "C" void phx_os_sim_leaks(phx_os_ctx *c, uint32_t *objects, uint64_t *bytes) {
    if (objects) *objects = (uint32_t)__atomic_load_n(&c->live_objects, __ATOMIC_ACQUIRE);
    if (bytes)   *bytes   = (uint64_t)__atomic_load_n(&c->live_bytes, __ATOMIC_ACQUIRE);
}

extern "C" void phx_os_sim_fail_next_alloc(phx_os_ctx *c, uint32_t n) {
    pthread_mutex_lock(&c->ctx_lock); c->fail_alloc_after = n; pthread_mutex_unlock(&c->ctx_lock);
}
extern "C" void phx_os_sim_fail_next_info(phx_os_ctx *c, uint32_t n) {
    pthread_mutex_lock(&c->ctx_lock); c->fail_info_after = n; pthread_mutex_unlock(&c->ctx_lock);
}
extern "C" void phx_os_sim_mem_alloc_hook(phx_os_ctx *c, void (*fn)(void *), void *user) {
    pthread_mutex_lock(&c->ctx_lock); c->alloc_hook = fn; c->alloc_hook_user = user; pthread_mutex_unlock(&c->ctx_lock);
}

extern "C" const struct phx_os_sim_violation *phx_os_sim_last_violation(phx_os_ctx *c) {
    return c->violation_seen ? &c->violation : nullptr;
}

extern "C" void phx_os_sim_reset_violation(phx_os_ctx *c) { c->violation_seen = 0; }
extern "C" void phx_os_sim_set_hdp_flush_dword(phx_os_ctx *c, uint32_t reg) { c->hdp_flush_dword = reg; }

extern "C" uint32_t phx_os_sim_dirty_lines(phx_os_ctx *c) { pthread_mutex_lock(&c->ctx_lock); uint32_t n = c->dirty_lines_live; pthread_mutex_unlock(&c->ctx_lock); return n; }
extern "C" uint32_t phx_os_sim_wc_windows(phx_os_ctx *c) { return c->wc_windows_total; }
extern "C" uint32_t phx_os_sim_log_dump(phx_os_ctx *c, char *out, uint32_t cap) {
    pthread_mutex_lock(&c->ctx_lock);
    uint32_t used = 0;
    for (uint32_t i = 0; i < c->log_count && used + 2 < cap; i++) {
        const char *l = c->log_lines[(c->log_head + i) % kLogCap];
        uint32_t n = (uint32_t)strlen(l); if (n > cap - used - 1) n = cap - used - 1;
        memcpy(out + used, l, n); used += n; out[used++] = '\n';
    }
    if (used < cap) out[used] = 0;
    pthread_mutex_unlock(&c->ctx_lock);
    return used;
}
extern "C" uint32_t phx_os_sim_log_dropped(phx_os_ctx *c) { return c->log_dropped; }
extern "C" void phx_os_sim_step(phx_os_ctx *c, uint64_t ns) { phx_os_sim_advance(c, ns); }
extern "C" void phx_os_sim_wc_window_readonly(phx_os_ctx *c, phx_os_mem *m) {
    (void)c;   // the marker lives on the window; the ctx is the API's shape
    if (!m || m->magic != kMemMagic || m->kind != PHX_OS_MEM_WC_ALIAS) return;
    m->wc_readonly = true;
}
extern "C" void phx_os_sim_reset_wc_closed_dirty_lines(phx_os_ctx *c) { pthread_mutex_lock(&c->ctx_lock); c->wc_closed_dirty_lines = 0; pthread_mutex_unlock(&c->ctx_lock); }
extern "C" uint32_t phx_os_sim_wc_closed_dirty_lines(phx_os_ctx *c) { return c->wc_closed_dirty_lines; }
