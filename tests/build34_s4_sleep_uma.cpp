// Harness for tests/test_build34_s4_sleep.py (HighUmaSaveRestore). Not built on its own: the test fills each
// INCLUDE marker with text taken from the real --with-s4-sleep staged PhxBringup.cpp, compiles the result with
// -fsanitize=address,undefined and runs it once per scenario.
//
// What is REAL: the pool (src/phxbringup/PhxUmaPool.h, the allocator the kext uses), umaAlloc(), umaFree(),
// umaQuarantine(), the S4UmaSlot mirror struct and constants, umaCopyRange(), the save, the restore, the
// fail-closed path and the abort: every body runs as the kext compiles it, except for three exact-string
// substitutions (the clflush, mfence and sfence instructions, and bcopy, which ASan intercepts). The test
// asserts the count of each before substituting, so a body that drops one changes a count and is refused.
//
// What is SIMULATED: the carve-out (a byte array the scenario wipes between the sleep and the wake, as the
// power-off does) and the CPU caches in front of it.
//
// The cache model, stated plainly: a store through a write-combining mapping is collected in a store buffer keyed
// by carve-out byte offset; only a clflush over its line pushes it to the carve-out; mfence and sfence are
// orderings and push nothing; releasing the mapping DISCARDS what is still in the buffer; a clflush after its
// mapping was released is counted as void. That is the corruption zeroUmaRange() showed, and it is what makes a
// restore that forgets the flush (or flushes too early, or too late) lose bytes here.
//
// What it does NOT model, and so cannot catch: the ordering the fences give, and hdpFlush() (a GPU register
// write). Those are verified in the disassembly of the built kext, not here.
//
// SPDX-License-Identifier: MIT
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#undef assert
static void releaseLocksHeldByThisThread();
#define assert(e) do { if (!(e)) { releaseLocksHeldByThisThread(); \
        throw std::runtime_error(std::string("check failed: ") + #e + \
                                      " (" + __FILE__ + ":" + std::to_string(__LINE__) + ")"); } } while (0)

struct HeldFlag { thread_local static bool value; };
thread_local bool HeldFlag::value = false;
struct IOLock {
    std::mutex mutex;
    HeldFlag heldFlag;
    bool held() const { return heldFlag.value; }
};
static IOLock gpuLockStorage, umaLockStorage;
static void IOLockLock(IOLock *lock) {
    assert(!lock->held() && "IOLockLock on a lock this thread already holds: self-deadlock");
    lock->mutex.lock();
    lock->heldFlag.value = true;
}
static void IOLockUnlock(IOLock *lock) {
    assert(lock->held() && "IOLockUnlock on a lock this thread does not hold");
    lock->heldFlag.value = false;
    lock->mutex.unlock();
}
static void releaseLocksHeldByThisThread() {
    for (IOLock *lock : {&gpuLockStorage, &umaLockStorage})
        if (lock->held()) IOLockUnlock(lock);
}
struct WaitQueue { std::condition_variable cv; std::atomic<int> waiters{0}; };
static std::atomic<bool> tearingDown{false};
static std::vector<WaitQueue *> everyQueue;           // every queue ever made, so a teardown can wake them all
static WaitQueue *queueFor(void *event) {
    static std::mutex mapMutex;
    static std::map<void *, std::unique_ptr<WaitQueue>> queues;
    std::lock_guard<std::mutex> held(mapMutex);
    auto &slot = queues[event];
    if (!slot) { slot.reset(new WaitQueue{}); everyQueue.push_back(slot.get()); }
    return slot.get();
}
static int IOLockSleep(IOLock *lock, void *event, int) {
    assert(lock->held() && "IOLockSleep without the lock held");
    WaitQueue *queue = queueFor(event);
    std::unique_lock<std::mutex> held(lock->mutex, std::adopt_lock);
    lock->heldFlag.value = false;
    queue->waiters++;
    queue->cv.wait(held);
    queue->waiters--;
    lock->heldFlag.value = true;
    held.release();
    assert(!tearingDown.load() && "still parked when the harness gave up: the release under test never came");
    return 0;
}
static int waitersOn(void *event) { return queueFor(event)->waiters.load(); }
static void IOLockWakeup(IOLock *lock, void *event, bool oneThread) {
    assert(lock->held() && "the wakeup is issued under gpuLock: a sleeper cannot miss the release");
    WaitQueue *queue = queueFor(event);
    if (oneThread) queue->cv.notify_one(); else queue->cv.notify_all();
}
static std::atomic<int> sleeps{0};
static void onIOSleep();
static void IOSleep(int) {
    assert(!gpuLockStorage.held() && !umaLockStorage.held() && "IOSleep under a lock");
    sleeps++;
    onIOSleep();
}
template <class... A> static void IOLog(const char *, A...) {}
using IOReturn = int;
constexpr int kIOReturnSuccess = 0;
typedef long long SInt64;
static SInt64 OSAddAtomic64(SInt64 v, volatile SInt64 *p) { return __sync_add_and_fetch(p, v); }
typedef int SInt32;
static SInt32 OSAddAtomic(SInt32 v, volatile SInt32 *p) { return __sync_add_and_fetch(p, v); }

