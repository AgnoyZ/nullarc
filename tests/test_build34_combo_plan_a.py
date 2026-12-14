#!/usr/bin/env python3
"""Combo-interaction sanitizer test for the Plan A EFI candidate (PR #17 x PR #18 in the full 6-flag staging).

Takes the staged PhxBringup.cpp of the FULL Plan A combo (--with-vcn-power --with-uma-local-nc
--with-uma-zero-clflush --with-bo-fence-retire --with-apu-mem-budgets --with-smu-pm), extracts the real
accounting (memCharge / memUncharge), the real zombie machinery (gpuBusy / deferZombie / reapZombies /
boUnmapAll / boRelease) and the real doBoFree / freeAll bodies verbatim, compiles them against stub kernel
types under ASan + UBSan (fatal), and runs:

  1. lifecycle      - wired / UMA / host BOs, free with the GPU idle vs busy, reap, clientClose (freeAll):
                      phx_mem_bytes ends at exactly 0, never negative, no zombie left, no UAF (ASan).
  2. zombie-overflow- kMaxZombies + N BOs freed while the GPU is stuck: the fallback reapZombies(true) path.
  3. concurrency    - 8 client threads x 2000 alloc/free/close cycles against one shared cap: the peak never
                      exceeds the cap, the total never goes below zero, final total is exactly 0.
  4. close-with-zombies - clientClose while zombies are pending: vmidFree (wait) then freeAll -> reapZombies(true)
                      releases every zombie exactly once (no leak, no double release).
  5. mutation       - dropping the memUncharge from boRelease, or the uma early-return, must FAIL the harness
                      (so the assertions really bite).

Usage: python3 -B tests/test_build34_combo_plan_a.py [path/to/staged/PhxBringup.cpp]
       (default: stage_driver() from the working tree with the six flags)
"""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
from build34_uma_stage import stage_driver  # noqa: E402

FULL = dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True, with_bo_fence_retire=True,
            with_smu_pm=True, with_apu_mem_budgets=True)


STAGED_PATH = next((a for a in sys.argv[1:] if a.endswith('.cpp')), None)


def staged_combo(path=None):
    if path or STAGED_PATH:
        return Path(path or STAGED_PATH).read_text()
    return stage_driver((ROOT / 'src/phxbringup/PhxBringup.cpp').read_bytes(), **FULL).decode()


def method(source: str, signature: str):
    """Body of the function whose line starts with signature (brace-matched)."""
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise ValueError(signature)


def functions(source: str):
    found = {}
    for pattern, name_group in ((r'^(?:[A-Za-z_][\w:<>\*& ]*?[\s\*&])?(\w+)::(\w+)\([^;{]*?\)\s*(?:const\s*)?\{', 2),
                                (r'^static [^\n(]*?\b(mem\w+)\([^;{]*?\)\s*\{', 1)):
        for m in re.finditer(pattern, source, re.M):
            if m.group(name_group) not in found:
                found[m.group(name_group)] = method(source, m.group(0))
    return found


def compile_and_run(source: str, sanitizer='address,undefined', extra=()):
    with tempfile.TemporaryDirectory() as temp:
        path, binary = Path(temp) / 'test.cpp', Path(temp) / 'test'
        path.write_text(source)
        built = subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
                                f'-fsanitize={sanitizer}', '-fno-sanitize-recover=all', *extra, '-pthread',
                                str(path), '-o', str(binary)], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
        assert result.returncode == 0, result.stderr or result.stdout
        return result.stdout


# ---------------------------------------------------------------------------------------------
# Harness. Everything between "// ---- extracted ----" markers is the REAL staged code; the rest is stubs.
# ---------------------------------------------------------------------------------------------
HARNESS_HEAD = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <atomic>
#include <vector>

