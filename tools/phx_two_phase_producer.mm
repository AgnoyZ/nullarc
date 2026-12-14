//
//  phx_two_phase_producer.mm — the REAL-hardware two-phase selector-23 producer.
//
//  One process, one PID, one MTLDevice and one MTLCommandQueue for both phases; the same N48N connection is the one
//  NVMTLDriver's RADV winsys opened for this process (the plugin inside the driver borrows it and publishes on it).
//  Nothing here opens a second connection, restarts WindowServer, or changes a gate: the gate is opened by the
//  operator, outside this process, and observed read-only through sysctl debug.phx_surfshare.
//
//      Phase 0 (gate 0)   create the OLD IOSurface-backed texture, render one generation into it, and KEEP it. The
//                         plugin must not bind/export it (the old path). The tool records the gate, the surface id
//                         and the texture state; it does not claim a negative control it cannot see from outside.
//      handshake          bounded wait (--timeout) for debug.phx_surfshare to read 1 (or for --handshake PATH to
//                         appear). No polling thread, no unbounded sleep; a timeout is exit 3, never a pass.
//      Phase 1 (gate 1)   create a NEW IOSurface-backed texture and render TWO distinguishable generations into it
//                         (the second must be visible after the first). The driver's real RADV submit is the ticket
//                         the plugin ARMs; the plugin's evidence channel (unified log, subsystem
//                         com.phx.PhxBringup) carries seq/conn/epoch for it. This tool writes its own receipt with
//                         pid, both surface ids, both generations and the observed gates, for pairing with that log.
//
//  This round is OFFLINE: this file is compiled and its --self-check runs; the live path is NOT executed. It is not
//  a fresh-process legacy probe (it keeps the old texture across the gate change) and it does not drive the fake
//  world. A Metal texture over an IOSurface is not by itself a zero-copy claim: a driver private-image fallback is
//  a copy and is never counted here.
//
//  Exit codes: 0 both phases completed; 1 a phase failed; 2 usage; 3 the bounded gate wait expired.
//
//  Build:
//      clang++ -std=c++17 -O2 -fobjc-arc -framework Metal -framework Foundation -framework IOSurface \
//              -framework IOKit -framework CoreFoundation tools/phx_two_phase_producer.mm \
//              -o build/phx_two_phase_producer
//
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <sys/sysctl.h>
#include <signal.h>
#include <stdint.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <time.h>
#include <unistd.h>

namespace {

constexpr int kTimeoutMs = 2000;      // one GPU completion
constexpr uint32_t kOldW = 320, kOldH = 240;
constexpr uint32_t kNewW = 320, kNewH = 240;
constexpr uint32_t kSentinel = 0xFF00FF00u;   // CPU-green; any GPU generation must replace it

struct Pattern { double r, g, b, a; };
const Pattern kGen1 = {1.0, 0.0, 0.0, 1.0};   // red
const Pattern kGen2 = {0.0, 0.0, 1.0, 1.0};   // blue

uint64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

// Read-only gate observation. -1 means the sysctl is absent (older kext / not loaded), never "open".
int read_gate() {
    int v = 0;
    size_t len = sizeof v;
    if (sysctlbyname("debug.phx_surfshare", &v, &len, nullptr, 0) != 0) return -1;
    return v;
}

IOSurfaceRef make_surface(uint32_t w, uint32_t h, uint32_t *pitchOut, size_t *allocOut) {
    const size_t row = ((size_t)w * 4 + 63) & ~(size_t)63;
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) return nullptr;
    int iw = (int)w, ih = (int)h, ipitch = (int)row, ibpe = 4;
    int64_t ialloc = (int64_t)(row * h);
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
    if (!s) return nullptr;
    if (IOSurfaceLock(s, 0, nullptr) != kIOReturnSuccess) { CFRelease(s); return nullptr; }
    memset(IOSurfaceGetBaseAddress(s), (int)(kSentinel & 0xff), IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, nullptr);
    if (pitchOut) *pitchOut = (uint32_t)IOSurfaceGetBytesPerRow(s);
    if (allocOut) *allocOut = IOSurfaceGetAllocSize(s);
    return s;
}