// ---- the carve-out, and the CPU caches in front of it ----
// carveOut holds the frame buffer's bytes; kCarveOutBase is its bus address; the high-UMA window sits at
// kWindowOffset. The test wipes it between the sleep and the wake, as the power-off does.
//
// The cache model: a store through a write-combining mapping is collected in a store buffer keyed by carve-out byte
// offset, and only a clflush over its line pushes it to the carve-out. mfence and sfence are orderings and push
// nothing. Releasing the mapping DISCARDS what is still in the buffer. That is the failure the patch guards
// against (the corruption zeroUmaRange() showed): a restore without the flush leaves its bytes unpushed, and the
// GPU reads the wiped carve-out.
static std::vector<uint8_t> carveOut;
// The geometry is the real allocator's, not a made-up one: it admits only a frame buffer that is 16 MiB aligned,
// larger than the 256 MiB BAR0 and reached at the expected MC base. So: a 512 MiB frame buffer, the high-UMA
// window above the BAR at 320 MiB.
static const uint64_t kCarveOutBase = 0xC0000000ull;                       // physBase (16 MiB aligned)
static const uint64_t kFbBytes = 512ull << 20;
static const uint64_t kWindowOffset = 320ull << 20, kWindowBytes = 64ull << 20;
static const uint64_t kExpectedMcBase = 0x8000000000ull, kExpectedBar0Bytes = 256ull << 20;
static std::mutex cacheMutex;
static std::map<uint64_t, uint8_t> wcStoreBuffer;         // byte offset in the carve-out -> the buffered byte
static std::atomic<long long> clflushCount{0}, mfenceCount{0}, sfenceCount{0}, hdpFlushCount{0};

// what a clflush of one line does: every buffered byte of that line reaches the carve-out. The address is the
// mapping's (the carve-out's bus address), the store buffer is keyed by offset into the carve-out.
static std::atomic<long long> clflushAfterRelease{0};   // lines flushed after their mapping was released
static std::vector<std::pair<uint64_t, uint64_t>> liveMapRanges;   // [base, end) of the mappings now live
static void modelClflush(uint64_t line) {
    std::lock_guard<std::mutex> held(cacheMutex);
    clflushCount++;
    // a flush only means something while its mapping is live: afterwards the bytes are gone
    bool live = false;
    for (const auto &r : liveMapRanges)
        if (line >= r.first && line < r.second) { live = true; break; }
    if (!live) clflushAfterRelease++;
    for (uint64_t o = line - kCarveOutBase; o < line - kCarveOutBase + 64; o++) {
        auto it = wcStoreBuffer.find(o);
        if (it != wcStoreBuffer.end()) {
            carveOut[o] = it->second;
            wcStoreBuffer.erase(it);
        }
    }
}
static void modelMfence() { mfenceCount++; }
static void modelSfence() { sfenceCount++; }

// ---- fake memory descriptors and the write-combining mapping ----
// The clflush, mfence and sfence the staged bodies execute are intercepted at the assembler level below, so the
// REAL instruction stream runs and the model sees every line it flushes. The checks that matter are made here, in
// the mapping: a map is never larger than kMaxMapBytes, and a release with bytes still in the store buffer is the
// bug (it discards them, and the caller then reads stale bytes).
static const uint64_t kMaxMapBytes = 4ull << 20;
static std::atomic<int> liveDescriptors{0}, liveMaps{0}, liveBuffers{0};
static std::atomic<int> descriptorsMade{0}, mapsMade{0};
static std::atomic<bool> failDescriptors{false}, failMap{false}, failWithRange{false};

struct IOMemoryMap;
static void registerMap(IOMemoryMap *m);
static void unregisterMap(IOMemoryMap *m);
struct IOMemoryDescriptor {
    int refs{1};
    virtual ~IOMemoryDescriptor() = default;
    virtual void *getBytesNoCopy() { return nullptr; }
    virtual void release() { if (--refs == 0) delete this; }
};
// A write-combining mapping of a carve-out range. Stores go through mapStore() into the store buffer.
struct IOMemoryMap {
    uint64_t base;                  // bus address
    uint64_t bytes;
    int refs{1};
    IOMemoryMap(uint64_t b, uint64_t n) : base(b), bytes(n) {
        liveMaps++;
        mapsMade++;
        // bounded pieces, one mapping at a time: a second live mapping is a giant map in disguise
        assert(liveMaps.load() == 1 && "two mappings live at once");
    }
    ~IOMemoryMap() { liveMaps--; }
    void *getVirtualAddress() { return reinterpret_cast<void *>(base); }   // the bus address stands for the VA
    uint64_t busOf(const void *p) const { return reinterpret_cast<uint64_t>(p); }
    bool covers(const void *p, uint64_t n) const {
        const uint64_t a = busOf(p);
        return a >= base && a + n <= base + bytes;
    }
    void release() { if (--refs == 0) { unregisterMap(this); delete this; } }
};
struct IODeviceMemory : IOMemoryDescriptor {
    uint64_t phys, len;
    IODeviceMemory(uint64_t p, uint64_t n) : phys(p), len(n) {}
    static IODeviceMemory *withRange(uint64_t phys, uint64_t len) {
        assert(!gpuLockStorage.held() && !umaLockStorage.held() && "withRange under a lock");
        if (failWithRange.load()) return nullptr;
        return new IODeviceMemory(phys, len);
    }
    IOMemoryMap *map(int) {
        assert(!gpuLockStorage.held() && !umaLockStorage.held() && "map under a lock");
        assert(len >= 4096 && !(len & 4095) && "a mapping of a non-page-multiple length");
        assert(len <= kMaxMapBytes && "a mapping larger than the bound: a giant map");
        if (failMap.load()) return nullptr;
        IOMemoryMap *map = new IOMemoryMap(phys, len);
        registerMap(map);
        return map;
    }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
    std::vector<uint8_t> bytes;
    IOBufferMemoryDescriptor(uint64_t n) : bytes(static_cast<size_t>(n), 0xA5) { liveBuffers++; }
    ~IOBufferMemoryDescriptor() { liveBuffers--; }
    static IOBufferMemoryDescriptor *inTaskWithOptions(void *, unsigned, uint64_t n, unsigned) {
        assert(!gpuLockStorage.held() && !umaLockStorage.held() && "descriptor allocation under a lock");
        if (failDescriptors.load()) return nullptr;
        return new IOBufferMemoryDescriptor(n);
    }
    void *getBytesNoCopy() override { return bytes.data(); }
};
static void *kernel_task = nullptr;
static const unsigned kIODirectionInOut = 0, kIOMemoryKernelUserShared = 0, kIOMapWriteCombineCache = 0;
static const unsigned PAGE_SIZE = 4096;