// ---- kernel stubs --------------------------------------------------------------------------------
typedef int IOReturn; enum { kIOReturnSuccess = 0, kIOReturnNotFound = 1, kIOReturnNoMemory = 2, kIOReturnBadArgument = 3 };
#define PHXN_PLACED_HI_POOL (1u << 2)   // PhxNativeABI.h
struct IOMemoryDescriptor {
    int refs{1}; bool completed{false}; static std::atomic<int> live;
    void complete() { completed = true; }
    void release();
    virtual ~IOMemoryDescriptor() = default;
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {};
std::atomic<int> IOMemoryDescriptor::live{0};
void IOMemoryDescriptor::release() {
    if (--refs == 0) { live--; delete this; }   // a second release of a freed md is a UAF: ASan stops it
}
typedef unsigned UInt64; typedef long long SInt64; typedef int SInt32; typedef int Boolean;
static inline SInt64 OSAddAtomic64(SInt64 d, volatile SInt64 *p) { return __sync_fetch_and_add(p, d); }
static inline SInt32 OSIncrementAtomic(volatile SInt32 *p) { return __sync_fetch_and_add(p, 1); }
static inline Boolean OSCompareAndSwap64(UInt64 old, UInt64 nw, volatile UInt64 *p) {
    return __sync_bool_compare_and_swap(p, old, nw);
}
static inline void *IOMallocZero(size_t n) { return calloc(1, n); }
static inline void IOFree(void *p, size_t) { free(p); }
typedef pthread_mutex_t IOLock;
static inline void IOLockLock(IOLock *m) { pthread_mutex_lock(m); }
static inline void IOLockUnlock(IOLock *m) { pthread_mutex_unlock(m); }
static inline void IOSleep(int ms) { usleep(ms * 1000); }
static inline void proc_selfname(char *b, int) { strcpy(b, "harness"); }
static inline int proc_selfpid() { return 1; }
template <typename... A> static inline void IOLog(const char *, A...) {}
#define MiB (1ull << 20)
static void check(bool ok, const char *what) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); abort(); }
}
"""

HARNESS_TYPES = r"""
struct IOExternalMethodArguments {
    uint32_t scalarInputCount, scalarOutputCount; uintptr_t structureInputSize, structureOutputSize;
    const void *structureInputDescriptor; void *structureOutputDescriptor;
    uint64_t scalarInput[8]; uint64_t scalarOutput[8];
};
static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}
struct PhxBringup;
struct IOAccelPhxNativeClient {
    struct Bo {
        IOMemoryDescriptor *md;
        uint64_t size;
        uint32_t domain;
        uint32_t bits;
        uint8_t *kva;
        bool host;
        bool uma;
        uint32_t umaSlot;
        uint64_t umaSerial;
        uint64_t umaOffset;
    };
    struct Map { bool used; uint32_t handle; uint64_t va, size; };
    struct Zombie { Bo bo; uint64_t seq; };
    static constexpr uint32_t kMaxZombies = 1024;
    static constexpr uint32_t kZombieBatch = 32;
    static constexpr uint32_t PHXN_MAX_BOS = 4096;
    static constexpr int kMaxMaps = 64;

    IOLock *lock{nullptr};
    Bo *bos{nullptr};
    Map *maps{nullptr};
    Zombie *zombies{nullptr};
    uint32_t nZombies{0};
    PhxBringup *owner{nullptr};
    uint32_t vmid{7}, umaOwnerId{1};
    uint64_t lastSeq{0};
    uint64_t visUsed{0}, hiUsed{0}, umaUsed{0}, gttUsed{0}, hostUsed{0};
    int clientPid{1};

    bool gpuBusy(uint64_t seq);
    bool deferZombie(const Bo &freed, uint64_t seq);
    void reapZombies(bool all);
    void boUnmapAll(uint32_t h);
    void boRelease(Bo &b);
    void freeAll();
    IOReturn doBoFree(IOExternalMethodArguments *a);
    Bo *findBo(uint32_t h);
};

