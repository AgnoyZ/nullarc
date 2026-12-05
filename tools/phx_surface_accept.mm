//
//  phx_surface_accept.mm — one bounded, opt-in Phase 1 acceptance workload for selector 23.
//
//  This is the executable the runbook names for Phase 1. It is deliberately NOT a simulation:
//
//    * the producer creates a real IOSurface and renders into it with Metal (a GPU render pass, completed within a
//      bounded timeout); the surface is first filled with a CPU sentinel, so the expected pixels can only be there
//      because the GPU wrote them;
//    * a second, independently exec'd process receives ONLY a Mach port holding a reference to that surface and
//      names it through the documented IOSurfaceLookupFromMachPort; it reads the same object back pixel-exact,
//      pitch/bounds aware, for two distinguishable generations of the same object;
//    * separate processes with no right prove the documented API does not yield the surface: one has neither port
//      nor id, and one knows the REAL target surface id, carries the REAL valid export cookie, and opens the real
//      selector-23 client, but never received the surface object. The kernel must refuse IMPORT as NotFound (4)
//      because only the IOSurface right is missing — not Unsupported (7, gate off) and not an I/O error. The
//      separate "holds the object but sends a bad cookie" control stays in the consumer (StaleHandle 5);
//    * the selector-23 legs use the PRODUCTION client (src/uapi/phx_surf_share_c.cpp over
//      phx::share::Client): a geometry-negative EXPORT, the real EXPORT, a foreign-cookie IMPORT refusal and the
//      real IMPORT in the consumer. Every answer is the kernel's own status/state. The held-grant/no-version
//      negative control uses a fresh 64x64 surface the consumer alone exports and never submits or arms: the
//      production plugin may legitimately publish the probe surface on the same canonical backing before the
//      handoff, so only a private control surface gives a deterministic NotFound.
//
//  What it CANNOT establish on its own, and therefore reports as an explicit missing observation rather than a
//  pass: selector-23 ARM/READY/COMPOSITE. ARM must name a sequence the SAME N48N connection actually submitted
//  (IOAccelPhxNativeClient::recentTicket). A Metal command-buffer completion is not an N48N scheduler submit, and
//  this standalone process does not perform a RADV submit, so ARM is expected to be refused and the fence leg is
//  SKIP. Nothing here can make that leg pass from CPU or Metal bytes. Nor does a successfully created Metal
//  texture prove the texture path is zero-copy: the driver may serve an IOSurface whose row pitch the DRM-linear
//  path refuses (the default 641x361) from a PRIVATE image with GPU copies. This workload proves the Metal bytes
//  and the selector-23 authorization, and says so; it never counts a private-image copy as zero-copy.
//
//  Exit codes:
//      0   every attempted check passed AND the selector-23 fence (ARM/READY/COMPOSITE) was established
//      1   a required check failed. This includes: SURFSHARE not advertised / capability withheld, any positive
//          EXPORT or IMPORT not returning Ok, any negative control refused for the wrong reason (I/O or gate-off),
//          a GPU/Mach/pipe/child timeout, a consumer check failure, or an ARM that was accepted without a submit.
//     20   both ends' authorization (EXPORT + IMPORT under the real ids/cookies) and the pixel phases are proven,
//          and the ONLY missing observation is the same-connection real RADV/N48N submit ticket, so ARM is
//          refused StaleHandle and the fence leg is SKIP. Metal or CPU completion can NEVER produce 20.
//      2   usage/argument error
//      3   the process-wide deadline (kOverallSec) expired; a synchronous Metal/IOKit call may have blocked
//
//  Timeouts and cleanup: Metal completion, mach_msg send/receive, pipe reads and every child wait are bounded by
//  kTimeoutMs, and the whole process by kOverallSec (SIGALRM). A timeout is a hard FAIL (exit 1), never an implicit
//  pass. Only a positive pid this process itself forked is ever waited on or signalled: a failed fork (pid < 0)
//  never reaches waitpid/kill, so waitpid(-1)'s ECHILD==-1 can never be mistaken for success and kill(-1) is never
//  issued. The consumer start is bounded by a timed handshake read; if it never names its Mach service, the parent
//  kills and reaps exactly that pid. SIGPIPE is ignored so a consumer that closed its end (EPIPE) is still reaped.
//  If the first GPU generation does not complete within its bound, the surface is never handed over.
//
//  Modes:
//      phx_surface_accept --self-check          # offline: pure logic + a CPU-fixture two-process plumbing test
//      phx_surface_accept --live                # real GPU + real selector-23 (requires debug.phx_surfshare=1)
//      phx_surface_accept --consumer ...        # internal: the exec'd second process
//      phx_surface_accept --negative            # internal: the no-port/no-id negative control
//      phx_surface_accept --negative-live SID C # internal: real id, no surface object; expects NotFound
//
//  Build (see the Makefile target build/phx_surface_accept):
//      clang++ -std=c++17 -O2 -Isrc -Isrc/uapi -c src/uapi/phx_surf_share_c.cpp -o build/phx_ss_c.o
//      clang++ -std=c++17 -O2 -Isrc -Isrc/uapi -c src/uapi/phx_surf_share_client.cpp -o build/phx_ss_client.o
//      clang++ -std=c++17 -O2 -fobjc-arc -Isrc -Isrc/uapi -c tools/phx_surface_accept.mm -o build/phx_surface_accept.o
//      clang++ -framework Metal -framework Foundation -framework IOSurface -framework IOKit \
//              -framework CoreFoundation build/phx_surface_accept.o build/phx_ss_c.o build/phx_ss_client.o \
//              -o build/phx_surface_accept
//
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <poll.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_span.h"

namespace {

constexpr int kTimeoutMs = 10000;
// PHXN_SS_FMT_BGRA8 from src/phxbringup/PhxNativeABI.h (C++); the C shim does not carry the format enum, so the
// one value this workload exports is mirrored here. It matches phx::mm::PixelFormat::Bgra8 == 1.
constexpr uint32_t kSsFmtBgra8 = 1;

// phx::Status values (src/phxbringup/core/phx_err.h) as the shell writes them onto the selector-23 wire:
// IOAccelPhxNativeClient::doSurfShare stores static_cast<uint32_t>(phx::Status) directly, no remap.
constexpr uint32_t kPhxStatusBadArgument = 3;    // malformed/mismatched geometry or layout
constexpr uint32_t kPhxStatusNotFound = 4;       // the id resolves to no surface under the calling task
constexpr uint32_t kPhxStatusStaleHandle = 5;    // unknown/foreign cookie, or no recent submit ticket
constexpr uint32_t kPhxStatusUnsupported = 7;    // gate off / op not enabled: NOT an authorization refusal

// A negative control only counts when the kernel refused for the documented authorization reason. A gate-off
// Unsupported, a NO_CAPABILITY (-1), a BAD_ARGUMENT (-3) or an IO_ERROR (-4) does not prove anything about
// authorization, so each predicate below excludes them.
bool refused_bad_geometry(int r, uint32_t status) {
    return r == PHX_SS_C_REFUSED && status == kPhxStatusBadArgument;
}
// StaleHandle is written raw onto the selector-23 wire (PhxSurfaceShare.cpp:575 stores static_cast<uint32_t> of
// phx::Status), so the core-only "shell maps to NotFound" comment does not apply here: NotFound (4) must be
// rejected for a bad cookie or a missing ticket. NotFound is only valid for the no-right IMPORT and no-version
// READY predicates below.
bool refused_stale(int r, uint32_t status) {
    return r == PHX_SS_C_REFUSED && status == kPhxStatusStaleHandle;
}
bool refused_not_found(int r, uint32_t status) {
    return r == PHX_SS_C_REFUSED && status == kPhxStatusNotFound;
}

// Monotonic milliseconds: every GPU/Mach/child wait below is bounded by kTimeoutMs against this clock.
uint64_t now_ms() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

// The whole process, including any synchronous Metal/IOKit call that never returns, is bounded by this. The
// handler does NO output: a blocked or full stderr pipe must not defeat the deadline. Exit code 3 alone reports it.
constexpr unsigned kOverallSec = 180;

void on_overall_deadline(int) {
    _exit(3);
}

// Only a positive pid this process itself forked may be waited on or signalled. This is the guard that keeps a
// failed fork (pid == -1) away from waitpid(-1) (whose ECHILD return of -1 would equal -1 and look like success)
// and away from kill(-1, SIGKILL). It is checked before any syscall in wait_child/stop_own_child.
bool is_started_child(pid_t pid) { return pid > 0; }

bool stop_own_child(pid_t pid) {
    return is_started_child(pid) && kill(pid, SIGKILL) == 0;
}

// The surface may only be handed over after the first GPU generation actually completed within its bound.
bool handoff_allowed(bool firstGpuCompleted) { return firstGpuCompleted; }

// ---- result accounting -------------------------------------------------------------------------------------------
int gPass = 0, gFail = 0, gSkip = 0;

void check(bool ok, const char *what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) ++gPass; else ++gFail;
}

