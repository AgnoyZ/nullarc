// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// System metrics collector for ErhaiStatus.
// The menu bar reads Mach host counters, 64-bit NET_RT_IFLIST2 byte counters and AppleSmartBattery; the panel's
// details are read only while it shows them.
#import "SystemMetrics.h"
#import "StatusFormat.h"
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>

enum { kErhaiMaxTrackedIfs = 24 };

typedef struct {
    uint16_t index;
    char name[16];
    uint64_t ibytes;
    uint64_t obytes;
} ErhaiIfCounter;

typedef struct {
    uint16_t index;
    char name[16];
    ErhaiNetLinkKind kind;
} ErhaiIfKind;

static BOOL readSysctlU64(const char *name, uint64_t *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL readSysctlInt(const char *name, int *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

// NullArcStatus: reads a 32-bit or 64-bit integer sysctl (the debug.phx_* counters are CTLTYPE_INT, some are q).
static BOOL readSysctlI64(const char *name, int64_t *out) {
    int64_t buf = 0;
    size_t sz = sizeof(buf);
    if (sysctlbyname(name, &buf, &sz, NULL, 0) != 0) return NO;
    if (sz == sizeof(int32_t)) {
        int32_t v = 0;
        memcpy(&v, &buf, sizeof(v));
        *out = v;
        return YES;
    }
    if (sz == sizeof(int64_t)) {
        *out = buf;
        return YES;
    }
    return NO;
}

static NSString *readSysctlString(const char *name) {
    char buf[64] = "";
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0 || buf[0] == '\0') return nil;
    return [NSString stringWithUTF8String:buf];
}

static NSString *readMachineName(void) {
    io_registry_entry_t product = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/product");
    NSString *name = ErhaiRegString(ErhaiRegProperty(product, @"product-name"));
    if (product) IOObjectRelease(product);
    return name ?: readSysctlString("hw.model") ?: @"Mac";
}

// NullArcStatus: the accelerator service with PerformanceStatistics, preferring PhxAccel when several match.
static io_service_t copyAcceleratorService(void) {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) return 0;
    io_service_t best = 0;
    int bestScore = -1;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(it))) {
        int score = 0;
        NSDictionary *ps = ErhaiRegProperty(svc, @"PerformanceStatistics");
        if ([ps isKindOfClass:[NSDictionary class]]) {
            if (ps[@"vramUsedBytes"] || ps[@"Device Utilization %"] || ps[@"GPU Core Clock(MHz)"]) score += 2;
            else if (ps[@"In use system memory"] || ps[@"GPU Activity(%)"]) score += 1;
        }
        if (IOObjectConformsTo(svc, "PhxAccel")) score += 10;
        if (score > bestScore) {
            if (best) IOObjectRelease(best);
            best = svc;
            bestScore = score;
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(it);
    return best;
}

static NSString *readAcceleratorModel(void) {
    io_service_t accel = copyAcceleratorService();
    if (!accel) accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!accel) return nil;
    NSString *model = ErhaiRegString(ErhaiRegProperty(accel, @"model"));
    // PhxAccel publishes the model on its parent IOPCIDevice ("AMD Radeon 780M").
    io_registry_entry_t cur = accel;
    IOObjectRetain(cur);
    for (int depth = 0; !model && cur && depth < 6; ++depth) {
        io_registry_entry_t parent = 0;
        if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS) break;
        model = ErhaiRegString(ErhaiRegProperty(parent, @"model"));
        IOObjectRelease(cur);
        cur = parent;
    }
    if (cur) IOObjectRelease(cur);
    IOObjectRelease(accel);
    return model;
}

static BOOL dictDouble(NSDictionary *dict, NSString *key, double *out) {
    id value = dict[key];
    if (![value isKindOfClass:[NSNumber class]]) return NO;
    *out = [value doubleValue];
    return YES;
}

static BOOL dictU64(NSDictionary *dict, NSString *key, uint64_t *out) {
    id value = dict[key];
    if (![value isKindOfClass:[NSNumber class]]) return NO;
    int64_t n = [value longLongValue];
    if (n < 0) return NO;
    *out = (uint64_t)n;
    return YES;
}

ErhaiGpuSample ErhaiParseGpuPerformanceStatistics(NSDictionary *stats, uint64_t vramTotalMB) {
    ErhaiGpuSample out = {0};
    if (![stats isKindOfClass:[NSDictionary class]]) return out;
    BOOL any = NO;
    double d = 0;
    if (dictDouble(stats, @"Device Utilization %", &d) || dictDouble(stats, @"GPU Activity(%)", &d)) {
        out.utilizationValid = YES;
        out.utilizationPct = erhai_clamp_percent(d);
        any = YES;
    }

    uint64_t used = 0, freeBytes = 0, vid = 0, sys = 0;
    BOOL hasUsed = dictU64(stats, @"vramUsedBytes", &used);
    BOOL hasFree = dictU64(stats, @"vramFreeBytes", &freeBytes);
    if (dictU64(stats, @"inUseVidMemoryBytes", &vid) || dictU64(stats, @"In use video memory", &vid)) {
        out.vidUsedValid = YES;
        out.inUseVidMemoryBytes = vid;
        any = YES;
    }
    if (dictU64(stats, @"inUseSysMemoryBytes", &sys) || dictU64(stats, @"In use system memory", &sys)) {
        out.sysUsedValid = YES;
        out.inUseSysMemoryBytes = sys;
        any = YES;
    }
    if (hasUsed || hasFree) {
        uint64_t total = erhai_gpu_vram_total(hasUsed ? used : 0, hasFree ? freeBytes : 0, vramTotalMB);
        if (total > 0) {
            out.vramValid = YES;
            out.vramUsedBytes = hasUsed ? used : 0;
            out.vramTotalBytes = total;
            out.vramFreeBytes = hasFree ? freeBytes : (total > out.vramUsedBytes ? total - out.vramUsedBytes : 0);
            any = YES;
        }
    }

    uint64_t gartUsed = 0, gartSize = 0, gartFree = 0;
    if (dictU64(stats, @"gartUsedBytes", &gartUsed)) {
        out.gartUsedBytes = gartUsed;
        if (dictU64(stats, @"gartSizeBytes", &gartSize)) {
            out.gartTotalBytes = gartSize;
        } else if (dictU64(stats, @"gartFreeBytes", &gartFree)) {
            out.gartTotalBytes = gartUsed + gartFree;
        }
        out.gartValid = out.gartTotalBytes > 0;
        any = YES;
    }

    if (dictDouble(stats, @"GPU Core Clock(MHz)", &d) || dictDouble(stats, @"GPU Core Clock", &d)) {
        out.coreClockValid = YES;
        out.coreClockMhz = d;
        any = YES;
    }
    if (dictDouble(stats, @"GPU Memory Clock", &d) || dictDouble(stats, @"GPU Memory Clock(MHz)", &d)) {
        out.memClockValid = YES;
        out.memClockMhz = d;
        any = YES;
    }
    if (dictDouble(stats, @"Temperature(C)", &d)) {
        out.tempValid = YES;
        out.tempC = d;
        any = YES;
    }
    if (dictDouble(stats, @"GPU Power(mW)", &d)) {
        out.powerValid = YES;
        out.powerW = d / 1000.0;
        any = YES;
    }
    if (dictDouble(stats, @"Total Power(W)", &d)) {
        out.totalPowerValid = YES;
        out.totalPowerW = d;
        any = YES;
    }
    out.valid = any;
    return out;
}

