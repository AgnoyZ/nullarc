// PhxCPPC.kext: AMD CPPC (Collaborative Processor Performance Control) for Zen 4 APUs on macOS.
//
// macOS has no AMD CPU performance driver: the cores run the firmware's legacy P-state with core performance boost,
// so even light load (software video decode) boosts to the top frequency. Linux amd-pstate (active mode) instead enables
// CPPC and leaves the frequency to the hardware, guided by min/max performance and an energy-performance preference
// (EPP, 0 = performance .. 255 = power). This kext exposes the same knobs, per sysctl, and changes nothing until told to.
//
//   debug.phx_cppc_supported   CPUID Fn8000_0008 EBX[27] (MSR CPPC)
//   debug.phx_cppc_dump        per CPU: CPPC enable, request (max/min/des/epp), caps, boost, P-state, APERF/MPERF/TSC
//                              deltas over 200 ms (effective clock = tsc_mhz * aperf / tsc while busy)
//   debug.phx_cppc_enable      write 1: MSR_AMD_CPPC_ENABLE on every CPU (one way until reset, as amd-pstate does)
//   debug.phx_cppc_epp/_min/_max  request fields (-1 = keep); debug.phx_cppc_apply write 1: write them on every CPU
//   debug.phx_cppc_boost       read: core performance boost on (HWCR CpbDis clear); write 0/1 to change it
//
// MSRs: AMD64 APM vol. 2 / Linux arch/x86/include/asm/msr-index.h.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/OSAtomic.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "PhxPmfCore.h"
#include "phx_cppc_policy.h"

extern "C" {
void mp_rendezvous_no_intrs(void (*action)(void *), void *arg);
int cpu_number(void);
}

static constexpr uint32_t kMsrCppcCap1 = 0xC00102B0, kMsrCppcEnable = 0xC00102B1, kMsrCppcReq = 0xC00102B3;
static constexpr uint32_t kMsrHwcr = 0xC0010015, kMsrPStateStat = 0xC0010063;
static constexpr uint32_t kMsrMperfRo = 0xC00000E7, kMsrAperfRo = 0xC00000E8, kMsrMperf = 0xE7, kMsrAperf = 0xE8;
static constexpr char kPhxCppcVersion[] = "1.0.4";
static uint32_t gMsrMperf = kMsrMperf, gMsrAperf = kMsrAperf;   // read-only copies when CPUID says EffFreqRO
static constexpr uint64_t kHwcrCpbDis = 1ull << 25;
static constexpr int kMaxCpus = 64;