void skip(const char *what) {
    printf("  [SKIP] %s\n", what);
    ++gSkip;
}

// ---- pixel format / patterns -------------------------------------------------------------------------------------
// IOSurface 'BGRA' + MTLPixelFormatBGRA8Unorm: memory bytes are B,G,R,A, so a little-endian uint32 is
// A<<24 | R<<16 | G<<8 | B. The GPU clear colour maps exactly this way.
uint32_t bgra8(double r, double g, double b, double a) {
    const uint32_t R = (uint32_t)(r * 255.0 + 0.5);
    const uint32_t G = (uint32_t)(g * 255.0 + 0.5);
    const uint32_t B = (uint32_t)(b * 255.0 + 0.5);
    const uint32_t A = (uint32_t)(a * 255.0 + 0.5);
    return (A << 24) | (R << 16) | (G << 8) | B;
}

struct Pattern {
    const char *name;
    double r, g, b, a;
    uint32_t rgba;
};

const Pattern kPatterns[] = {
    {"red",   1, 0, 0, 1, 0xFFFF0000u},
    {"green", 0, 1, 0, 1, 0xFF00FF00u},
};
constexpr uint32_t kSentinel = 0xA5A5A5A5u;   // pre-fill: only the GPU can replace it with a pattern

// ---- pitch/bounds-aware verification -----------------------------------------------------------------------------
// `pitch` must be the surface's real bytesPerRow; every visible pixel is addressed with it, and the last visible
// byte must be inside `alloc`. A caller that passes a packed width instead of the real pitch is caught because the
// padded bytes are the sentinel, not the expected pattern.
bool verify_rgba8(const uint8_t *base, size_t alloc, size_t pitch, uint32_t w, uint32_t h, uint32_t expected,
                  char *why, size_t cap) {
    if (!base) { snprintf(why, cap, "null base address"); return false; }
    if (!w || !h) { snprintf(why, cap, "zero geometry %ux%u", w, h); return false; }
    if (pitch < (size_t)w * 4) {
        snprintf(why, cap, "pitch %zu < row bytes %zu", pitch, (size_t)w * 4);
        return false;
    }
    const uint64_t required = (uint64_t)(h - 1) * pitch + (uint64_t)w * 4;
    if (required > alloc) {
        snprintf(why, cap, "visible %llu B exceeds allocation %zu B",
                 (unsigned long long)required, alloc);
        return false;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = base + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t got = 0;
            memcpy(&got, row + (size_t)x * 4, 4);
            if (got != expected) {
                snprintf(why, cap, "pixel (%u,%u) = 0x%08x, want 0x%08x", x, y, got, expected);
                return false;
            }
        }
    }
    return true;
}

bool verify_surface(IOSurfaceRef s, uint32_t expected, char *why, size_t cap) {
    if (!s) { snprintf(why, cap, "null surface"); return false; }
    if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
        snprintf(why, cap, "IOSurfaceLock(read-only) failed");
        return false;
    }
    const bool ok = verify_rgba8((const uint8_t *)IOSurfaceGetBaseAddress(s), IOSurfaceGetAllocSize(s),
                                 IOSurfaceGetBytesPerRow(s), (uint32_t)IOSurfaceGetWidth(s),
                                 (uint32_t)IOSurfaceGetHeight(s), expected, why, cap);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return ok;
}

void fill_surface_cpu(IOSurfaceRef s, uint32_t value) {
    if (!s || IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) return;
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(s);
    const size_t pitch = IOSurfaceGetBytesPerRow(s);
    const uint32_t w = (uint32_t)IOSurfaceGetWidth(s), h = (uint32_t)IOSurfaceGetHeight(s);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) memcpy(base + (size_t)y * pitch + (size_t)x * 4, &value, 4);
    IOSurfaceUnlock(s, 0, NULL);
}

// ---- IOSurface creation -----------------------------------------------------------------------------------------
IOSurfaceRef make_surface(uint32_t w, uint32_t h, uint32_t *pitchOut, size_t *allocOut) {
    // Request a 64-byte aligned row that is >= w*4, so a real IOSurface usually carries genuine row padding and the
    // readback exercises the pitch path rather than a packed buffer by accident.
    const size_t row = ((size_t)w * 4 + 63) & ~(size_t)63;
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) return NULL;
    int iw = (int)w, ih = (int)h, ipitch = (int)row;
    int64_t ialloc = (int64_t)(row * h);
    int ibpe = 4;                    // BGRA8: one 32-bit pixel. Without this IOSurface reports bytesPerElement 1,
                                     // and a driver private-image fallback (the 641x361 non-linear row pitch
                                     // case) reads that as a 1-byte element and refuses to sync the surface.
    uint32_t fourcc = 0x42475241u;   // 'BGRA'
    CFNumberRef nw = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &iw);
    CFNumberRef nh = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &ih);
    CFNumberRef np = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &ipitch);
    CFNumberRef nb = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &ialloc);
    CFNumberRef ne = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &ibpe);
    CFNumberRef nf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fourcc);
    CFDictionarySetValue(dict, kIOSurfaceWidth, nw);
    CFDictionarySetValue(dict, kIOSurfaceHeight, nh);
    CFDictionarySetValue(dict, kIOSurfaceBytesPerElement, ne);
    CFDictionarySetValue(dict, kIOSurfaceBytesPerRow, np);
    CFDictionarySetValue(dict, kIOSurfaceAllocSize, nb);
    CFDictionarySetValue(dict, kIOSurfacePixelFormat, nf);
    CFRelease(nw); CFRelease(nh); CFRelease(np); CFRelease(nb); CFRelease(ne); CFRelease(nf);

    IOSurfaceRef s = IOSurfaceCreate(dict);
    CFRelease(dict);
    if (!s) return NULL;

    // CPU sentinel: if the GPU render pass never ran, the readback is this value, never a pattern.
    if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) { CFRelease(s); return NULL; }
    memset(IOSurfaceGetBaseAddress(s), (int)(kSentinel & 0xff), IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, NULL);
    if (pitchOut) *pitchOut = (uint32_t)IOSurfaceGetBytesPerRow(s);
    if (allocOut) *allocOut = IOSurfaceGetAllocSize(s);
    return s;
}

// ---- the wire message: ONLY a Mach port right + informational identity ------------------------------------------
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface_port;
    uint64_t generation;   // informational: the generation the producer wrote before sending
    uint32_t surfaceID;    // informational; the port is the authority, never this number
    uint32_t reserved;
} SurfaceMsg;

// ---- small I/O helpers ------------------------------------------------------------------------------------------
bool write_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    while (n) {
        const ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return false; }
        p += w; n -= (size_t)w;
    }
    return true;
}