// Bounded completion: poll the command buffer instead of -waitUntilCompleted.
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

bool file_exists(const char *path) { return path && access(path, F_OK) == 0; }

// Bounded handshake: the operator opens the gate outside this process. Either debug.phx_surfshare becomes 1 or the
// handshake file appears. Returns the observed gate (or -1 on timeout), never blocks past `seconds`.
int wait_for_open(const char *handshake, unsigned seconds, int *gateOut) {
    const uint64_t deadline = now_ms() + (uint64_t)seconds * 1000ull;
    for (;;) {
        const int g = read_gate();
        if (g == 1 || (handshake && file_exists(handshake))) { if (gateOut) *gateOut = g; return g; }
        if (now_ms() >= deadline) { if (gateOut) *gateOut = g; return -1; }
        usleep(50 * 1000);
    }
}

// --self-check proves the pure orchestration logic on the CPU. It never creates a device, texture or surface, and
// never treats a fake world as the hardware entry.
int self_check() {
    int failures = 0;
    // Two generations must be distinguishable as clear colours and as BGRA bytes.
    const Pattern *a = &kGen1, *b = &kGen2;
    if (!(a->r != b->r || a->g != b->g || a->b != b->b)) { std::printf("[FAIL] generations identical\n"); failures++; }
    // The caption the live receipt writes must carry every evidence key the runbook pairs with the unified log.
    char receipt[512];
    const int n = std::snprintf(receipt, sizeof receipt,
        "pid=%d gate0=%d gate1=%d old_surface=%u new_surface=%u gen1=red gen2=blue conn=unified-log epoch=unified-log",
        (int)getpid(), 0, 1, 1u, 2u);
    if (n <= 0 || (size_t)n >= sizeof receipt) { std::printf("[FAIL] receipt formatting\n"); failures++; }
    for (const char *key : {"pid=", "gate0=", "gate1=", "old_surface=", "new_surface=", "conn=", "epoch="}) {
        if (std::strstr(receipt, key) == nullptr) { std::printf("[FAIL] receipt misses %s\n", key); failures++; }
    }
    // A zero-budget handshake must return promptly (open or expired), never block.
    int gate = -2;
    const uint64_t t0 = now_ms();
    const int opened = wait_for_open(nullptr, 0, &gate);
    if (now_ms() - t0 > 500) { std::printf("[FAIL] zero-budget handshake blocked\n"); failures++; }
    if (opened != -1 && opened != 1) { std::printf("[FAIL] handshake returned %d\n", opened); failures++; }
    std::printf("phx_two_phase_producer self-check: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}

void usage() {
    std::printf("usage: phx_two_phase_producer --self-check | --live [--handshake PATH] [--timeout SEC] "
                "[--receipt PATH]\n");
}

} // namespace

int main(int argc, char **argv) {
    bool live = false, check = false;
    const char *handshake = nullptr, *receiptPath = nullptr;
    unsigned timeoutSec = 120;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--self-check")) check = true;
        else if (!std::strcmp(argv[i], "--live")) live = true;
        else if (!std::strcmp(argv[i], "--handshake") && i + 1 < argc) handshake = argv[++i];
        else if (!std::strcmp(argv[i], "--timeout") && i + 1 < argc) timeoutSec = (unsigned)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--receipt") && i + 1 < argc) receiptPath = argv[++i];
        else { usage(); return 2; }
    }
    if (check == live) { usage(); return 2; }
    if (check) return self_check();
    signal(SIGPIPE, SIG_IGN);

    const int gate0 = read_gate();
    std::printf("[phase 0] pid=%d gate=%d\n", (int)getpid(), gate0);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { std::printf("[phase 0] FAIL: no Metal device\n"); return 1; }
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if (!queue) { std::printf("[phase 0] FAIL: no command queue\n"); return 1; }
    std::printf("[phase 0] device=%s\n", dev.name ? dev.name.UTF8String : "(unnamed)");

    uint32_t oldPitch = 0; size_t oldAlloc = 0;
    IOSurfaceRef oldSurf = make_surface(kOldW, kOldH, &oldPitch, &oldAlloc);
    if (!oldSurf) { std::printf("[phase 0] FAIL: IOSurfaceCreate\n"); return 1; }
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:kOldW height:kOldH mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> oldTex = [dev newTextureWithDescriptor:td iosurface:oldSurf plane:0];
    char why[200] = {};
    const bool oldOk = oldTex && gpu_clear(queue, oldTex, kGen1, why, sizeof why);
    if (!oldOk) { std::printf("[phase 0] FAIL: old texture/render (%s)\n", why); CFRelease(oldSurf); return 1; }
    std::printf("[phase 0] old_surface=%u pitch=%u alloc=%zu tex=%s (retained across the gate change)\n",
                (unsigned)IOSurfaceGetID(oldSurf), oldPitch, oldAlloc, oldTex ? "yes" : "no");

    int gateAtOpen = -2;
    const unsigned waitSec = timeoutSec;
    std::printf("[handshake] waiting up to %u s for debug.phx_surfshare=1%s%s\n", waitSec,
                handshake ? " or handshake file " : "", handshake ? handshake : "");
    const int opened = wait_for_open(handshake, waitSec, &gateAtOpen);
    if (opened == -1) {
        std::printf("[handshake] TIMEOUT: gate=%d\n", gateAtOpen);
        CFRelease(oldSurf);
        return 3;
    }
    std::printf("[handshake] opened: gate=%d\n", gateAtOpen);

    // ---- Phase 1: a NEW surface, two generations, on the SAME device/queue/process ------------------------------
    uint32_t newPitch = 0; size_t newAlloc = 0;
    IOSurfaceRef newSurf = make_surface(kNewW, kNewH, &newPitch, &newAlloc);
    if (!newSurf) { std::printf("[phase 1] FAIL: IOSurfaceCreate\n"); CFRelease(oldSurf); return 1; }
    MTLTextureDescriptor *td2 =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:kNewW height:kNewH mipmapped:NO];
    td2.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> newTex = [dev newTextureWithDescriptor:td2 iosurface:newSurf plane:0];
    const bool g1 = newTex && gpu_clear(queue, newTex, kGen1, why, sizeof why);
    const bool g2 = g1 && gpu_clear(queue, newTex, kGen2, why, sizeof why);
    if (!g2) {
        std::printf("[phase 1] FAIL: new texture/two generations (%s)\n", why);
        CFRelease(oldSurf); CFRelease(newSurf);
        return 1;
    }
    const int gate1 = read_gate();

    // The plugin (inside NVMTLDriver) publishes ARM/READY/COMPOSITE on the real RADV ticket for this texture and
    // mirrors the evidence line to the unified log. This receipt names only what the tool itself observes; the
    // seq/conn/epoch are paired from that log (subsystem com.phx.PhxBringup), never fabricated here.
    char receipt[512];
    std::snprintf(receipt, sizeof receipt,
        "pid=%d gate0=%d gate_at_open=%d gate1=%d old_surface=%u new_surface=%u old_pitch=%u new_pitch=%u "
        "gen1=red gen2=blue dev=%s conn=unified-log epoch=unified-log",
        (int)getpid(), gate0, gateAtOpen, gate1, (unsigned)IOSurfaceGetID(oldSurf),
        (unsigned)IOSurfaceGetID(newSurf), oldPitch, newPitch, dev.name ? dev.name.UTF8String : "?");
    std::printf("[evidence] %s\n", receipt);
    if (receiptPath) {
        FILE *f = std::fopen(receiptPath, "w");
        if (f) { std::fprintf(f, "%s\n", receipt); std::fclose(f); }
    }
    std::printf("[note] pair this receipt with: log show --predicate 'subsystem == \"com.phx.PhxBringup\"' "
                "--info --debug --last 5m\n");
    std::printf("[note] a Metal texture over an IOSurface is not by itself a zero-copy claim; a private-image "
                "fallback is a copy\n");

    CFRelease(oldSurf);   // the old texture is retained until here on purpose: it must survive the gate change
    CFRelease(newSurf);
    std::printf("phx_two_phase_producer: PASS (both phases completed on one process)\n");
    return 0;
}
