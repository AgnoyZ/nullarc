/*
 * phx_boot_bringup.c -- selector 128: the in-kernel one-shot MES/KIQ bring-up (Item #77, B-35 / KI-05).
 *
 *   phx_boot_bringup layout    read-only: the geometry the kernel derived from the live registers + validity
 *   phx_boot_bringup boot [--sdma]
 *                              run the fixed sequence once this boot, adopt both queues (flags 0 or UNHALT_SDMA)
 *   phx_boot_bringup claim     mark the GPU driven and re-run matching so PhxAccel starts (once per boot)
 *   phx_boot_bringup status    read-only: latch state, phase, counters, phx-startup bits
 *
 *   phx_boot_bringup stage-fw --fw-dir DIR
 *                              selector 129: validate + stage the fixed linux-firmware files through the bounded
 *                              in-kernel PSP firmware state machine (TOC, PRELUDE, 17 entries, FINALIZE)
 *   phx_boot_bringup fw-status read-only: selector 129 phase, mask, geometry validity, last step/error
 *
 * Selector 128 takes exactly two scalars (op, flags); selector 129 takes three (op, arg0, arg1) plus at most
 * 4 KiB of structure input for STAGE_CHUNK. There is no address, offset, opcode, payload or geometry argument
 * anywhere: the kernel takes fixed values and derives everything else itself. IOKit returns:
 *   kIOReturnNotPrivileged (0xe00002c1) -- not root
 *   kIOReturnBadArgument   (0xe00002c2) -- unknown op or flag bit (never masked)
 *   kIOReturnUnsupported   (0xe00002c7) -- the geometry is not the proven layout (nothing was written)
 *   kIOReturnBusy          (0xe00002d5) -- a bootstrap is running right now
 *   kIOReturnExclusiveAccess (0xe00002c9) -- this boot already ran it (success or failure); never a second program
 *
 * Exit codes: 0 ok, 1 usage, 74 a step failed, 75 firmware file/directory rejected, 77 not root.
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define UC_TYPE 0x4E34384Eu
#define SEL_HELLO 0
#define SEL_BOOT_BRINGUP 128          /* PHXN_SEL_BOOT_BRINGUP */

#define OP_LAYOUT 0u
#define OP_BOOT 1u
#define OP_CLAIM 2u
#define OP_STATUS 3u
#define F_UNHALT_SDMA 0x1u            /* PHXN_BOOT_F_UNHALT_SDMA */

#define SEL_BOOT_FW_STAGE 129         /* PHXN_SEL_BOOT_FW_STAGE */
#define FW_OP_STAGE_CHUNK 1u          /* PHXN_FWSTAGE_OP_STAGE_CHUNK */
#define FW_OP_PRELUDE     2u          /* PHXN_FWSTAGE_OP_PRELUDE */
#define FW_OP_LOAD_ENTRY  3u          /* PHXN_FWSTAGE_OP_LOAD_ENTRY */
#define FW_OP_FINALIZE    4u          /* PHXN_FWSTAGE_OP_FINALIZE */
#define FW_OP_STATUS      5u          /* PHXN_FWSTAGE_OP_STATUS */
#define FW_CHUNK_MAX      4096u       /* PHXN_FWSTAGE_CHUNK_MAX */
#define FW_TOC_BYTES      2304u       /* PHXN_FWSTAGE_TOC_BYTES */
#define FW_TOC_FILE_OFF   256u
#define FW_ENTRY_COUNT    17u         /* PHXN_FWSTAGE_ENTRY_COUNT */

#define KIOR_NOT_PRIVILEGED 0xE00002C1u
#define KIOR_BAD_ARGUMENT   0xE00002C2u
#define KIOR_EXCLUSIVE      0xE00002C9u
#define KIOR_UNSUPPORTED    0xE00002C7u
#define KIOR_BUSY           0xE00002D5u
#define EX_STEP_FAILED 74
#define EX_FW_REJECTED 75
#define EX_NOT_ROOT 77

/* The fixed linux-firmware set. Sizes are the exact final offsets (last entry end / TOC end) so a truncated or
 * padded file is rejected before any selector call. */