static BOOL numberFromDisplayParam(id value, double *out) {
    if (![value isKindOfClass:[NSDictionary class]]) return ErhaiRegDouble(value, out);
    double v = 0, max = 0, min = 0;
    if (!ErhaiRegDouble(((NSDictionary *)value)[@"value"], &v) ||
        !ErhaiRegDouble(((NSDictionary *)value)[@"max"], &max)) return NO;
    ErhaiRegDouble(((NSDictionary *)value)[@"min"], &min);
    if (max <= min) return NO;
    *out = erhai_clamp_percent(100.0 * (v - min) / (max - min));
    return YES;
}

// NullArcStatus: PhxAMDFB reports the active panel refresh and PhxFBBacklightDiag the backlight level.
static BOOL readPhxDisplay(double *outHz, double *outBrightness) {
    io_service_t fb = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxAMDFB"));
    if (!fb) return NO;
    BOOL any = NO;
    if (outHz) {
        int64_t mhz = 0;
        if (ErhaiRegInt(ErhaiRegProperty(fb, @"PhxFBDrrActiveRefreshMilliHz"), &mhz) && mhz > 0) {
            *outHz = (double)mhz / 1000.0;
            any = YES;
        }
    }
    if (outBrightness) {
        NSString *diag = ErhaiRegString(ErhaiRegProperty(fb, @"PhxFBBacklightDiag"));
        double pct = 0;
        if (diag && erhai_parse_backlight_diag(diag.UTF8String, &pct)) {
            *outBrightness = pct;
            any = YES;
        }
    }
    IOObjectRelease(fb);
    return any;
}

static BOOL readDisplayParamBrightness(double *outPct) {
    static const char *const classes[] = { "AppleBacklightDisplay", "IODisplay" };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(classes[i]));
        if (!svc) continue;
        NSDictionary *params = ErhaiRegProperty(svc, @"IODisplayParameters");
        double pct = 0;
        BOOL ok = [params isKindOfClass:[NSDictionary class]] &&
                  numberFromDisplayParam(params[@"brightness"], &pct);
        IOObjectRelease(svc);
        if (ok) {
            *outPct = pct;
            return YES;
        }
    }
    return NO;
}

static BOOL regInt(io_service_t svc, NSString *key, int64_t *out) {
    return ErhaiRegInt(ErhaiRegProperty(svc, key), out);
}

static BOOL regBool(io_service_t svc, NSString *key, BOOL *out) {
    int64_t v = 0;
    if (!regInt(svc, key, &v)) return NO;
    *out = v != 0;
    return YES;
}

// A maximum or limit of 0 or less means none is set.
static BOOL readLimit(ErhaiSource *source, double *value, NSUInteger index) {
    return [source read:value at:index] && *value > 0.0;
}

@implementation ErhaiMetricsCollector {
    ErhaiProfile *_profile;
    host_t _host;
    vm_size_t _pageSize;
    uint64_t _totalMemBytes;

    BOOL _havePrevCpu;
    ErhaiCpuSample _lastCpuSample;
    unsigned _physicalCount;
    unsigned _prevCoreCount;
    uint32_t _prevCoreTicks[kErhaiMaxCpuCores][CPU_STATE_MAX];

    uint8_t *_netBuf;
    size_t _netBufCap;
    BOOL _haveNetSample;
    uint64_t _prevNetNs;
    uint64_t _cumulativeRx;
    uint64_t _cumulativeTx;
    unsigned _prevIfCount;
    ErhaiIfCounter _prevIfs[kErhaiMaxTrackedIfs];
    ErhaiNetSample _lastNetSample;
    unsigned _ifKindCount;
    ErhaiIfKind _ifKinds[kErhaiMaxTrackedIfs];

    unsigned _perfLevelCount;
    unsigned _perfLevelCores[kErhaiMaxClusters];
    time_t _bootTime;
    BOOL _displayRead;
    BOOL _displayValid;
    uint32_t _displayWidthPx;
    uint32_t _displayHeightPx;
    double _displayRefreshHz;
    int64_t _designCapacity;

    ErhaiSource *_clusterFreq;
    ErhaiSource *_clusterMaxFreq;
    ErhaiSource *_clusterLimitFreq;
    ErhaiSource *_cpuTemp;
    ErhaiSource *_speedLimit;
    ErhaiSource *_gpuMaxFreq;
    ErhaiSource *_gpuLimitFreq;
    ErhaiSource *_gpuIrq;
    ErhaiSource *_gpuTemp;
    ErhaiSource *_skinTemp;
    ErhaiSource *_refreshRate;
    ErhaiSource *_brightness;

    ErhaiService *_battery;
}