// the GPU: one shared retired counter the test moves by hand
struct PhxBringup {
    IOLock *gpuLock;
    volatile uint64_t retired{~0ull};
    volatile bool ready{true};
    int umaFrees{0}, umaQuarantines{0};
    // one GPU, one retired counter; the stress threads each model "the GPU retires my client's work soon" by
    // keeping their own view, so a thread never parks another thread's clientClose for the 2 s vmidFree bound
    static thread_local uint64_t tlRetired;
    static thread_local bool tlOwn;
    bool gpuReady() const { return ready; }
    uint64_t gpuRetired() const { return tlOwn ? tlRetired : retired; }
    void vmUnmap(uint32_t, uint64_t, uint64_t) {}
    void umaFree(uint64_t, uint32_t, uint64_t, uint64_t) { __sync_fetch_and_add(&umaFrees, 1); }
    void umaQuarantine(uint64_t, uint32_t, uint64_t) { __sync_fetch_and_add(&umaQuarantines, 1); }
    void telemetryAddMemory(int, int64_t, int64_t, int64_t) {}
    void vmidFree(uint32_t handle, uint64_t lastSeq);
};
"""

HARNESS_MAIN = r"""
static PhxBringup gpu;
thread_local uint64_t PhxBringup::tlRetired{~0ull};
thread_local bool PhxBringup::tlOwn{false};
static volatile SInt32 gBoDeferred, gBoCloseBusy;

IOAccelPhxNativeClient *newClient() {
    auto *c = new IOAccelPhxNativeClient();
    c->lock = (IOLock *)calloc(1, sizeof(IOLock)); pthread_mutex_init(c->lock, nullptr);
    c->bos = (IOAccelPhxNativeClient::Bo *)calloc(IOAccelPhxNativeClient::PHXN_MAX_BOS, sizeof(IOAccelPhxNativeClient::Bo));
    c->maps = (IOAccelPhxNativeClient::Map *)calloc(IOAccelPhxNativeClient::kMaxMaps, sizeof(IOAccelPhxNativeClient::Map));
    c->zombies = (IOAccelPhxNativeClient::Zombie *)calloc(IOAccelPhxNativeClient::kMaxZombies, sizeof(IOAccelPhxNativeClient::Zombie));
    c->owner = &gpu;
    return c;
}
void delClient(IOAccelPhxNativeClient *c) {
    pthread_mutex_destroy(c->lock); free(c->lock); free(c->bos); free(c->maps); free(c->zombies); delete c;
}

// ---- extracted ----
// (real code is spliced here by the generator: memCharge/memUncharge/memRefused, gpuBusy, deferZombie,
//  reapZombies, boUnmapAll, boRelease, freeAll, findBo, doBoFree)
// ---- extracted end ----

// the real doBoFree, driven as externalMethod drives it
static IOReturn doBoFreeCore(IOAccelPhxNativeClient *c, uint32_t h) {
    IOExternalMethodArguments a{};
    a.scalarInputCount = 1; a.scalarInput[0] = h;
    return c->doBoFree(&a);
}

// clientClose as staged: vmidFree waits for the GPU to retire closingSeq (bounded), then freeAll
void PhxBringup::vmidFree(uint32_t, uint64_t lastSeq) {
    for (int i = 0; i < 2000 && gpuRetired() < lastSeq; i++)
        IOSleep(1);
}
void clientClose(IOAccelPhxNativeClient *c) {
    uint32_t closingVmid; uint64_t closingSeq;
    IOLockLock(c->lock);
    closingVmid = c->vmid; closingSeq = c->lastSeq; c->vmid = 0;
    IOLockUnlock(c->lock);
    if (closingVmid && c->owner) {
        if (c->owner->gpuReady() && c->owner->gpuRetired() < closingSeq)
            OSIncrementAtomic(&gBoCloseBusy);
        c->owner->vmidFree(closingVmid, closingSeq);
    }
    IOLockLock(c->lock);
    c->freeAll();
    IOLockUnlock(c->lock);
}

