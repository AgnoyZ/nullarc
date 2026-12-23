// SPDX-License-Identifier: MIT
// backend_iokit.cpp — the real macOS kext backend of os_iface. THE ONLY FILE under core/ permitted to include
// IOKit / libkern / kern / pexpert / sys headers (gate G1). Every instruction sequence here is lifted verbatim
// from the live-verified build34 PhxBringup.cpp (81f45aa2...) so the kernel behaviour is the one that works on the
// 780M today: clflush/mfence/sfence, the HDP flush window + GRBM_STATUS read-back, IOBufferMemoryDescriptor with the
// GPUVM physical mask, the write-combining IODeviceMemory mapping, host-import prepare(), IOLock/IOLockSleep,
// mach_absolute_time, thread_call, lazy sysctl registration, and a COPY of the boot_args EFI map.
//
// Compiled with: -mkernel -fapple-kext -fno-rtti -fno-exceptions -nostdinc -std=c++17 (gate G4).
// No C++ runtime: no new/delete, no STL, no static constructors that allocate.
#include "os_iface.h"
#include "phx_log_ring.h"

#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <sys/param.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <os/log.h>        // Item 265 P1: the unified-log mirror of phx_os_log (public kext KPI; MacKernelSDK Headers/os)
#include <string.h>
#include <stdarg.h>

// PHX_OS_STUB: a service the kext backend does not hook yet logs ONCE (NullMoth's NV_XNU_STUB_HIT discipline), so a
// missing primitive is visible in the log instead of silently doing nothing.
// OSCompareAndSwap takes a volatile UInt32* (not a bool*), and it returns true when the swap HAPPENED -- i.e. on the
// first hit. The first version passed a bool* (a different, 1-byte object) and logged on every hit but the first.
// No primitive in this backend is a stub today: the macro exists for the next one, and gate K4 asserts the linked
// image contains no "phx_os_iokit: STUB" string at all.
#define PHX_OS_STUB(name) do { static volatile UInt32 _hit = 0; \
    if (OSCompareAndSwap(0, 1, &_hit)) IOLog("phx_os_iokit: STUB %s\n", name); } while (0)

// ---- objects ------------------------------------------------------------------------------------------------
struct phx_os_mem {
    uint32_t                 magic;
    int                      kind;
    uint64_t                 bytes;
    IOBufferMemoryDescriptor *bufMd;    // SYS_PAGES / CONTIG
    IOMemoryDescriptor       *hostMd;   // host import / shared surface window (retained, prepared)
    uint64_t                 hostOff;   // hostMd's byte offset that this mem's offset 0 names
    IOMemoryMap              *wcMap;    // WC_ALIAS / WB_ALIAS (a map of a physical range)
    int                       mapMode;  // 0 none, 1 write-back (kIOMapDefaultCache), 2 write-combining
    uint64_t                 phys;
    uint8_t                 *kva;       // SYS_PAGES / CONTIG: the buffer; WC_ALIAS: the mapping
};

struct phx_os_mutex {
    IOLock     *lock;
    int         rank;
    const char *name;
    phx_os_ctx *ctx;
};

struct PhxOsTimer {
    thread_call_t     call;
    phx_os_timer_fn   fn;
    void             *arg;
    phx_os_ctx       *ctx;
    uint32_t          periodMs;
    volatile bool     stop;
};

SYSCTL_DECL(_debug);   // the "debug" node: the live kext's sysctls live under it

static const uint32_t kMemMagic = 0x5048584Du;
static const uint32_t kGrbmStatus = 0x0DE3u;   // hdpFlush()'s read-back barrier
// Per-context sysctl OID capacity. KI-11: 128 slots rejected the whole final 7-row PM power-limit/STAPM table
// (129 rows registered across all PhxBringup v2 tables); 256 leaves 127 slots of headroom. Keep in sync with
// backend_sim.cpp's kSysctlCap so offline tests mirror the exact kernel bound.
static constexpr uint32_t kMaxSysctlOids = 256;
static constexpr uint32_t kSysctlOidsWarnWater = (kMaxSysctlOids * 3u) / 4u;   // 192: log loudly before overflow
static_assert(kMaxSysctlOids == 256, "KI-11: per-context sysctl OID capacity is 256");