static inline uint64_t rdmsr(uint32_t m) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
static inline void wrmsr(uint32_t m, uint64_t v) {
    __asm__ __volatile__("wrmsr" ::"c"(m), "a"(static_cast<uint32_t>(v)), "d"(static_cast<uint32_t>(v >> 32)));
}
static inline uint64_t rdtsc64() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
static inline void cpuid(uint32_t leaf, uint32_t r[4]) {
    __asm__ __volatile__("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

struct CpuSnap {
    uint64_t cap1, en, req, hwcr, pstat, aperf, mperf, tsc;
    int seen;
};
static CpuSnap gSnap[kMaxCpus], gSnap2[kMaxCpus];
static volatile SInt32 gNcpu = 0;
static int gSupported = 0, gEpp = 128, gMin = -1, gMax = 160, gApplied = 0, gEnabled = 0;
static bool gPhxOff = false, gPmfOff = false;
static phx::RescueOptions gRescue;
static IOLock *gLock = nullptr;

static void snapOne(void *arg) {
    CpuSnap *s = static_cast<CpuSnap *>(arg);
    const int c = cpu_number();
    if (c < 0 || c >= kMaxCpus)
        return;
    CpuSnap &x = s[c];
    x.tsc = rdtsc64();
    x.aperf = rdmsr(gMsrAperf);
    x.mperf = rdmsr(gMsrMperf);
    x.cap1 = rdmsr(kMsrCppcCap1);
    x.en = rdmsr(kMsrCppcEnable);
    x.req = rdmsr(kMsrCppcReq);
    x.hwcr = rdmsr(kMsrHwcr);
    x.pstat = rdmsr(kMsrPStateStat);
    x.seen = 1;
}

struct WriteOp {
    int what;          // 1 enable CPPC, 2 request, 3 boost
    uint64_t value;    // request fields (masked by keep) or boost on/off
    uint64_t keepMask; // request bits to keep from the current value
    bool ownMax, ownMin; // request: max = this CPU's highest perf, min = its lowest nonlinear perf (CAP1)
};
static void writeOne(void *arg) {
    const WriteOp *w = static_cast<const WriteOp *>(arg);
    if (w->what == 1) {
        if (!(rdmsr(kMsrCppcEnable) & 1))
            wrmsr(kMsrCppcEnable, 1);
        // The firmware leaves MSR_AMD_CPPC_REQ at 0 while CPPC is off. Enabled like that, max perf 0 pins every core
        // at its lowest clock (544 MHz on a Ryzen 7 255) until something writes the request: start from this CPU's
        // own limits (max = highest, min = lowest nonlinear, desired 0), the EPP as it is.
        const uint64_t req = rdmsr(kMsrCppcReq);
        if ((req & 0xff) == 0) {
            const uint64_t c1 = rdmsr(kMsrCppcCap1);
            wrmsr(kMsrCppcReq, (req & ~0xffffffull) | ((c1 >> 24) & 0xff) | (((c1 >> 8) & 0xff) << 8));
        }
    } else if (w->what == 2) {
        const uint64_t cur = rdmsr(kMsrCppcReq);
        uint64_t v = w->value;
        if (w->ownMax || w->ownMin) {
            // the cores differ (preferred cores: highest 196..232 on a Ryzen 7 255), so one value for all would cap
            // the best ones; amd-pstate also writes each CPU's own limits
            const uint64_t c1 = rdmsr(kMsrCppcCap1);
            if (w->ownMax)
                v = (v & ~0xffull) | ((c1 >> 24) & 0xff);
            if (w->ownMin)
                v = (v & ~0xff00ull) | (((c1 >> 8) & 0xff) << 8);
        }
        wrmsr(kMsrCppcReq, (cur & w->keepMask) | (v & ~w->keepMask));
    } else if (w->what == 3) {
        const uint64_t h = rdmsr(kMsrHwcr);
        wrmsr(kMsrHwcr, w->value ? (h & ~kHwcrCpbDis) : (h | kHwcrCpbDis));
    }
}

static void snapshot(CpuSnap *s) {
    bzero(s, sizeof(CpuSnap) * kMaxCpus);
    mp_rendezvous_no_intrs(snapOne, s);
    int n = 0;
    for (int i = 0; i < kMaxCpus; i++)
        n += s[i].seen;
    gNcpu = n;
}

// ---- sysctls -------------------------------------------------------------------------------------------------------
static int handleDump(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gSupported)
        return SYSCTL_OUT(req, "CPPC not supported\n", 19);
    IOLockLock(gLock);
    snapshot(gSnap);
    IOSleep(200);
    snapshot(gSnap2);
    const size_t cap = 160 * (kMaxCpus + 3);
    char *buf = static_cast<char *>(IOMalloc(cap));
    if (!buf) {
        IOLockUnlock(gLock);
        return ENOMEM;
    }
    // snprintf returns the length it wanted; a negative return (or one past the room left) would wrap size_t o
    size_t o = 0;
    int n = snprintf(buf + o, cap - o, "cpu en  max min des epp | lowest lnl nominal highest | boost pst | aperf_d mperf_d tsc_d\n");
    for (int i = 0; n > 0 && o < cap - 160 && i < kMaxCpus; i++) {
        const CpuSnap &a = gSnap[i], &b = gSnap2[i];
        if (!a.seen || !b.seen)
            continue;
        const uint64_t r = b.req, c1 = b.cap1;
        o += static_cast<size_t>(n);
        n = snprintf(buf + o, cap - o, "%3d %2llu %4llu %3llu %3llu %3llu | %6llu %3llu %7llu %7llu | %5s %3llu | %llu %llu %llu\n", i,
                      b.en & 1, r & 0xff, (r >> 8) & 0xff, (r >> 16) & 0xff, (r >> 24) & 0xff, c1 & 0xff,
                      (c1 >> 8) & 0xff, (c1 >> 16) & 0xff, (c1 >> 24) & 0xff, (b.hwcr & kHwcrCpbDis) ? "off" : "on",
                      b.pstat & 7, b.aperf - a.aperf, b.mperf - a.mperf, b.tsc - a.tsc);
    }
    o += n > 0 ? static_cast<size_t>(n) : 0;
    if (o > cap)
        o = cap;
    IOLockUnlock(gLock);
    const int err = SYSCTL_OUT(req, buf, o);
    IOFree(buf, cap);
    return err;
}

static int handleEnable(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gEnabled;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 1 || !gSupported || gPhxOff)
        return EINVAL;
    IOLockLock(gLock);
    WriteOp w = {1, 0, 0};
    mp_rendezvous_no_intrs(writeOne, &w);
    snapshot(gSnap);
    gEnabled = (gSnap[0].en & 1) ? 1 : 0;
    IOLockUnlock(gLock);
    IOLog("PhxCPPC: CPPC enable -> %d\n", gEnabled);
    return 0;
}