bool read_all_timeout(int fd, void *buf, size_t n, int timeout_ms) {
    char *p = (char *)buf;
    const uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (n) {
        const uint64_t now = now_ms();
        if (now >= deadline) return false;
        struct pollfd pfd = {fd, POLLIN, 0};
        int pr;
        do { pr = poll(&pfd, 1, (int)(deadline - now)); } while (pr < 0 && errno == EINTR);
        if (pr <= 0) return false;   // deadline, EOF-without-POLLIN, or a poll error
        const ssize_t r = read(fd, p, n);
        if (r < 0) { if (errno == EINTR) continue; return false; }
        if (r == 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

int poll_byte(int fd, int timeout_ms) {
    struct pollfd pfd = {fd, POLLIN, 0};
    int pr;
    do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR);
    if (pr <= 0 || !(pfd.revents & POLLIN)) return -1;
    unsigned char b = 0;
    return read(fd, &b, 1) == 1 ? (int)b : -1;
}

// Generation signals on the control pipe are BINARY bytes (0..2), never ASCII digits: the consumer compares them to
// the pattern index. Acknowledgements stay ASCII '1'/'0' so a short read is obviously wrong.
bool write_gen(int fd, uint8_t generation) { return write_all(fd, &generation, 1); }

// Bounded reap of a child THIS process started. A non-positive pid is rejected before any syscall: waitpid(-1)
// returning -1/ECHILD must never compare equal to a -1 pid and be reported as success, and kill(-1, SIGKILL) must
// never be issued. On timeout only the exact pid is signalled, then reaped by a bounded WNOHANG loop (never a
// blocking waitpid).
bool wait_child(pid_t pid, int timeout_ms, int *statusOut) {
    if (!is_started_child(pid)) return false;
    int waited = 0;
    for (;;) {
        int st = 0;
        const pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) { if (statusOut) *statusOut = st; return true; }
        if (r < 0 && errno != EINTR) return false;   // ECHILD (already reaped) is never a success
        if (waited >= timeout_ms) {
            stop_own_child(pid);
            for (int i = 0; i < 200; ++i) {   // up to 2 s to reap a SIGKILLed child
                const pid_t k = waitpid(pid, &st, WNOHANG);
                if (k == pid) { if (statusOut) *statusOut = st; return false; }
                if (k < 0 && errno != EINTR) return false;
                usleep(10 * 1000);
            }
            return false;
        }
        usleep(10 * 1000);
        waited += 10;
    }
}

// The only entry point call sites use for a forked pid; it refuses a failed fork before wait_child sees it.
bool reap_forked(pid_t pid, int timeout_ms, int *statusOut) {
    if (!is_started_child(pid)) return false;
    return wait_child(pid, timeout_ms, statusOut);
}

// ---- the exec'd consumer ----------------------------------------------------------------------------------------
// It receives the surface ONLY as a Mach port right, names it through IOSurfaceLookupFromMachPort, verifies the
// generation the producer reports, then verifies one later generation signalled on the control pipe. `cookie` is
// the producer's selector-23 cookie; `live` is 1 only when the kernel granted SURFSHARE.
int consumer_child(int name_fd, int ctl_fd, int ack_fd, uint64_t cookie, int live) {
    @autoreleasepool {
        printf("consumer pid %d\n", (int)getpid());
        mach_port_t recv = MACH_PORT_NULL;
        kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &recv);
        if (kr != KERN_SUCCESS) { printf("  [FAIL] consumer: mach_port_allocate 0x%x\n", kr); return 2; }
        kr = mach_port_insert_right(mach_task_self(), recv, recv, MACH_MSG_TYPE_MAKE_SEND);
        if (kr != KERN_SUCCESS) { printf("  [FAIL] consumer: insert_right 0x%x\n", kr); return 2; }
        char service[128];
        snprintf(service, sizeof(service), "phx_surf_accept_%ld", (long)getpid());
        kr = bootstrap_register(bootstrap_port, service, recv);
        if (kr != KERN_SUCCESS) { printf("  [FAIL] consumer: bootstrap_register 0x%x\n", kr); return 2; }
        if (!write_all(name_fd, service, sizeof(service))) return 2;
        close(name_fd);

        unsigned char buf[4096] = {};
        mach_msg_header_t *header = (mach_msg_header_t *)buf;
        header->msgh_size = sizeof(buf);
        kr = mach_msg(header, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT, 0, sizeof(buf), recv,
                      kTimeoutMs, MACH_PORT_NULL);
        if (kr != KERN_SUCCESS) {
            printf("  [FAIL] consumer: mach_msg receive 0x%x\n", kr);
            return 2;
        }
        SurfaceMsg *msg = (SurfaceMsg *)buf;
        if (msg->body.msgh_descriptor_count != 1 ||
            msg->surface_port.type != MACH_MSG_PORT_DESCRIPTOR) {
            printf("  [FAIL] consumer: message did not carry exactly one port descriptor\n");
            return 2;
        }
        const mach_port_t port = msg->surface_port.name;
        IOSurfaceRef s = IOSurfaceLookupFromMachPort(port);
        mach_port_deallocate(mach_task_self(), port);
        mach_port_mod_refs(mach_task_self(), recv, MACH_PORT_RIGHT_RECEIVE, -1);
        check(s != NULL, "consumer names the surface only through the OS Mach port");
        if (!s) return 2;

        const uint32_t sid = (uint32_t)IOSurfaceGetID(s);
        check(sid == msg->surfaceID, "authorized receipt is the same IOSurface object/ID");
        printf("  surface id=%u %ux%u pitch=%zu alloc=%zu\n", sid, (uint32_t)IOSurfaceGetWidth(s),
               (uint32_t)IOSurfaceGetHeight(s), IOSurfaceGetBytesPerRow(s), IOSurfaceGetAllocSize(s));

        // selector-23 IMPORT in this task: the kernel re-resolves the surface under THIS task. The valid grant is
        // held through the FINAL generation readback below; it is released only after both generations are read.
        phx_ss_client *c = NULL;
        uint32_t imp = 0;
        if (live) {
            int capable = 0;
            c = phx_ss_open(&capable);
            if (!c || !capable) {
                check(false, "consumer could not negotiate selector-23 SURFSHARE (gate off or older kext)");
            } else {
                uint32_t pitch = 0, status = 0;
                uint64_t length = 0;
                // The kernel stores and returns the exported LENGTH, which is the whole page-aligned allocation
                // span (see phx_surf_span.h), not merely the pixel-visible end. Compute the same span here and
                // require both the layout and the span; the pixel reads below still cover only every visible row.
                const uint64_t visible = (uint64_t)IOSurfaceGetBytesPerRow(s) * IOSurfaceGetHeight(s);
                uint64_t wantLen = 0;
                const int spanOk = phx_surface_export_span(visible, IOSurfaceGetAllocSize(s),
                                                           (uint64_t)getpagesize(), &wantLen);
                const int r = phx_ss_import(c, sid, 0, cookie, PHX_SS_C_PERM_READ, &imp, &pitch, &length,
                                            &status);
                const bool imported = (r == PHX_SS_C_OK && imp != 0 && status == 0 && spanOk == 0 &&
                                       pitch == IOSurfaceGetBytesPerRow(s) && length == wantLen &&
                                       wantLen >= visible);
                check(imported, "consumer IMPORT receives the same plane/layout and page span the producer EXPORTed");
                printf("         visible=%llu export_span=%llu import_len=%llu\n", (unsigned long long)visible,
                       (unsigned long long)wantLen, (unsigned long long)length);
                if (!imported) printf("         IMPORT result=%d status=%u bo=%u pitch=%u len=%llu span_ok=%d\n", r,
                                      status, imp, pitch, (unsigned long long)length, spanOk);

                // Same real surface id, a foreign cookie: the kernel must refuse StaleHandle. I/O or gate-off is
                // not an authorization refusal, so it does not count.
                uint32_t boBad = 0, pitchBad = 0, statusBad = 0;
                uint64_t lenBad = 0;
                const int rb = phx_ss_import(c, sid, 0, cookie ^ 1ull, PHX_SS_C_PERM_READ, &boBad, &pitchBad,
                                             &lenBad, &statusBad);
                check(refused_stale(rb, statusBad),
                      "IMPORT of the real surface id with a foreign cookie is refused StaleHandle");
                if (!refused_stale(rb, statusBad))
                    printf("         result=%d status=%u (want refused=%d status=%u StaleHandle; Unsupported=%u "
                           "is gate-off and IO_ERROR is I/O, neither proves authorization)\n", rb, statusBad,
                           PHX_SS_C_REFUSED, kPhxStatusStaleHandle, kPhxStatusUnsupported);

                // Deterministic held-grant/no-version control. The main probe surface may legitimately be
                // published by the production plugin before this handoff (same canonical backing, a real
                // producer version), so its READY(seq=0) answer is NOT a stable negative control. Export a
                // fresh surface that only this consumer owns and never submit or arm it: READY must be
                // NotFound because the grant is held but no version exists, regardless of what the production
                // path does with the main surface.
                uint32_t cpitch = 0;
                size_t callocSize = 0;
                IOSurfaceRef control = make_surface(64, 64, &cpitch, &callocSize);
                if (!control) {
                    check(false, "control surface for READY negative control was created");
                } else {
                    const uint32_t csid = (uint32_t)IOSurfaceGetID(control);
                    const uint64_t cvisible = (uint64_t)cpitch * 64;
                    uint64_t cspan = 0;
                    const int cspanOk = phx_surface_export_span(cvisible, callocSize,
                                                                 (uint64_t)getpagesize(), &cspan);
                    uint64_t ccookie = 0;
                    uint32_t cbo = 0, cstatus = 0;
                    const int ce = (cspanOk == 0 && IOSurfaceGetBytesPerElement(control) == 4)
                                       ? phx_ss_export(c, csid, 0, kSsFmtBgra8, 64, 64, cpitch, 0, cspan,
                                                       PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &ccookie,
                                                       &cbo, &cstatus)
                                       : -1;
                    check(ce == PHX_SS_C_OK && cbo != 0 && cstatus == 0 && ccookie != 0,
                          "control: consumer EXPORTs a fresh 64x64 BGRA surface it alone owns");
                    uint32_t cst = 0;
                    const int cr = phx_ss_ready(c, csid, 0, 0, &cst, &cstatus);
                    check(refused_not_found(cr, cstatus),
                          "READY with the held control grant and no ARM reports NotFound (no version)");
                    if (!refused_not_found(cr, cstatus))
                        printf("         result=%d status=%u (NotFound=%u proves the grant is held; StaleHandle=%u "
                               "would mean no grant; Unsupported=%u is gate-off)\n", cr, cstatus,
                               kPhxStatusNotFound, kPhxStatusStaleHandle, kPhxStatusUnsupported);
                    if (cbo) phx_ss_release(c, cbo);
                    CFRelease(control);
                }

                // Observation, not a negative control: a production publisher may already have armed this exact
                // canonical backing before the handoff. NotFound is the no-producer case; Ok names a real
                // version for the backing this connection holds. Anything else is still a failure.
                uint32_t st = 0;
                const int rr = phx_ss_ready(c, sid, 0, 0, &st, &status);
                const bool readyObservation = refused_not_found(rr, status) ||
                    (rr == PHX_SS_C_OK && status == 0 && st >= 1 && st <= 5);
                check(readyObservation,
                      "READY on the probe surface is NotFound or names a version for the held backing "
                      "(legitimate production publication cannot fail the control)");
                if (!readyObservation)
                    printf("         result=%d status=%u state=%u (NotFound=%u or Ok with a state 1..5)\n",
                           rr, status, st, kPhxStatusNotFound);
            }
        } else {
            skip("consumer selector-23 legs: live mode not requested for this process");
        }

        // The first generation was written before the port was sent.
        char why[200] = {};
        const bool first = verify_surface(s, kPatterns[0].rgba, why, sizeof(why));
        check(first, "consumer reads the producer's first GPU generation through its own reference");
        if (!first) printf("         %s\n", why);

        if (!write_all(ack_fd, first ? "1" : "0", 1)) return 2;
        if (!first) {
            if (c) { if (imp) phx_ss_release(c, imp); phx_ss_close(c); }
            CFRelease(s);
            return 1;
        }

        // One later generation on the SAME object: no new surface, no new port. The imported grant stays valid.
        const int gen = poll_byte(ctl_fd, kTimeoutMs);
        bool later = false;
        if (gen == 2) {
            why[0] = 0;
            later = verify_surface(s, kPatterns[1].rgba, why, sizeof(why));
            check(later, "consumer reads the second GPU generation on the same object/backing");
            if (!later) printf("         %s\n", why);
        } else if (gen == 0) {
            skip("consumer later-generation readback: producer ended early");
        } else {
            check(false, "consumer later-generation signal (expected generation 2)");
        }
        write_all(ack_fd, later ? "1" : "0", 1);

        // Final readback is done: only now release the grant and close this connection.
        if (c) {
            if (imp) phx_ss_release(c, imp);
            phx_ss_close(c);
        }

        // drain the end signal
        (void)poll_byte(ctl_fd, 1000);
        CFRelease(s);
        return gFail ? 1 : 0;   // every consumer check (selector-23 and pixels) enters the process exit code
    }
}

