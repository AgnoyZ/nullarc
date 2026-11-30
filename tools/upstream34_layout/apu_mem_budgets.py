#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in: APU memory budgets across all clients (upstream PR #17, composed on the UMA-staged driver).

Nothing here edits the baseline. `candidate_driver()` is a deterministic transform of the *already staged*
PhxBringup.cpp (the output of build34_uma_stage.stage_driver() without this flag); every anchor must match exactly
once or it refuses. It never builds, installs or loads a kext and touches no hardware.

What it adds (debug.phx_mem_*):
  - phx_mem_bytes / phx_mem_peak: the bytes of BO memory the kernel has wired for all clients together, and its peak;
  - phx_mem_cap_mb: a ceiling on that total (6144 MiB; 0 = no cap). A BO that would pass it is refused with
    kIOReturnNoMemory instead of being made;
  - phx_mem_ref_*: why allocations were refused (visible / high pool, GTT, the cap, handles, map slots, page tables,
    kernel allocation, host imports), so a "VRAM full" in an app can be traced to the limit that said no;
  - larger per-client pools: CPU-visible 1 GiB, high 3 GiB, GTT 2 GiB per client / 512 MiB per BO.

What is counted, and why:
  - counted: every BO the kernel wires for a client, i.e. the IOBufferMemoryDescriptor behind a CPU-visible, high-pool
    or GTT BO, and a host import (the caller's pages, prepared). These are the allocations that use system RAM.
  - NOT counted: a BO backed by the high-UMA pool (b.uma). Its bytes come from the UMA carve-out PhxUmaPool owns, not
    from wired system RAM: charging them would count the carve-out against a system-RAM ceiling and refuse BOs while
    the machine still has RAM (upstream has no such BO: its high pool is wired).
  - charged when the BO is certain to be made (a handle was found), given back if the kernel allocation then fails;
  - given back in boRelease(), the one place wired BO memory is released. A BO freed while the GPU may still read it is
    kept as a zombie (--with-bo-fence-retire) and released when it is reaped, so it stays counted until then: the
    memory is still wired. Nothing else releases a wired BO.

Differences from the upstream PR, each deliberate for this driver:
  - the UMA-aware accounting above, and a charge that cannot overshoot the cap under concurrent creators: the bytes
    are reserved first and rolled back if the cap says no, instead of being checked against a value that another
    thread may have changed since;
  - the per-client placement order is kept (high-UMA pool, then CPU-visible, then the wired high pool): the PR's
    high-pool-first order was a fix for a build whose visible pool filled with everything, and is not this driver's;
  - kPtChunks stays at the value the UMA staging sets (192): the PR's 256 is a page-table size, not a memory budget.
"""
import hashlib

DRIVER = 'src/phxbringup/PhxBringup.cpp'

# ---- what the counter may reach: the cap and the pools ---------------------------------------------------------
CAPS_ANCHOR = '''// Pools reported to RADV. E1 backs every BO with system memory, so these are budgets, not hardware:
// BAR0 is 256 MiB on this machine, the UMA carve-out 6 GiB.
static constexpr uint64_t kVisTotal = 256ull << 20;
static constexpr uint64_t kHiTotal = 1536ull << 20;
static constexpr uint64_t kGttCap = 512ull << 20;
static constexpr uint64_t kGttMaxBo = 256ull << 20;
'''
CAPS_INSERT = '''// Pools reported to RADV. E1 backs every BO with system memory, so these are budgets, not hardware; a CPU mapping of
// any BO is its own pages (clientMemoryForType), never BAR0. Per client they are larger than they were, and
// debug.phx_mem_cap_mb bounds what all clients wire together (see phx_mem_* below).
static constexpr uint64_t kVisTotal = 1024ull << 20;
static constexpr uint64_t kHiTotal = 3072ull << 20;
static constexpr uint64_t kGttCap = 2048ull << 20;
static constexpr uint64_t kGttMaxBo = 512ull << 20;

// debug.phx_mem_*: BO memory the kernel has wired for every client (BOs and host imports), its cap, and why an
// allocation was refused. A BO backed by the high-UMA pool is carve-out memory, not wired RAM: it is not counted.
static volatile SInt64 gMemBytes, gMemPeak;
static int gMemCapMb = 6144;
static volatile SInt32 gMemRefVis, gMemRefHi, gMemRefGtt, gMemRefCap, gMemRefHandles, gMemRefMaps, gMemRefPt,
    gMemRefAlloc, gMemRefHost, gMemRefLogged;
SYSCTL_QUAD(_debug, OID_AUTO, phx_mem_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gMemBytes,
            "bytes of BOs and host imports wired for all clients (UMA-pool BOs excluded)");
SYSCTL_QUAD(_debug, OID_AUTO, phx_mem_peak, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gMemPeak, "peak of phx_mem_bytes");
SYSCTL_INT(_debug, OID_AUTO, phx_mem_cap_mb, CTLFLAG_RW | CTLFLAG_LOCKED, &gMemCapMb, 0,
           "MiB all clients may have wired together (0 no cap)");
#define PHX_MEM_RO(name, var, desc) SYSCTL_INT(_debug, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&var, 0, desc)
PHX_MEM_RO(phx_mem_ref_vis, gMemRefVis, "VRAM BOs refused: the client's CPU-visible pool was full");
PHX_MEM_RO(phx_mem_ref_hi, gMemRefHi, "VRAM BOs refused: the wired high pool was full");
PHX_MEM_RO(phx_mem_ref_gtt, gMemRefGtt, "GTT BOs refused: the client's GTT pool was full or the BO too big");
PHX_MEM_RO(phx_mem_ref_cap, gMemRefCap, "BOs refused by phx_mem_cap_mb");
PHX_MEM_RO(phx_mem_ref_handles, gMemRefHandles, "BOs refused: the client had no free handle");
PHX_MEM_RO(phx_mem_ref_maps, gMemRefMaps, "GPU mappings refused: the client had no free map slot");
PHX_MEM_RO(phx_mem_ref_pt, gMemRefPt, "GPU mappings refused: the client's page tables were full");
PHX_MEM_RO(phx_mem_ref_alloc, gMemRefAlloc, "BOs refused: the kernel had no memory for them");
PHX_MEM_RO(phx_mem_ref_host, gMemRefHost, "host imports refused: the client's import budget was full");
static struct sysctl_oid *const kMemOids[] = {
    &sysctl__debug_phx_mem_bytes, &sysctl__debug_phx_mem_peak, &sysctl__debug_phx_mem_cap_mb,
    &sysctl__debug_phx_mem_ref_vis, &sysctl__debug_phx_mem_ref_hi, &sysctl__debug_phx_mem_ref_gtt,
    &sysctl__debug_phx_mem_ref_cap, &sysctl__debug_phx_mem_ref_handles, &sysctl__debug_phx_mem_ref_maps,
    &sysctl__debug_phx_mem_ref_pt, &sysctl__debug_phx_mem_ref_alloc, &sysctl__debug_phx_mem_ref_host,
};
// Counts a refusal; the first 32 are logged with the calling process (externalMethod runs on the caller's thread).
static void memRefused(volatile SInt32 *counter, const char *why, uint64_t size) {
    OSIncrementAtomic(counter);
    if (OSIncrementAtomic(&gMemRefLogged) < 32) {
        char name[32] = {};
        proc_selfname(name, sizeof(name));
        IOLog("PhxBringup: %s refused %llu KiB for %s[%d] (all clients have %lld MiB wired, cap %d MiB)\\n", why,
              (unsigned long long)(size >> 10), name, proc_selfpid(), (long long)(gMemBytes >> 20), gMemCapMb);
    }
}
// Reserves size from the all-client total before anything is allocated; false (counted) when the cap says no, in
// which case nothing is reserved. The bytes are taken first and given back if that passes the cap, so two clients
// allocating at once cannot both be told yes against a total the other has not added to yet.
static bool memCharge(uint64_t size) {
    const int capMb = gMemCapMb;
    const SInt64 bytes = static_cast<SInt64>(size);
    const SInt64 now = OSAddAtomic64(bytes, &gMemBytes) + bytes;
    if (capMb > 0 && static_cast<uint64_t>(now) > (static_cast<uint64_t>(capMb) << 20)) {
        OSAddAtomic64(-bytes, &gMemBytes);
        memRefused(&gMemRefCap, "phx_mem_cap_mb", size);
        return false;
    }
    for (SInt64 peak = gMemPeak; now > peak; peak = gMemPeak)
        if (OSCompareAndSwap64(static_cast<UInt64>(peak), static_cast<UInt64>(now), reinterpret_cast<volatile UInt64 *>(&gMemPeak)))
            break;
    return true;
}
// Gives reserved bytes back. A release is only ever paired with a charge, but a counter that could go below zero
// would wrap to a huge unsigned total and refuse everything after: so it is held at zero, and that is logged.
static void memUncharge(uint64_t size) {
    const SInt64 bytes = static_cast<SInt64>(size);
    for (SInt64 now = OSAddAtomic64(-bytes, &gMemBytes) - bytes; now < 0; now = gMemBytes)
        if (OSCompareAndSwap64(static_cast<UInt64>(now), 0, reinterpret_cast<volatile UInt64 *>(&gMemBytes))) {
            if (OSIncrementAtomic(&gMemRefLogged) < 32)
                IOLog("PhxBringup: phx_mem_bytes was %lld bytes below zero: a release had no charge\\n", -now);
            break;
        }
}
'''

# ---- vmPte(): a page table that cannot grow --------------------------------------------------------------------
VM_PTE_ANCHOR = '''        if (!(*e & 1)) {
            if (!alloc || c.used >= c.pages)
                return nullptr;
'''
VM_PTE_INSERT = '''        if (!(*e & 1)) {
            if (!alloc || c.used >= c.pages) {
                if (alloc)
                    OSIncrementAtomic(&gMemRefPt);   // a mapping needed a page table and the context has no room for one
                return nullptr;
            }
'''

# ---- doBoCreate(): refusals counted, wired BOs charged --------------------------------------------------------
# The fork's doBoCreate answers a VRAM|NO_CPU_ACCESS request from the high-UMA pool first and returns there; what
# follows is the wired path, unchanged in its order (CPU-visible, then the wired high pool, then GTT).
BOCREATE_ANCHOR = '''    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && (bos[h].md || bos[h].uma))
        h++;
    if (h >= PHXN_MAX_BOS)
        return kIOReturnNoResources;

    if (wantsHiUma) {
'''
BOCREATE_INSERT = '''    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && (bos[h].md || bos[h].uma))
        h++;
    if (h >= PHXN_MAX_BOS) {
        memRefused(&gMemRefHandles, "BO handle", size);
        return kIOReturnNoResources;
    }

    if (wantsHiUma) {
'''
BOCREATE_POOL_ANCHOR = '''        } else if (wantsHiUma && hiUsed + size <= kHiTotal) {
            domain = 4;
            bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;
            pool = &hiUsed;
        } else {
            return kIOReturnNoMemory;
        }
    } else {
'''
BOCREATE_POOL_INSERT = '''        } else if (wantsHiUma && hiUsed + size <= kHiTotal) {
            domain = 4;
            bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;
            pool = &hiUsed;
        } else {
            // the CPU-visible pool is full. When the BO was eligible for the wired high pool, that was full too;
            // otherwise only the visible pool was ever in question.
            if (wantsHiUma)
                memRefused(&gMemRefHi, "VRAM (CPU-visible and wired high pools full)", size);
            else
                memRefused(&gMemRefVis, "CPU-visible VRAM", size);
            return kIOReturnNoMemory;
        }
    } else {
'''
BOCREATE_GTT_ANCHOR = '''        if (size > kGttMaxBo || gttUsed + size > effectiveGttCap)
            return kIOReturnNoMemory;
        domain = 2;
'''
BOCREATE_GTT_INSERT = '''        if (size > kGttMaxBo || gttUsed + size > effectiveGttCap) {
            memRefused(&gMemRefGtt, "GTT", size);
            return kIOReturnNoMemory;
        }
        domain = 2;
'''
# Charged once the BO is certain to be made: the pool is chosen and a handle was found.
BOCREATE_CHARGE_ANCHOR = '''    (void)align;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, PAGE_SIZE);
    if (!md)
        return kIOReturnNoMemory;
    bzero(md->getBytesNoCopy(), size);
    *pool += size;
'''
BOCREATE_CHARGE_INSERT = '''    (void)align;
    if (!memCharge(size))
        return kIOReturnNoMemory;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, PAGE_SIZE);
    if (!md) {
        memUncharge(size);
        memRefused(&gMemRefAlloc, "kernel allocation", size);
        return kIOReturnNoMemory;
    }
    bzero(md->getBytesNoCopy(), size);
    *pool += size;
'''

# ---- boRelease(): the one place wired BO memory is released ----------------------------------------------------
# After the b.uma return, so a high-UMA BO (never charged) gives nothing back. A BO kept as a zombie by
# doBoFree() is released here when it is reaped: it stays counted for as long as its memory is wired.
BORELEASE_ANCHOR = '''        b = Bo{};
        return;
    }
    if (b.host)
        b.md->complete();
    if (b.md)
        b.md->release();
    b = Bo{};
}
'''
BORELEASE_INSERT = '''        b = Bo{};
        return;
    }
    if (b.host)
        b.md->complete();
    if (b.md)
        b.md->release();
    memUncharge(b.size);
    b = Bo{};
}
'''

# ---- doBoImportHost(): refusals counted, the caller's pages charged while they are prepared -----------------
IMPORT_ANCHOR = '''    if (size > kHostMaxBo || hostUsed + size > kHostCap)
        return kIOReturnNoMemory;
    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && (bos[h].md || bos[h].uma))
        h++;
    if (h >= PHXN_MAX_BOS)
        return kIOReturnNoResources;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, task);
    if (!md)
        return kIOReturnNoMemory;
    const IOReturn r = md->prepare();
    if (r != kIOReturnSuccess) {
        md->release();
        return r;
    }
'''
IMPORT_INSERT = '''    if (size > kHostMaxBo || hostUsed + size > kHostCap) {
        memRefused(&gMemRefHost, "host import", size);
        return kIOReturnNoMemory;
    }
    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && (bos[h].md || bos[h].uma))
        h++;
    if (h >= PHXN_MAX_BOS) {
        memRefused(&gMemRefHandles, "BO handle (host import)", size);
        return kIOReturnNoResources;
    }
    if (!memCharge(size))
        return kIOReturnNoMemory;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, task);
    if (!md) {
        memUncharge(size);
        return kIOReturnNoMemory;
    }
    const IOReturn r = md->prepare();
    if (r != kIOReturnSuccess) {
        md->release();
        memUncharge(size);
        return r;
    }
'''

# ---- doGemVa(): a mapping refused for want of a map slot --------------------------------------------------------
GEMVA_ANCHOR = '''        if (freei < 0)
            return kIOReturnNoMemory;
        if (b->uma && (v->flags & PHX_AMDGPU_VM_PAG'''
GEMVA_INSERT = '''        if (freei < 0) {
            memRefused(&gMemRefMaps, "GPU map slot", v->map_size);
            return kIOReturnNoMemory;
        }
        if (b->uma && (v->flags & PHX_AMDGPU_VM_PAG'''

# ---- the sysctls, after whichever optional module registered last ----------------------------------------------
# Both anchors still match once whatever was composed: the SMU PM module inserts before the very same text, and
# an insert that ends with its own anchor keeps the anchor single-match.
SYSCTL_REGISTER_ANCHOR = '    }\n    if (type != PHXN_UC_TYPE)\n'
SYSCTL_REGISTER_INSERT = '''        for (struct sysctl_oid *o : kMemOids)
            sysctl_register_oid(o);
''' + SYSCTL_REGISTER_ANCHOR
SYSCTL_UNREGISTER_ANCHOR = '        gSysctlUp = 0;\n    }\n'
SYSCTL_UNREGISTER_INSERT = '''        for (struct sysctl_oid *o : kMemOids)
            sysctl_unregister_oid(o);
''' + SYSCTL_UNREGISTER_ANCHOR

REPLACEMENTS = [
    (CAPS_ANCHOR, CAPS_INSERT),
    (VM_PTE_ANCHOR, VM_PTE_INSERT),
    (BOCREATE_ANCHOR, BOCREATE_INSERT),
    (BOCREATE_POOL_ANCHOR, BOCREATE_POOL_INSERT),
    (BOCREATE_GTT_ANCHOR, BOCREATE_GTT_INSERT),
    (BOCREATE_CHARGE_ANCHOR, BOCREATE_CHARGE_INSERT),
    (BORELEASE_ANCHOR, BORELEASE_INSERT),
    (IMPORT_ANCHOR, IMPORT_INSERT),
    (GEMVA_ANCHOR, GEMVA_INSERT),
    (SYSCTL_REGISTER_ANCHOR, SYSCTL_REGISTER_INSERT),
    (SYSCTL_UNREGISTER_ANCHOR, SYSCTL_UNREGISTER_INSERT),
]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def _once(source, old, new, what):
    if source.count(old) != 1:
        raise ValueError('APU memory budget anchor drift: ' + what)
    return source.replace(old, new, 1)


def candidate_driver(staged):
    """Apply the memory budgets to an already UMA-staged PhxBringup.cpp; refuse any anchor drift.

    Refuses a text that already carries the module (a second copy would double every charge)."""
    text = staged if isinstance(staged, str) else staged.decode()
    if 'static struct sysctl_oid *const kMemOids[]' in text:
        raise ValueError('APU memory budget anchor drift: the driver already carries phx_mem_*')
    for old, new in REPLACEMENTS:
        text = _once(text, old, new, old.strip().splitlines()[0][:60])
    return text.encode()


# The numbers the staged driver must carry, for tests and for the report.
VIS_TOTAL = 1024 << 20
HI_TOTAL = 3072 << 20
GTT_CAP = 2048 << 20
GTT_MAX_BO = 512 << 20
DEFAULT_CAP_MB = 6144
REFUSAL_COUNTERS = ('vis', 'hi', 'gtt', 'cap', 'handles', 'maps', 'pt', 'alloc', 'host')
OID_NAMES = ('phx_mem_bytes', 'phx_mem_peak', 'phx_mem_cap_mb') + tuple('phx_mem_ref_' + c for c in REFUSAL_COUNTERS)


class Budget:
    """The accounting rule, in Python, for the tests to check the staged C++ against.

    wired BO (vis / hi / gtt, or a host import): charged when made, given back when its memory is released.
    high-UMA BO: never charged (carve-out memory, not wired RAM)."""

    def __init__(self, cap_bytes=DEFAULT_CAP_MB << 20):
        self.cap = cap_bytes
        self.total = 0
        self.peak = 0

    def charge(self, size, uma=False):
        if uma:
            return True
        if self.cap and self.total + size > self.cap:
            return False
        self.total += size
        self.peak = max(self.peak, self.total)
        return True

    def release(self, size, uma=False):
        if uma:
            return
        assert size <= self.total, 'released more than was ever charged'
        self.total -= size