static int handleApply(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gApplied;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 1 || !gSupported || gPhxOff)
        return EINVAL;
    IOLockLock(gLock);
    snapshot(gSnap);
    const uint64_t c1 = gSnap[0].cap1;
    const int lowest = static_cast<int>(c1 & 0xff), highest = static_cast<int>((c1 >> 24) & 0xff);
    uint64_t val = 0, keep = ~0ull;
    bool ownMax = false, ownMin = false;
    if (gMax == -2) {
        ownMax = true;
        keep &= ~0xffull;
    } else if (gMax >= 0) {
        if (gMax < lowest || gMax > highest) { IOLockUnlock(gLock); return EINVAL; }
        val |= static_cast<uint64_t>(gMax);
        keep &= ~0xffull;
    }
    if (gMin == -2) {
        ownMin = true;
        keep &= ~0xff00ull;
    } else if (gMin >= 0) {
        if (gMin < lowest || gMin > highest || (gMax >= 0 && gMin > gMax)) { IOLockUnlock(gLock); return EINVAL; }
        val |= static_cast<uint64_t>(gMin) << 8;
        keep &= ~0xff00ull;
    }
    if (gEpp >= 0) {
        if (gEpp > 255) { IOLockUnlock(gLock); return EINVAL; }
        val |= static_cast<uint64_t>(gEpp) << 24;
        keep &= ~0xff000000ull;
    }
    // desired performance 0: autonomous selection (amd-pstate active / EPP mode)
    val |= 0;
    keep &= ~0xff0000ull;
    WriteOp w = {2, val, keep, ownMax, ownMin};
    mp_rendezvous_no_intrs(writeOne, &w);
    gApplied = 1;
    IOLockUnlock(gLock);
    IOLog("PhxCPPC: request max %d min %d epp %d (desired 0) applied (-2: each CPU's own)\n", gMax, gMin, gEpp);
    return 0;
}

static int handleBoost(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    IOLockLock(gLock);
    snapshot(gSnap);
    int v = (gSnap[0].hwcr & kHwcrCpbDis) ? 0 : 1;
    IOLockUnlock(gLock);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 0 && v != 1)
        return EINVAL;
    IOLockLock(gLock);
    WriteOp w = {3, static_cast<uint64_t>(v), 0};
    mp_rendezvous_no_intrs(writeOne, &w);
    IOLockUnlock(gLock);
    IOLog("PhxCPPC: core performance boost -> %d\n", v);
    return 0;
}

SYSCTL_INT(_debug, OID_AUTO, phx_cppc_supported, CTLFLAG_RD | CTLFLAG_LOCKED, &gSupported, 0, "MSR CPPC (CPUID Fn8000_0008 EBX[27])");
SYSCTL_PROC(_debug, OID_AUTO, phx_cppc_dump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, handleDump, "A",
            "per-CPU CPPC state");
SYSCTL_PROC(_debug, OID_AUTO, phx_cppc_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, handleEnable, "I",
            "write 1: enable CPPC on every CPU (until reset)");
SYSCTL_INT(_debug, OID_AUTO, phx_cppc_epp, CTLFLAG_RW | CTLFLAG_LOCKED, &gEpp, 0, "EPP 0..255 (-1 keep)");
SYSCTL_INT(_debug, OID_AUTO, phx_cppc_min, CTLFLAG_RW | CTLFLAG_LOCKED, &gMin, 0, "min perf (-1 keep, -2 each CPU's lowest nonlinear)");
SYSCTL_INT(_debug, OID_AUTO, phx_cppc_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gMax, 0, "max perf (-1 keep, -2 each CPU's highest)");
SYSCTL_PROC(_debug, OID_AUTO, phx_cppc_apply, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, handleApply, "I",
            "write 1: write epp/min/max (desired 0) on every CPU");
SYSCTL_PROC(_debug, OID_AUTO, phx_cppc_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, handleBoost, "I",
            "core performance boost (HWCR CpbDis clear) 1 on / 0 off");

