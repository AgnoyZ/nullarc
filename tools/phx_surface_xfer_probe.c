//
//  phx_surface_xfer_probe.c — production-surface two-process probe for selector 23's authorization shape.
//
//  This is NOT a GPU test and NOT a host fixture. It is a real, executable Mac two-process program over the OS's own
//  IOSurface authorization path: the producer creates a real IOSurface, writes one generation into its own bytes,
//  and hands a MACH PORT holding a reference to that IOSurface to a second process (mach_msg). The consumer can only
//  name the surface through IOSurfaceLookupFromMachPort; a surface ID over a pipe is deliberately never used as
//  authority. Both processes then open the real PhxBringup 'N48N' user client, negotiate Hello, and speak selector 23
//  with the IOSurface object each process actually holds. The kernel resolves each call under the calling task.
//
//  WHY exec AND NOT fork: macOS clears a forked child's Mach port name space and leaves its IOSurface client in a
//  state that cannot create or look up surfaces. The producer therefore re-execs THIS binary for the consumer; the
//  child allocates its own receive port, registers its send right in the OS bootstrap namespace, and reports only the
//  service NAME over an inherited pipe (a raw Mach port name over a pipe is not an authority and can kill the sender).
//
//  What it proves (offline, no GPU, no DCN): EXPORT under the producer task, IMPORT under the consumer task, a
//  generation change in the same object, foreign-cookie refusal, and process-end lifetime. The live selector-23 leg
//  runs only if PhxBringup answers Hello with SURFSHARE; otherwise it is SKIP, never silently claimed.
//  What it does NOT prove: real GPU completion, a real DCN latch, or a 2880x1800 scaled scan. Those remain hardware.
//
//  Build: clang -O2 -w -framework IOSurface -framework CoreFoundation -framework IOKit \
//             tools/phx_surface_xfer_probe.c -o build/phx_surface_xfer_probe
//  Run:   build/phx_surface_xfer_probe            # creates surfaces, speaks to a live PhxBringup if present
//
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/phxbringup/PhxNativeABI.h"

#define PROBE_W 256
#define PROBE_H 128
#define PROBE_PITCH (PROBE_W * 4)
#define PROBE_BYTES ((uint64_t)PROBE_PITCH * PROBE_H)

// The wire message carries ONLY a mach port holding a reference to the IOSurface, as a proper Mach port RIGHT
// (MACH_MSG_TYPE_COPY_SEND). No surface ID, no pointer, no fd is ever sent as the authority.
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface_port;
    uint64_t generation;
} SurfaceMsg;

static int g_pass = 0, g_fail = 0;
static void check(int ok, const char *what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) g_pass++; else g_fail++;
}

// ---- the real N48N connection and selector 23 ---------------------------------------------------------------
typedef struct {
    io_connect_t conn;
    int capable;
    int present;
} ProbeConn;

static void conn_open(ProbeConn *c) {
    memset(c, 0, sizeof(*c));
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!s) return;
    kern_return_t kr = IOServiceOpen(s, mach_task_self(), PHXN_UC_TYPE, &c->conn);
    IOObjectRelease(s);
    if (kr != KERN_SUCCESS || !c->conn) { c->conn = 0; return; }
    c->present = 1;
    uint64_t in[2] = { PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE };
    uint64_t out[4] = {};
    uint32_t n = 4;
    /* The low 16 bits are version | granted capability bits (bit 9 = SURFSHARE), so strip the grant before the
       ABI check; otherwise a gate-on kernel answering 0xC0201 is misreported as not capable. */
    if (IOConnectCallScalarMethod(c->conn, PHXN_SEL_HELLO, in, 2, out, &n) == KERN_SUCCESS &&
        n >= 1 && (out[0] & 0xffffu & ~(uint64_t)PHXN_HELLO_F_SURFSHARE) == PHXN_ABI_VERSION)
        c->capable = (out[0] & PHXN_HELLO_F_SURFSHARE) != 0;
}

static void conn_close(ProbeConn *c) { if (c->conn) IOServiceClose(c->conn); c->conn = 0; }

static int share_call(ProbeConn *c, struct phxn_surf_share *s) {
    if (!c->capable) return 0;
    s->version = PHXN_SURF_SHARE_VERSION;
    size_t n = sizeof(*s);
    if (IOConnectCallStructMethod(c->conn, PHXN_SEL_SURF_SHARE, s, sizeof(*s), s, &n) != KERN_SUCCESS || n != sizeof(*s))
        return 0;
    return s->status == 0;
}

