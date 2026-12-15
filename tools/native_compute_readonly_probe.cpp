// Read-only live probe: open PhxBringup and report its ABI state. Submits nothing, maps nothing, writes nothing.
// SPDX-License-Identifier: MIT
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "PhxNativeABI.h"

static int call(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t inN,
                const void *data, size_t dataBytes, uint64_t *out, uint32_t outN,
                void *reply, size_t replyBytes) {
    uint32_t count = outN; size_t size = replyBytes;
    kern_return_t kr = IOConnectCallMethod(c, sel, in, inN, data, dataBytes,
        out, outN ? &count : NULL, reply, replyBytes ? &size : NULL);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "selector %u kr=0x%x\n", sel, kr); return 0; }
    if (outN && count != outN) { fprintf(stderr, "selector %u outCount %u != %u\n", sel, count, outN); return 0; }
    if (replyBytes && size != replyBytes) { fprintf(stderr, "selector %u replySize %zu != %zu\n", sel, size, replyBytes); return 0; }
    return 1;
}

int main(void) {
    printf("euid=%u\n", (unsigned)geteuid());
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) { fprintf(stderr, "no PhxBringup service\n"); return 2; }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &conn);
    IOObjectRelease(svc);
    printf("IOServiceOpen kr=0x%x conn=%u\n", kr, (unsigned)conn);
    if (kr != KERN_SUCCESS) return 3;

    const uint64_t hi[2] = { PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR };
    uint64_t hello[4] = {0};
    if (!call(conn, PHXN_SEL_HELLO, hi, 2, NULL, 0, hello, 4, NULL, 0)) return 4;
    printf("hello: abi=0x%llx build=%llu maxIbs=%llu vmid=%llu\n",
        (unsigned long long)hello[0], (unsigned long long)hello[1],
        (unsigned long long)hello[2], (unsigned long long)hello[3]);

    phxn_info info; memset(&info, 0, sizeof info);
    if (!call(conn, PHXN_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, 0, &info, sizeof info)) return 5;
    printf("info: abi=%u build=%u flags=0x%x vmid=%u gc=0x%x maxIbs=%u maxBos=%u\n",
        info.abi_version, info.kext_build, info.flags, info.vmid, info.gc_version,
        info.max_ibs, info.max_bos);
    printf("info: vaLow=0x%llx..0x%llx vaHigh=0x%llx..0x%llx\n",
        (unsigned long long)info.va_low_first, (unsigned long long)info.va_low_last,
        (unsigned long long)info.va_high_first, (unsigned long long)info.va_high_last);
    printf("info: seq emitted=%llu retired=%llu  vramVis=%llu/%llu gtt=%llu/%llu\n",
        (unsigned long long)info.seq_emitted, (unsigned long long)info.seq_retired,
        (unsigned long long)info.vram_vis_free, (unsigned long long)info.vram_vis_total,
        (unsigned long long)info.gtt_used, (unsigned long long)info.gtt_cap);
    printf("NATIVE_BOOT=%d S1B_POSITIVE=%d\n",
        (info.flags & PHXN_INFO_NATIVE_BOOT) != 0, (info.flags & PHXN_INFO_S1B_POSITIVE) != 0);

    IOServiceClose(conn);
    return 0;
}