- (instancetype)initWithProfile:(ErhaiProfile *)profile {
    self = [super init];
    if (!self) return nil;
    _profile = profile;
    _host = mach_host_self();
    _pageSize = 4096;
    (void)host_page_size(_host, &_pageSize);
    (void)readSysctlU64("hw.memsize", &_totalMemBytes);

    NSMutableArray *names = [NSMutableArray array];
    int levels = 0;
    if (readSysctlInt("hw.nperflevels", &levels) && levels > 0) {
        if (levels > kErhaiMaxClusters) levels = kErhaiMaxClusters;
        for (int i = 0; i < levels; ++i) {
            char key[64];
            snprintf(key, sizeof(key), "hw.perflevel%d.physicalcpu", i);
            int cores = 0;
            if (!readSysctlInt(key, &cores) || cores <= 0) break;
            snprintf(key, sizeof(key), "hw.perflevel%d.name", i);
            [names addObject:readSysctlString(key) ?: @""];
            _perfLevelCores[_perfLevelCount++] = (unsigned)cores;
        }
    }
    _clusterNames = profile.clusterNames.count > 0 ? profile.clusterNames : [names copy];
    _machineName = readMachineName();
    _gpuName = [[profile source:kErhaiSlotGpuName] string] ?: readAcceleratorModel();
    int phys = 0;
    if (readSysctlInt("hw.physicalcpu", &phys) && phys > 0) {
        _physicalCount = (unsigned)phys;
    } else if (readSysctlInt("hw.perflevel0.physicalcpu", &phys) && phys > 0) {
        _physicalCount = (unsigned)phys;
    }

    _clusterFreq = [profile source:kErhaiSlotClusterFreq];
    _clusterMaxFreq = [profile source:kErhaiSlotClusterMaxFreq];
    _clusterLimitFreq = [profile source:kErhaiSlotClusterLimitFreq];
    _cpuTemp = [profile source:kErhaiSlotCpuTemp];
    _speedLimit = [profile source:kErhaiSlotCpuSpeedLimit];
    _gpuMaxFreq = [profile source:kErhaiSlotGpuMaxFreq];
    _gpuLimitFreq = [profile source:kErhaiSlotGpuLimitFreq];
    _gpuIrq = [profile source:kErhaiSlotGpuIrq];
    _gpuTemp = [profile source:kErhaiSlotGpuTemp];
    _skinTemp = [profile source:kErhaiSlotSkinTemp];
    _refreshRate = [profile source:kErhaiSlotRefreshRate];
    _brightness = [profile source:kErhaiSlotBrightness];
    _battery = [[ErhaiService alloc] initWithClass:@"AppleSmartBattery"];
    _kernelRelease = readSysctlString("kern.osrelease");
    struct timeval bt = {0};
    size_t btSize = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &btSize, NULL, 0) == 0) _bootTime = bt.tv_sec;
    return self;
}

- (void)dealloc {
    if (_host) mach_port_deallocate(mach_task_self(), _host);
    free(_netBuf);
}

// The profile's controller classes first, then the System Configuration type; an Ethernet below a USB host is USB.
- (ErhaiNetLinkKind)classifyInterface:(const char *)name {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, name));
    __block ErhaiNetLinkKind kind = ErhaiNetLinkNone;
    if (svc) {
        [_profile.networkClasses enumerateKeysAndObjectsUsingBlock:^(NSString *cls, NSNumber *k, BOOL *stop) {
            if (ErhaiRegConformsUpward(svc, cls.UTF8String)) {
                kind = (ErhaiNetLinkKind)k.integerValue;
                *stop = YES;
            }
        }];
    }
    if (kind == ErhaiNetLinkNone) {
        NSString *bsd = [NSString stringWithUTF8String:name];
        NSArray *all = CFBridgingRelease(SCNetworkInterfaceCopyAll());
        for (id obj in all) {
            SCNetworkInterfaceRef iface = (__bridge SCNetworkInterfaceRef)obj;
            if (![bsd isEqualToString:(__bridge NSString *)SCNetworkInterfaceGetBSDName(iface)]) continue;
            CFStringRef type = SCNetworkInterfaceGetInterfaceType(iface);
            if (CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) kind = ErhaiNetLinkWiFi;
            else if (CFEqual(type, kSCNetworkInterfaceTypeWWAN)) kind = ErhaiNetLinkCellular;
            break;
        }
    }
    if (kind == ErhaiNetLinkNone) {
        kind = svc && ErhaiRegConformsUpward(svc, "IOUSBHostDevice") ? ErhaiNetLinkUSB : ErhaiNetLinkEthernet;
    }
    if (svc) IOObjectRelease(svc);
    return kind;
}

- (ErhaiNetLinkKind)kindOfInterface:(const char *)name index:(uint16_t)index {
    for (unsigned i = 0; i < _ifKindCount; ++i) {
        if (_ifKinds[i].index == index && strcmp(_ifKinds[i].name, name) == 0) return _ifKinds[i].kind;
    }
    ErhaiNetLinkKind kind = [self classifyInterface:name];
    ErhaiIfKind *slot = &_ifKinds[_ifKindCount < kErhaiMaxTrackedIfs ? _ifKindCount++ : kErhaiMaxTrackedIfs - 1];
    slot->index = index;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->kind = kind;
    return kind;
}