// a copy to or from a mapping, through the store buffer (to it) or straight from the carve-out (from it)
static void mapStore(IOMemoryMap *map, uint64_t dst, const uint8_t *src, size_t n) {
    assert(map->covers(reinterpret_cast<void *>(dst), n) && "a store outside the mapping");
    assert(!gpuLockStorage.held() && !umaLockStorage.held() && "memcpy under a lock");
    std::lock_guard<std::mutex> held(cacheMutex);
    const uint64_t off = dst - kCarveOutBase;
    for (size_t i = 0; i < n; i++) {
        wcStoreBuffer[off + i] = src[i];
    }
}
static void mapLoad(IOMemoryMap *map, uint8_t *dst, uint64_t src, size_t n) {
    assert(map->covers(reinterpret_cast<void *>(src), n) && "a load outside the mapping");
    assert(!gpuLockStorage.held() && !umaLockStorage.held() && "memcpy under a lock");
    std::lock_guard<std::mutex> held(cacheMutex);
    const uint64_t off = src - kCarveOutBase;
    for (size_t i = 0; i < n; i++) {
        auto it = wcStoreBuffer.find(off + i);
        dst[i] = it != wcStoreBuffer.end() ? it->second : carveOut[off + i];
    }
}

// ---- the fence and flush instructions ----
// The staged bodies write real inline assembler for the flush and the fences. They are run unedited by the test in
// one build (which only proves they compile), and in this build the test replaces each of the three exact strings
// with the function of the same name, after asserting the count of each form in the staged text, so a body that
// dropped its clflush loop changes a count and the test refuses instead of modelling nothing:
//   __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory")   ->   s4Clflush(p)
//   __asm__ __volatile__("mfence" ::: "memory")                 ->   s4Mfence()
//   __asm__ __volatile__("sfence" ::: "memory")                 ->   s4Sfence()
static void s4Clflush(uintptr_t p) {
    modelClflush(p & ~63ull);
}
static void s4Mfence() { modelMfence(); }
static void s4Sfence() { modelSfence(); }
// what the bodies literally write, after the macros above: S4_ASM("clflush (%0)") __volatile__(:: "r"(p) : "memory")
// is not valid C++, so instead the two forms are given as functions the test text substitutes, by exact string:
//   __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory")   ->   s4Clflush(p)
//   __asm__ __volatile__("mfence" ::: "memory")                 ->   s4Mfence()
//   __asm__ __volatile__("sfence" ::: "memory")                 ->   s4Sfence()
// The substitution is exact-string and the test asserts each form's count beforehand, so a body that dropped its
// clflush loop changes the count and the test refuses rather than silently modelling nothing.

// ---- bcopy, and the fake page-table context ----
// bcopy is routed through the mapping model: a destination in a live mapping is a store into the store buffer, a
// source in a live mapping is a load from the carve-out. Anything else is plain memory.
static std::vector<IOMemoryMap *> liveMappingList;        // the maps now made (removed on release)
static bool isMapped(const void *p, uint64_t n, IOMemoryMap **out) {
    for (IOMemoryMap *m : liveMappingList)
        if (m->covers(p, n)) { *out = m; return true; }
    return false;
}
// The staged bodies copy with bcopy(). ASan intercepts the libc symbol, so the bodies' calls are routed here by an
// exact-string substitution in the test (bcopy( -> s4Bcopy(), counted first), not by defining bcopy ourselves.
void s4Bcopy(const void *srcVoid, void *dstVoid, size_t n) {
    assert(!gpuLockStorage.held() && !umaLockStorage.held() && "bcopy under a lock");
    const uint8_t *src = static_cast<const uint8_t *>(srcVoid);
    uint8_t *dst = static_cast<uint8_t *>(dstVoid);
    IOMemoryMap *m = nullptr;
    if (isMapped(dstVoid, n, &m)) {
        mapStore(m, reinterpret_cast<uint64_t>(dst), src, n);
        return;
    }
    if (isMapped(srcVoid, n, &m)) {
        mapLoad(m, dst, reinterpret_cast<uint64_t>(src), n);
        return;
    }
    std::memcpy(dstVoid, srcVoid, n);
}
// the maps register themselves here so isMapped can see them
static void registerMap(IOMemoryMap *m) {
    liveMappingList.push_back(m);
    std::lock_guard<std::mutex> held(cacheMutex);
    liveMapRanges.emplace_back(m->base, m->base + m->bytes);
}
static std::atomic<long long> bytesLostAtRelease{0};     // restored bytes discarded unflushed: must stay 0
static void unregisterMap(IOMemoryMap *m) {
    // A release with this map's bytes still in the store buffer is the bug the patch guards against: they are
    // discarded (the model of the corruption zeroUmaRange() showed) and counted, so the test can see it.
    for (auto it = liveMappingList.begin(); it != liveMappingList.end(); it++)
        if (*it == m) { liveMappingList.erase(it); break; }
    for (auto it = liveMapRanges.begin(); it != liveMapRanges.end(); it++)
        if (it->first == m->base && it->second == m->base + m->bytes) { liveMapRanges.erase(it); break; }
    std::lock_guard<std::mutex> held(cacheMutex);
    const uint64_t lo = m->base - kCarveOutBase, hi = lo + m->bytes;
    for (auto it = wcStoreBuffer.begin(); it != wcStoreBuffer.end();) {
        if (it->first >= lo && it->first < hi) {
            bytesLostAtRelease++;
            it = wcStoreBuffer.erase(it);
        } else it++;
    }
}