// ---- Item 245/248: runtime native ACPI PMF guard (VPC0.DYTC + \_SB.ALIB) --------------------------------------------
// Thin IOKit bridge over phxpmf::Core. All ACPI evaluations are serialized on gPmfLock, separate from the MSR
// lock gLock, and nothing here issues an MSR write. The module is opt-in: startup only probes read-only DYTC
// query/status; every write requires an explicit sysctl. Refusals return EINVAL / EBUSY / ENOTSUP.
// Item 267: CB-01 OEM power modes are selected by DYTC SET words (DUAP/DUPF/DUBT -> VPC0.TCAM -> 27-byte XSMU
// ALIB(0x0C) packet); the legacy 17-byte PLVL packet exposed through phx_pmf_alib_mw is not a CB-01 power lever
// and stays only for backward compatibility with existing callers/tests.
// Item 248: debug.phx_pmf_dytc_status serves the cached DYTC(2) status (TTL 5000 ms). A cache miss/refresh is
// serialized on gPmfStatusLock and evaluates ACPI WITHOUT holding gPmfLock, so fast PMF sysctls and writes are
// never stalled by a slow 0.3-3.6 s DYTC(2) call; a concurrent stale reader returns the cached value instead of
// blocking. The cache is populated by probe(), refreshed after every successful DYTC apply, and TTL-refreshed
// on read.
static IOLock *gPmfLock = nullptr;
static IOLock *gPmfStatusLock = nullptr;
static IOACPIPlatformDevice *gPmfSb = nullptr;
static IOACPIPlatformDevice *gPmfVpc0 = nullptr;
static phxpmf::Core gPmf;
static bool gPmfBackendSet = false;
static bool gPmfAlibPresent = false;

static uint64_t pmfNowMs(void *) {
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000ull;
}

static bool pmfDytcEval(void *, uint32_t cmd, uint32_t *result) {
    if (!gPmfVpc0)
        return false;
    OSNumber *arg = OSNumber::withNumber(static_cast<unsigned long long>(cmd), 32);
    if (!arg)
        return false;
    OSObject *params[1] = { arg };
    OSObject *res = nullptr;
    const IOReturn kr = gPmfVpc0->evaluateObject("DYTC", result ? &res : nullptr, params, 1);
    arg->release();
    if (kr != kIOReturnSuccess) {
        if (res)
            res->release();
        return false;
    }
    if (result) {
        OSNumber *num = OSDynamicCast(OSNumber, res);
        if (!num) {
            if (res)
                res->release();
            return false;
        }
        *result = static_cast<uint32_t>(num->unsigned64BitValue());
    }
    if (res)
        res->release();
    return true;
}

static bool pmfAlibEval(void *, uint32_t func, const uint8_t *packet, uint32_t len) {
    if (!gPmfSb || !gPmfAlibPresent || !packet || len == 0)
        return false;
    OSNumber *fn = OSNumber::withNumber(static_cast<unsigned long long>(func), 32);
    OSData *data = OSData::withBytes(packet, len);
    if (!fn || !data) {
        if (fn)
            fn->release();
        if (data)
            data->release();
        return false;
    }
    OSObject *params[2] = { fn, data };
    // result = nullptr: IOACPIPlatformDevice evaluates the method and discards any return object
    // internally, so no OSObject is retained or leaked here, and a method with no return value
    // (the AE_AML_NO_RETURN_VALUE class seen on Firebat, BUGS.md B-01) is tolerated. Existence is
    // verified once at probe time with validateObject("ALIB").
    const IOReturn kr = gPmfSb->evaluateObject("ALIB", nullptr, params, 2);
    fn->release();
    data->release();
    return kr == kIOReturnSuccess;
}

static bool pmfAcpiNameMatches(IORegistryEntry *e, const char *name) {
    if (!e || !name)
        return false;
    char buf[64];
    int len = static_cast<int>(sizeof(buf) - 1);
    if (!e->getPathComponent(buf, &len, gIOACPIPlane))
        return false;
    if (len < 0)
        return false;
    if (len >= static_cast<int>(sizeof(buf)))
        len = static_cast<int>(sizeof(buf) - 1);
    buf[len] = '\0';
    for (int i = 0; i < len; i++) {
        if (buf[i] == '@') {
            buf[i] = '\0';
            break;
        }
    }
    int i = 0;
    while (buf[i] != '\0' && name[i] != '\0' && buf[i] == name[i])
        i++;
    return buf[i] == '\0' && name[i] == '\0';
}