// A fresh process with no Mach port and no surface id. The documented lookup API must not yield a surface.
int negative_child() {
    @autoreleasepool {
        printf("negative-control pid %d (no port, no surface id)\n", (int)getpid());
        IOSurfaceRef byPort = IOSurfaceLookupFromMachPort(MACH_PORT_NULL);
        check(byPort == NULL, "IOSurfaceLookupFromMachPort without a port yields no surface");
        if (byPort) CFRelease(byPort);
        IOSurfaceRef byId = IOSurfaceLookup(0);
        check(byId == NULL, "IOSurfaceLookup(0) yields no surface");
        if (byId) CFRelease(byId);
        return (byPort == NULL && byId == NULL) ? 0 : 1;
    }
}

// A fresh process that knows the REAL target surface id and carries the REAL valid export cookie, and opens the
// real selector-23 client, but never received the surface object. The kernel must refuse IMPORT because the id
// resolves to no surface under THIS task (NotFound): only the IOSurface right is missing. Unsupported (gate off) or
// IO_ERROR (I/O) is not that refusal, so neither makes the negative control pass. Success means authorization is
// broken and the run fails. The separate "holds the object, bad cookie" control lives in the consumer (StaleHandle).
int negative_live_child(uint32_t sid, uint64_t cookie) {
    @autoreleasepool {
        printf("selector-23 negative-control pid %d (real surface id %u, real cookie, no surface object)\n",
               (int)getpid(), sid);
        int capable = 0;
        phx_ss_client *c = phx_ss_open(&capable);
        if (!c || !capable) {
            check(false, "negative control could not negotiate SURFSHARE (gate off or older kext)");
            if (c) phx_ss_close(c);
            return 1;
        }
        uint32_t bo = 0, pitch = 0, status = 0;
        uint64_t length = 0;
        const int r = phx_ss_import(c, sid, 0, cookie, PHX_SS_C_PERM_READ, &bo, &pitch, &length, &status);
        const bool refused = refused_not_found(r, status);
        check(refused, "IMPORT of the real surface id without the surface object is refused NotFound");
        if (!refused)
            printf("         result=%d status=%u (want refused=%d status=%u NotFound; Unsupported=%u is gate-off, "
                   "IO_ERROR is I/O; result=%d Ok would mean unauthorized access succeeded)\n", r, status,
                   PHX_SS_C_REFUSED, kPhxStatusNotFound, kPhxStatusUnsupported, PHX_SS_C_OK);
        if (r == PHX_SS_C_OK && bo) phx_ss_release(c, bo);
        phx_ss_close(c);
        return refused ? 0 : 1;
    }
}

// ---- consumer plumbing -------------------------------------------------------------------------------------------
struct Consumer {
    pid_t pid = -1;
    int ctl = -1;    // parent writes generation signals
    int ack = -1;    // parent reads acknowledgements
    mach_port_t recv = MACH_PORT_NULL;
};