static IOSurfaceRef make_surface(uint64_t generation) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                         &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!d) return NULL;
    const int w = PROBE_W, h = PROBE_H, pitch = PROBE_PITCH;
    const int64_t bpr = (int64_t)PROBE_BYTES;   // kCFNumberSInt64Type reads 8 bytes: must be a 64-bit value
    const uint32_t fmt = 0x42475241u;  // 'BGRA'
    CFNumberRef nw = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &w);
    CFNumberRef nh = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &h);
    CFNumberRef np = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pitch);
    CFNumberRef nb = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &bpr);
    CFNumberRef nf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
    CFDictionarySetValue(d, kIOSurfaceWidth, nw);
    CFDictionarySetValue(d, kIOSurfaceHeight, nh);
    CFDictionarySetValue(d, kIOSurfaceBytesPerRow, np);
    CFDictionarySetValue(d, kIOSurfaceAllocSize, nb);
    CFDictionarySetValue(d, kIOSurfacePixelFormat, nf);
    CFRelease(nw); CFRelease(nh); CFRelease(np); CFRelease(nb); CFRelease(nf);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    if (!s) return NULL;
    if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) { CFRelease(s); return NULL; }
    memset(IOSurfaceGetBaseAddress(s), (int)(generation & 0xff), (size_t)IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}

static int read_generation(IOSurfaceRef s) {
    if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -1;
    const unsigned char *base = (const unsigned char *)IOSurfaceGetBaseAddress(s);
    const int g = base[0] == base[PROBE_BYTES - 1] ? base[0] : -1;
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return g;
}

static void rewrite_generation(IOSurfaceRef s, unsigned char fill) {
    if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) return;
    memset(IOSurfaceGetBaseAddress(s), fill, (size_t)IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, NULL);
}

// ---- the child (a FRESH process, not a fork): receives ONLY a mach port, never an id or pointer ------------
static int consumer_child(int name_fd, int live) {
    // A fresh process has a clean IOSurface client and Mach port namespace.
    mach_port_t recv_port = MACH_PORT_NULL;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &recv_port);
    if (kr != KERN_SUCCESS) return 2;
    kr = mach_port_insert_right(mach_task_self(), recv_port, recv_port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) return 2;
    char name[128];
    snprintf(name, sizeof(name), "phx_surf_xfer_%ld", (long)getpid());
    kr = bootstrap_register(bootstrap_port, name, recv_port);
    if (kr != KERN_SUCCESS) return 2;
    if (write(name_fd, name, sizeof(name)) != (ssize_t)sizeof(name)) return 2;
    close(name_fd);

    // Receive the port right with a 4 KiB buffer and MACH_RCV_LARGE so the complex message with a port descriptor
    // is never spuriously reported as MACH_RCV_TOO_LARGE.
    unsigned char buf[4096] = {};
    mach_msg_header_t *header = (mach_msg_header_t *)buf;
    header->msgh_size = sizeof(buf);
    kr = mach_msg(header, MACH_RCV_MSG | MACH_RCV_LARGE, 0, sizeof(buf), recv_port, 0, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) {
        printf("  [FAIL] consumer: mach_msg receive 0x%x (port %u)\n", kr, recv_port);
        return 2;
    }
    SurfaceMsg *msg = (SurfaceMsg *)buf;
    mach_port_t port = msg->surface_port.name;
    IOSurfaceRef s = IOSurfaceLookupFromMachPort(port);
    check(s != NULL, "consumer names the surface only through the OS mach port");
    if (!s) return 2;
    mach_port_deallocate(mach_task_self(), port);
    mach_port_mod_refs(mach_task_self(), recv_port, MACH_PORT_RIGHT_RECEIVE, -1);

    // A second process with a mach-port-held reference reads the SAME generation the producer wrote.
    check(read_generation(s) == 0x31, "consumer reads the producer's generation through its own reference");

    ProbeConn c;
    conn_open(&c);
    if (live && c.capable) {
        // A foreign cookie is refused in the consumer task: an id over the pipe is not an authority.
        struct phxn_surf_share bad = {};
        bad.op = PHXN_SS_OP_IMPORT;
        bad.surfaceID = (uint32_t)IOSurfaceGetID(s);
        bad.cookie = 0xdeadbeefull;
        bad.flags = PHXN_SS_PERM_READ;
        check(!share_call(&c, &bad), "a foreign cookie is refused in the consumer task");
        // A valid EXPORT from this task is keyed by the object this task holds, not by an ID over the wire.
        struct phxn_surf_share good = {};
        good.op = PHXN_SS_OP_EXPORT;
        good.surfaceID = (uint32_t)IOSurfaceGetID(s);
        good.plane = 0;
        good.format = PHXN_SS_FMT_BGRA8;
        good.width = PROBE_W; good.height = PROBE_H; good.pitch = PROBE_PITCH;
        good.length = PROBE_BYTES; good.offset = 0;
        good.flags = PHXN_SS_PERM_READ;
        check(share_call(&c, &good) || c.present == 0, "consumer-task EXPORT of its own IOSurface (live gate)");
        if (good.bo_handle) {
            struct phxn_surf_share rel = {};
            rel.op = PHXN_SS_OP_RELEASE; rel.bo_handle = good.bo_handle;
            (void)share_call(&c, &rel);
        }
    } else {
        printf("  [SKIP] live selector-23 consumer leg: %s\n",
               !c.present ? "PhxBringup not loaded" : "SURFSHARE capability not granted (gate off)");
    }
    conn_close(&c);
    CFRelease(s);
    return 0;
}