struct phx_os_ctx {
    struct phx_os_pci_info info;
    volatile uint32_t *mmio;            // BAR5 (dword pointer); set by the shell through phx_os_iokit_attach()
    uint64_t            mmioDwords;
    uint32_t            hdpFlushDword;  // 0 when the NBIO remap register was implausible (then no flush is written)
    volatile uint32_t  *ringBase;       // the WC drain's read-back address (BAR0 ring base), set by the shell
    IOLock             *ctxLock;
    // sysctls: registered lazily on the first client, exactly as the live kext does (it starts from the boot
    // collection, before BSD is up).
    // 256 slots (KI-11): the live 4A5DC6E3 registers 61 (debug.phxbos_flush, phxbos_flush_bytes and 59 debug.phx_*),
    // v2 adds the rest of kSysctls (66 rows total), then surfshare, power-notify, VCN, VCN-GPUVM, GFXOFF, PM floor
    // and the 7 PM power-limit/STAPM rows = 129 rows. The earlier 128-slot cap dropped that final table whole.
    struct sysctl_oid  *oids[kMaxSysctlOids];
    uint32_t            nOids;
    bool                oidHighWaterLogged;
    phx_os_efi_desc   *efi;             // a copy taken once at attach
    uint32_t            efiCount;
    uint32_t            efiCursor;   // phx_os_bootargs_efi_map's consumption cursor (reset by a NULL out)
    PhxOsTimer        *timers[16];
    uint32_t            nTimers;
};

// ---- HDP flush: the live kext's hdpFlush() verbatim, with the aperture bounds checked -------------------------
// hdpFlush() is reached from the WC drain (every submission) and from attach; before attach (or on a BAR5 that was
// rejected) mmio is null, and a null dereference here is a kernel panic on the first submission.
static inline void hdpFlush(phx_os_ctx *c) {
    if (!c || !c->mmio) return;
    if (c->hdpFlushDword && c->hdpFlushDword < c->mmioDwords)
        c->mmio[c->hdpFlushDword] = 0;
    if (kGrbmStatus < c->mmioDwords)
        (void)c->mmio[kGrbmStatus];
}

// ---- context ------------------------------------------------------------------------------------------------
extern "C" phx_os_ctx *phx_os_ctx_create(const struct phx_os_pci_info *info) {
    phx_os_ctx *c = (phx_os_ctx *)IOMallocZero(sizeof(*c));
    if (!c) return nullptr;
    if (info) c->info = *info;
    c->ctxLock = IOLockAlloc();
    if (!c->ctxLock) { IOFree(c, sizeof(*c)); return nullptr; }
    return c;
}

extern "C" void phx_os_ctx_destroy(phx_os_ctx *c) {
    if (!c) return;
    if (c->nTimers) IOLog("phx_os_iokit: ctx destroyed with %u live timers\n", c->nTimers);
    for (uint32_t i = c->nOids; i > 0; i--) { sysctl_unregister_oid(c->oids[i - 1]); IOFree(c->oids[i - 1], sizeof(struct sysctl_oid)); }
    c->nOids = 0;
    if (c->efi) { IOFree(c->efi, c->efiCount * sizeof(phx_os_efi_desc)); c->efi = nullptr; }
    if (c->ctxLock) { IOLockFree(c->ctxLock); c->ctxLock = nullptr; }
    IOFree(c, sizeof(*c));
}

// The shell calls this from start() once BAR5 is mapped and the HDP flush dword is known (phx-hdp-flush-dword),
// and it also copies the boot_args EFI memory map into the ctx (blueprint §4.1: a copy, never a pointer).
extern "C" void phx_os_iokit_attach(phx_os_ctx *c, volatile uint32_t *mmio, uint64_t dwords, uint32_t hdpFlushDword) {
    c->mmio = mmio; c->mmioDwords = dwords; c->hdpFlushDword = hdpFlushDword;
    // boot_args (x86_64): the EFI memory map lives at bootArgs + 1032 (physical address), +1036 size, +1040 stride.
    // Mirrors the staged probeUmaReadOnly()'s reading of PE_state.bootArgs, but copies into kernel memory.
    const uint8_t *args = reinterpret_cast<const uint8_t *>(PE_state.bootArgs);
    if (!args) return;
    uint64_t mapPhys = 0, mapLen = 0, stride = 0;
    memcpy(&mapPhys, args + 1032, 4);
    memcpy(&mapLen, args + 1036, 4);
    memcpy(&stride, args + 1040, 4);
    if (!mapPhys || !mapLen || mapLen > (1ull << 20) || stride < 40 || !stride || (stride & 7) || !c->ctxLock) return;
    IODeviceMemory *dm = IODeviceMemory::withRange(mapPhys, mapLen);
    if (!dm) return;
    IOMemoryMap *map = dm->map(kIOMapInhibitCache);
    dm->release();
    if (!map) return;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    const uint32_t count = (uint32_t)(mapLen / stride);
    if (count && count <= 512) {
        phx_os_efi_desc *copy = (phx_os_efi_desc *)IOMallocZero(count * sizeof(phx_os_efi_desc));
        if (copy) {
            for (uint32_t i = 0; i < count; i++) {
                const uint8_t *e = p + (size_t)i * stride;
                phx_os_efi_desc &d = copy[i];
                memcpy(&d.physical, e + 8, 8);
                memcpy(&d.pages, e + 24, 8);
                memcpy(&d.type, e + 0, 4);
                memcpy(&d.attributes, e + 32, 8);
                d.map_physical = mapPhys;
            }
            IOLockLock(c->ctxLock);
            c->efi = copy; c->efiCount = count;
            IOLockUnlock(c->ctxLock);
        }
    }
    map->release();
}

