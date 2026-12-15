/*
 * phx_boot_bringup.c -- selector 128: the in-kernel one-shot MES/KIQ bring-up (Item #77, B-35 / KI-05).
 *
 *   phx_boot_bringup layout    read-only: the geometry the kernel derived from the live registers + validity
 *   phx_boot_bringup boot [--sdma]
 *                              run the fixed sequence once this boot, adopt both queues (flags 0 or UNHALT_SDMA)
 *   phx_boot_bringup claim     mark the GPU driven and re-run matching so PhxAccel starts (once per boot)
 *   phx_boot_bringup status    read-only: latch state, phase, counters, phx-startup bits
 *
 * Root only. There is no address, offset, opcode, payload or geometry argument anywhere: the kernel takes exactly
 * two scalars (op, flags) and derives everything else itself. IOKit returns:
 *   kIOReturnNotPrivileged (0xe00002c1) -- not root
 *   kIOReturnBadArgument   (0xe00002c2) -- unknown op or flag bit (never masked)
 *   kIOReturnUnsupported   (0xe00002c7) -- the geometry is not the proven layout (nothing was written)
 *   kIOReturnBusy          (0xe00002d5) -- a bootstrap is running right now
 *   kIOReturnExclusiveAccess (0xe00002c9) -- this boot already ran it (success or failure); never a second program
 *
 * Exit codes: 0 ok, 1 usage, 74 a step failed, 77 not root.
 */
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UC_TYPE 0x4E34384Eu
#define SEL_HELLO 0
#define SEL_BOOT_BRINGUP 128          /* PHXN_SEL_BOOT_BRINGUP */

#define OP_LAYOUT 0u
#define OP_BOOT 1u
#define OP_CLAIM 2u
#define OP_STATUS 3u
#define F_UNHALT_SDMA 0x1u            /* PHXN_BOOT_F_UNHALT_SDMA */

#define KIOR_NOT_PRIVILEGED 0xE00002C1u
#define KIOR_BAD_ARGUMENT   0xE00002C2u
#define KIOR_EXCLUSIVE      0xE00002C9u
#define KIOR_UNSUPPORTED    0xE00002C7u
#define KIOR_BUSY           0xE00002D5u
#define EX_STEP_FAILED 74
#define EX_NOT_ROOT 77

static io_connect_t conn;

static int open_kext(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "PhxBringup service not found\n");
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), UC_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr) {
        fprintf(stderr, "IOServiceOpen: 0x%08x\n", (unsigned)kr);
        return -1;
    }
    uint64_t in[2] = {1, 1u << 8};   /* ABI 1, request the additive MINOR capabilities */
    uint64_t out[4] = {0, 0, 0, 0};
    uint32_t n = 4;
    kr = IOConnectCallScalarMethod(conn, SEL_HELLO, in, 2, out, &n);
    if (kr) {
        fprintf(stderr, "Hello: 0x%08x\n", (unsigned)kr);
        return -1;
    }
    if (out[1] != 36) fprintf(stderr, "warning: phx-build=%llu, selector 128 is a build-36 contract\n",
                              (unsigned long long)out[1]);
    return 0;
}

static int call(uint32_t op, uint32_t flags, uint64_t out[8])
{
    uint64_t in[2] = {op, flags};
    uint32_t n = 8;
    for (int i = 0; i < 8; i++) out[i] = 0;
    return (int)IOConnectCallScalarMethod(conn, SEL_BOOT_BRINGUP, in, 2, out, &n);
}

static int explain(int kr)
{
    switch ((uint32_t)kr) {
    case KIOR_NOT_PRIVILEGED: fprintf(stderr, "not root (kIOReturnNotPrivileged)\n"); return EX_NOT_ROOT;
    case KIOR_BAD_ARGUMENT:   fprintf(stderr, "unknown op or flag bit (kIOReturnBadArgument)\n"); break;
    case KIOR_UNSUPPORTED:    fprintf(stderr, "geometry refused, nothing written (kIOReturnUnsupported)\n"); break;
    case KIOR_BUSY:           fprintf(stderr, "a bootstrap is running (kIOReturnBusy)\n"); break;
    case KIOR_EXCLUSIVE:      fprintf(stderr, "already ran this boot, latched (kIOReturnExclusiveAccess)\n"); break;
    default:                  break;
    }
    fprintf(stderr, "selector 128 op failed: 0x%08x\n", (unsigned)kr);
    return EX_STEP_FAILED;
}

static void print_layout(const uint64_t v[8])
{
    printf("mc_base=0x%llx fb_phys=0x%llx fb_bytes=0x%llx aperture_bytes=0x%llx table_phys=0x%llx "
           "default_phys=0x%llx tmr_phys=0x%llx geometry_valid=%llu\n",
           (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
           (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5],
           (unsigned long long)v[6], (unsigned long long)v[7]);
}

static void print_status(const uint64_t v[8])
{
    static const char *kStates[] = {"never", "running", "succeeded", "failed"};
    unsigned state = v[0] <= 3 ? (unsigned)v[0] : 0;
    printf("state=%u(%s) phase=%llu reg_writes=%llu vram_writes=%llu doorbells=%llu startup=0x%llx "
           "mes_fence=%llu geometry_valid=%llu\n",
           state, kStates[state], (unsigned long long)v[1], (unsigned long long)v[2],
           (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5],
           (unsigned long long)v[6], (unsigned long long)v[7]);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s layout|boot [--sdma]|claim|status\n", argv[0]);
        return 1;
    }
    uint32_t flags = 0;
    const char *cmd = argv[1];
    if (strcmp(cmd, "layout") && strcmp(cmd, "status") && strcmp(cmd, "claim") && strcmp(cmd, "boot")) {
        fprintf(stderr, "usage: %s layout|boot [--sdma]|claim|status\n", argv[0]);
        return 1;
    }
    if (!strcmp(cmd, "boot")) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--sdma")) flags |= F_UNHALT_SDMA;
            else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
        }
    } else if (argc > 2) {
        fprintf(stderr, "%s takes no arguments\n", cmd);
        return 1;
    }
    if (open_kext()) return EX_STEP_FAILED;

    uint64_t out[8];
    int kr;
    if (!strcmp(cmd, "layout")) {
        kr = call(OP_LAYOUT, 0, out);
        if (kr) return explain(kr);
        print_layout(out);
    } else if (!strcmp(cmd, "status")) {
        kr = call(OP_STATUS, 0, out);
        if (kr) return explain(kr);
        print_status(out);
    } else if (!strcmp(cmd, "boot")) {
        kr = call(OP_BOOT, flags, out);
        if (kr) return explain(kr);
        print_status(out);
        printf("boot: ok\n");
    } else if (!strcmp(cmd, "claim")) {
        kr = call(OP_CLAIM, 0, out);
        if (kr) return explain(kr);
        printf("claim: ok\n");
    }
    IOServiceClose(conn);
    return 0;
}