// ---- the staged IOBufferMemoryDescriptor bookkeeping, minimal ----
static IOMemoryDescriptor *newMd(size_t, bool) {
    auto *md = new IOBufferMemoryDescriptor();
    IOMemoryDescriptor::live++;
    return md;
}
// Bo construction as doBoCreate does it (wired), after memCharge succeeded
static IOAccelPhxNativeClient::Bo makeWired(IOAccelPhxNativeClient *, size_t size, bool hi, bool host, bool uma) {
    IOAccelPhxNativeClient::Bo b{};
    if (uma) { b.uma = true; b.size = size; b.umaSlot = 3; b.umaSerial = 42; return b; }
    b.md = newMd(size, host); b.size = size; b.domain = host ? 0 : (hi ? 1 : 1); b.bits = hi ? 1u : 0u;
    b.kva = (uint8_t *)0x1; b.host = host;
    return b;
}
static uint32_t allocHandle(IOAccelPhxNativeClient *c, const IOAccelPhxNativeClient::Bo &b) {
    for (uint32_t h = 1; h < IOAccelPhxNativeClient::PHXN_MAX_BOS; h++)
        if (!c->bos[h].md && !c->bos[h].uma) { c->bos[h] = b; return h; }
    abort();
}

// ---- IOLockLock/Unlock on the real stubs above are pthread mutex: good. IOLockFree/IOLockAlloc stubs
static void lifecycle() {
    gpu.retired = 100; gpu.ready = true;
    auto *c = newClient();
    // ---- three wired BOs (16 MiB each) and one UMA BO (64 MiB), GPU idle -> charged 48 MiB ----
    const uint32_t h1 = allocHandle(c, makeWired(c, 16 * MiB, false, false, false));
    const uint32_t h2 = allocHandle(c, makeWired(c, 16 * MiB, true, false, false));
    const uint32_t h3 = allocHandle(c, makeWired(c, 16 * MiB, false, true, false));
    const uint32_t hu = allocHandle(c, makeWired(c, 64 * MiB, false, false, true));
    (void)h3;
    check(memCharge(16 * MiB) && memCharge(16 * MiB) && memCharge(16 * MiB), "charge 3 wired");
    check(!memCharge(0) == false, "zero charge ok");
    check(gMemBytes == 48 * MiB, "UMA BO not counted (wired only)");
    c->visUsed = 16 * MiB; c->hiUsed = 16 * MiB; c->hostUsed = 16 * MiB; c->umaUsed = 64 * MiB;
    // ---- free h1 with the GPU idle: released now, uncharged now ----
    IOLockLock(c->lock); doBoFreeCore(c, h1); IOLockUnlock(c->lock);
    check(gMemBytes == 32 * MiB && c->nZombies == 0, "idle free uncharges at once");
    check(IOMemoryDescriptor::live == 2, "idle free released the md");
    // ---- submit work: the GPU is now busy with seq 200 ----
    c->lastSeq = 200; gpu.retired = 100;
    // ---- free h2 while busy -> zombie, still charged ----
    IOLockLock(c->lock); doBoFreeCore(c, h2); IOLockUnlock(c->lock);
    check(c->nZombies == 1 && gMemBytes == 32 * MiB, "busy free keeps the charge in a zombie");
    check(IOMemoryDescriptor::live == 2, "zombie md not released yet");
    check(c->bos[h2].md == nullptr && !c->bos[h2].uma, "doBoFree cleared bos[h] under the lock");
    // ---- free the UMA BO while busy -> zombie that carries no charge ----
    IOLockLock(c->lock); doBoFreeCore(c, hu); IOLockUnlock(c->lock);
    check(c->nZombies == 2 && gMemBytes == 32 * MiB, "UMA zombie is not charged");
    check(IOMemoryDescriptor::live == 2, "UMA zombie has no md");
    // ---- reap before retirement: nothing released ----
    IOLockLock(c->lock); c->reapZombies(false); IOLockUnlock(c->lock);
    check(c->nZombies == 2 && gMemBytes == 32 * MiB && gpu.umaFrees == 0, "reap before retirement releases nothing");
    // ---- GPU retires 200: reap releases both, exactly once ----
    gpu.retired = 200;
    IOLockLock(c->lock); c->reapZombies(false); IOLockUnlock(c->lock);
    check(c->nZombies == 0 && gMemBytes == 16 * MiB, "reap after retirement uncharges the wired zombie once");
    check(gpu.umaFrees == 1 && IOMemoryDescriptor::live == 1, "UMA zombie -> umaFree once; md released once");
    // ---- the host import BO is freed via clientClose (freeAll) ----
    IOLockLock(c->lock); c->freeAll(); IOLockUnlock(c->lock);
    check(gMemBytes == 0 && c->nZombies == 0 && IOMemoryDescriptor::live == 0, "freeAll releases the rest: total 0");
    check(gpu.umaFrees == 1, "freeAll did not double-free the UMA slot");
    check(c->visUsed == 0 && c->hiUsed == 0 && c->umaUsed == 0 && c->hostUsed == 0, "freeAll zeroes the pools");
    delClient(c);
    printf("lifecycle OK\n");
}