enum { FF_TOC = 0, FF_PFP, FF_ME, FF_MEC, FF_SDMA, FF_MES2, FF_MES1, FF_IMU, FF_RLC, FF_COUNT };
static const struct { const char *file; uint32_t size; } kFwFiles[FF_COUNT] = {
    {"psp_13_0_4_toc.bin", 2560u},
    {"gc_11_0_1_pfp.bin", 263424u},
    {"gc_11_0_1_me.bin", 263424u},
    {"gc_11_0_1_mec.bin", 268160u},   /* 256 hdr + 267008 loaded slice + 896 trailing metadata */
    {"sdma_6_0_1.bin", 34560u},
    {"gc_11_0_1_mes_2.bin", 266976u},
    {"gc_11_0_1_mes1.bin", 235600u},
    {"gc_11_0_1_imu.bin", 132352u},
    {"gc_11_0_1_rlc.bin", 157040u},
};
/* Byte-for-byte the 17 `L` lines of tools/phxctl/bringup5.sh, in the same order. */
static const struct { uint32_t file; uint32_t fileOffset; uint32_t fwType; uint32_t bufOffset; uint32_t size; }
    kFwEntries[FW_ENTRY_COUNT] = {
    {FF_PFP,  256u,   2u,  0x000000u, 263168u},
    {FF_ME,   256u,   1u,  0x100000u, 263168u},
    {FF_MEC,  256u,   4u,  0x200000u, 267008u},
    {FF_SDMA, 256u,   71u, 0x380000u, 17408u},
    {FF_SDMA, 17664u, 72u, 0x3C0000u, 16896u},
    {FF_MES2, 256u,   33u, 0x400000u, 135648u},
    {FF_MES2, 135904u, 34u, 0x440000u, 131072u},
    {FF_MES1, 256u,   81u, 0x480000u, 104272u},
    {FF_MES1, 104528u, 82u, 0x4C0000u, 131072u},
    {FF_IMU,  256u,   68u, 0x500000u, 66048u},
    {FF_IMU,  66304u, 69u, 0x600000u, 66048u},
    {FF_RLC,  25344u, 20u, 0x700000u, 2560u},
    {FF_RLC,  27904u, 21u, 0x720000u, 21104u},
    {FF_RLC,  49008u, 26u, 0x800000u, 66048u},
    {FF_RLC,  115056u, 48u, 0x840000u, 33280u},
    {FF_RLC,  148336u, 25u, 0x880000u, 8704u},
    {FF_RLC,  256u,   8u,  0x300000u, 25088u},
};