extern "C" void phx_os_iokit_set_ring(phx_os_ctx *c, volatile uint32_t *ringBase) { c->ringBase = ringBase; }

// ---- 1-2 MMIO -----------------------------------------------------------------------------------------------
// Bounds and attachment are checked HERE, not only in the shell: a register index past the aperture, or a read
// before phx_os_iokit_attach() ran, dereferenced whatever happened to follow the null mmio pointer (a kernel panic
// the first time a timer fired before start() finished mapping BAR5). Reads answer 0 and writes are dropped: a
// register the aperture does not have reads as the PCIe default anyway.
extern "C" uint32_t phx_os_mmio_read(phx_os_ctx *c, uint32_t reg) {
    if (!c || !c->mmio || reg >= c->mmioDwords) return 0;
    return c->mmio[reg];
}
extern "C" void phx_os_mmio_write(phx_os_ctx *c, uint32_t reg, uint32_t val) {
    if (!c || !c->mmio || reg >= c->mmioDwords) return;
    c->mmio[reg] = val;
}

// ---- 4-7 memory ---------------------------------------------------------------------------------------------
extern "C" int phx_os_mem_alloc(phx_os_ctx *c, int kind, uint64_t bytes, uint64_t align, phx_os_mem **out) {
    (void)c; (void)align;   // alignment: page only (see the comment below), the GPUVM mask for CONTIG
    if (!out || !bytes) return 1;
    *out = nullptr;
    phx_os_mem *m = (phx_os_mem *)IOMallocZero(sizeof(*m));
    if (!m) return 1;
    m->magic = kMemMagic; m->kind = kind; m->bytes = bytes;
    if (kind == PHX_OS_MEM_SYS_PAGES) {
        // the live kext's user-BO allocation: page-aligned only (an alignment above the page size made every
        // allocation PHYSICALLY CONTIGUOUS via kmem_alloc_contig and failed under fragmentation, 2026-10-21)
        m->bufMd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, bytes, PAGE_SIZE);
        if (!m->bufMd) { IOFree(m, sizeof(*m)); return 1; }
        bzero(m->bufMd->getBytesNoCopy(), bytes);
    } else if (kind == PHX_OS_MEM_CONTIG) {
        if (bytes > PHX_OS_CONTIG_MAX_BYTES) { IOFree(m, sizeof(*m)); return 1; }
        // the live kext's page-table chunk allocation (ptTablePhys)
        m->bufMd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, PHX_OS_CONTIG_ADDR_MASK);
        if (!m->bufMd) { IOFree(m, sizeof(*m)); return 1; }
        bzero(m->bufMd->getBytesNoCopy(), bytes);
    } else if (kind == PHX_OS_MEM_WC_ALIAS) {
        // the live zeroUmaRange / umaCopyRange mapping: IODeviceMemory::withRange + map(kIOMapWriteCombineCache)
        IODeviceMemory *dm = IODeviceMemory::withRange(align, bytes);
        if (!dm) { IOFree(m, sizeof(*m)); return 1; }
        m->wcMap = dm->map(kIOMapWriteCombineCache);
        dm->release();
        if (!m->wcMap) { IOFree(m, sizeof(*m)); return 1; }
        m->mapMode = 2;
        m->kva = reinterpret_cast<uint8_t *>(m->wcMap->getVirtualAddress());
        m->phys = align;
        *out = m;
        return 0;
    } else if (kind == PHX_OS_MEM_WB_ALIAS) {
        // Short-lived write-back cacheable alias of a physical host-DRAM carve-out range (e.g. VCN arena chunks,
        // <= 4 MiB per window). IODeviceMemory's kIOMapDefaultCache maps uncacheable (kIOMapInhibitCache) on XNU,
        // so request kIOMapCopybackCache explicitly for true WB DDR5 speed, falling back to write-combining only
        // if copyback is refused. Caller performs explicit clflush + mfence/sfence around every transfer.
        IODeviceMemory *dm = IODeviceMemory::withRange(align, bytes);
        if (!dm) { IOFree(m, sizeof(*m)); return 1; }
        m->wcMap = dm->map(kIOMapCopybackCache);   // true write-back, cacheable
        m->mapMode = m->wcMap ? 1 : 2;
        if (!m->wcMap) m->wcMap = dm->map(kIOMapWriteCombineCache);   // fall back; never fail purely on cache mode
        dm->release();
        if (!m->wcMap) { IOFree(m, sizeof(*m)); return 1; }
        m->kva = reinterpret_cast<uint8_t *>(m->wcMap->getVirtualAddress());
        m->phys = align;
        static volatile UInt32 gWbAliasLogged = 0;
        if (OSCompareAndSwap(0, 1, &gWbAliasLogged)) {
            IOLog("PhxBringup: phx_os WB_ALIAS first map phys=0x%llx bytes=0x%llx mode=%s\n",
                  (unsigned long long)align, (unsigned long long)bytes,
                  m->mapMode == 1 ? "copyback (WB)" : "write-combining (copyback unavailable)");
        }
        *out = m;
        return 0;
    } else {
        IOFree(m, sizeof(*m)); return 1;
    }
    m->phys = m->bufMd->getPhysicalAddress();
    m->kva = static_cast<uint8_t *>(m->bufMd->getBytesNoCopy());
    *out = m;
    return 0;
}