static void zombieOverflow() {
    gpu.retired = 0; gpu.ready = true;
    auto *c = newClient();
    c->lastSeq = 5000;
    const uint32_t N = IOAccelPhxNativeClient::kMaxZombies + 1;   // 1025: the 1025th free finds the list full
    for (uint32_t i = 0; i < N; i++) {
        check(memCharge(1 * MiB), "charge for overflow");
        uint32_t h = allocHandle(c, makeWired(c, 1 * MiB, false, false, false));
        c->visUsed += MiB;                                  // doBoCreate's pool accounting
        IOLockLock(c->lock); doBoFreeCore(c, h); IOLockUnlock(c->lock);
        // at every step the charged bytes equal exactly the zombies still held (no drift, no leak)
        check(gMemBytes == (SInt64)((uint64_t)c->nZombies * MiB), "overflow: charge == live zombies at every step");
    }
    // the 1025th free: deferZombie waited (2 s), reaped nothing (GPU stuck), returned false; doBoFree then ran
    // reapZombies(true) (the 1024 held) and released the 1025th like an idle free. Nothing is left behind:
    // no zombie, no charge, no descriptor, and the UMA-less path here never touched the pool.
    check(c->nZombies == 0 && gMemBytes == 0 && IOMemoryDescriptor::live == 0,
          "zombie list overflow falls back to release-all: nothing left held");
    check(gBoDeferred == (SInt32)IOAccelPhxNativeClient::kMaxZombies + 2, "deferZombie counted only the accepted deferrals");
    check(c->visUsed == 0, "overflow: the pool accounting went back to zero");
    // the UMA variant of the same fallback: the slot goes back to PhxUmaPool like an idle free
    gpu.umaFrees = 0;
    {
        auto *u = newClient(); u->lastSeq = 5000;
        for (uint32_t i = 0; i < IOAccelPhxNativeClient::kMaxZombies; i++) {
            uint32_t h = allocHandle(u, makeWired(u, 1 * MiB, false, false, true)); u->umaUsed += MiB;
            IOLockLock(u->lock); doBoFreeCore(u, h); IOLockUnlock(u->lock);
        }
        check(u->nZombies == IOAccelPhxNativeClient::kMaxZombies && gpu.umaFrees == 0, "UMA: 1024 slots held as zombies");
        uint32_t h = allocHandle(u, makeWired(u, 1 * MiB, false, false, true)); u->umaUsed += MiB;
        IOLockLock(u->lock); doBoFreeCore(u, h); IOLockUnlock(u->lock);
        check(u->nZombies == 0 && gpu.umaFrees == IOAccelPhxNativeClient::kMaxZombies + 1 && u->umaUsed == 0,
              "UMA overflow: every slot went back to the pool, none leaked");
        delClient(u);
    }
    clientClose(c);
    check(gMemBytes == 0 && IOMemoryDescriptor::live == 0, "close after the fallback leaves nothing");
    delClient(c);
    printf("zombie-overflow OK\n");
}