static IOACPIPlatformDevice *pmfFindDevice(IORegistryEntry *root, const char *name, int depth) {
    if (!root || depth > 8)
        return nullptr;
    if (pmfAcpiNameMatches(root, name)) {
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, root);
        if (dev) {
            dev->retain();
            return dev;
        }
    }
    OSIterator *it = root->getChildIterator(gIOACPIPlane);
    if (!it)
        return nullptr;
    IOACPIPlatformDevice *found = nullptr;
    OSObject *obj = nullptr;
    while (!found && (obj = it->getNextObject())) {
        IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj);
        if (child)
            found = pmfFindDevice(child, name, depth + 1);
    }
    it->release();
    return found;
}

static void pmfSetupAndProbe() {
    if (!gPmfLock)
        return;
    IOLockLock(gPmfLock);
    if (!gPmfBackendSet) {
        phxpmf::Backend b;
        b.ctx = nullptr;
        b.dytc = pmfDytcEval;
        b.alib = pmfAlibEval;
        b.nowMs = pmfNowMs;
        gPmf.setBackend(b);
        gPmfBackendSet = true;
    }
    if (!gPmfSb || !gPmfVpc0) {
        IORegistryEntry *sb = IORegistryEntry::fromPath("/_SB", gIOACPIPlane);
        if (sb) {
            IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, sb);
            if (dev && gPmfSb != dev) {
                dev->retain();
                if (gPmfSb)
                    gPmfSb->release();
                gPmfSb = dev;
            }
            sb->release();
        }
        if (gPmfSb) {
            IOACPIPlatformDevice *vpc = pmfFindDevice(gPmfSb, "VPC0", 0);
            if (vpc) {
                if (gPmfVpc0)
                    gPmfVpc0->release();
                gPmfVpc0 = vpc;
            }
        }
    }
    const bool vpcFound = gPmfVpc0 != nullptr;
    const bool sbFound = gPmfSb != nullptr;
    // ALIB is a \_SB method (not a registry node): verify it once at probe time so a host with
    // VPC0 but no ALIB does not advertise support and then fail every ALIB write.
    gPmfAlibPresent = sbFound && gPmfSb->validateObject("ALIB") == kIOReturnSuccess;
    const bool alibFound = gPmfAlibPresent;
    gPmf.setSupported(vpcFound && sbFound && alibFound);
    int rc = phxpmf::kErrENOTSUP;
    if (gPmf.supported())
        rc = gPmf.probe();
    const uint32_t ver = gPmf.dytcVerRaw(), st = gPmf.dytcStatusRaw(), mode = gPmf.dytcMode();
    const uint32_t errs = gPmf.errors(), dis = gPmf.disarmed() ? 1u : 0u;
    IOLockUnlock(gPmfLock);
    IOLog("PhxCPPC: PMF VPC0 %s, _SB %s, ALIB %s, probe rc=%d dytc_ver=0x%x dytc_status=0x%x dytc_mode=0x%x errors=%u disarmed=%u\n",
          vpcFound ? "found" : "absent", sbFound ? "found" : "absent", alibFound ? "found" : "absent", rc,
          ver, st, mode, errs, dis);
}