bool start_consumer(const char *self, uint64_t cookie, int live, Consumer *out,
                    const char *mode = "--consumer", int timeout_ms = kTimeoutMs) {
    int name_pipe[2] = {-1, -1}, ctl[2] = {-1, -1}, ack[2] = {-1, -1};
    if (pipe(name_pipe) != 0) return false;
    if (pipe(ctl) != 0) { close(name_pipe[0]); close(name_pipe[1]); return false; }
    if (pipe(ack) != 0) {
        close(name_pipe[0]); close(name_pipe[1]); close(ctl[0]); close(ctl[1]);
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(name_pipe[0]); close(name_pipe[1]);
        close(ctl[0]); close(ctl[1]);
        close(ack[0]); close(ack[1]);
        return false;
    }
    if (pid == 0) {
        close(name_pipe[0]); close(ctl[1]); close(ack[0]);
        char a[16], b[16], c[16], d[32], e[4];
        snprintf(a, sizeof(a), "%d", name_pipe[1]);
        snprintf(b, sizeof(b), "%d", ctl[0]);
        snprintf(c, sizeof(c), "%d", ack[1]);
        snprintf(d, sizeof(d), "%llu", (unsigned long long)cookie);
        snprintf(e, sizeof(e), "%d", live ? 1 : 0);
        char *args[] = {(char *)self, (char *)mode, a, b, c, d, e, NULL};
        execv(self, args);
        _exit(127);
    }
    close(name_pipe[1]); close(ctl[0]); close(ack[1]);
    // Bounded handshake: a child that dies or hangs before naming its Mach service must not block the parent.
    char service[128] = {};
    const bool named = read_all_timeout(name_pipe[0], service, sizeof(service), timeout_ms);
    close(name_pipe[0]);
    if (!named) {
        stop_own_child(pid);
        reap_forked(pid, timeout_ms, NULL);
        close(ctl[1]); close(ack[0]);
        return false;
    }
    mach_port_t recv = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, service, &recv) != KERN_SUCCESS) {
        stop_own_child(pid);
        reap_forked(pid, timeout_ms, NULL);
        close(ctl[1]); close(ack[0]);
        return false;
    }
    out->pid = pid;
    out->ctl = ctl[1];
    out->ack = ack[0];
    out->recv = recv;
    return true;
}

void stop_consumer(Consumer *c) {
    if (c->ctl >= 0) close(c->ctl);
    if (c->ack >= 0) close(c->ack);
    if (c->recv != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), c->recv);
    c->ctl = c->ack = -1;
    c->recv = MACH_PORT_NULL;
}

bool send_surface(Consumer *c, IOSurfaceRef s, uint64_t generation) {
    const mach_port_t sport = IOSurfaceCreateMachPort(s);
    if (sport == MACH_PORT_NULL) return false;
    SurfaceMsg msg = {};
    msg.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.header.msgh_remote_port = c->recv;
    msg.header.msgh_local_port = MACH_PORT_NULL;
    msg.header.msgh_size = sizeof(msg);
    msg.body.msgh_descriptor_count = 1;
    msg.surface_port.name = sport;
    msg.surface_port.disposition = MACH_MSG_TYPE_COPY_SEND;
    msg.surface_port.type = MACH_MSG_PORT_DESCRIPTOR;
    msg.generation = generation;
    msg.surfaceID = (uint32_t)IOSurfaceGetID(s);
    const kern_return_t kr = mach_msg(&msg.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0,
                                      MACH_PORT_NULL, kTimeoutMs, MACH_PORT_NULL);
    mach_port_deallocate(mach_task_self(), sport);
    return kr == KERN_SUCCESS;
}

// Bounded GPU completion: poll the command buffer's status against a monotonic deadline rather than calling the
// unbounded -waitUntilCompleted. A timeout is reported as a failure and never treated as completion.
bool gpu_clear(id<MTLCommandQueue> queue, id<MTLTexture> texture, const Pattern &p, char *why, size_t cap) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(p.r, p.g, p.b, p.a);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    [cb commit];
    const uint64_t deadline = now_ms() + (uint64_t)kTimeoutMs;
    while (cb.status != MTLCommandBufferStatusCompleted && cb.status != MTLCommandBufferStatusError) {
        if (now_ms() >= deadline) {
            snprintf(why, cap, "GPU completion timed out after %d ms (status %ld)", kTimeoutMs, (long)cb.status);
            return false;
        }
        usleep(1000);
    }
    if (cb.status != MTLCommandBufferStatusCompleted) {
        snprintf(why, cap, "command buffer status %ld", (long)cb.status);
        return false;
    }
    if (cb.error) {
        snprintf(why, cap, "%s", cb.error.localizedDescription.UTF8String);
        return false;
    }
    return true;
}

// Pure exit decision, so the offline guards can prove that a recorded failure (including a wire-NotFound refusal
// where StaleHandle was required) can never be reported as 20.
int exit_for(int failures, bool fenceEstablished) {
    if (failures) return 1;
    return fenceEstablished ? 0 : 20;
}

int summary_exit(bool fenceEstablished) {
    printf("phx_surface_accept: %d passed, %d failed, %d skipped\n", gPass, gFail, gSkip);
    return exit_for(gFail, fenceEstablished);
}