- (ErhaiCpuSample)sampleCpu {
    ErhaiCpuSample out = {0};
    out.physicalCount = _physicalCount;
    natural_t cpuCount = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(_host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo || cpuCount == 0) return out;

    unsigned stored = cpuCount < (natural_t)kErhaiMaxCpuCores ? (unsigned)cpuCount : (unsigned)kErhaiMaxCpuCores;
    uint32_t curTicks[kErhaiMaxCpuCores][CPU_STATE_MAX];
    memset(curTicks, 0, sizeof(curTicks));
    for (natural_t i = 0; i < cpuCount; ++i) {
        const integer_t *ticks = &cpuInfo[(size_t)i * CPU_STATE_MAX];
        if (i < stored) {
            for (int s = 0; s < CPU_STATE_MAX; ++s) curTicks[i][s] = (uint32_t)ticks[s];
        }
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)numCpuInfo * sizeof(integer_t));
    out.logicalCount = stored;

    if (_havePrevCpu) {
        // Sum modular 32-bit tick deltas per logical CPU so a single counter wrap never underflows.
        uint64_t dUser = 0, dSys = 0, dIdle = 0;
        for (unsigned i = 0; i < stored; ++i) {
            double pct = -1.0;
            if (i < _prevCoreCount) {
                dUser += (uint64_t)(uint32_t)(curTicks[i][CPU_STATE_USER] - _prevCoreTicks[i][CPU_STATE_USER]) +
                         (uint64_t)(uint32_t)(curTicks[i][CPU_STATE_NICE] - _prevCoreTicks[i][CPU_STATE_NICE]);
                dSys += (uint64_t)(uint32_t)(curTicks[i][CPU_STATE_SYSTEM] - _prevCoreTicks[i][CPU_STATE_SYSTEM]);
                dIdle += (uint64_t)(uint32_t)(curTicks[i][CPU_STATE_IDLE] - _prevCoreTicks[i][CPU_STATE_IDLE]);
                pct = erhai_cpu_core_percent(_prevCoreTicks[i][CPU_STATE_USER],
                                             _prevCoreTicks[i][CPU_STATE_NICE],
                                             _prevCoreTicks[i][CPU_STATE_SYSTEM],
                                             _prevCoreTicks[i][CPU_STATE_IDLE],
                                             curTicks[i][CPU_STATE_USER],
                                             curTicks[i][CPU_STATE_NICE],
                                             curTicks[i][CPU_STATE_SYSTEM],
                                             curTicks[i][CPU_STATE_IDLE]);
            }
            if (pct >= 0.0) out.corePercent[i] = pct;
            else if (_lastCpuSample.coreLoadValid && i < _lastCpuSample.logicalCount) out.corePercent[i] = _lastCpuSample.corePercent[i];
        }
        uint64_t dTot = dUser + dSys + dIdle;
        if (dTot == 0) {
            out = _lastCpuSample;
            out.physicalCount = _physicalCount;
            out.logicalCount = stored;
        } else {
            out.userPercent   = 100.0 * (double)dUser / (double)dTot;
            out.systemPercent = 100.0 * (double)dSys / (double)dTot;
            out.totalPercent  = 100.0 * (double)(dUser + dSys) / (double)dTot;
            out.valid = YES;
            out.coreLoadValid = stored > 0;
            _lastCpuSample = out;
        }
    }
    memcpy(_prevCoreTicks, curTicks, (size_t)stored * sizeof(curTicks[0]));
    _prevCoreCount = stored;
    _havePrevCpu = YES;
    return out;
}