static int handlePmfSupported(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = gPmf.supported() ? 1 : 0;
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfDytcVer(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.dytcVerRaw());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfDytcStatus(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gPmfLock)
        return EBUSY;
    if (req->newptr)
        return EINVAL;
    int v = 0;
    bool refresh = false;
    IOLockLock(gPmfLock);
    v = static_cast<int>(gPmf.dytcStatusRaw());
    refresh = gPmf.supported() && !gPmf.disarmed() && gPmf.statusRefreshDue();
    IOLockUnlock(gPmfLock);
    if (refresh && gPmfStatusLock && IOLockTryLock(gPmfStatusLock)) {
        // Re-check under the state lock: another reader may have refreshed before we got the status lock.
        bool need = false;
        IOLockLock(gPmfLock);
        need = gPmf.supported() && !gPmf.disarmed() && gPmf.statusRefreshDue();
        v = static_cast<int>(gPmf.dytcStatusRaw());
        IOLockUnlock(gPmfLock);
        if (need) {
            uint32_t raw = 0u;
            const bool ok = pmfDytcEval(nullptr, phxpmf::kDytcCmdGet, &raw);
            IOLockLock(gPmfLock);
            if (gPmf.supported() && !gPmf.disarmed()) {
                if (ok)
                    gPmf.commitStatusSuccess(raw);
                else
                    gPmf.commitStatusFailure(phxpmf::kErrEIO);
                v = static_cast<int>(gPmf.dytcStatusRaw());
            }
            IOLockUnlock(gPmfLock);
        }
        IOLockUnlock(gPmfStatusLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfDytcMode(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.dytcMode());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfDytcReassert(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gPmfLock)
        return EBUSY;
    int v = 0;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v == 0)
        return 0;
    if (gPhxOff || gPmfOff)
        return EBUSY;
    // Item 267: strict whitelist in phxpmf::isAllowedReassertMode: 1 DUAP (0x000FB001 then
    // 0x00105001), 2 DUPF (0x0012B001), 3 DUBT (0x0013B001). Any other value (negative, 4+ or a
    // raw DYTC word) is refused with EINVAL before any ACPI call and counted in `rejected` by the
    // core; no user-supplied 32-bit word is ever forwarded to DYTC.
    IOLockLock(gPmfLock);
    const int rc = gPmf.reassertDytc(static_cast<uint32_t>(v));
    const uint32_t applies = gPmf.applies(), errors = gPmf.errors(), rejected = gPmf.rejected(), last = gPmf.lastErr();
    const uint32_t dis = gPmf.disarmed() ? 1u : 0u;
    IOLockUnlock(gPmfLock);
    IOLog("PhxCPPC: PMF DYTC reassert mode=%d rc=%d applies=%u errors=%u rejected=%u last_err=%u disarmed=%u\n", v, rc,
          applies, errors, rejected, last, dis);
    return rc == EINVAL ? EINVAL : (rc == 0 ? 0 : EBUSY);
}

static int handlePmfAlibMw(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gPmfLock)
        return EBUSY;
    int v = 0;
    IOLockLock(gPmfLock);
    v = static_cast<int>(gPmf.alibMw());
    IOLockUnlock(gPmfLock);
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    // PMF/ALIB remains observational. Active power-limit writes are intentionally disabled.
    return EBUSY;
    /*IOLockLock(gPmfLock);
    const int rc = gPmf.applyAlibMw(static_cast<uint32_t>(v));
    const uint32_t applies = gPmf.applies(), errors = gPmf.errors(), rejected = gPmf.rejected(), last = gPmf.lastErr();
    const uint32_t dis = gPmf.disarmed() ? 1u : 0u;
    IOLockUnlock(gPmfLock);
    IOLog("PhxCPPC: PMF ALIB(0x0C) mw=%d rc=%d applies=%u errors=%u rejected=%u last_err=%u disarmed=%u\n", v, rc,
          applies, errors, rejected, last, dis);
    return rc;*/
}

static int handlePmfApplies(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.applies());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfErrors(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.errors());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfRejected(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.rejected());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfLastErr(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = static_cast<int>(gPmf.lastErr());
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int handlePmfDisarmed(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        v = gPmf.disarmed() ? 1 : 0;
        IOLockUnlock(gPmfLock);
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_supported, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfSupported, "I", "runtime ACPI PMF ready (VPC0 and _SB.ALIB found)");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_dytc_ver, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfDytcVer, "I", "raw DYTC(0) QUERY version/caps result");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_dytc_status, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfDytcStatus, "I", "raw DYTC(2) status DWORD (cached; refreshed at most once per 5000 ms)");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_dytc_mode, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfDytcMode, "I", "decoded DYTC v5 status (function[11:8] mode[15:12])");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_dytc_reassert, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfDytcReassert, "I",
            "0 noop; 1 DUAP (0x000FB001 then 0x00105001); 2 DUPF (0x0012B001); 3 DUBT (0x0013B001)");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_alib_mw, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfAlibMw, "I",
            "0 disabled; [15000,50000] mW: legacy ALIB(0x0C) 17-byte packet (CB-01 OEM power is DYTC XSMU)");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_applies, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfApplies, "I", "completed PMF write actions");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_errors, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfErrors, "I", "ACPI PMF evaluation failures");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_rejected, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfRejected, "I", "requests refused by value/whitelist validation");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_last_err, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfLastErr, "I", "last PMF errno (0 after success)");
SYSCTL_PROC(_debug, OID_AUTO, phx_pmf_disarmed, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            handlePmfDisarmed, "I", "latched after 3 consecutive ACPI failures");