extern "C" void phx_os_mem_free(phx_os_ctx *c, phx_os_mem *m) {
    (void)c;
    if (!m) return;
    if (m->hostMd) {
        // host import: the pages were the caller's; complete() unprepares the descriptor (boRelease)
        m->hostMd->complete();
        m->hostMd->release();
    }
    if (m->wcMap) m->wcMap->release();
    if (m->bufMd) m->bufMd->release();
    m->magic = 0;
    IOFree(m, sizeof(*m));
}

extern "C" int phx_os_mem_info(phx_os_ctx *c, const phx_os_mem *m, uint64_t offset, struct phx_os_mem_info *out) {
    (void)c;
    if (!m || m->magic != kMemMagic || offset >= m->bytes) return 1;
    if (out) {
        out->bytes = m->bytes; out->kind = m->kind; out->kva = m->kva; out->phys = m->phys;
        if (m->bufMd) {
            IOByteCount segLen = 0;
            const addr64_t pa = m->bufMd->getPhysicalSegment(offset, &segLen, kIOMemoryMapperNone);
            out->phys = pa; out->kva = m->bufMd->getBytesNoCopy();
        } else if (m->hostMd) {
            IOByteCount segLen = 0;
            // never dereferenced by the kernel; hostOff makes a surface plane window start at its own offset
            out->phys = m->hostMd->getPhysicalSegment(m->hostOff + offset, &segLen, kIOMemoryMapperNone);
        } else if (m->kind == PHX_OS_MEM_WB_ALIAS) {
            // a contiguous mapping: the page containing `offset`
            out->phys = m->phys + (offset & ~(PHX_OS_PAGE_BYTES - 1));
        }
    }
    return 0;
}

extern "C" int phx_os_mem_import(phx_os_ctx *c, uint64_t user_va, uint64_t bytes, void *task, phx_os_mem **out) {
    (void)c;
    if (!out || !user_va || !bytes || (user_va & 4095) || (bytes & 4095) || !task) return 1;
    *out = nullptr;
    // the live kext's doBoImportHost: a descriptor over the caller's pages, prepared for as long as the BO lives
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(user_va, bytes, kIODirectionInOut, (task_t)task);
    if (!md) return 1;
    const IOReturn r = md->prepare();
    if (r != kIOReturnSuccess) { md->release(); return 1; }
    phx_os_mem *m = (phx_os_mem *)IOMallocZero(sizeof(*m));
    if (!m) {
        // prepare() succeeded: the pages are wired and the descriptor owns the prepare. release() alone leaked the
        // prepare (the pages stayed wired for the life of the kext); complete() is the unprepare, then release().
        md->complete();
        md->release();
        return 1;
    }
    m->magic = kMemMagic; m->kind = PHX_OS_MEM_SYS_PAGES; m->bytes = bytes; m->hostMd = md;
    *out = m;
    return 0;
}