static io_connect_t conn;
static uint64_t hello_abi, hello_build;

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
    hello_abi = out[0];
    hello_build = out[1];
    if (out[1] != 36) fprintf(stderr, "warning: phx-build=%llu, selectors 128/129 are a build-36 contract\n",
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

static int explain_sel(int sel, int kr)
{
    switch ((uint32_t)kr) {
    case KIOR_NOT_PRIVILEGED: fprintf(stderr, "not root (kIOReturnNotPrivileged)\n"); return EX_NOT_ROOT;
    case KIOR_BAD_ARGUMENT:   fprintf(stderr, "unknown op or bad shape (kIOReturnBadArgument)\n"); break;
    case KIOR_UNSUPPORTED:    fprintf(stderr, "geometry refused, nothing written (kIOReturnUnsupported)\n"); break;
    case KIOR_BUSY:           fprintf(stderr, "a bootstrap is running, or phase refused (kIOReturnBusy)\n"); break;
    case KIOR_EXCLUSIVE:      fprintf(stderr, "already ran or loaded this boot, latched (kIOReturnExclusiveAccess)\n"); break;
    default:                  break;
    }
    fprintf(stderr, "selector %d op failed: 0x%08x\n", sel, (unsigned)kr);
    return EX_STEP_FAILED;
}

static int explain(int kr) { return explain_sel(SEL_BOOT_BRINGUP, kr); }

static void print_layout(const uint64_t v[8])
{
    printf("mc_base=0x%llx fb_phys=0x%llx fb_bytes=0x%llx aperture_bytes=0x%llx table_phys=0x%llx "
           "default_phys=0x%llx tmr_phys=0x%llx geometry_valid=%llu hello_abi=0x%x hello_build=%llu\n",
           (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
           (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5],
           (unsigned long long)v[6], (unsigned long long)v[7], (unsigned)hello_abi,
           (unsigned long long)hello_build);
}

static void print_fw_status(const uint64_t v[8])
{
    static const char *kPhases[] = {"idle", "busy", "tmr_ready", "done", "failed"};
    unsigned phase = v[0] <= 4 ? (unsigned)v[0] : 4;
    const char *pn = v[0] <= 4 ? kPhases[phase] : "unknown";
    printf("phase=%llu(%s) loaded_mask=0x%05llx loaded_entries=%llu geometry_valid=%llu toc_staged=%llu "
           "last_step=%llu last_error=%llu\n",
           (unsigned long long)v[0], pn, (unsigned long long)v[1], (unsigned long long)v[6],
           (unsigned long long)v[2], (unsigned long long)v[5], (unsigned long long)v[3],
           (unsigned long long)v[4]);
}

/* selector 129 call: scalar input is always exactly (op, arg0, arg1); bytes is non-NULL only for STAGE_CHUNK. */
static int fw_call(uint32_t op, uint32_t arg0, uint32_t arg1, const void *bytes, size_t len, uint64_t out[8])
{
    uint64_t in[3] = {op, arg0, arg1};
    uint32_t n = 8;
    for (int i = 0; i < 8; i++) out[i] = 0;
    return (int)IOConnectCallMethod(conn, SEL_BOOT_FW_STAGE, in, 3, bytes, len, out, &n, NULL, NULL);
}

/* Read and validate every fixed file from DIR before any I/O. Each open is O_NOFOLLOW + S_ISREG + exact size. */
static int fw_load_all(const char *dir, uint8_t *data[FF_COUNT])
{
    for (int i = 0; i < FF_COUNT; i++) data[i] = NULL;
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) {
        fprintf(stderr, "fw-dir %s rejected: %s\n", dir, strerror(errno));
        return -1;
    }
    for (int i = 0; i < FF_COUNT; i++) {
        int fd = openat(dfd, kFwFiles[i].file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "firmware %s rejected: %s\n", kFwFiles[i].file, strerror(errno));
            close(dfd);
            return -1;
        }
        struct stat st;
        if (fstat(fd, &st) != 0) {
            fprintf(stderr, "firmware %s fstat failed: %s\n", kFwFiles[i].file, strerror(errno));
            close(fd); close(dfd);
            return -1;
        }
        if (!S_ISREG(st.st_mode)) {
            fprintf(stderr, "firmware %s rejected: not a regular file (symlink or special file)\n", kFwFiles[i].file);
            close(fd); close(dfd);
            return -1;
        }
        if (st.st_size < 0 || (uint64_t)st.st_size != kFwFiles[i].size) {
            fprintf(stderr, "firmware %s rejected: size %lld, expected %u\n", kFwFiles[i].file,
                    (long long)st.st_size, kFwFiles[i].size);
            close(fd); close(dfd);
            return -1;
        }
        uint8_t *buf = (uint8_t *)malloc(kFwFiles[i].size);
        if (!buf) {
            fprintf(stderr, "firmware %s: out of memory\n", kFwFiles[i].file);
            close(fd); close(dfd);
            return -1;
        }
        size_t got = 0;
        while (got < kFwFiles[i].size) {
            ssize_t r = read(fd, buf + got, kFwFiles[i].size - got);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) {
                fprintf(stderr, "firmware %s rejected: short read (%zu/%u)\n", kFwFiles[i].file, got,
                        kFwFiles[i].size);
                free(buf); close(fd); close(dfd);
                return -1;
            }
            got += (size_t)r;
        }
        close(fd);
        data[i] = buf;
    }
    close(dfd);
    return 0;
}