- (ErhaiMemSample)sampleMemory {
    ErhaiMemSample out = {0};
    out.totalBytes = _totalMemBytes;
    vm_statistics64_data_t vm = {0};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    kern_return_t kr = host_statistics64(_host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (kr != KERN_SUCCESS) return out;

    uint64_t appPages = vm.internal_page_count > vm.purgeable_count
        ? (vm.internal_page_count - vm.purgeable_count) : 0;
    uint64_t wiredPages = vm.wire_count;
    uint64_t compPages = vm.compressor_page_count;

    out.appBytes = appPages * (uint64_t)_pageSize;
    out.wiredBytes = wiredPages * (uint64_t)_pageSize;
    out.compressedBytes = compPages * (uint64_t)_pageSize;
    out.usedBytes = (appPages + wiredPages + compPages) * (uint64_t)_pageSize;
    if (out.totalBytes > 0) {
        double pct = 100.0 * (double)out.usedBytes / (double)out.totalBytes;
        out.usedPercent = erhai_clamp_percent(pct);
    }
    out.valid = YES;
    return out;
}

- (ErhaiNetSample)sampleNetwork {
    uint64_t nowNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_haveNetSample && nowNs >= _prevNetNs && (nowNs - _prevNetNs) < 50000000ULL) {
        return _lastNetSample;
    }

    ErhaiNetSample out = {0};

    int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
    size_t len = 0;
    BOOL sysctlOk = NO;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t needed = 0;
        if (sysctl(mib, 6, NULL, &needed, NULL, 0) != 0 || needed == 0) {
            return _haveNetSample ? _lastNetSample : out;
        }
        size_t targetCap = needed + (needed >> 2) + 2048;
        if (attempt > 0 && _netBufCap * 2 > targetCap) {
            targetCap = _netBufCap * 2;
        }
        if (targetCap > _netBufCap) {
            uint8_t *nb = (uint8_t *)realloc(_netBuf, targetCap);
            if (!nb) return _haveNetSample ? _lastNetSample : out;
            _netBuf = nb;
            _netBufCap = targetCap;
        }
        len = _netBufCap;
        if (sysctl(mib, 6, _netBuf, &len, NULL, 0) == 0 && len > 0) {
            sysctlOk = YES;
            break;
        }
        if (errno != ENOMEM) {
            return _haveNetSample ? _lastNetSample : out;
        }
    }
    if (!sysctlOk) {
        return _haveNetSample ? _lastNetSample : out;
    }

    ErhaiIfCounter curIfs[kErhaiMaxTrackedIfs];
    unsigned curIfCount = 0;
    uint64_t tickDeltaRx = 0;
    uint64_t tickDeltaTx = 0;
    uint64_t totalRxPkts = 0;
    uint64_t totalTxPkts = 0;
    uint64_t totalErrs = 0;

    int bestRank = 0;
    uint64_t bestTraffic = 0;
    ErhaiNetLinkKind bestKind = ErhaiNetLinkNone;
    char bestName[16] = {0};

    size_t off = 0;
    const size_t minDlOffset = sizeof(struct if_msghdr2) + offsetof(struct sockaddr_dl, sdl_data);
    ErhaiRtMsgView view;
    while (erhai_rtmsg_next(_netBuf, len, &off, &view)) {
        if (view.type == RTM_IFINFO2 && view.msglen >= minDlOffset) {
            struct if_msghdr2 ifm2;
            memcpy(&ifm2, view.payload, sizeof(ifm2));
            const int reqFlags = IFF_UP | IFF_RUNNING;
            if ((ifm2.ifm_flags & reqFlags) == reqFlags && !(ifm2.ifm_flags & IFF_LOOPBACK)) {
                char ifname[16];
                if (erhai_extract_rt_ifname(view.payload, view.msglen,
                                            sizeof(struct if_msghdr2),
                                            offsetof(struct sockaddr_dl, sdl_family),
                                            offsetof(struct sockaddr_dl, sdl_nlen),
                                            offsetof(struct sockaddr_dl, sdl_data),
                                            AF_LINK, ifname, sizeof(ifname)) &&
                    erhai_is_counted_net_interface(ifname)) {
                    uint64_t ib = ifm2.ifm_data.ifi_ibytes;
                    uint64_t ob = ifm2.ifm_data.ifi_obytes;
                    totalRxPkts += ifm2.ifm_data.ifi_ipackets;
                    totalTxPkts += ifm2.ifm_data.ifi_opackets;
                    totalErrs += ifm2.ifm_data.ifi_ierrors + ifm2.ifm_data.ifi_oerrors;
                    uint64_t ifDelta = 0;

                    if (_haveNetSample) {
                        for (unsigned p = 0; p < _prevIfCount; ++p) {
                            if (_prevIfs[p].index == ifm2.ifm_index &&
                                strcmp(_prevIfs[p].name, ifname) == 0) {
                                uint64_t dRx = ib >= _prevIfs[p].ibytes ? (ib - _prevIfs[p].ibytes) : 0;
                                uint64_t dTx = ob >= _prevIfs[p].obytes ? (ob - _prevIfs[p].obytes) : 0;
                                tickDeltaRx += dRx;
                                tickDeltaTx += dTx;
                                ifDelta = dRx + dTx;
                                break;
                            }
                        }
                    }

                    if (curIfCount < kErhaiMaxTrackedIfs) {
                        ErhaiIfCounter *slot = &curIfs[curIfCount++];
                        slot->index = ifm2.ifm_index;
                        memcpy(slot->name, ifname, sizeof(slot->name));
                        slot->ibytes = ib;
                        slot->obytes = ob;
                    }

                    ErhaiNetLinkKind kind = [self kindOfInterface:ifname index:ifm2.ifm_index];
                    // Prefer an interface carrying live packets or real received frames over an empty stub en0.
                    int rank = (ifDelta > 0) ? 4 : ((ib > 0) ? (kind == ErhaiNetLinkWiFi ? 3 : 2) : 1);
                    if (rank > bestRank || (rank == bestRank && ifDelta > bestTraffic)) {
                        bestRank = rank;
                        bestTraffic = ifDelta;
                        bestKind = kind;
                        memcpy(bestName, ifname, sizeof(bestName));
                    }
                }
            }
        }
    }

    uint64_t prevCumRx = _cumulativeRx;
    uint64_t prevCumTx = _cumulativeTx;
    _cumulativeRx += tickDeltaRx;
    _cumulativeTx += tickDeltaTx;

    double dtSec = (_haveNetSample && nowNs > _prevNetNs) ? (double)(nowNs - _prevNetNs) / 1e9 : 0.0;
    out.valid = YES;
    out.activeLink = curIfCount > 0;
    out.primaryKind = out.activeLink ? bestKind : ErhaiNetLinkNone;
    memcpy(out.primaryInterface, bestName, sizeof(out.primaryInterface));
    if (_haveNetSample && dtSec <= 15.0) {
        out.rxBytesPerSec = erhai_compute_net_rate(prevCumRx, _cumulativeRx, dtSec);
        out.txBytesPerSec = erhai_compute_net_rate(prevCumTx, _cumulativeTx, dtSec);
    } else {
        out.rxBytesPerSec = 0;
        out.txBytesPerSec = 0;
    }
    out.sessionRxBytes = _cumulativeRx;
    out.sessionTxBytes = _cumulativeTx;
    out.totalRxPackets = totalRxPkts;
    out.totalTxPackets = totalTxPkts;
    out.totalErrors = totalErrs;

    _prevIfCount = curIfCount;
    if (curIfCount > 0) {
        memcpy(_prevIfs, curIfs, (size_t)curIfCount * sizeof(ErhaiIfCounter));
    }
    _prevNetNs = nowNs;
    _haveNetSample = YES;
    _lastNetSample = out;
    return out;
}