// ---- live workload ----------------------------------------------------------------------------------------------
int run_live(const char *self, uint32_t w, uint32_t h) {
    @autoreleasepool {
        printf("Phase 1 selector-23 acceptance workload (live GPU + real kernel calls)\n");
        uint32_t pitch = 0;
        size_t alloc = 0;
        IOSurfaceRef surf = make_surface(w, h, &pitch, &alloc);
        check(surf != NULL, "producer creates a real IOSurface with the target geometry");
        if (!surf) return summary_exit(false);
        check(IOSurfaceGetBytesPerElement(surf) == 4,
              "BGRA surface reports bytesPerElement=4, so a private-image fallback reads the real element size");
        const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
        printf("  producer pid %d surface id=%u %ux%u pitch=%u alloc=%zu sentinel=0x%08x\n",
               (int)getpid(), sid, w, h, pitch, alloc, kSentinel);

        // Producer-side selector-23. A missing capability is a hard FAIL: without a positive EXPORT/IMPORT there
        // is no authorization proof, so this can never be reported as exit 20.
        bool exported = false;
        uint64_t cookie = 0;
        uint32_t bo = 0;
        phx_ss_client *pc = phx_ss_open(nullptr);
        check(pc != nullptr, "selector-23 SURFSHARE capability negotiated (gate on, SURFSHARE kext)");
        if (!pc) {
            CFRelease(surf);
            return summary_exit(false);
        }

        // The visible rows end at pitch*h, but the selector window must be page aligned and inside the surface's
        // page-rounded descriptor. phx_surface_export_span() is the same rule NVMTLDriver uses for this surface, so
        // the probe cannot export a length the production pair would import differently. The pixel checks below
        // remain pitch/bounds aware and read only the visible rows, which the span must contain.
        const uint64_t visible = (uint64_t)pitch * h;
        uint64_t exportLen = 0;
        const int spanOk = phx_surface_export_span(visible, (uint64_t)alloc, (uint64_t)getpagesize(), &exportLen);
        check(spanOk == 0 && exportLen % (uint64_t)getpagesize() == 0 && exportLen >= visible,
              "EXPORT names the page-aligned allocation span and every visible row fits inside it");
        printf("  visible rows=%llu B  export span=%llu B  page=%d\n", (unsigned long long)visible,
               (unsigned long long)exportLen, getpagesize());
        if (spanOk != 0) {
            phx_ss_close(pc);
            CFRelease(surf);
            return summary_exit(false);
        }

        uint64_t ckNeg = 0;
        uint32_t boNeg = 0, stNeg = 0;
        const int rn = phx_ss_export(pc, sid, 0, kSsFmtBgra8, w + 1, h, pitch, 0,
                                     exportLen, PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE,
                                     &ckNeg, &boNeg, &stNeg);
        check(refused_bad_geometry(rn, stNeg),
              "EXPORT with mismatched geometry is refused BadArgument (not I/O/gate)");
        if (!refused_bad_geometry(rn, stNeg))
            printf("         result=%d status=%u (want refused=%d status=%u BadArgument; Unsupported=%u is "
                   "gate-off and IO_ERROR is I/O)\n", rn, stNeg, PHX_SS_C_REFUSED, kPhxStatusBadArgument,
                   kPhxStatusUnsupported);

        uint32_t status = 0;
        const int r = phx_ss_export(pc, sid, 0, kSsFmtBgra8, w, h, pitch, 0,
                                    exportLen, PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE,
                                    &cookie, &bo, &status);
        exported = (r == PHX_SS_C_OK && cookie != 0 && bo != 0 && status == 0);
        check(exported, "producer EXPORT binds the canonical backing");
        if (!exported) printf("         EXPORT result=%d status=%u cookie=%llu bo=%u\n", r, status,
                              (unsigned long long)cookie, bo);

        // Fork both helpers BEFORE initialising Metal: macOS is not fork-safe with a live GPU context. The
        // consumer is always told live=1 because the capability above is proven; if the EXPORT failed its REAL
        // import must fail visibly instead of being skipped.
        Consumer con;
        const bool started = start_consumer(self, cookie ? cookie : 1ull, 1, &con);
        check(started, "exec'd a second process that received no surface id or pointer");
        if (!started) {
            if (exported) phx_ss_release(pc, bo);
            phx_ss_close(pc);
            CFRelease(surf);
            return summary_exit(false);
        }
        printf("  consumer pid %d (independent process)\n", (int)con.pid);

        // No-right control #1: neither a port nor an id. The documented lookup API must yield nothing.
        pid_t ppid = fork();
        if (ppid == 0) {
            char *args[] = {(char *)self, (char *)"--negative", NULL};
            execv(self, args);
            _exit(127);
        }
        if (!is_started_child(ppid)) {
            check(false, "could not fork the no-port negative control");
        } else {
            int pst = 0;
            const bool preaped = reap_forked(ppid, kTimeoutMs, &pst);
            check(preaped && WIFEXITED(pst) && WEXITSTATUS(pst) == 0,
                  "a process with neither port nor id cannot name the surface");
        }

        // No-right control #2 (the authorization negative): the same REAL surface id and the REAL valid export
        // cookie, but NO surface object in the child's task. Only the IOSurface right is missing, so the kernel
        // must refuse IMPORT as NotFound. The separate "holds the object, bad cookie" control stays in the
        // consumer (StaleHandle). This control means something only when a valid cookie was really exported.
        if (exported) {
            char sidarg[16], ckarg[32];
            snprintf(sidarg, sizeof(sidarg), "%u", sid);
            snprintf(ckarg, sizeof(ckarg), "%llu", (unsigned long long)cookie);
            pid_t npid = fork();
            if (npid == 0) {
                char *args[] = {(char *)self, (char *)"--negative-live", sidarg, ckarg, NULL};
                execv(self, args);
                _exit(127);
            }
            if (!is_started_child(npid)) {
                check(false, "could not fork the no-right selector-23 control");
            } else {
                int nst = 0;
                const bool nreaped = reap_forked(npid, kTimeoutMs, &nst);
                check(nreaped && WIFEXITED(nst) && WEXITSTATUS(nst) == 0,
                      "the real surface id and real cookie without the surface object are refused IMPORT "
                      "(NotFound)");
            }
        } else {
            printf("  no-right selector-23 control not run: no valid export cookie\n");
        }

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        check(dev != nil, "Metal device present");
        id<MTLTexture> texture = nil;
        id<MTLCommandQueue> queue = nil;
        if (dev) {
            printf("  device: %s\n", dev.name ? dev.name.UTF8String : "(unnamed)");
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                  width:w height:h mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            texture = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            queue = [dev newCommandQueue];
        }
        check(texture != nil,
              "Metal texture created over the IOSurface plane 0 (texture creation only; not a zero-copy claim)");
        check(queue != nil, "Metal command queue");
        // The Metal API does not say whether the driver imported the IOSurface pages or fell back to a private
        // image with copies. In particular, a row pitch the DRM-linear path refuses (641x361) falls back to a
        // private texture; that path is a copy. This workload proves the GPU bytes and the selector-23
        // authorization, never that the texture path is zero-copy.
        printf("  texture path: Metal texture over plane 0; a driver private-image fallback is a copy and this leg "
               "does not claim zero-copy\n");

        // Generation 1: the GPU clears red, then the port is sent. If this generation does not complete within its
        // bound, the surface is withheld: no port is sent and the consumer (our own child) is killed and reaped.
        char why[200] = {};
        const bool g1 = texture && queue && gpu_clear(queue, texture, kPatterns[0], why, sizeof(why));
        check(g1, "GPU render/clear #1 completed (generation 1)");
        if (!g1) printf("         %s\n", why);

        bool g2 = false, a1ok = false, a2ok = false;
        if (handoff_allowed(g1)) {
            const bool sent = send_surface(&con, surf, 1);
            check(sent, "producer sends only the Mach port over mach_msg (no id/pointer as authority)");
            if (!sent) stop_own_child(con.pid);   // no handoff: do not leave the consumer waiting
            const int a1 = sent ? poll_byte(con.ack, kTimeoutMs) : -1;
            a1ok = (a1 == '1');
            check(a1ok, "consumer read generation 1 through its own reference");
            if (a1ok) {
                g2 = texture && queue && gpu_clear(queue, texture, kPatterns[1], why, sizeof(why));
                check(g2, "GPU render/clear #2 completed (generation 2)");
                if (g2) {
                    // A consumer that already died closes its end; EPIPE is ignored (SIGPIPE) and the reap below
                    // still runs.
                    write_gen(con.ctl, 2);
                    const int a2 = poll_byte(con.ack, kTimeoutMs);
                    a2ok = (a2 == '1');
                    check(a2ok, "consumer read generation 2 on the same object/backing");
                }
            }
        } else {
            printf("  first GPU generation failed; surface withheld (no handoff)\n");
            stop_own_child(con.pid);
        }
        write_gen(con.ctl, 0);
        int cst = 0;
        const bool creaped = reap_forked(con.pid, kTimeoutMs, &cst);
        if (handoff_allowed(g1)) {
            check(creaped && WIFEXITED(cst) && WEXITSTATUS(cst) == 0,
                  "consumer exited cleanly after its reads and selector-23 checks");
        }
        stop_consumer(&con);

        // The selector-23 fence leg: ARM must name a real N48N submit ticket on THIS connection. A Metal
        // command-buffer completion is not one, so this is reported as an explicit missing observation. The refusal
        // must be the ticket refusal (StaleHandle), never an I/O or gate-off error: only then is the missing
        // RADV ticket the sole gap and exit 20 legitimate.
        bool fence = false;
        if (exported) {
            uint32_t state = 0, ast = 0;
            uint64_t acked = 0;
            const int ra = phx_ss_arm_acked(pc, sid, 0, 0, &state, &ast, &acked);
            if (ra == PHX_SS_C_OK) {
                check(false, "selector-23 ARM accepted authorization this connection never submitted");
            } else if (refused_stale(ra, ast)) {
                skip("selector-23 ARM/READY/COMPOSITE: the kernel refused ARM StaleHandle because this "
                     "connection submitted no N48N ticket; a Metal completion is not a scheduler submit. "
                     "The production RADV winsys must record the submit on its own connection.");
            } else {
                check(false, "selector-23 ARM was refused by I/O or gate state, not by the missing N48N ticket");
                printf("         result=%d status=%u (want refused=%d status=%u StaleHandle; Unsupported=%u is "
                       "gate-off and IO_ERROR is I/O)\n", ra, ast, PHX_SS_C_REFUSED, kPhxStatusStaleHandle,
                       kPhxStatusUnsupported);
            }
            phx_ss_release(pc, bo);
        }
        phx_ss_close(pc);
        CFRelease(surf);
        printf("  fence established: %s\n", fence ? "yes" : "no (see the SKIP above)");
        return summary_exit(fence && g1 && g2 && a1ok && a2ok);
    }
}