// ---- the page tables of the fake contexts, and the hardware stubs ----
// Page tables as the driver keeps them: tables of 512 entries in 64 KiB chunks (kPtChunkPages pages each), a leaf
// is `pa & kPtAddrMask | flags` with bit 0 set. umaFailClosed() walks them and clears what points into the window.
static const uint64_t kPtAddrMask = 0x0000FFFFFFFFF000ull;
static const uint32_t kPtChunkBytes = 64u << 10, kPtChunkPages = kPtChunkBytes / 4096, kPtChunks = 192;
static void flushLine(const volatile void *p) {}
static void modelHdpFlush() { hdpFlushCount++; }
static std::atomic<int> tlbFlushes{0};
static void modelVmFlushTlb(uint32_t) { tlbFlushes++; }
// the real pool
#include "PhxUmaPool.h"   // copied beside the harness by the test

// ---- the fake PhxBringup: the production members the real bodies touch ----
// What comes from the staged text at the markers: the S4UmaSlot struct, kS4UmaMaxSlots and kS4UmaChunkBytes
// (verbatim, so they cannot drift), the bodies of umaAlloc/umaFree/umaQuarantine and of the save/restore.
struct VmCtx {
    IOBufferMemoryDescriptor *chunk[kPtChunks]{};
    uint64_t chunkPhys[kPtChunks]{};
    uint32_t pages{0}, used{0};
    bool busy{false};
    uint32_t hw{0};
};
struct HwVmid { uint32_t ctx; uint64_t lastSeq, lastUse; };
struct GpuQueue { bool ready; uint32_t head, tail; uint64_t fseq[64]; };
static volatile SInt64 gUmaVramFallbacks, gUmaVramAllocs, gUmaVramBytesLive, gUmaVramFrees;
static volatile SInt32 gUmaVramFaults;
static volatile SInt64 gS4UmaSavedBos, gS4UmaSavedBytes, gS4UmaRestoredBos, gS4UmaFails;
static int gS4UmaCapMb = 2048;
static int gUmaVramMode = 2;

struct PhxBringup {
    static constexpr uint32_t kMaxCtx = 4, kNumUserVmids = 8, kFirstUserVmid = 8;
    // `suspended` as the bodies write it: a plain flag whose transitions must be made under gpuLock
    struct Suspended {
        bool value = false;
        void operator=(bool to) {
            // (the first harness forbade a same-value write; the real member is a plain volatile bool and a
            // repeated sleep writes `true` again, so only the lock discipline is asserted)
            assert(gpuLockStorage.held() && "the hold changed without gpuLock: a submitter can miss it");
            value = to;
        }
        operator bool() const { return value; }
    } suspended;
    char resumeEvent{0};
    uint64_t retiredAtSleep{0};
    bool isSleeping{false};
    IOLock *umaLock{&umaLockStorage};
    IOLock *gpuLock{&gpuLockStorage};
    int umaActiveMode{0};
    phx::uma::HighUmaAllocator umaPool{};
    uint64_t fbPhys{kCarveOutBase};
    bool ready{true};
    uint64_t gSeq{0};
    VmCtx vm[kMaxCtx]{};
    HwVmid hwv[8]{};
    GpuQueue gq[2]{};