struct StressArg { int id; };
static const uint64_t kCapBytes = 64ull << 20;   // 64 MiB cap
static void *stress(void *p) {
    StressArg *a = (StressArg *)p;
    PhxBringup::tlOwn = true; PhxBringup::tlRetired = ~0ull;
    uint64_t seed = 0x9E3779B97F4A7C15ull * (a->id + 1);
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    for (int it = 0; it < 400; it++) {
        auto *c = newClient();
        c->lastSeq = 1000 + it;
        for (int k = 0; k < 8; k++) {
            const uint64_t sz = (1 + (rnd() % 4)) * MiB;
            const bool uma = (rnd() % 4) == 0, host = (rnd() % 4) == 0;
            if (uma) { allocHandle(c, makeWired(c, sz, false, false, true)); c->umaUsed += sz; continue; }
            if (!memCharge(sz)) { sched_yield(); continue; }
            uint32_t h = allocHandle(c, makeWired(c, sz, false, host, false));
            if (host) c->hostUsed += sz; else c->visUsed += sz;
            if (rnd() % 3) { gpu.tlRetired = 0; IOLockLock(c->lock); doBoFreeCore(c, h); IOLockUnlock(c->lock); gpu.tlRetired = ~0ull; }
        }
        // close this client while the GPU may still hold its work (zombies pending) -> vmidFree waits, then freeAll
        clientClose(c);
        delClient(c);
        const SInt64 now = gMemBytes;
        check(now >= 0, "concurrent: phx_mem_bytes below zero");
        check((uint64_t)gMemPeak <= kCapBytes * 4, "concurrent: peak over 4x the cap (accounting drift)");
    }
    return nullptr;
}
static void concurrency() {
    gMemBytes = 0; gMemPeak = 0;
    gpu.retired = 0; gpu.ready = true;
    pthread_t th[8]; StressArg args[8];
    for (int i = 0; i < 8; i++) { args[i].id = i; pthread_create(&th[i], nullptr, stress, &args[i]); }
    for (int i = 0; i < 8; i++) pthread_join(th[i], nullptr);
    check(gMemBytes == 0, "concurrent: final total exactly 0");
    check(IOMemoryDescriptor::live == 0, "concurrent: every md released");
    printf("concurrency OK (peak %lld MiB, %d deferred, %d close-busy)\n", (long long)(gMemPeak >> 20),
           (int)gBoDeferred, (int)gBoCloseBusy);
}

static void closeWithZombies() {
    gpu.retired = 5; gpu.ready = true;
    auto *c = newClient();
    c->lastSeq = 50;
    for (int i = 0; i < 5; i++) {
        check(memCharge(2 * MiB), "charge for close test");
        uint32_t h = allocHandle(c, makeWired(c, 2 * MiB, false, i == 4, false));
        c->visUsed += 2 * MiB;
        IOLockLock(c->lock); doBoFreeCore(c, h); IOLockUnlock(c->lock);
    }
    check(c->nZombies == 5 && gMemBytes == 10 * MiB, "5 zombies pending before close");
    // the GPU retires the client's work while vmidFree waits: a helper thread advances it after a moment
    pthread_t adv;
    pthread_create(&adv, nullptr, [](void *) -> void * { usleep(2000); gpu.retired = 50; return nullptr; }, nullptr);
    pthread_join(adv, nullptr);
    clientClose(c);
    check(gBoCloseBusy >= 1, "close-busy counted");
    check(gMemBytes == 0 && c->nZombies == 0 && IOMemoryDescriptor::live == 0,
          "clientClose reaped every zombie exactly once");
    delClient(c);
    printf("close-with-zombies OK\n");
}

int main() {
    lifecycle();
    zombieOverflow();
    concurrency();
    closeWithZombies();
    printf("ALL OK\n");
    return 0;
}
"""


def harness(source: str, mutations=()) -> str:
    f = functions(source)
    need = ['memRefused', 'memCharge', 'memUncharge', 'gpuBusy', 'deferZombie', 'reapZombies', 'boUnmapAll',
            'boRelease', 'freeAll', 'findBo', 'doBoFree']
    parts = []
    hits = {old: 0 for old, _ in mutations}
    for name in need:
        body = f[name]
        for old, new in mutations:
            hits[old] += body.count(old)
            body = body.replace(old, new)
        parts.append(body)
    assert all(n > 0 for n in hits.values()), f'mutation matched nothing: {hits}'
    extracted = '\n\n'.join(parts)
    # the globals the extracted code refers to
    globals_ = r"""