- (void)sampleAddressInto:(ErhaiPanelDetails *)out primaryInterface:(const char *)primaryIf {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return;
    int bestRank = 0;
    for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        if (!erhai_is_counted_net_interface(ifa->ifa_name)) continue;
        char ip[INET_ADDRSTRLEN] = {0};
        if (!inet_ntop(AF_INET, &((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip, sizeof(ip))) continue;
        BOOL routable = strncmp(ip, "169.254.", 8) != 0;
        BOOL primary = primaryIf && strcmp(ifa->ifa_name, primaryIf) == 0;
        int rank = (primary ? 2 : 0) + (routable ? 1 : 0) + 1;
        if (rank <= bestRank) continue;
        bestRank = rank;
        snprintf(out->addressInterface, sizeof(out->addressInterface), "%s", ifa->ifa_name);
        snprintf(out->address, sizeof(out->address), "%s", ip);
    }
    freeifaddrs(ifap);
}

- (void)sampleClustersInto:(ErhaiPanelDetails *)out {
    if (!(out->available & ErhaiAvailableClusterFreq)) {
        out->clusterCount = _perfLevelCount;
        for (unsigned i = 0; i < _perfLevelCount; ++i) out->clusters[i].cores = _perfLevelCores[i];
        return;
    }
    NSUInteger n = MIN([_clusterFreq count], (NSUInteger)kErhaiMaxClusters);
    double order[kErhaiMaxClusters];
    for (NSUInteger d = 0; d < n; ++d) {
        ErhaiClusterInfo *c = &out->clusters[d];
        double max = 0;
        c->freqValid = [_clusterFreq read:&c->mhz at:d];
        BOOL hasMax = readLimit(_clusterMaxFreq, &max, d);
        if (!readLimit(_clusterLimitFreq, &c->limitMhz, d)) c->limitMhz = hasMax ? max : 0.0;
        order[d] = hasMax ? max : c->mhz;
    }
    // Fastest first, the order of hw.perflevelN and of the profile's names.
    for (NSUInteger i = 0; i < n; ++i) {
        for (NSUInteger j = i + 1; j < n; ++j) {
            if (order[j] > order[i]) {
                double o = order[i]; order[i] = order[j]; order[j] = o;
                ErhaiClusterInfo t = out->clusters[i]; out->clusters[i] = out->clusters[j]; out->clusters[j] = t;
            }
        }
    }
    out->clusterCount = (unsigned)n;
    for (unsigned i = 0; i < n; ++i) out->clusters[i].cores = _perfLevelCount == n ? _perfLevelCores[i] : 0;
}

- (void)displayChanged {
    _displayRead = NO;
}

- (void)readDisplay {
    _displayRead = YES;
    _displayValid = NO;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (!mode) return;
    _displayWidthPx = (uint32_t)CGDisplayModeGetPixelWidth(mode);
    _displayHeightPx = (uint32_t)CGDisplayModeGetPixelHeight(mode);
    _displayRefreshHz = CGDisplayModeGetRefreshRate(mode);
    _displayValid = _displayWidthPx > 0 && _displayHeightPx > 0;
    CGDisplayModeRelease(mode);
}

- (ErhaiGpuSample)sampleGpu {
    io_service_t accel = copyAcceleratorService();
    if (!accel) return (ErhaiGpuSample){0};
    NSDictionary *stats = ErhaiRegProperty(accel, @"PerformanceStatistics");
    uint64_t vramTotalMB = 0;
    io_registry_entry_t cur = accel;
    IOObjectRetain(cur);
    for (int depth = 0; cur && depth < 6; ++depth) {
        int64_t mb = 0;
        if (vramTotalMB == 0 && ErhaiRegInt(ErhaiRegProperty(cur, @"VRAM,totalMB"), &mb) && mb > 0) {
            vramTotalMB = (uint64_t)mb;
        }
        io_registry_entry_t parent = 0;
        if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS) {
            IOObjectRelease(cur);
            cur = 0;
            break;
        }
        IOObjectRelease(cur);
        cur = parent;
    }
    if (cur) IOObjectRelease(cur);
    IOObjectRelease(accel);
    return ErhaiParseGpuPerformanceStatistics(stats, vramTotalMB);
}

- (ErhaiNullArcSample)sampleNullArc {
    ErhaiNullArcSample out = {0};
    int iv = 0;
    int64_t v = 0;

    // Phoenix PMU temperatures are centi-degrees C (debug.phx_pm_soc_temp = 4750 -> 47.5 C).
    if (readSysctlInt("debug.phx_pm_soc_temp", &iv)) {
        out.present = YES;
        out.cpuTempValid = YES;
        out.cpuTempC = (double)iv / 100.0;
    }
    if (readSysctlInt("debug.phx_pm_gfx_temp", &iv)) {
        out.present = YES;
        out.gfxTempValid = YES;
        out.gfxTempC = (double)iv / 100.0;
    }
    // The SMU13 StapmCurrentLimit/StapmOpnLimit sysctls keep an _mw suffix but report WATTS on Phoenix
    // (verified in src/phxbringup/core/phx_ip.h and live: 8 / 54 W for a 50 W sustained limit).
    int64_t stapmCur = 0, stapmOpn = 0;
    BOOL hasStapmCur = readSysctlI64("debug.phx_pm_stapm_cur_mw", &stapmCur);
    BOOL hasStapmOpn = readSysctlI64("debug.phx_pm_stapm_opn_mw", &stapmOpn);
    if (hasStapmCur || hasStapmOpn) {
        out.present = YES;
        out.stapmValid = YES;
        out.stapmCurW = hasStapmCur ? (double)stapmCur : 0.0;
        out.stapmOpnW = hasStapmOpn ? (double)stapmOpn : 0.0;
    }
    // CurrentSocketPower is milliwatts (debug.phx_pm_socket_mw = 4750 -> 4.75 W).
    if (readSysctlI64("debug.phx_pm_socket_mw", &v)) {
        out.present = YES;
        out.socketValid = YES;
        out.socketW = (double)v / 1000.0;
    }

    int64_t supported = 0, disarmed = 0, applies = 0;
    BOOL hasSupported = readSysctlI64("debug.phx_pmf_supported", &supported);
    BOOL hasDisarmed = readSysctlI64("debug.phx_pmf_disarmed", &disarmed);
    if (hasSupported || hasDisarmed) {
        out.present = YES;
        out.pmfValid = YES;
        out.pmfSupported = hasSupported && supported != 0;
        out.pmfDisarmed = hasDisarmed && disarmed != 0;
    }
    if (readSysctlI64("debug.phx_pmf_applies", &applies)) {
        out.present = YES;
        out.pmfValid = YES;
        out.pmfAppliesValid = YES;
        out.pmfApplies = applies > 0 ? (uint64_t)applies : 0;
    }
    if (readSysctlI64("debug.phx_pm_throttler", &v)) {
        out.present = YES;
        out.throttlerValid = YES;
        out.throttler = v;
    }

    if (readSysctlI64("debug.phx_cppc_boost", &v)) {
        out.present = YES;
        out.cppcBoostValid = YES;
        out.cppcBoost = v;
    }
    if (readSysctlI64("debug.phx_cppc_max", &v)) {
        out.present = YES;
        out.cppcMaxValid = YES;
        out.cppcMax = v;
    }
    if (readSysctlI64("debug.phx_cppc_epp", &v)) {
        out.present = YES;
        out.cppcEppValid = YES;
        out.cppcEpp = v;
    }

    double hz = 0, brightness = -1;
    if (readPhxDisplay(&hz, &brightness)) {
        out.present = YES;
        if (hz > 0) {
            out.refreshValid = YES;
            out.refreshHz = hz;
        }
        if (brightness >= 0) {
            out.brightnessValid = YES;
            out.brightnessPct = brightness;
        }
    }
    if (readSysctlI64("debug.phxfb_zerocopy", &v)) {
        out.present = YES;
        out.zerocopyValid = YES;
        out.zerocopy = v;
    }
    if (readSysctlI64("debug.phxfb_zc_async", &v)) {
        out.present = YES;
        out.asyncZcValid = YES;
        out.asyncZc = v;
    }
    if (readSysctlI64("debug.phxfb_hwcursor", &v)) {
        out.present = YES;
        out.hwCursorValid = YES;
        out.hwCursor = v;
    }
    if (readSysctlI64("debug.phx_vcn_gpuvm", &v)) {
        out.present = YES;
        out.vcnGpuvmValid = YES;
        out.vcnGpuvm = v;
    }
    if (readSysctlI64("debug.phx_vcn_errors", &v)) {
        out.present = YES;
        out.vcnErrorsValid = YES;
        out.vcnErrors = v;
    }
    if (readSysctlI64("debug.phx_vcn_resets", &v)) {
        out.present = YES;
        out.vcnResetsValid = YES;
        out.vcnResets = v;
    }

    static const char *const faultNames[kErhaiFaultCount] = {
        "debug.phx_pm_errors",
        "debug.phx_hang_kills",
        "debug.phx_soft_resets",
        "debug.phx_uma_vram_faults",
        "debug.phxfb_zc_faults",
        "debug.phx_vcn_errors",
        "debug.phx_vcn_resets",
    };
    BOOL anyFault = NO;
    for (unsigned i = 0; i < kErhaiFaultCount; ++i) {
        if (!readSysctlI64(faultNames[i], &v)) continue;
        out.present = YES;
        out.faultPresent[i] = YES;
        out.faultCounters[i] = v > 0 ? (uint64_t)v : 0;
        out.faultTotal += out.faultCounters[i];
        anyFault = YES;
    }
    out.faultsValid = anyFault;
    return out;
}