// ---- offline self-check -------------------------------------------------------------------------------------------
int self_check_logic() {
    printf("self-check: pure logic\n");
    check(bgra8(1, 0, 0, 1) == kPatterns[0].rgba, "BGRA8 red constant matches the GPU clear colour");
    check(bgra8(0, 1, 0, 1) == kPatterns[1].rgba, "BGRA8 green constant matches the GPU clear colour");
    check(kPatterns[0].rgba != kPatterns[1].rgba, "the two generations are distinguishable");
    check(sizeof(SurfaceMsg) <= 4096, "the Mach message fits the 4 KiB receive buffer");

    const uint32_t w = 7, h = 5;
    const size_t pitch = 64;   // padded: 7*4 = 28, real pitch 64
    const uint32_t want = kPatterns[0].rgba;
    std::vector<uint8_t> buf(pitch * h, 0xA5);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) memcpy(buf.data() + y * pitch + x * 4, &want, 4);
    char why[200] = {};

    check(verify_rgba8(buf.data(), buf.size(), pitch, w, h, want, why, sizeof(why)),
          "verifier accepts a padded, pitch-aware buffer");

    std::vector<uint8_t> packed = buf;
    check(!verify_rgba8(packed.data(), packed.size(), (size_t)w * 4, w, h, want, why, sizeof(why)),
          "verifier rejects a caller that ignores the real pitch");

    std::vector<uint8_t> wrong = buf;
    const uint32_t bad = 0xDEADBEEFu;
    memcpy(wrong.data() + (h - 1) * pitch + (w - 1) * 4, &bad, 4);
    check(!verify_rgba8(wrong.data(), wrong.size(), pitch, w, h, want, why, sizeof(why)),
          "verifier rejects a single wrong pixel");

    std::vector<uint8_t> shortbuf(pitch * (h - 1), 0xA5);
    check(!verify_rgba8(shortbuf.data(), shortbuf.size(), pitch, w, h, want, why, sizeof(why)),
          "verifier rejects a buffer shorter than the visible extent");

    check(!verify_rgba8(buf.data(), buf.size(), (size_t)w * 4 - 1, w, h, want, why, sizeof(why)),
          "verifier rejects a pitch below one row of pixels");

    check(!verify_rgba8(buf.data(), buf.size(), pitch, w, h, kPatterns[1].rgba, why, sizeof(why)),
          "verifier rejects the wrong generation's pattern");

    // The negative controls must accept ONLY the kernel's authorization refusal, never I/O or gate-off.
    check(refused_not_found(PHX_SS_C_REFUSED, kPhxStatusNotFound),
          "negative control accepts the kernel NotFound refusal");
    check(!refused_not_found(PHX_SS_C_REFUSED, kPhxStatusUnsupported),
          "negative control rejects gate-off Unsupported as authorization");
    check(!refused_not_found(PHX_SS_C_IO_ERROR, kPhxStatusNotFound),
          "negative control rejects an I/O failure as authorization");
    check(refused_stale(PHX_SS_C_REFUSED, kPhxStatusStaleHandle),
          "foreign-cookie refusal accepts StaleHandle");
    check(!refused_stale(PHX_SS_C_REFUSED, kPhxStatusUnsupported),
          "foreign-cookie refusal rejects gate-off Unsupported");
    check(!refused_stale(PHX_SS_C_REFUSED, kPhxStatusNotFound),
          "StaleHandle refusal rejects wire NotFound (the raw phx::Status has no IOReturn alias)");
    check(exit_for(1, false) == 1,
          "a recorded StaleHandle mismatch (wire NotFound) exits 1, never 20");
    check(exit_for(0, false) == 20 && exit_for(0, true) == 0,
          "exit 20/0 remain reachable only with zero failed checks");
    check(refused_bad_geometry(PHX_SS_C_REFUSED, kPhxStatusBadArgument),
          "geometry-negative accepts BadArgument");
    check(!refused_bad_geometry(PHX_SS_C_IO_ERROR, kPhxStatusBadArgument),
          "geometry-negative rejects an I/O failure");

    // The export/import span is the page-aligned allocation, not the unaligned visible end. These are the exact
    // live geometries: 641x361 has pitch 2624 and alloc 947264 (not page aligned), 640x360 has 921600 (aligned).
    uint64_t span = 0;
    check(phx_surface_export_span(2624ull * 361ull, 947264ull, 4096, &span) == 0 && span == 950272ull,
          "export span: default 641x361 rounds the 947264 B allocation up to a 4 KiB page span (950272)");
    check(phx_surface_export_span(2560ull * 360ull, 921600ull, 4096, &span) == 0 && span == 921600ull,
          "export span: 640x360 stays the page-aligned 921600 B allocation");
    check(phx_surface_export_span(2624ull * 361ull, 947264ull, 16384, &span) == 0 && span == 950272ull &&
          span % 16384 == 0,
          "export span: a 16 KiB import alignment still yields a covering aligned span");
    check(phx_surface_export_span(4097ull, 4096ull, 4096, &span) != 0,
          "export span refuses visible rows that do not fit the aligned allocation");
    check(phx_surface_export_span(2560ull * 360ull, 0, 4096, &span) != 0,
          "export span refuses an empty allocation");
    check(phx_surface_export_span(2560ull * 360ull, 921600ull, 0, &span) != 0 &&
          phx_surface_export_span(2560ull * 360ull, 921600ull, 3000, &span) != 0,
          "export span refuses a zero or non-power-of-two alignment");
    check(phx_surface_export_span(UINT64_MAX, UINT64_MAX, 4096, &span) != 0,
          "export span refuses an alignment round-up that overflows");

    return gFail ? 1 : 0;
}

// A CPU-fixture run of the exact two-process protocol: real IOSurface, real Mach port, real exec, real pitch
// verification. It is NOT GPU acceptance and never opens PhxBringup; it catches plumbing bugs before hardware.
int self_check_plumbing(const char *self) {
    @autoreleasepool {
        printf("self-check: two-process plumbing (CPU fixture; no GPU, no driver)\n");
        const uint32_t w = 23, h = 9;   // deliberately narrow; 64-byte padded rows
        uint32_t pitch = 0;
        size_t alloc = 0;
        IOSurfaceRef surf = make_surface(w, h, &pitch, &alloc);
        check(surf != NULL, "plumbing: created a CPU fixture IOSurface");
        if (!surf) return 1;
        check(IOSurfaceGetBytesPerElement(surf) == 4,
              "plumbing: the BGRA fixture declares bytesPerElement=4, not the default 1");
        printf("  fixture surface id=%u %ux%u pitch=%u alloc=%zu\n", IOSurfaceGetID(surf), w, h, pitch, alloc);

        fill_surface_cpu(surf, kPatterns[0].rgba);
        char why[200] = {};
        check(verify_surface(surf, kPatterns[0].rgba, why, sizeof(why)),
              "plumbing: the fixture holds generation 1 before the handoff");

        pid_t npid = fork();
        if (npid == 0) {
            char *args[] = {(char *)self, (char *)"--negative", NULL};
            execv(self, args);
            _exit(127);
        }
        if (!is_started_child(npid)) {
            check(false, "plumbing: could not fork the no-port control");
        } else {
            int nst = 0;
            const bool nreaped = reap_forked(npid, kTimeoutMs, &nst);
            check(nreaped && WIFEXITED(nst) && WEXITSTATUS(nst) == 0,
                  "plumbing: a process without the port cannot name a surface");
        }

        Consumer con;
        const bool started = start_consumer(self, 0, 0, &con);
        check(started, "plumbing: exec'd the second process");
        if (!started) { CFRelease(surf); return 1; }

        check(send_surface(&con, surf, 1), "plumbing: sent the Mach port");
        const int a1 = poll_byte(con.ack, kTimeoutMs);
        check(a1 == '1', "plumbing: consumer read generation 1 through the port");

        if (a1 == '1') {
            fill_surface_cpu(surf, kPatterns[1].rgba);
            write_gen(con.ctl, 2);
            const int a2 = poll_byte(con.ack, kTimeoutMs);
            check(a2 == '1', "plumbing: consumer read generation 2 on the same object");
        }
        write_gen(con.ctl, 0);
        int cst = 0;
        const bool creaped = reap_forked(con.pid, kTimeoutMs, &cst);
        check(creaped && WIFEXITED(cst) && WEXITSTATUS(cst) == 0, "plumbing: consumer exited cleanly");
        stop_consumer(&con);
        CFRelease(surf);
        return gFail ? 1 : 0;
    }
}