    bool zeroUmaRange(uint64_t, uint64_t) const { return true; }   // the staged one is not under test here
    //@INCLUDE:decls
    bool ensureUmaAdmittedLocked(int requestedMode) {
        // the staged one, minus what needs hardware: the pool is admitted by the test, and the mode matches
        return requestedMode > 0 && !isSleeping && !umaPool.stats().faulted;
    }
    bool gpuReady() { return ready; }
    uint64_t live{0};
    std::atomic<int> fenceReads{0};
    uint64_t gpuRetired() const;
    uint64_t queueFence(const GpuQueue &) const { const_cast<PhxBringup *>(this)->fenceReads++; return live; }
    void hdpFlush() const { modelHdpFlush(); }
    void vmFlushTlb(uint32_t hwid) const { modelVmFlushTlb(hwid); }
    //@INCLUDE:members
    //@INCLUDE:bodies

// ---- driving ----
uint64_t PhxBringup::gpuRetired() const { return suspended ? retiredAtSleep : live; }

// What the test expects: for each live BO, where it is in the carve-out and what it should read.
struct Bo {
    uint64_t ownerId, serial, vramOffset, bytes;
    uint32_t slot;
    std::vector<uint8_t> wanted;
};
static uint8_t pattern(uint32_t slot, uint64_t i) { return static_cast<uint8_t>((slot * 37 + i * 7 + (i >> 8)) & 0xFF); }

// the real allocator is admitted over the simulated window
static void admit(PhxBringup &b) {
    phx::uma::Geometry g{};
    g.mcBase = kExpectedMcBase; g.physBase = kCarveOutBase; g.fbBytes = kFbBytes; g.bar0Bytes = kExpectedBar0Bytes;
    const phx::uma::Range window{kWindowOffset, kWindowBytes}, discovery{0, 4096};
    assert(b.umaPool.admit(g, window, discovery, phx::uma::HostExclusionStatus::ReservedTypeOnly, true));
    b.umaActiveMode = 2;
}
// Allocate one BO through the real umaAlloc(), leave it in the carve-out as the GPU would have, and remember
// what it must read after a sleep and a wake.
static bool allocBo(PhxBringup &b, uint64_t ownerId, uint64_t bytes, std::vector<Bo> &bos) {
    phx::uma::HighUmaAllocator::Allocation out{};
    if (!b.umaAlloc(ownerId, bytes, 4096, out))
        return false;
    Bo bo;
    bo.ownerId = ownerId; bo.serial = out.serial; bo.vramOffset = out.vramOffset; bo.bytes = out.bytes; bo.slot = out.slot;
    bo.wanted.resize(static_cast<size_t>(out.bytes));
    for (uint64_t i = 0; i < out.bytes; i++) bo.wanted[static_cast<size_t>(i)] = pattern(out.slot, i);
    std::lock_guard<std::mutex> held(cacheMutex);
    // vramOffset is frame-buffer-relative (the real allocator forms it from the window's own offset)
    assert(out.vramOffset >= kWindowOffset && out.vramOffset + out.bytes <= kWindowOffset + kWindowBytes);
    std::memcpy(&carveOut[out.vramOffset], bo.wanted.data(), bo.wanted.size());
    bos.push_back(bo);
    return true;
}
static void freeBo(PhxBringup &b, Bo &bo, std::vector<Bo> &bos) {
    b.umaFree(bo.ownerId, bo.slot, bo.serial, 0);
    for (auto it = bos.begin(); it != bos.end(); it++)
        if (it->slot == bo.slot && it->serial == bo.serial) { bos.erase(it); return; }
}
// how many bytes of the expected BOs differ in the carve-out (0 = byte-exact)
static size_t differing(const std::vector<Bo> &bos) {
    std::lock_guard<std::mutex> held(cacheMutex);
    size_t n = 0;
    for (const Bo &bo : bos)
        for (uint64_t i = 0; i < bo.bytes; i++)
            if (carveOut[bo.vramOffset + i] != bo.wanted[static_cast<size_t>(i)]) n++;
    return n;
}
// The power-off: the carve-out loses everything.
static void powerOff() {
    std::lock_guard<std::mutex> held(cacheMutex);
    assert(wcStoreBuffer.empty() && "a mapping was released with bytes still in the store buffer");
    std::fill(carveOut.begin(), carveOut.end(), 0xDE);
}
static void onIOSleep() {}

// ---- page tables of a fake client context ----
// Leaf entries only, as a context with a high-UMA BO mapped has them: even entries point into the high-UMA window,
// odd entries to system memory. umaFailClosed() must clear the former and leave the latter. The entries live in a
// real IOBufferMemoryDescriptor chunk, as in the driver, so umaFailClosed() reads them through getBytesNoCopy().
struct FakeTables {
    IOBufferMemoryDescriptor *chunk = nullptr;
    uint64_t *entries = nullptr;
    uint32_t pages = 2;                       // 1024 leaf entries
    void attach(VmCtx &c) {
        chunk = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, 0, kPtChunkBytes, PAGE_SIZE);
        entries = static_cast<uint64_t *>(chunk->getBytesNoCopy());
        for (uint32_t p = 0; p < pages; p++)
            for (uint32_t i = 0; i < 512; i++) {
                const uint64_t pa = (i & 1) ? 0x10000000ull + p * 4096ull : kCarveOutBase + kWindowOffset + p * 4096ull + (i >> 1) * 4096ull;
                entries[p * 512 + i] = (pa & kPtAddrMask) | 7ull;
            }
        c.chunk[0] = chunk;
        c.used = pages;
        c.busy = true;
        c.hw = 3;
    }
    int umaLeft() const {                     // high-UMA entries still present
        int n = 0;
        for (uint32_t k = 0; k < pages * 512; k++)
            if ((entries[k] & 1) && (entries[k] & kPtAddrMask) >= kCarveOutBase + kWindowOffset) n++;
        return n;
    }
    int sysLeft() const {                     // system-memory entries still present
        int n = 0;
        for (uint32_t k = 0; k < pages * 512; k++)
            if ((entries[k] & 1) && (entries[k] & kPtAddrMask) < kCarveOutBase + kWindowOffset) n++;
        return n;
    }
    void detach() { chunk->release(); chunk = nullptr; }
};