static struct sysctl_oid *const kOids[] = {
    &sysctl__debug_phx_cppc_supported, &sysctl__debug_phx_cppc_dump, &sysctl__debug_phx_cppc_enable,
    &sysctl__debug_phx_cppc_epp,       &sysctl__debug_phx_cppc_min,  &sysctl__debug_phx_cppc_max,
    &sysctl__debug_phx_cppc_apply,     &sysctl__debug_phx_cppc_boost,
    &sysctl__debug_phx_pmf_supported,  &sysctl__debug_phx_pmf_dytc_ver, &sysctl__debug_phx_pmf_dytc_status,
    &sysctl__debug_phx_pmf_dytc_mode,  &sysctl__debug_phx_pmf_dytc_reassert, &sysctl__debug_phx_pmf_alib_mw,
    &sysctl__debug_phx_pmf_applies,    &sysctl__debug_phx_pmf_errors, &sysctl__debug_phx_pmf_rejected,
    &sysctl__debug_phx_pmf_last_err,   &sysctl__debug_phx_pmf_disarmed,
};

// ---- the service -----------------------------------------------------------------------------------------------------
class PhxCPPC : public IOService {
    OSDeclareDefaultStructors(PhxCPPC)
    thread_call_t regCall{nullptr};
    bool registered{false};
    static void late(thread_call_param_t self, thread_call_param_t);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(PhxCPPC, IOService)

// The kext is injected by the bootloader and starts long before BSD: sysctls go up 20 s later.
void PhxCPPC::late(thread_call_param_t self, thread_call_param_t) {
    PhxCPPC *me = static_cast<PhxCPPC *>(self);
    for (struct sysctl_oid *o : kOids)
        sysctl_register_oid(o);
    me->registered = true;
    IOLockLock(gLock);
    snapshot(gSnap);
    // Apply the shared policy only from this delayed, sleepable callback.  CPPC
    // writes are therefore kept out of the early IOService start path.
    phx::PolicyConfig policyConfig;
    policyConfig.epp = gEpp;
    policyConfig.maxPerformance = gMax;
    phx::Policy bootPolicy(gRescue, policyConfig, false);
    const phx::PolicyAction bootAction = bootPolicy.boot(0);
    if (bootAction.applyCppc && gSupported) {
        WriteOp enable = {1, 0, 0, false, false};
        mp_rendezvous_no_intrs(writeOne, &enable);
        snapshot(gSnap);
        const uint64_t cap = gSnap[0].cap1;
        const int lowest = static_cast<int>(cap & 0xff), highest = static_cast<int>((cap >> 24) & 0xff);
        if (gMax >= lowest && gMax <= highest && gEpp >= 0 && gEpp <= 255) {
            uint64_t value = static_cast<uint64_t>(gMax) | (static_cast<uint64_t>(gEpp) << 24);
            WriteOp request = {2, value, ~(0xffull | 0xff000000ull), false, false};
            mp_rendezvous_no_intrs(writeOne, &request);
            gApplied = 1;
        }
        snapshot(gSnap);
    }
    IOLockUnlock(gLock);
    const uint64_t c1 = gSnap[0].cap1, r = gSnap[0].req;
    gEnabled = (gSnap[0].en & 1) ? 1 : 0;
    IOLog("PhxCPPC %s: %d CPUs, CPPC enabled %d, caps lowest %llu nonlinear %llu nominal %llu highest %llu, request max %llu "
          "min %llu des %llu epp %llu, boost %s\n",
          kPhxCppcVersion, static_cast<int>(gNcpu), gEnabled, c1 & 0xff, (c1 >> 8) & 0xff, (c1 >> 16) & 0xff, (c1 >> 24) & 0xff,
          r & 0xff, (r >> 8) & 0xff, (r >> 16) & 0xff, (r >> 24) & 0xff, (gSnap[0].hwcr & kHwcrCpbDis) ? "off" : "on");
    // PMF attachment and read-only probe happen after the MSR lock is released.  The
    // ACPI state lock is never nested under gLock.
    pmfSetupAndProbe();
    const int dytcMode = phx::dytcReassertCode(bootAction.dytc);
    if (dytcMode != 0 && !gPhxOff && !gPmfOff && gPmfLock != nullptr) {
        int rc = phxpmf::kErrENOTSUP;
        bool attempted = false;
        uint32_t status = 0u, mode = 0u, applies = 0u, errors = 0u, rejected = 0u, lastErr = 0u, disarmed = 0u;
        IOLockLock(gPmfLock);
        if (gPmf.supported() && !gPmf.disarmed()) {
            attempted = true;
            rc = gPmf.reassertDytc(static_cast<uint32_t>(dytcMode));
            status = gPmf.dytcStatusRaw();
            mode = gPmf.dytcMode();
            applies = gPmf.applies();
            errors = gPmf.errors();
            rejected = gPmf.rejected();
            lastErr = gPmf.lastErr();
            disarmed = gPmf.disarmed() ? 1u : 0u;
        }
        IOLockUnlock(gPmfLock);
        if (attempted)
            IOLog("PhxCPPC: boot PMF DYTC auto-reassert mode=%d rc=%d status=0x%08x cur_mode=0x%04x applies=%u errors=%u rejected=%u last_err=%u disarmed=%u\n",
                  dytcMode, rc, status, mode, applies, errors, rejected, lastErr, disarmed);
    }
}

bool PhxCPPC::start(IOService *provider) {
    if (!IOService::start(provider))
        return false;
    char dytcArg[16] = {};
    uint32_t rescueFlag = 0;
    gRescue.phxOff = PE_parse_boot_argn("-phxoff", &rescueFlag, sizeof(rescueFlag));
    const bool pmOff = PE_parse_boot_argn("-phxpm_off", &rescueFlag, sizeof(rescueFlag));
    const bool selfStartOff = PE_parse_boot_argn("-phxselfstart_off", &rescueFlag, sizeof(rescueFlag));
    gRescue.pmOff = pmOff;
    gRescue.selfStartOff = selfStartOff;
    gRescue.pmfOff = PE_parse_boot_argn("-phxpmf_off", &rescueFlag, sizeof(rescueFlag));
    if (PE_parse_boot_argn("-phxdytc", dytcArg, sizeof(dytcArg))) {
        char assembled[32] = "-phxdytc=";
        size_t offset = sizeof("-phxdytc=") - 1;
        for (size_t i = 0; i + offset + 1 < sizeof(assembled) && dytcArg[i] != '\0'; ++i)
            assembled[offset + i] = dytcArg[i];
        gRescue = phx::RescueOptions::parse(assembled);
        gRescue.phxOff = PE_parse_boot_argn("-phxoff", &rescueFlag, sizeof(rescueFlag));
        gRescue.pmOff = pmOff;
        gRescue.selfStartOff = selfStartOff;
        gRescue.pmfOff = PE_parse_boot_argn("-phxpmf_off", &rescueFlag, sizeof(rescueFlag));
    }
    gPhxOff = gRescue.phxOff;
    gPmfOff = gRescue.pmfOff;
    uint32_t r[4];
    cpuid(0, r);
    const bool amd = r[1] == 0x68747541 && r[3] == 0x69746e65 && r[2] == 0x444d4163;   // "AuthenticAMD"
    cpuid(0x80000000, r);
    const uint32_t maxExt = r[0];
    if (amd && maxExt >= 0x80000008) {
        cpuid(0x80000008, r);
        gSupported = (r[1] >> 27) & 1;
        cpuid(0x80000007, r);
        if ((r[3] >> 10) & 1) {          // EffFreqRO: MPerfReadOnly / APerfReadOnly
            gMsrMperf = kMsrMperfRo;
            gMsrAperf = kMsrAperfRo;
        }
    }
    if (!gSupported) {
        IOLog("PhxCPPC: no MSR CPPC on this CPU, not starting\n");
        return false;
    }
    gLock = IOLockAlloc();
    gPmfLock = IOLockAlloc();
    gPmfStatusLock = IOLockAlloc();
    regCall = thread_call_allocate(late, this);
    if (!gLock || !gPmfLock || !gPmfStatusLock || !regCall)
        return false;
    uint64_t d;
    clock_interval_to_deadline(20000, kMillisecondScale, &d);
    thread_call_enter_delayed(regCall, d);
    registerService();
    return true;
}

void PhxCPPC::stop(IOService *provider) {
    if (regCall) {
        thread_call_cancel_wait(regCall);
        thread_call_free(regCall);
        regCall = nullptr;
    }
    if (registered)
        for (struct sysctl_oid *o : kOids)
            sysctl_unregister_oid(o);
    // Lock order matches the refresh path: status lock -> PMF state lock. Holding the status lock
    // ensures no in-flight DYTC(2) evaluation can still reference gPmfVpc0/gPmfSb when they are released.
    if (gPmfStatusLock)
        IOLockLock(gPmfStatusLock);
    if (gPmfLock) {
        IOLockLock(gPmfLock);
        gPmf.clear();
        gPmfBackendSet = false;
        gPmfAlibPresent = false;
        IOLockUnlock(gPmfLock);
    }
    if (gPmfVpc0) {
        gPmfVpc0->release();
        gPmfVpc0 = nullptr;
    }
    if (gPmfSb) {
        gPmfSb->release();
        gPmfSb = nullptr;
    }
    if (gPmfStatusLock)
        IOLockUnlock(gPmfStatusLock);
    IOService::stop(provider);
}