- (ErhaiPanelDetails)sampleDetails:(ErhaiDetail)what primaryInterface:(const char *)primaryIf {
    ErhaiPanelDetails out = {0};
    if ([_clusterFreq count]) out.available |= ErhaiAvailableClusterFreq;
    if ([_cpuTemp count]) out.available |= ErhaiAvailableCpuTemp;
    if ([_speedLimit count]) out.available |= ErhaiAvailableSpeedLimit;
    if ([_gpuMaxFreq count]) out.available |= ErhaiAvailableGpuFreq;

    if (what & ErhaiDetailClusters) [self sampleClustersInto:&out];
    if (what & ErhaiDetailCpuTemp) out.cpuTempValid = [_cpuTemp read:&out.cpuTempC];
    if (what & ErhaiDetailSpeedLimit) out.speedLimitValid = readLimit(_speedLimit, &out.speedLimitPct, 0);

    if (what & ErhaiDetailLoad) {
        out.loadValid = getloadavg(out.load, 3) >= 3;
    }

    if (what & ErhaiDetailMemory) {
        struct xsw_usage xsw = {0};
        size_t xswSize = sizeof(xsw);
        if (sysctlbyname("vm.swapusage", &xsw, &xswSize, NULL, 0) == 0 && xswSize >= sizeof(xsw)) {
            out.swapValid = YES;
            out.swapUsedBytes = xsw.xsu_used;
        }
        int pressure = 0;
        if (readSysctlInt("kern.memorystatus_vm_pressure_level", &pressure)) {
            out.pressureValid = YES;
            out.pressureLevel = pressure;
        }
    }

    if (what & ErhaiDetailAddresses) [self sampleAddressInto:&out primaryInterface:primaryIf];

    if (what & ErhaiDetailHardware) {
        out.gpuFreqValid = readLimit(_gpuMaxFreq, &out.gpuMaxMhz, 0);
        if (!readLimit(_gpuLimitFreq, &out.gpuLimitMhz, 0)) out.gpuLimitMhz = 0.0;
        double irq = 0;
        out.gpuIrqActive = [_gpuIrq read:&irq] && irq != 0;
        out.gpuTempValid = [_gpuTemp read:&out.gpuTempC];
        out.skinTempValid = [_skinTemp read:&out.skinTempC];

        if (!_displayRead) [self readDisplay];
        out.displayValid = _displayValid;
        out.displayWidthPx = _displayWidthPx;
        out.displayHeightPx = _displayHeightPx;
        out.displayRefreshHz = _displayRefreshHz;
        double hz = 0;
        if ([_refreshRate read:&hz] && hz > 0) out.displayRefreshHz = hz;
        if (out.displayRefreshHz < 1.0) {
            double phxHz = 0;
            if (readPhxDisplay(&phxHz, NULL) && phxHz > 0) out.displayRefreshHz = phxHz;
        }
        out.brightnessValid = [_brightness read:&out.brightnessPct];
        if (!out.brightnessValid) {
            double pct = 0;
            if (readPhxDisplay(NULL, &pct)) {
                out.brightnessValid = YES;
                out.brightnessPct = pct;
            } else if (readDisplayParamBrightness(&pct)) {
                out.brightnessValid = YES;
                out.brightnessPct = pct;
            }
        }

        struct statfs fs;
        if (statfs("/System/Volumes/Data", &fs) == 0 || statfs("/", &fs) == 0) {
            uint64_t total = (uint64_t)fs.f_blocks * fs.f_bsize;
            uint64_t avail = (uint64_t)fs.f_bavail * fs.f_bsize;
            out.storageValid = total > 0;
            out.storageTotalBytes = total;
            out.storageUsedBytes = total > avail ? total - avail : 0;
        }
        time_t now = time(NULL);
        if (_bootTime > 0 && now > _bootTime) out.uptimeSeconds = (uint64_t)(now - _bootTime);
    }
    return out;
}