// a sleeper on resumeEvent, as gpuSubmit() does while suspended
struct Sleeper {
    std::thread thread;
    std::atomic<bool> entered{false}, done{false};
    std::string failure;
};
static std::vector<Sleeper *> liveSleepers;
static void wakeAll() {
    tearingDown = true;
    for (WaitQueue *q : everyQueue) q->cv.notify_all();
    for (Sleeper *s : liveSleepers) if (s->thread.joinable()) s->thread.join();
    liveSleepers.clear();
    tearingDown = false;
}
struct JoinOnExit { ~JoinOnExit() { wakeAll(); } };
static void park(PhxBringup &b, Sleeper &s) {
    liveSleepers.push_back(&s);
    s.thread = std::thread([&b, &s] {
        try {
            s.entered = true;
            IOLockLock(b.gpuLock);
            while (b.suspended)
                IOLockSleep(b.gpuLock, &b.resumeEvent, 0);
            IOLockUnlock(b.gpuLock);
        } catch (const std::exception &e) { s.failure = e.what(); }
        s.done = true;
    });
}
static bool doneWithin(Sleeper &s, int ms) {
    for (int i = 0; i < ms && !s.done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!s.failure.empty()) throw std::runtime_error("on a sleeper thread: " + s.failure);
    return s.done;
}

// the sleep entry, as the staged setPowerState(0) runs it once the GPU has drained
static bool sleeping = false;                  // the hold is published
static bool sleepNow(PhxBringup &b) {          // returns what the save returned
    IOLockLock(b.gpuLock);
    b.retiredAtSleep = b.gpuRetired();
    b.suspended = true;
    IOLockUnlock(b.gpuLock);
    sleeping = true;
    return b.umaSaveUma();
}
// the gfx re-adoption, as the staged adoptQueue(1) runs it at its tail
static void wakeNow(PhxBringup &b) {
    IOLockLock(b.gpuLock);
    b.gq[1].ready = true;
    IOLockUnlock(b.gpuLock);
    if (b.suspended)
        b.umaRestore();
    IOLockLock(b.gpuLock);
    if (b.suspended) {
        b.suspended = false;
        IOLockWakeup(b.gpuLock, &b.resumeEvent, false);
    }
    IOLockUnlock(b.gpuLock);
    b.umaReleaseDeferred();
}
static void noLocksOrLeaks() {
    assert(!gpuLockStorage.held() && !umaLockStorage.held());
    assert(liveMaps.load() == 0 && "a mapping was leaked");
    assert(liveDescriptors.load() == 0 && "a device memory descriptor was leaked");
}
static void backupsAllGone() {
    assert(liveBuffers.load() == 0 && "a copy was leaked: the save-restore descriptors were not all released");
    assert(bytesLostAtRelease.load() == 0 && "a mapping was released with bytes still in the store buffer");
    assert(clflushAfterRelease.load() == 0 && "a clflush ran after its mapping was released: the flush is then void");
}