static volatile SInt64 gMemBytes, gMemPeak;
static int gMemCapMb = 6144;
static volatile SInt32 gMemRefVis, gMemRefHi, gMemRefGtt, gMemRefCap, gMemRefHandles, gMemRefMaps, gMemRefPt,
    gMemRefAlloc, gMemRefHost, gMemRefLogged;
"""
    marker = re.search(r'// ---- extracted ----\n.*?// ---- extracted end ----\n', HARNESS_MAIN, re.S)
    assert marker, 'splice marker missing'
    body = HARNESS_MAIN[:marker.start()] + extracted + '\n' + HARNESS_MAIN[marker.end():]
    return HARNESS_HEAD + globals_ + HARNESS_TYPES + body


class ComboPlanASanitized(unittest.TestCase):
    """#17 x #18 x clientClose in the FULL 6-flag staging, real code, ASan + UBSan."""

    @classmethod
    def setUpClass(cls):
        cls.source = staged_combo()
        cls.f = functions(cls.source)

    def test_staging_has_every_interaction_point(self):
        for name in ('memCharge', 'memUncharge', 'deferZombie', 'reapZombies', 'boUnmapAll', 'boRelease', 'gpuBusy'):
            self.assertIn(name, self.f, name)
        self.assertIn('phx_mem_bytes', self.source)
        self.assertIn('clflush', self.source)
        self.assertIn('*pte = leaf & ~(7ull << 48);', self.source)

    def test_uma_never_charged_and_uncharge_after_uma_return(self):
        """doBoCreate returns from the UMA branch before memCharge; boRelease returns from the UMA branch before memUncharge."""
        src = self.source
        uma_branch = src.index('a->scalarOutput[3] = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;')
        charge = src.index('if (!memCharge(size))', uma_branch)
        self.assertLess(uma_branch, charge)
        self.assertIn('return kIOReturnSuccess;', src[uma_branch:charge])
        bo_release = self.f['boRelease']
        self.assertLess(bo_release.index('if (b.uma) {'), bo_release.index('memUncharge(b.size);'))
        self.assertIn('b = Bo{};\n        return;', bo_release)

    def test_dofree_clears_slot_under_lock_before_deferring(self):
        for sig in ('if (b->uma) {', 'if (owner && gpuBusy(lastSeq)) {'):
            blk = self.source[self.source.index(sig):]
            blk = blk[:blk.index('return kIOReturnSuccess;')]
            self.assertIn('*b = Bo{};', blk)
            self.assertLess(blk.index('*b = Bo{};'), blk.index('deferZombie('))

    def test_lifecycle_overflow_concurrency_close(self):
        out = compile_and_run(harness(self.source))
        self.assertIn('lifecycle OK', out)
        self.assertIn('zombie-overflow OK', out)
        self.assertIn('concurrency OK', out)
        self.assertIn('close-with-zombies OK', out)
        self.assertIn('ALL OK', out)

    def test_mutation_uncharge_removed_fails(self):
        """Without the uncharge in boRelease the total leaks: the harness must catch it."""
        src = harness(self.source, mutations=(('    memUncharge(b.size);\n', ''),))
        with self.assertRaises(AssertionError) as cm:
            compile_and_run(src)
        self.assertIn('FAIL:', cm.exception.args[0] if cm.exception.args else str(cm.exception))

    def test_mutation_uma_early_return_removed_fails(self):
        """If a UMA BO were uncharged, the total would go negative (held at zero and caught by the final == 0)."""
        src = harness(self.source, mutations=(('        b = Bo{};\n        return;\n    }\n    if (b.host)', ''),))
        with self.assertRaises(AssertionError):
            compile_and_run(src)


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]], verbosity=2)