// A window of an ALREADY-AUTHORIZED in-kernel memory descriptor (an IOSurface plane, resolved by the shell under
// the calling task) as a phx_os_mem. This is not a contract primitive: only the IOKit side of the shell can have
// such a descriptor, and it is declared in v2/PhxV2Backend.h. The descriptor is retained and prepared for the life
// of the mem (the same prepare()/complete() pairing PhxAccel's iopMapSurface uses on a surface descriptor); the
// window is named by hostOff, so no sub-descriptor object is needed on LP64. No physical address or kernel pointer
// is returned to userspace -- mem_info resolves a physical segment only for the GPU mapper.
extern "C" int phx_os_iokit_mem_from_descriptor(phx_os_ctx *c, IOMemoryDescriptor *md, uint64_t offset, uint64_t bytes,
                                                phx_os_mem **out) {
    (void)c;
    if (!md || !out || !bytes || (offset & 4095) || (bytes & 4095)) return 1;
    *out = nullptr;
    const uint64_t total = md->getLength();
    if (offset > total || bytes > total - offset) return 1;   // the window is not inside the surface
    if (md->prepare() != kIOReturnSuccess) return 1;
    phx_os_mem *m = (phx_os_mem *)IOMallocZero(sizeof(*m));
    if (!m) {
        md->complete();
        return 1;
    }
    md->retain();   // owned by the mem; free() completes and releases it
    m->magic = kMemMagic; m->kind = PHX_OS_MEM_SYS_PAGES; m->bytes = bytes; m->hostMd = md; m->hostOff = offset;
    *out = m;
    return 0;
}