- (ErhaiPowerSample)readPowerFull:(BOOL)full {
    ErhaiPowerSample out = {0};
    io_service_t batt = _battery.service;
    if (!batt) return out;

    BOOL rawExt = NO, ext = NO;
    BOOL hasRawExt = regBool(batt, @"AppleRawExternalConnected", &rawExt);
    BOOL hasExt = regBool(batt, @kIOPMPSExternalConnectedKey, &ext);
    out.online = hasRawExt ? rawExt : ext;
    regBool(batt, @kIOPMPSIsChargingKey, &out.charging);
    regBool(batt, @"FullyCharged", &out.fullyCharged);
    BOOL installed = YES;
    out.batteryInstalled = regBool(batt, @kIOPMPSBatteryInstalledKey, &installed) ? installed : YES;

    NSDictionary *tel = ErhaiRegProperty(batt, @"PowerTelemetryData");
    int64_t vin = 0, iin = 0, pin = 0, pbatt = 0, load = 0;
    BOOL telemetry = NO;
    if ([tel isKindOfClass:[NSDictionary class]]) {
        if (ErhaiRegInt(tel[@"SystemVoltageIn"], &vin) && vin > 0) out.inputMv = (uint32_t)vin;
        if (ErhaiRegInt(tel[@"SystemCurrentIn"], &iin) && iin > 0) out.inputMa = (uint32_t)iin;
        BOOL hasPin = ErhaiRegInt(tel[@"SystemPowerIn"], &pin);
        BOOL hasBatt = ErhaiRegInt(tel[@"BatteryPower"], &pbatt);
        BOOL hasLoad = ErhaiRegInt(tel[@"SystemLoad"], &load);
        telemetry = hasPin || hasBatt || hasLoad;
    }
    out.valid = hasRawExt || hasExt || telemetry;

    int64_t adapterWatts = 0;
    if (full) {
        int64_t cur = 0, max = 100, volt = 0, amp = 0, temp = 0, ttf = 0, tte = 0, fullCap = 0, cycles = 0;
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCurrentCapacityKey, &cur)) {
            out.percent = (int)(regInt(batt, @kIOPMPSMaxCapacityKey, &max) && max > 0 && max != 100
                                ? (cur * 100 + max / 2) / max : cur);
            out.percent = MAX(0, MIN(100, out.percent));
            out.valid = YES;
        }
        if (regInt(batt, @kIOPMPSVoltageKey, &volt) && volt > 0) out.voltageMv = (int)volt;
        if (regInt(batt, @"InstantAmperage", &amp) || regInt(batt, @kIOPMPSAmperageKey, &amp)) out.amperageMa = (int)amp;
        if (regInt(batt, @"Temperature", &temp)) {
            out.temperatureC = (double)temp / 100.0;
            out.temperatureValid = out.temperatureC > -40.0 && out.temperatureC < 120.0;
        }
        // 65535 is the gauge's "not known".
        if (regInt(batt, @"AvgTimeToFull", &ttf) && ttf > 0 && ttf < 65535) out.timeToFullMin = (unsigned)ttf;
        if (regInt(batt, @"AvgTimeToEmpty", &tte) && tte > 0 && tte < 65535) out.timeToEmptyMin = (unsigned)tte;
        // Health: the full charge capacity over the design capacity, in mAh. Apple silicon publishes MaxCapacity as
        // a percentage, so the mAh is NominalChargeCapacity or AppleRawMaxCapacity there.
        if (out.batteryInstalled && !_designCapacity) regInt(batt, @kIOPMPSDesignCapacityKey, &_designCapacity);
        if (_designCapacity > 0 &&
            (regInt(batt, @"NominalChargeCapacity", &fullCap) || regInt(batt, @"AppleRawMaxCapacity", &fullCap) ||
             (regInt(batt, @kIOPMPSMaxCapacityKey, &fullCap) && fullCap > 100)) && fullCap > 0) {
            out.healthValid = YES;
            out.healthPct = MIN(100.0, 100.0 * (double)fullCap / (double)_designCapacity);
        }
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCycleCountKey, &cycles) && cycles >= 0) {
            out.cyclesValid = YES;
            out.cycleCount = (unsigned)cycles;
        }
    }
    // Every read, so the menu bar and the panel judge fast charging alike.
    NSDictionary *adapter = out.online ? ErhaiRegProperty(batt, @kIOPMPSAdapterDetailsKey) : nil;
    if ([adapter isKindOfClass:[NSDictionary class]]) {
        ErhaiRegInt(adapter[@kIOPMPSAdapterDetailsWattsKey], &adapterWatts);
        NSString *desc = ErhaiRegString(adapter[@kIOPMPSAdapterDetailsDescriptionKey]);
        if (desc) snprintf(out.adapterDescription, sizeof(out.adapterDescription), "%s", desc.UTF8String);
    }

    out.batteryW = pbatt ? (double)pbatt / 1000.0 : (double)out.voltageMv * out.amperageMa / 1e6;
    if (out.online) out.inputW = pin > 0 ? (double)pin / 1000.0 : (double)MAX(adapterWatts, 0);
    out.loadW = load > 0 ? (double)load / 1000.0 : (!out.online && out.batteryW < 0 ? -out.batteryW : 0.0);
    NSString *marker = _profile.fastChargeMarker;
    out.fastCharging = out.online && out.batteryInstalled &&
                       (out.inputW >= 18.0 || adapterWatts >= 18 ||
                        (marker.length > 0 && strcasestr(out.adapterDescription, marker.UTF8String)));
    return out;
}

@end