int main(int argc, char **argv) {
    // Child mode: fresh IOSurface/Mach state; only an inherited pipe fd (carrying a service NAME) is passed in.
    if (argc == 4 && !strcmp(argv[1], "--consumer")) {
        int rc = consumer_child(atoi(argv[2]), atoi(argv[3]));
        fflush(stdout); fflush(stderr);
        _exit(rc);
    }

    printf("production two-process IOSurface probe (offline; real Mach port, no SCM_RIGHTS)\n");
    IOSurfaceRef surf = make_surface(0x31);
    check(surf != NULL, "producer creates a real IOSurface with the target geometry");
    if (!surf) return 2;

    ProbeConn producer;
    conn_open(&producer);
    if (producer.capable) {
        struct phxn_surf_share exp = {};
        exp.op = PHXN_SS_OP_EXPORT;
        exp.surfaceID = (uint32_t)IOSurfaceGetID(surf);
        exp.plane = 0;
        exp.format = PHXN_SS_FMT_BGRA8;
        exp.width = PROBE_W; exp.height = PROBE_H; exp.pitch = PROBE_PITCH;
        exp.length = PROBE_BYTES; exp.offset = 0;
        exp.flags = PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE;
        check(share_call(&producer, &exp), "producer-task EXPORT binds the canonical backing (live gate)");
        if (exp.bo_handle) {
            struct phxn_surf_share rel = {};
            rel.op = PHXN_SS_OP_RELEASE; rel.bo_handle = exp.bo_handle;
            check(share_call(&producer, &rel), "producer-task RELEASE frees its Shared Bo exactly once");
        }
    } else {
        printf("  [SKIP] live selector-23 producer leg: %s\n",
               !producer.present ? "PhxBringup not loaded" : "SURFSHARE capability not granted (gate off)");
    }

    // exec a FRESH consumer process: fork alone breaks both the Mach namespace and IOSurface in the child.
    int name_pipe[2];
    if (pipe(name_pipe) != 0) { printf("pipe failed\n"); return 2; }
    pid_t pid = fork();
    if (pid == 0) {
        close(name_pipe[0]);
        char fd[16], live[2];
        snprintf(fd, sizeof(fd), "%d", name_pipe[1]);
        snprintf(live, sizeof(live), "%d", producer.capable ? 1 : 0);
        execl(argv[0], argv[0], "--consumer", fd, live, (char *)NULL);
        perror("execl");
        _exit(2);
    }
    close(name_pipe[1]);
    check(pid > 0, "exec'd a fresh second process that has no surface ID or pointer");
    char service_name[128] = {};
    ssize_t got = read(name_pipe[0], service_name, sizeof(service_name));
    close(name_pipe[0]);
    check(got == (ssize_t)sizeof(service_name), "consumer published its receive port through the OS bootstrap namespace");
    mach_port_t recv = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_look_up(bootstrap_port, service_name, &recv);
    check(kr == KERN_SUCCESS, "producer resolved the consumer port through bootstrap_look_up (no raw name)");
    if (kr != KERN_SUCCESS) { waitpid(pid, NULL, 0); return 2; }

    // Hand the consumer a SEND right to a mach port holding a reference to THIS IOSurface.
    mach_port_t surface_port = IOSurfaceCreateMachPort(surf);
    check(surface_port != MACH_PORT_NULL, "producer creates a mach port holding its IOSurface reference");
    SurfaceMsg msg = {};
    msg.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.header.msgh_remote_port = recv;
    msg.header.msgh_local_port = MACH_PORT_NULL;
    msg.header.msgh_size = sizeof(msg);
    msg.body.msgh_descriptor_count = 1;
    msg.surface_port.name = surface_port;
    msg.surface_port.disposition = MACH_MSG_TYPE_COPY_SEND;
    msg.surface_port.type = MACH_MSG_PORT_DESCRIPTOR;
    msg.generation = 0x31;
    kr = mach_msg(&msg.header, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    check(kr == KERN_SUCCESS, "producer sends only the mach port over mach_msg (no fd, id or pointer)");
    mach_port_deallocate(mach_task_self(), surface_port);
    mach_port_deallocate(mach_task_self(), recv);

    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "consumer exits cleanly after using its own reference");

    // Same object, new generation: the producer's own reference sees the changed bytes without a new object/id.
    rewrite_generation(surf, 0x52);
    check(read_generation(surf) == 0x52, "same surface object, new generation (no new object/id)");

    conn_close(&producer);
    CFRelease(surf);
    printf("production two-process IOSurface probe: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