static int fw_stage_region(uint32_t slot, const uint8_t *src, uint32_t len, uint64_t out[8])
{
    uint32_t off = 0;
    while (off < len) {
        uint32_t n = len - off;
        if (n > FW_CHUNK_MAX) n = FW_CHUNK_MAX;
        int kr = fw_call(FW_OP_STAGE_CHUNK, slot, off, src + off, n, out);
        if (kr) return explain_sel(SEL_BOOT_FW_STAGE, kr);
        off += n;
    }
    return 0;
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
        fprintf(stderr, "usage: %s layout|boot [--sdma]|claim|status|stage-fw --fw-dir DIR|fw-status\n", argv[0]);
        return 1;
    }
    uint32_t flags = 0;
    const char *cmd = argv[1];
    const char *fw_dir = NULL;
    int known = !strcmp(cmd, "layout") || !strcmp(cmd, "status") || !strcmp(cmd, "claim") ||
                !strcmp(cmd, "boot") || !strcmp(cmd, "stage-fw") || !strcmp(cmd, "fw-status");
    if (!known) {
        fprintf(stderr, "usage: %s layout|boot [--sdma]|claim|status|stage-fw --fw-dir DIR|fw-status\n", argv[0]);
        return 1;
    }
    if (!strcmp(cmd, "boot")) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--sdma")) flags |= F_UNHALT_SDMA;
            else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
        }
    } else if (!strcmp(cmd, "stage-fw")) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--fw-dir") && i + 1 < argc && !fw_dir) fw_dir = argv[++i];
            else { fprintf(stderr, "usage: %s stage-fw --fw-dir DIR\n", argv[0]); return 1; }
        }
        if (!fw_dir || !*fw_dir) {
            fprintf(stderr, "usage: %s stage-fw --fw-dir DIR\n", argv[0]);
            return 1;
        }
    } else if (argc > 2) {
        fprintf(stderr, "%s takes no arguments\n", cmd);
        return 1;
    }

    uint8_t *fw[FF_COUNT];
    for (int i = 0; i < FF_COUNT; i++) fw[i] = NULL;
    if (!strcmp(cmd, "stage-fw")) {
        if (fw_load_all(fw_dir, fw)) return EX_FW_REJECTED;   /* validate files before any I/O */
    }
    if (open_kext()) {
        for (int i = 0; i < FF_COUNT; i++) free(fw[i]);
        return EX_STEP_FAILED;
    }

    uint64_t out[8];
    int kr, rc = 0;
    if (!strcmp(cmd, "layout")) {
        kr = call(OP_LAYOUT, 0, out);
        if (kr) rc = explain(kr);
        else print_layout(out);
    } else if (!strcmp(cmd, "status")) {
        kr = call(OP_STATUS, 0, out);
        if (kr) rc = explain(kr);
        else print_status(out);
    } else if (!strcmp(cmd, "boot")) {
        kr = call(OP_BOOT, flags, out);
        if (kr) rc = explain(kr);
        else { print_status(out); printf("boot: ok\n"); }
    } else if (!strcmp(cmd, "claim")) {
        kr = call(OP_CLAIM, 0, out);
        if (kr) rc = explain(kr);
        else printf("claim: ok\n");
    } else if (!strcmp(cmd, "fw-status")) {
        kr = fw_call(FW_OP_STATUS, 0, 0, NULL, 0, out);
        if (kr) rc = explain_sel(SEL_BOOT_FW_STAGE, kr);
        else print_fw_status(out);
    } else if (!strcmp(cmd, "stage-fw")) {
        /* 1. TOC slot 0: psp_13_0_4_toc.bin bytes [256, 256+2304). */
        rc = fw_stage_region(0, fw[FF_TOC] + FW_TOC_FILE_OFF, FW_TOC_BYTES, out);
        /* 2. PRELUDE: psp destroy -> create 0x1100000 -> raw 0x20 TOC -> raw 0x5 TMR. */
        if (!rc) {
            kr = fw_call(FW_OP_PRELUDE, 0, 0, NULL, 0, out);
            if (kr) rc = explain_sel(SEL_BOOT_FW_STAGE, kr);
        }
        /* 3. Each fixed entry in bringup5.sh order: stage its file slice, then LOAD_ENTRY. */
        for (uint32_t i = 0; !rc && i < FW_ENTRY_COUNT; i++) {
            const uint32_t fi = kFwEntries[i].file;
            if (kFwEntries[i].fileOffset > kFwFiles[fi].size ||
                kFwEntries[i].size > kFwFiles[fi].size - kFwEntries[i].fileOffset) {
                fprintf(stderr, "internal firmware table error at entry %u\n", i);
                rc = EX_FW_REJECTED;
                break;
            }
            rc = fw_stage_region(i + 1u, fw[fi] + kFwEntries[i].fileOffset, kFwEntries[i].size, out);
            if (!rc) {
                kr = fw_call(FW_OP_LOAD_ENTRY, i, 0, NULL, 0, out);
                if (kr) rc = explain_sel(SEL_BOOT_FW_STAGE, kr);
            }
        }
        /* 4. FINALIZE: AUTOLOAD_RLC, SMU 0x3/0, 0x2/0, 0x16/1, 2 s settle. */
        if (!rc) {
            kr = fw_call(FW_OP_FINALIZE, 0, 0, NULL, 0, out);
            if (kr) rc = explain_sel(SEL_BOOT_FW_STAGE, kr);
            else { print_fw_status(out); printf("stage-fw: ok\n"); }
        }
    }
    IOServiceClose(conn);
    for (int i = 0; i < FF_COUNT; i++) free(fw[i]);
    return rc;
}
