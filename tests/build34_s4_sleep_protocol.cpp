// Harness for tests/test_build34_s4_sleep.py (SuspendResumeProtocol). Not built on its own: the test fills each
// INCLUDE marker with a body taken from the real --with-s4-sleep staged PhxBringup.cpp, compiles the result with
// -fsanitize=address,undefined and runs it. The IOLock calls are a real mutex and condition variable whose discipline
// is asserted per thread; IOSleep does not sleep, it lets the fake GPU retire one submission.
// SPDX-License-Identifier: MIT
#include <atomic>
#include <cassert>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <exception>
#include <initializer_list>
#include <utility>
// a failed check throws instead of aborting: on a worker thread an abort would take the message with it
#undef assert
// a failed check first releases whatever locks its own thread holds, then throws: the exception unwinds
// through scope guards that join sleepers, and those must be able to take the lock to wake
static void releaseLocksHeldByThisThread();
#define assert(e) do { if (!(e)) { releaseLocksHeldByThisThread(); \
        throw std::runtime_error(std::string("check failed: ") + #e + \
                                      " (" + __FILE__ + ":" + std::to_string(__LINE__) + ")"); } } while (0)
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

// ---- fake kernel surface: a real mutex and condition variable behind the IOLock calls ----
// The discipline is asserted per thread: a lock is not taken twice, not released unheld, not slept under.
static std::mutex gpuMutex, umaMutex;
// one wait queue per event address, as the event the sleeper passes is what a wakeup names
struct WaitQueue { std::mutex *mutex; std::condition_variable cv; std::atomic<int> waiters{0}; };
static std::vector<WaitQueue *> everyQueue;
static std::atomic<bool> tearingDown{false};
static WaitQueue *queueFor(std::mutex *mutex, void *event) {
    static std::mutex mapMutex;
    static std::map<std::pair<std::mutex *, void *>, std::unique_ptr<WaitQueue>> queues;
    std::lock_guard<std::mutex> held(mapMutex);
    auto key = std::make_pair(mutex, event);
    auto &slot = queues[key];
    if (!slot) { slot.reset(new WaitQueue{mutex, {}, 0}); everyQueue.push_back(slot.get()); }
    return slot.get();
}
// "held by the thread asking": one flag per lock object and per thread. A plain thread_local member would be one
// flag for the whole class, so the uma lock being held would make the gpu lock look held.
struct HeldFlag { thread_local static bool value; };
thread_local bool HeldFlag::value = false;
struct IOLock { std::mutex mutex; HeldFlag heldFlag; bool held() const { return heldFlag.value; } };
static IOLock gpuLockStorage, umaLockStorage;
// whatever locks the calling thread holds are let go: used by a failed check, before it throws
static void releaseLocksHeldByThisThread() {
    for (IOLock *lock : {&gpuLockStorage, &umaLockStorage})
        if (lock->held()) { lock->heldFlag.value = false; lock->mutex.unlock(); }
}
// how many sleepers are parked on one event of one lock
static int waitersOn(IOLock *lock, void *event) { return queueFor(&lock->mutex, event)->waiters.load(); }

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
// as specified: atomically release the lock and block; on return the lock is held again
static int IOLockSleep(IOLock *lock, void *event, int) {
    assert(lock->held() && "IOLockSleep without the lock held");
    assert(lock == &gpuLockStorage && "sleeping on a lock other than gpuLock");
    assert(event && "sleeping on a null event");
    WaitQueue *queue = queueFor(&lock->mutex, event);
    std::unique_lock<std::mutex> held(lock->mutex, std::adopt_lock);
    lock->heldFlag.value = false;
    queue->waiters++;
    queue->cv.wait(held);
    queue->waiters--;
    held.release();
    lock->heldFlag.value = true;
    // woken by the teardown, not by the release under test: the wait this thread is in never ends (a broken patch)
    assert(!tearingDown.load() && "still parked when the harness gave up: the release under test never came");
    return 0;
}
// oneThread = false: every waiter on the event is woken
static void IOLockWakeup(IOLock *lock, void *event, bool oneThread) {
    assert(lock == &gpuLockStorage && "waking a lock other than gpuLock");
    assert(event && "waking a null event");
    assert(lock->held() && "the wakeup is issued under gpuLock: a sleeper cannot miss the release");
    WaitQueue *queue = queueFor(&lock->mutex, event);   // the waiters on THIS event, and no others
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
constexpr int kIOReturnSuccess = 0, IOPMAckImplied = 0, THREAD_UNINT = 0;

//@INCLUDE:members

//@INCLUDE:setPowerState

//@INCLUDE:gpuRetired

// a submitter: the production wait block of gpuSubmit(), then "the submission"
struct Submitter {
    std::thread thread;
    std::atomic<bool> entered{false}, done{false};
    std::string failure;
};
// every thread still parked on resumeEvent; released at the end, on success and on a failed check alike, before
// the objects they wait on go out of scope (a destroyed joinable std::thread would terminate the process and take
// the message of the failed check with it)
static std::vector<Submitter *> liveSubmitters;
void PhxBringup::start(Submitter &who) {
    liveSubmitters.push_back(&who);
    who.thread = std::thread([this, &who] {
        try { submitWait(who); } catch (const std::exception &e) { who.failure = e.what(); who.done = true; }
    });
}

void PhxBringup::submitWait(Submitter &who) {
    enteredSubmits++;
    who.entered = true;
//@INCLUDE:waitBlock
    who.done = true;
    leftSubmits++;
}
// The staged tail is dropped in whole: it lets go of gpuLock itself (the first of its two sections), restores,
// takes the lock again and releases. So the harness takes the lock at the top, as adoptQueue() does, and nothing
// after: the tail ends with the lock free.
void PhxBringup::adopt(uint32_t qi) {
    IOLockLock(gpuLock);
//@INCLUDE:drop
    gq[qi].ready = true;      // stands for the queue fields the real adoptQueue writes here
//@INCLUDE:release
    assert(!gpuLock->held() && "adoptQueue() returned with gpuLock held");
    assert(!umaLock->held() && "adoptQueue() returned with umaLock held");
}
//@INCLUDE:hangHead
    if (gpuLock) {
        IOLockLock(gpuLock);
        for (GpuQueue &q : gq)
            retireQueueLocked(q);
        IOLockUnlock(gpuLock);
    }
    hangPasses++;
}