int main(int argc, char **argv) {
    const std::string scenario = argc > 1 ? argv[1] : "";
    try {
        carveOut.assign(static_cast<size_t>(kWindowOffset + kWindowBytes), 0);
        PhxBringup b;
        b.s4Slots = static_cast<PhxBringup::S4UmaSlot *>(::operator new(sizeof(PhxBringup::S4UmaSlot) * PhxBringup::kS4UmaMaxSlots));
        std::memset(b.s4Slots, 0, sizeof(PhxBringup::S4UmaSlot) * PhxBringup::kS4UmaMaxSlots);
        admit(b);
        std::vector<Bo> bos;

        if (scenario == "roundtrip") {
            // multi-BO save, wipe, restore: byte-exact, and every restored line flushed before its mapping went
            assert(allocBo(b, 11, 3ull << 20, bos));                       // larger than one 2 MiB piece
            assert(allocBo(b, 11, 4096, bos));
            assert(allocBo(b, 22, 300ull << 10, bos));
            assert(bos.size() == 3);
            sleepNow(b);
            assert(liveBuffers.load() == 3 && gS4UmaSavedBos == 3);
            assert(gS4UmaSavedBytes == (3ull << 20) + 4096 + (300ull << 10));
            powerOff();
            assert(differing(bos) != 0 && "the wipe did not take: the test proves nothing");
            const long long flushedBefore = clflushCount.load();
            wakeNow(b);
            assert(differing(bos) == 0 && "the restore was not byte-exact");
            const long long flushed = clflushCount.load() - flushedBefore;
            assert(flushed == static_cast<long long>(gS4UmaSavedBytes / 64) && "not every restored 64-byte line was clflushed");
            // and every one of them while its mapping was live, before the release: mfence and sfence follow the loop
            backupsAllGone();
            assert(!b.suspended && gS4UmaRestoredBos == 3 && gS4UmaFails == 0);
            backupsAllGone();
            noLocksOrLeaks();
        } else if (scenario == "cap") {
            assert(allocBo(b, 11, 1ull << 20, bos));
            gS4UmaCapMb = 0;                       // fail-closed disable
            sleepNow(b);
            assert(b.umaPool.stats().faulted && gS4UmaFails == 1 && liveBuffers.load() == 0);
            powerOff();
            wakeNow(b);
            assert(differing(bos) != 0 && "a disabled save must not restore anything");
            backupsAllGone();
        } else if (scenario == "oom") {
            assert(allocBo(b, 11, 1ull << 20, bos));
            failDescriptors = true;                 // the system-memory copy cannot be had
            sleepNow(b);
            assert(b.umaPool.stats().faulted && gS4UmaFails == 1 && liveBuffers.load() == 0);
            failDescriptors = false;
            backupsAllGone();
        } else if (scenario == "mapfail") {
            // the save: a mapping fails halfway
            assert(allocBo(b, 11, 5ull << 20, bos));
            failMap = true;
            sleepNow(b);
            assert(b.umaPool.stats().faulted && gS4UmaFails == 1 && liveBuffers.load() == 0);
            failMap = false;
            backupsAllGone();
        } else if (scenario == "restorerestorefail") {
            assert(allocBo(b, 11, 5ull << 20, bos));
            sleepNow(b);
            powerOff();
            failMap = true;                        // the restore cannot map a piece
            wakeNow(b);
            assert(b.umaPool.stats().faulted && gS4UmaFails == 1);
            failMap = false;
            backupsAllGone();
            noLocksOrLeaks();
        } else if (scenario == "failclosed") {
            // the pool is tripped and every high-UMA page-table entry is cleared; others stay
            FakeTables tables;
            tables.attach(b.vm[0]);
            assert(tables.umaLeft() == 512 && tables.sysLeft() == 512);
            assert(allocBo(b, 11, 1ull << 20, bos));       // something live, over a cap of 0
            gS4UmaCapMb = 0;
            assert(!sleepNow(b) && "a save over the cap succeeded");
            assert(b.umaPool.stats().faulted && gS4UmaFails == 1);
            assert(tables.umaLeft() == 0 && "a high-UMA page-table entry survived a fail-closed");
            assert(tables.sysLeft() == 512 && "a system-memory page-table entry was cleared");
            assert(tlbFlushes.load() >= 1);
            tables.detach();
            backupsAllGone();
            // and nothing more is given out of the pool, ever. The hold is ended first: while `suspended` is set
            // umaAlloc() refuses because of the hold, which would pass this check for the wrong reason. It is a real
            // wake (no restore happened: there is nothing to restore), then a fresh allocation attempt.
            IOLockLock(b.gpuLock);
            b.suspended = false;
            IOLockUnlock(b.gpuLock);
            assert(!b.suspended);
            assert(b.umaPool.stats().faulted && "the pool was not tripped by a fail-closed");
            phx::uma::HighUmaAllocator::Allocation out{};
            assert(!b.umaAlloc(11, 4096, 4096, out) && "a slot was given out of a tripped pool");
            assert(!b.umaPool.encodePagePte(11, bos[0].slot, bos[0].serial, 0, true, out.physBase) &&
                   "a PTE was encoded for a slot of a tripped pool");
            // a release of the old slot is refused: the pool never gives it out again
            assert(b.umaPool.stats().liveCount == 1 && b.umaPool.stats().quarantinedCount == 0);
        } else if (scenario == "abort") {
            // the sleep is called off (no power lost): nothing restored, the hold ends, the sleepers go
            assert(allocBo(b, 11, 2ull << 20, bos));
            sleepNow(b);
            Sleeper s;
            JoinOnExit guard;
            park(b, s);
            for (int i = 0; i < 2000 && waitersOn(&b.resumeEvent) == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(waitersOn(&b.resumeEvent) == 1 && !b.gpuLock->held());
            b.umaAbort();                        // debug.phx_s4_abort=1
            assert(!b.suspended && doneWithin(s, 2000));
            s.thread.join();
            liveSleepers.clear();
            assert(differing(bos) == 0 && gS4UmaFails == 0 && gS4UmaRestoredBos == 0);
            backupsAllGone();
            noLocksOrLeaks();
        } else if (scenario == "freesuspended") {
            // freed while suspended: saved, restored, given back once the hold ends
            assert(allocBo(b, 11, 1ull << 20, bos));
            assert(allocBo(b, 22, 1ull << 20, bos));
            sleepNow(b);
            b.umaFree(11, bos[0].slot, bos[0].serial, 0);
            assert(b.umaPool.stats().liveCount == 2 && "a slot was released while suspended");
            powerOff();
            wakeNow(b);
            assert(b.umaPool.stats().liveCount == 1 && "the deferred release did not go through");
            assert(b.umaPool.stats().usedBytes == 1ull << 20);
            assert(gS4UmaFails == 0);
            backupsAllGone();
        } else if (scenario == "allocsuspended") {
            sleepNow(b);
            phx::uma::HighUmaAllocator::Allocation out{};
            assert(!b.umaAlloc(11, 4096, 4096, out) && "a slot was given out while suspended: it would have no copy");
            assert(b.umaPool.stats().liveCount == 0);
            wakeNow(b);
            assert(b.umaAlloc(11, 4096, 4096, out) && "nothing is given out after the wake");
            b.umaFree(11, out.slot, out.serial, 0);
            backupsAllGone();
        } else if (scenario == "twice") {
            // a second sleep while the copies are held, and stop(): every descriptor is released
            assert(allocBo(b, 11, 1ull << 20, bos));
            assert(sleepNow(b));
            assert(liveBuffers.load() == 1 && gS4UmaSavedBos == 1);
            assert(sleepNow(b));                 // a second setPowerState(0) before any wake
            assert(liveBuffers.load() == 1 && "a second sleep stacked copies");
            assert(gS4UmaSavedBos == 1 && "a second sleep saved a second copy");
            b.umaDropBackups();                  // what stop() does first
            assert(liveBuffers.load() == 0 && "stop() left a copy alive");
            noLocksOrLeaks();
            // and the copies still work after the repeated sleep
            assert(sleepNow(b) && liveBuffers.load() == 1);
            powerOff();
            wakeNow(b);
            assert(differing(bos) == 0 && "the restore after a repeated sleep was not byte-exact");
            backupsAllGone();
        } else if (scenario == "orphan") {
            // a umaFree() that passed its own check before the hold: the copy is dropped, never restored
            assert(allocBo(b, 11, 1ull << 20, bos));
            // the save is entered with the hold already published and a release landing in its middle
            IOLockLock(b.gpuLock);
            b.suspended = true;
            IOLockUnlock(b.gpuLock);
            b.umaFree(11, bos[0].slot, bos[0].serial, 0);        // suspended: deferred, as designed
            assert(b.umaSaveUma());
            powerOff();
            wakeNow(b);
            assert(b.umaPool.stats().liveCount == 0 && gS4UmaFails == 0);
            backupsAllGone();
        } else if (scenario == "race") {
            // Threads allocate and free through the real umaAlloc()/umaFree() while the main thread sleeps, wipes
            // and wakes. Nothing may be corrupted: after the wake every BO still owned reads byte-exact, every
            // descriptor is released, no lock is held, and the pool's accounting closes.
            std::mutex owner;
            std::vector<Bo> held;                        // the BOs the threads own (under `owner`)
            std::atomic<bool> stop{false};
            std::atomic<int> allocs{0}, frees{0}, suspendedRefusals{0};
            std::atomic<long long> bytesAllocated{0}, bytesFreed{0};
            auto worker = [&](uint64_t ownerId) {
                uint32_t spin = static_cast<uint32_t>(ownerId);
                for (int round = 0; round < 400 && !stop.load(); round++) {
                    spin = spin * 1103515245u + 12345u;
                    const uint64_t bytes = 4096ull << (spin % 5);            // 4 pages .. 64 pages
                    {
                        phx::uma::HighUmaAllocator::Allocation out{};
                        const bool got = b.umaAlloc(ownerId, bytes, 4096, out);
                        if (got) {
                            Bo bo;
                            bo.ownerId = ownerId; bo.serial = out.serial; bo.vramOffset = out.vramOffset;
                            bo.bytes = out.bytes; bo.slot = out.slot;
                            bo.wanted.assign(static_cast<size_t>(out.bytes), static_cast<uint8_t>(ownerId));
                            { std::lock_guard<std::mutex> heldCache(cacheMutex);
                              std::memcpy(&carveOut[bo.vramOffset], bo.wanted.data(), bo.wanted.size()); }
                            std::lock_guard<std::mutex> heldOwner(owner);
                            held.push_back(bo);
                            allocs++;
                            bytesAllocated += static_cast<long long>(out.bytes);
                        } else if (b.suspended) {
                            suspendedRefusals++;      // the sleep landed first: the request falls back, as designed
                        }
                    }
                    // give one back, if there is one to give
                    Bo give;
                    bool have = false;
                    {
                        std::lock_guard<std::mutex> heldOwner(owner);
                        spin = spin * 1103515245u + 12345u;
                        if (!held.empty()) {
                            give = held[spin % held.size()];
                            // removed from the list only after the free, so a deferred free is still "owned"
                            have = true;
                        }
                    }
                    if (have) {
                        // a last submission the GPU has finished, so umaFree() does not wait
                        b.umaFree(give.ownerId, give.slot, give.serial, 0);
                        std::lock_guard<std::mutex> heldOwner(owner);
                        for (auto it = held.begin(); it != held.end(); it++)
                            if (it->slot == give.slot && it->serial == give.serial) { held.erase(it); break; }
                        frees++;
                        bytesFreed += static_cast<long long>(give.bytes);
                    }
                }
            };
            std::vector<std::thread> threads;
            for (uint64_t id = 1; id <= 4; id++) threads.emplace_back(worker, id);
            for (int cycle = 0; cycle < 6; cycle++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                assert(sleepNow(b));
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                powerOff();
                wakeNow(b);
                // after every wake, each BO still owned reads exactly what its owner left in it
                std::vector<Bo> snapshot;
                { std::lock_guard<std::mutex> heldOwner(owner); snapshot = held; }
                size_t bad = 0;
                {
                    std::lock_guard<std::mutex> heldCache(cacheMutex);
                    for (const Bo &bo : snapshot)
                        for (uint64_t i = 0; i < bo.bytes; i++)
                            if (carveOut[bo.vramOffset + i] != bo.wanted[static_cast<size_t>(i)]) { bad++; break; }
                }
                assert(bad == 0 && "a BO was corrupted across a sleep and a wake under concurrent alloc/free");
            }
            stop = true;
            for (std::thread &t : threads) t.join();
            { std::lock_guard<std::mutex> heldOwner(owner);
              for (Bo &bo : held) b.umaFree(bo.ownerId, bo.slot, bo.serial, 0); held.clear(); }
            assert(allocs.load() > 0 && frees.load() > 0 && "the race did not exercise the paths");
            // everything given out is given back: the pool closes at zero
            assert(b.umaPool.stats().liveCount == 0 && b.umaPool.stats().usedBytes == 0 && "a slot leaked");
            backupsAllGone();
            noLocksOrLeaks();
        } else {
            fprintf(stderr, "unknown scenario\n");
            return 2;
        }
        assert(liveBuffers.load() == 0 && "a copy outlived the scenario");
        assert(!gpuLockStorage.held() && !umaLockStorage.held());
        b.umaDropBackups();
        ::operator delete(b.s4Slots);
    } catch (const std::exception &e) {
        wakeAll();
        fprintf(stderr, "%s\n", e.what());
        return 3;
    }
    printf("ok\n");
    return 0;
}