// ---- 8-9 cache maintenance (the live kext's sequences, verbatim) -------------------------------------------
extern "C" int phx_os_cache_maint(phx_os_ctx *c, int op, const void *kva, uint64_t bytes) {
    if (op != PHX_OS_CACHE_WC_DRAIN && !kva) return 1;   // WC_DRAIN is a hdpFlush(): it names no range
    // A ranged flush with a zero length executes no clflush and used to be a silent success: that is exactly
    // the live 6CDF4F65 RC1 (0 clflush over a 64 MiB map). Refuse it in the hardware backend too.
    if ((op == PHX_OS_CACHE_FLUSH_LINE || op == PHX_OS_CACHE_WB_INV) && bytes == 0) return 1;
    const uint8_t *p = static_cast<const uint8_t *>(kva);
    switch (op) {
    case PHX_OS_CACHE_FLUSH_LINE:
        for (uint64_t o = 0; o < bytes; o += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(p + o) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
        return 0;
    case PHX_OS_CACHE_WB_INV:
        // the --with-uma-zero-clflush fix and the S4 restore: clflush every 64-byte line, then mfence, then sfence
        for (uint64_t o = 0; o < bytes; o += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(p + o) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
        __asm__ __volatile__("sfence" ::: "memory");
        return 0;
    case PHX_OS_CACHE_WC_DRAIN:
        // gpuSubmit L936-945: sfence; read back the ring base; HDP flush; mfence. (The shell writes the writeback
        // shadow between the two halves exactly as the live kext does: it calls this twice with the wb write between.)
        __asm__ __volatile__("sfence" ::: "memory");
        if (c && c->ringBase)   // the ring base the shell installed; null before adoptQueue
            (void)*reinterpret_cast<const volatile uint32_t *>(c->ringBase);
        hdpFlush(c);
        __asm__ __volatile__("mfence" ::: "memory");
        return 0;
    default:
        return 1;
    }
}

// ---- 10-14 mutex + condvar ------------------------------------------------------------------------------------
extern "C" phx_os_mutex *phx_os_mutex_alloc(phx_os_ctx *c, const char *name, int rank) {
    IOLock *l = IOLockAlloc();
    if (!l) return nullptr;
    phx_os_mutex *m = (phx_os_mutex *)IOMallocZero(sizeof(*m));
    if (!m) { IOLockFree(l); return nullptr; }
    m->lock = l; m->rank = rank; m->name = name; m->ctx = c;
    return m;
}
extern "C" void phx_os_mutex_lock(phx_os_mutex *m)   { IOLockLock(m->lock); }
extern "C" void phx_os_mutex_unlock(phx_os_mutex *m) { IOLockUnlock(m->lock); }
extern "C" int  phx_os_mutex_sleep(phx_os_mutex *m, void *event, uint64_t timeout_ns) {
    if (timeout_ns == 0) {
        IOLockSleep(m->lock, event, THREAD_UNINT);
        return 0;
    }
    // IOLockSleepDeadline: the lock is released while waiting, as IOLockSleep; the result tells a timeout apart
    uint64_t deadline;
    nanoseconds_to_absolutetime(timeout_ns, &deadline);
    deadline += mach_absolute_time();
    const int r = IOLockSleepDeadline(m->lock, event, deadline, THREAD_UNINT);
    return r == THREAD_TIMED_OUT ? 1 : 0;
}
extern "C" void phx_os_mutex_wake(phx_os_mutex *m, void *event) { IOLockWakeup(m->lock, event, false); }
extern "C" void phx_os_mutex_free(phx_os_mutex *m) {
    if (!m) return;
    IOLockFree(m->lock);
    IOFree(m, sizeof(*m));
}

// ---- 15-16 time ------------------------------------------------------------------------------------------------
extern "C" uint64_t phx_os_time_ns(phx_os_ctx *c) {
    (void)c;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
// IOSleep() takes MILLISECONDS (IODelay takes microseconds). The first version passed the microsecond count
// straight through, so every 1000 us sleep -- the BO zombie hold (2000 of them), the UMA free wait (2000), the
// scheduler's ring-space retry -- slept 1000 ms instead of 1 ms: a client close that should have waited 2 s could
// wait half an hour with the GPU lock in play. Every core caller passes exactly 1000 us, so the conversion is the
// live kext's IOSleep(1) restored; a sub-millisecond request spins in IODelay (it cannot be expressed in ms) and 0
// is a no-op rather than a surprise 1 ms.
extern "C" void phx_os_sleep_us(phx_os_ctx *c, uint32_t us) {
    (void)c;
    if (!us) return;
    if (us < 1000) { IODelay(us); return; }
    IOSleep((us + 999) / 1000);
}
extern "C" void phx_os_delay_us(phx_os_ctx *c, uint32_t us) { (void)c; IODelay(us); }

// ---- 17 log: formatted ONCE into a bounded stack buffer, then one IOLog ----------------------------------
// A variadic contract needs one libc formatting call; this is the only one in the backend (vsnprintf, public KPI:
// libkern/libkern.h, which recommends it over the deprecated vsprintf). Bounded: no unbounded varargs go into IOLog
// and no allocation. (An earlier version kept a 64-line ring in the ctx for a shell to republish; nothing ever read
// it, and it needed a second unproven libc call, strlcpy. Both the ring and the copy are gone. See gate K2.)
//
// Item 268 (Part A): the 12 KiB static BSS ring below is that observability gap closed properly: every formatted
// phx[E/I/D] line is recorded with a monotonic sequence number, level and NUL-terminated truncated text BEFORE the
// unchanged IOLog/os_log calls. On this macOS the EFI-injected image's IOLog/os_log lines are dropped by the kernel's
// unified-log sender resolution, so the ring is the only in-kernel copy; it is read back read-only through selector
// 114 op 1 (no new sysctl OID, no KPI import, no allocation, lock-free/atomic). 64 slots x 192 B = 12 KiB BSS.
static phx::logring::Ring g_phxLogRing;

extern "C" void phx_os_log(phx_os_ctx *c, int level, const char *fmt, ...) {
    (void)c;
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    const char levelChar = level == PHX_OS_LOG_ERROR ? 'E' : level == PHX_OS_LOG_INFO ? 'I' : 'D';
    g_phxLogRing.write(levelChar, buf);
    IOLog("phx[%c] %s\n", levelChar, buf);
    // Item 265 P1: IOLog is not persisted to the unified log or /var/log/system.log on this machine (the
    // 2026-12-23 hang left no phx[I]/phx[E] line in either), which is the observability gap behind the unattributed
    // debug.phx_hang_kills 0->4. Mirror every line through the public <os/log.h> KPI: os_log_error for errors and
    // os_log (OS_LOG_TYPE_DEFAULT, persisted) otherwise. The format strings are constants, as the os_log macro
    // requires; buf is already bounded to 191 bytes (the 256-byte physical cap of one entry).
    if (level == PHX_OS_LOG_ERROR)
        os_log_error(OS_LOG_DEFAULT, "phx[E] %{public}s", buf);
    else if (level == PHX_OS_LOG_INFO)
        os_log(OS_LOG_DEFAULT, "phx[I] %{public}s", buf);
    else
        os_log(OS_LOG_DEFAULT, "phx[D] %{public}s", buf);
}

// Read-only accessors over the static log ring (phx_log_ring.h). Defined here for the kernel; backend_sim.cpp
// provides the same two symbols for the offline tests. No allocation, no lock, bounded copy.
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

// ---- 18 sysctl: lazily registered, as the live kext does on the first client --------------------------------
// A sysctl_oid needs a name string and a handler; the SYSCTL_* macros build those at file scope. The backend
// builds the struct here at runtime (the oid_list must be set up in registration order, which is what the macro
// expansion does too). Only the two variable-backed types are supported; 'p' (proc) sysctls are the shell's.
extern "C" int phx_os_sysctl_register(phx_os_ctx *c, const struct phx_os_sysctl_def *defs, uint32_t count) {
    if (!defs) return count ? 1 : 0;
    if (!c) return 1;
    constexpr uint32_t kMaxOids = (uint32_t)(sizeof(c->oids) / sizeof(c->oids[0]));
    static_assert(kMaxOids == kMaxSysctlOids, "oids[] capacity must match kMaxSysctlOids");
    // Capacity first: a table that does not fit must not register half of itself and leave the rest of the caller's
    // OIDs pointing at variables the kernel cannot see. Log the exact overflow so a future table addition is
    // immediately visible in the kernel log instead of looking like a generic registration failure.
    if (count > kMaxOids || c->nOids + count > kMaxOids) {
        IOLog("phx_os_iokit: sysctl OID table rejected: have %u, adding %u, max %u\n",
              c->nOids, count, kMaxOids);
        return 1;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!defs[i].name || !defs[i].var || (defs[i].type != PHX_OS_SYSCTL_TYPE_INT && defs[i].type != PHX_OS_SYSCTL_TYPE_QUAD))
            return 1;
        // The same struct the SYSCTL_INT / SYSCTL_QUAD macros build, field by field: SYSCTL_STRUCT_INIT
        // stringifies its name argument (#name), so a runtime name cannot go through it. The macro puts the
        // struct in a linker set that registers at load, before BSD is up; the live kext registers lazily on
        // the first client, and so does this. INT: arg2 = sizeof(int), fmt "I"; QUAD: arg2 = 0, fmt "Q".
        // The handler follows the TYPE: CTLTYPE_QUAD with sysctl_handle_int (the first cut set it unconditionally)
        // reads and writes a 4-byte int where the caller's quad lives, i.e. the top half of every 64-bit counter
        // was never read and a write truncated the value. XNU dispatches on oid_handler, not on oid_kind.
        const bool isInt = defs[i].type == PHX_OS_SYSCTL_TYPE_INT;
        const bool rdOnly = (defs[i].flags & PHX_OS_SYSCTL_RD) != 0;
        struct sysctl_oid *oid = (struct sysctl_oid *)IOMallocZero(sizeof(*oid));
        if (!oid) return 1;
        oid->oid_parent  = &sysctl__debug_children;
        oid->oid_number  = OID_AUTO;
        oid->oid_kind    = (int)((isInt ? CTLTYPE_INT : CTLTYPE_QUAD) |
                                 (rdOnly ? CTLFLAG_RD : CTLFLAG_RW) | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid->oid_arg1    = defs[i].var;
        oid->oid_arg2    = (int)(isInt ? sizeof(int) : 0);
        oid->oid_name    = defs[i].name;
        oid->oid_handler = isInt ? sysctl_handle_int : sysctl_handle_quad;
        oid->oid_fmt     = isInt ? "I" : "Q";
        oid->oid_descr   = defs[i].desc;
        oid->oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(oid);
        c->oids[c->nOids++] = oid;
    }
    // High-water diagnostic: log once when the table reaches 75% of capacity, so a future addition that pushes the
    // total toward kMaxSysctlOids is caught before an entire table is dropped.
    if (!c->oidHighWaterLogged && c->nOids >= kSysctlOidsWarnWater) {
        c->oidHighWaterLogged = true;
        IOLog("phx_os_iokit: sysctl OID high-water %u/%u registered\n", c->nOids, kMaxOids);
    }
    return 0;
}

// ---- 19 periodic timer: thread_call, with the cancel_wait contract -------------------------------------------
// `stop` is the documented thread_call self-rearm idiom (the live kext's hangStop/hangCall): set it with RELEASE
// before cancel_wait, read it with ACQUIRE before re-arming, so a tick that is already running either sees the flag
// and does not arm again, or armed before the cancel and is cancelled by it.
static void phxOsTimerTick(thread_call_param_t p0, thread_call_param_t) {
    PhxOsTimer *t = (PhxOsTimer *)p0;
    if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return;
    t->fn(t->arg);
    if (!__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
        uint64_t d;
        clock_interval_to_deadline(t->periodMs, kMillisecondScale, &d);
        thread_call_enter_delayed(t->call, d);
    }
}

// The timers[] registry is written by a client's start/stop thread and by timer cancellation from any thread: the
// first cut mutated it lock-free (two cancels could hand out the same slot twice and lose a timer). Every mutation
// is under ctxLock now. thread_call_cancel_wait() is called with the lock DROPPED: it waits for a running callback,
// and the callback must never be blocked behind the registry lock.
extern "C" int phx_os_timer_periodic(phx_os_ctx *c, uint32_t period_ms, phx_os_timer_fn fn, void *arg, void **timer_out) {
    if (!c) return 1;
    if (timer_out == nullptr && fn == nullptr) {
        // cancel: thread_call_cancel_wait, free, unregister
        PhxOsTimer *t = (PhxOsTimer *)arg;
        if (!t) return 0;
        __atomic_store_n(&t->stop, true, __ATOMIC_RELEASE);
        thread_call_cancel_wait(t->call);
        if (c->ctxLock) IOLockLock(c->ctxLock);
        for (uint32_t i = 0; i < c->nTimers; i++)
            if (c->timers[i] == t) { c->timers[i] = c->timers[--c->nTimers]; break; }
        if (c->ctxLock) IOLockUnlock(c->ctxLock);
        thread_call_free(t->call);
        IOFree(t, sizeof(*t));
        return 0;
    }
    if (!fn || !timer_out || !period_ms) return 1;
    *timer_out = nullptr;
    const uint32_t kMaxTimers = (uint32_t)(sizeof(c->timers) / sizeof(c->timers[0]));
    PhxOsTimer *t = (PhxOsTimer *)IOMallocZero(sizeof(*t));
    if (!t) return 1;
    t->fn = fn; t->arg = arg; t->ctx = c; t->periodMs = period_ms;
    t->call = thread_call_allocate(phxOsTimerTick, t);
    if (!t->call) { IOFree(t, sizeof(*t)); return 1; }
    if (c->ctxLock) IOLockLock(c->ctxLock);
    const bool full = c->nTimers >= kMaxTimers;
    if (!full) c->timers[c->nTimers++] = t;
    if (c->ctxLock) IOLockUnlock(c->ctxLock);
    if (full) { thread_call_free(t->call); IOFree(t, sizeof(*t)); return 1; }
    uint64_t d;
    clock_interval_to_deadline(period_ms, kMillisecondScale, &d);
    thread_call_enter_delayed(t->call, d);
    *timer_out = t;
    return 0;
}

// ---- 20 boot-args EFI map: the copy taken at attach ---------------------------------------------------------------
// Consuming copy: each call copies the next <= max descriptors and advances the cursor; out == NULL resets the
// cursor and returns the total count. The cursor is the only mutable state and is read/written under ctxLock, so a
// probe (single-threaded at start) and a later reader cannot interleave chunks.
extern "C" uint32_t phx_os_bootargs_efi_map(phx_os_ctx *c, struct phx_os_efi_desc *out, uint32_t max) {
    if (!c->efi) return 0;
    if (!out) {
        if (c->ctxLock) IOLockLock(c->ctxLock);
        c->efiCursor = 0;
        if (c->ctxLock) IOLockUnlock(c->ctxLock);
        return c->efiCount;
    }
    if (c->ctxLock) IOLockLock(c->ctxLock);
    uint32_t from = c->efiCursor;
    if (from > c->efiCount) from = c->efiCount;
    const uint32_t n = c->efiCount - from < max ? c->efiCount - from : max;
    for (uint32_t i = 0; i < n; i++) out[i] = c->efi[from + i];
    c->efiCursor = from + n;
    if (c->ctxLock) IOLockUnlock(c->ctxLock);
    return n;
}

// ---- WC alias window (the live kext's zeroUmaRange / umaCopyRange mapping) -----------------------------------
// Maps [phys, phys + bytes) write-combining and returns the kernel VA; the caller must phx_os_iokit_wc_unmap it.
extern "C" void *phx_os_iokit_wc_map(phx_os_ctx *c, uint64_t phys, uint64_t bytes, IOMemoryMap **mapOut) {
    (void)c;
    IODeviceMemory *dm = IODeviceMemory::withRange(phys, bytes);
    if (!dm) return nullptr;
    IOMemoryMap *map = dm->map(kIOMapWriteCombineCache);
    dm->release();
    if (!map) return nullptr;
    *mapOut = map;
    return reinterpret_cast<void *>(map->getVirtualAddress());
}
extern "C" void phx_os_iokit_wc_unmap(phx_os_ctx *c, IOMemoryMap *map) { (void)c; if (map) map->release(); }

// ---- clientMemoryForType: the descriptor behind a BO ----------------------------------------------------------
// The live kext kept the IOMemoryDescriptor each Bo was made from and retained it for the mapping. The core's
// BoTable keeps the phx_os_mem, so the shell asks the backend for the same object: a SYS_PAGES BO lends its
// IOBufferMemoryDescriptor, a host import its (prepared) IOMemoryDescriptor, and a high-UMA BO nothing -- there is
// no CPU mapping of the carve-out, so clientMemoryForType refuses it. Returns RETAINED, or NULL.
extern "C" IOMemoryDescriptor *phx_os_iokit_mem_descriptor(phx_os_ctx *c, phx_os_mem *m) {
    (void)c;
    if (!m || m->magic != kMemMagic) return nullptr;
    IOMemoryDescriptor *md = m->bufMd ? static_cast<IOMemoryDescriptor *>(m->bufMd)
                                      : static_cast<IOMemoryDescriptor *>(m->hostMd);
    if (md) md->retain();
    return md;
}