// ---- driving ----
static std::mutex releaseMutex;
static void releaseAll() {
    // only when a check has already failed: on a normal scope exit every submitter is done, and a sleeper woken
    // here must go back into its wait. On a failure the wait under test may never end, and the thread must still end.
    tearingDown = std::uncaught_exceptions() > 0;
    { std::lock_guard<std::mutex> held(releaseMutex); for (WaitQueue *q : everyQueue) q->cv.notify_all(); }
    for (Submitter *s : liveSubmitters) if (s->thread.joinable()) s->thread.join();
    liveSubmitters.clear();
}
// declared after the submitters of its scope, so on scope exit, however it is left, it runs before they are
// destroyed: a joinable std::thread destroyed terminates the process and takes the failed check's message with it
struct ReleaseOnExit { ~ReleaseOnExit() { releaseAll(); } };
static PhxBringup *driven = nullptr;
static void onIOSleep() { if (driven->advanceOnSleep) driven->live++; }   // the GPU retires one submission per ms
static bool doneWithin(Submitter &s, int ms) {
    for (int i = 0; i < ms && !s.done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!s.failure.empty()) throw std::runtime_error("on a submitter thread: " + s.failure);
    return s.done;
}
static void stillBlocked(PhxBringup &b, Submitter &s, const char *what) {
    for (int i = 0; i < 2000 && !s.entered; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(s.entered && !doneWithin(s, 150));   // it is in the wait, and 150 ms later it still is
    assert(!s.done);
}
int main() {
  try {
    PhxBringup b; driven = &b;
    b.gSeq = 100; b.arm(100);
    {
        // ---- running: a submit does not wait at all ----
        {
        Submitter s; b.start(s);
        ReleaseOnExit guard;            // declared last: destroyed first, it joins the thread
        assert(doneWithin(s, 2000) && s.entered.load());   // it ran and was not held
        s.thread.join();
        liveSubmitters.clear();
        (void)guard;
        }
    }
    // ---- a compute re-adoption while running: every binding dropped, an out-of-step one too; nothing released ----
    b.vm[3].hw = 9; b.vm[40].hw = 15;
    b.hwv[1].ctx = 4; b.hwv[7].ctx = 41; b.hwv[2].ctx = 77; b.hwv[7].lastSeq = 500;
    b.adopt(0);
    assert(b.vm[3].hw == 0 && b.vm[40].hw == 0 && b.vm[95].hw == 0);
    assert(b.hwv[1].ctx == 0 && b.hwv[7].ctx == 0 && b.hwv[2].ctx == 0 && b.hwv[7].lastSeq == 0);
    assert(!b.suspended);

    // ---- sleep with two submissions still running: drained (the sleeps unlocked), then held ----
    b.gSeq = 110; b.arm(108);
    sleeps = 0;
    b.setPowerState(0, nullptr);
    assert(b.isSleeping && b.suspended && b.retiredAtSleep == 110);
    assert(sleeps == 2 && b.live == 110 && !b.gpuLock->held() && !b.umaLock->held());

    // ---- asleep: gpuRetired() is frozen and reads no fence ----
    b.gSeq = 500;                       // whatever the image holds: the answer does not move
    b.fenceReads = 0;
    assert(b.gpuRetired() == 110 && b.fenceReads == 0);
    // ---- asleep: hangCheck() takes no lock and reads no fence ----
    b.hangCheck();
    assert(b.fenceReads == 0 && b.hangPasses == 0);

    // ---- asleep: submitters park on resumeEvent with gpuLock released ----
    // the guard is declared after the submitters: destroyed first, it releases and joins them before their storage
    // goes, however this scope is left
    {
    Submitter a, c;
    ReleaseOnExit guard;
    b.start(a); b.start(c);
    stillBlocked(b, a, "first submitter");
    // the first is parked, and on resumeEvent: the very address the release wakes (the second may still be on its
    // way there, so it is counted exactly once both are known to be blocked, below)
    assert(waitersOn(b.gpuLock, &b.resumeEvent) >= 1 && !b.gpuLock->held());
    // the lock is free while they wait: another thread can take it
    { IOLockLock(b.gpuLock); IOLockUnlock(b.gpuLock); }

    // ---- the compute queue is adopted first: bindings dropped again, the sleepers are NOT released ----
    b.vm[5].hw = 12; b.hwv[4].ctx = 6;
    b.adopt(0);
    assert(b.vm[5].hw == 0 && b.hwv[4].ctx == 0 && b.suspended);
    stillBlocked(b, a, "first submitter after the compute re-adoption");
    stillBlocked(b, c, "second submitter after the compute re-adoption");
    assert(waitersOn(b.gpuLock, &b.resumeEvent) == 2 && waitersOn(b.gpuLock, &b.isSleeping) == 0);

    // ---- the gfx queue is adopted: the hold ends and EVERY sleeper is woken ----
    b.adopt(1);
    assert(!b.suspended && !b.gpuLock->held());
    assert(doneWithin(a, 2000) && doneWithin(c, 2000));
    a.thread.join(); c.thread.join();
    liveSubmitters.clear();
    (void)guard;
    }

    // ---- awake: fences are read again ----
    b.gSeq = 100; b.arm(100);
    b.fenceReads = 0;
    assert(b.gpuRetired() == 100 && b.fenceReads > 0);
    b.hangCheck();
    assert(b.fenceReads > 0 && b.hangPasses == 1 && !b.gpuLock->held());

    // ---- a GPU that never finishes: the drain gives up after its bound, unlocked, and holds anyway ----
    PhxBringup k; driven = &k;
    k.advanceOnSleep = false;          // its fence never moves
    k.gSeq = 40; k.arm(0);
    sleeps = 0;
    k.setPowerState(0, nullptr);
    assert(sleeps == 2000 && k.retiredAtSleep == 0 && k.suspended && !k.gpuLock->held() && !k.umaLock->held());
    // ---- a GPU that was not up at the sleep: nothing drained, nothing held ----
    PhxBringup e; driven = &e;
    e.ready = false; e.gSeq = 50; e.arm(0);
    sleeps = 0;
    e.setPowerState(0, nullptr);
    assert(e.isSleeping && !e.suspended && sleeps == 0);
    // ---- a high-UMA pool at the sleep: no fault is tripped any more (the contents are saved instead). The save
    // runs once the GPU is drained and held, after umaLock is out of the way, with no lock held across it ----
    PhxBringup u; driven = &u;
    u.umaActiveMode = 2; u.gSeq = 10; u.arm(5);
    u.saves = 0; u.savesHeld = 0; u.savesSuspended = 0;
    u.setPowerState(0, nullptr);
    assert(u.umaFaultTrips == 0 && "the sleep entry still trips the pool: nothing would be saved");
    assert(u.retiredAtSleep == 10 && u.suspended && !u.umaLock->held() && !u.gpuLock->held());
    assert(u.saves == 1 && "the save did not run");
    assert(u.savesSuspended == 1 && "the save ran before the hold was published");
    assert(u.savesHeld == 0 && "a lock was held across the save");
    // ---- the power change to wake says what is held and releases nothing itself ----
    u.setPowerState(1, nullptr);
    assert(!u.isSleeping && u.suspended);
  } catch (const std::exception &e) { releaseAll(); fprintf(stderr, "%s\n", e.what()); return 3; }
    printf("ok\n");
}