// Targeted offline checks for the cleanup and bounded-handshake defects found in review. No real signal is sent to
// anything except children this test itself forked, and a failed-fork pid is never given to waitpid/kill.
int self_check_cleanup(const char *self) {
    printf("self-check: cleanup and bounded-handshake guards\n");

    // A failed fork (pid == -1) must never reach waitpid(-1) or kill(-1): waitpid(-1) returns -1 on ECHILD, which
    // would equal a -1 pid and look like success, and kill(-1, SIGKILL) would signal every process we can reach.
    check(!is_started_child(-1) && !is_started_child(0),
          "a non-positive pid is never treated as a started child");
    int st = 0;
    check(!reap_forked(-1, 100, &st) && !reap_forked(0, 100, &st),
          "a failed fork (pid < 0) is never waited on");
    check(!stop_own_child(-1) && !stop_own_child(0),
          "a failed fork (pid < 0) is never signalled");

    // wait_child times out on, kills and reaps ONLY the child it was given; another child is untouched.
    pid_t a = fork();
    if (a == 0) { sleep(30); _exit(0); }
    pid_t b = fork();
    if (b == 0) { sleep(30); _exit(0); }
    check(is_started_child(a) && is_started_child(b), "cleanup fixture: started two children");
    if (is_started_child(a) && is_started_child(b)) {
        int ast = 0;
        const bool atimed = wait_child(a, 200, &ast);
        check(!atimed && WIFSIGNALED(ast) && WTERMSIG(ast) == SIGKILL,
              "wait_child times out, kills and reaps only the child it was given");
        int bst = 0;
        check(waitpid(b, &bst, WNOHANG) == 0, "the other started child was not signalled or reaped");
        stop_own_child(b);
        int b2 = 0;
        check(wait_child(b, 2000, &b2), "the other started child is reaped by its own wait");
    } else {
        if (is_started_child(a)) { stop_own_child(a); reap_forked(a, 2000, NULL); }
        if (is_started_child(b)) { stop_own_child(b); reap_forked(b, 2000, NULL); }
    }

    // A silent Mach-name handshake must time out instead of blocking a bare read forever.
    int hp[2] = {-1, -1};
    if (pipe(hp) == 0) {
        char buf[4] = {};
        const uint64_t t0 = now_ms();
        const bool got = read_all_timeout(hp[0], buf, sizeof(buf), 150);
        const uint64_t dt = now_ms() - t0;
        check(!got && dt < 2000, "read_all_timeout bounds a silent Mach-name handshake");
        const bool echoed = write_all(hp[1], "abc", 3) && read_all_timeout(hp[0], buf, 3, 1000) &&
                            memcmp(buf, "abc", 3) == 0;
        check(echoed, "read_all_timeout still reads a complete handshake");
        close(hp[0]); close(hp[1]);
    } else {
        check(false, "cleanup fixture: handshake pipe");
    }

    // The real start_consumer path must give up on a child that never names its Mach service, not block in read().
    {
        const uint64_t t0 = now_ms();
        Consumer bad;
        const bool badStarted = start_consumer(self, 0, 0, &bad, "--no-hello", 300);
        const uint64_t dt = now_ms() - t0;
        check(!badStarted && dt < 5000,
              "start_consumer times out and reaps a child that never names its Mach service");
    }

    // If the consumer closes its end, the parent's write gets EPIPE (SIGPIPE ignored) and the child is still reaped.
    int target[2] = {-1, -1}, sync[2] = {-1, -1};
    if (pipe(target) == 0 && pipe(sync) == 0) {
        pid_t c = fork();
        if (c == 0) {
            close(target[0]);
            close(sync[0]);
            (void)!write(sync[1], "x", 1);
            _exit(0);
        }
        if (is_started_child(c)) {
            close(target[0]); close(sync[1]);
            char x = 0;
            const ssize_t got = read(sync[0], &x, 1);
            const bool wrote = write_all(target[1], "z", 1);
            int cst = 0;
            const bool reaped = reap_forked(c, kTimeoutMs, &cst);
            check(got == 1 && !wrote && reaped && WIFEXITED(cst) && WEXITSTATUS(cst) == 0,
                  "EPIPE on a closed pipe still allows the child to be reaped");
            close(target[1]); close(sync[0]);
        } else {
            check(false, "cleanup fixture: fork for the EPIPE case");
            close(target[0]); close(target[1]); close(sync[0]); close(sync[1]);
        }
    } else {
        check(false, "cleanup fixture: EPIPE pipes");
        if (target[0] >= 0) { close(target[0]); close(target[1]); }
        if (sync[0] >= 0) { close(sync[0]); close(sync[1]); }
    }

    // The first GPU frame gates the surface handoff (the live path withholds on failure).
    check(!handoff_allowed(false) && handoff_allowed(true),
          "a failed first GPU frame withholds the surface handoff");

    return gFail ? 1 : 0;
}

} // namespace

// ---- entry point ------------------------------------------------------------------------------------------------
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);   // keep the exec'd child's lines in order with the parent's
    // A consumer that closed its pipe must surface as EPIPE, not kill us; and every process (parent and every
    // exec'd helper) self-terminates if a synchronous Metal/IOKit call never returns.
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, on_overall_deadline);
    alarm(kOverallSec);
    const int kDefaultW = 641, kDefaultH = 361;   // odd sizes make a padded bytesPerRow more likely

    if (argc >= 2 && !strcmp(argv[1], "--consumer")) {
        if (argc != 7) return 2;
        return consumer_child(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
                              strtoull(argv[5], NULL, 10), atoi(argv[6]));
    }
    if (argc >= 2 && !strcmp(argv[1], "--negative")) return negative_child();
    // Test-only: never names a Mach service, so the parent's bounded handshake must give up and reap it.
    if (argc >= 2 && !strcmp(argv[1], "--no-hello")) { sleep(30); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "--negative-live")) {
        if (argc != 4) return 2;
        return negative_live_child((uint32_t)strtoul(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
    }

    if (argc >= 2 && !strcmp(argv[1], "--self-check")) {
        printf("phx_surface_accept self-check (offline)\n");
        int rc = self_check_logic();
        rc |= self_check_plumbing(argv[0]);
        rc |= self_check_cleanup(argv[0]);
        printf("phx_surface_accept self-check: %d passed, %d failed\n", gPass, gFail);
        return rc ? 1 : 0;
    }

    if (argc >= 2 && !strcmp(argv[1], "--live")) {
        uint32_t w = kDefaultW, h = kDefaultH;
        for (int i = 2; i < argc; ++i) {
            if (!strcmp(argv[i], "--surface") && i + 1 < argc) {
                unsigned a = 0, b = 0;
                if (sscanf(argv[++i], "%ux%u", &a, &b) == 2 && a && b && a <= 16384 && b <= 16384) {
                    w = a; h = b;
                } else {
                    fprintf(stderr, "bad --surface %s (want WxH)\n", argv[i]);
                    return 2;
                }
            } else {
                fprintf(stderr, "unknown argument %s\n", argv[i]);
                return 2;
            }
        }
        return run_live(argv[0], w, h);
    }

    fprintf(stderr,
            "usage:\n"
            "  %s --self-check                 offline logic + CPU-fixture two-process plumbing\n"
            "  %s --live [--surface WxH]       real GPU + real selector-23 (opt-in; gate must be on)\n"
            "exit codes: 0 fence established, 1 failure (incl. missing capability/positive call/timeout),\n"
            "            20 authorization+pixels proven and only the same-connection RADV ticket is missing,\n"
            "            3 overall deadline (%us) expired in a synchronous call\n",
            argv[0], argv[0], kOverallSec);
    return 2;
}
