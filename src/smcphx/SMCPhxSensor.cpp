// SPDX-License-Identifier: MIT
// SMCPhxSensor.kext — read-only AMD Zen 3/4 CPU temperature and package power for VirtualSMC.
//
// Why this exists: VirtualSMC + SMCProcessor cover Intel's MSRs; on the Ryzen 7 8845H (Family 19h,
// Model 75h Hawk Point) there is no Intel DTS/RAPL, so Stats and iStat Menus show no CPU temperature
// or power at all. The only upstream AMD option, trulyspinach/SMCAMDProcessor, is built on
// AMDRyzenCPUPowerManagement.kext, which writes P-state and CPB MSRs; that fights PhxCPPC.kext and
// is unsafe on a mobile Zen 4 APU. This plugin reads the two *hardware counters* macOS already has
// and publishes them as ordinary AppleSMC keys. It writes nothing.
//
// Strict read-only contract (enforced by review, by phx_smc_math.h's shape, and by build.sh's
// disassembly gates):
//   * no WRMSR anywhere in the image;
//   * no SMU/MP1 mailbox access at all (PhxBringup owns the GPU SMU13 mailbox exclusively);
//   * the only PCI configuration write is the SMN *index latch* at 0x60, and only ever with the
//     fixed, read-only k10temp thermal address 0x00059800. The data port 0x64 is only ever read.
//     Both use the TWO-argument IOPCIDevice accessors (the device's own bus/device/function, not a raw
//     IOPCIAddressSpace), still one transaction under smnLock_ (an IOLock: IOPCIDevice::configWrite32
//     may sleep, so a spin lock could not be used here).
//   * the only MSR access is RDMSR of RAPL's power-unit and package-energy counters through
//     rdmsr_carefully(); an unsupported MSR returns an error instead of a #GP panic.
//
// Sampling: one IOTimerEventSource tick per second reads SMN and RAPL on the workloop thread and
// publishes the decoded values into two atomics. The SMC key handlers copy those atomics and never
// touch hardware, so an SMC read can never stall in PCI configuration space — and VirtualSMC is free
// to call readAccess() with preemption disabled, where a sleeping lock is illegal.
//
// Fan RPM (Item 252, ThinkBook 16 G6+ AHP only): a second, dedicated low-frequency workloop timer
// calls the confirmed read-only ACPI getter \_SB.GZFD.WMAE(0, 0x11, {TYP0,0,FEA0=3,DEV0=4}) for
// TYP0=1/2. That branch only reads EC0.FA1S/FA2S (SystemMemory CCMM offsets 0x104/0x12B, 100 RPM
// units); it never writes EC registers and never calls the mutating ERCD/ERWT/EIDW mailbox paths.
// VFAN._FST is a static placeholder (FANL -> 0/2500/3500/4500) and is not used. The fan keys
// (FNum/F0*/F1*) are served from atomics; if GZFD/WMAE is absent the fan count stays 0 (fail closed).
//
// Temperature keys are registered as soon as an admitted AMD Family 19h CPU is seen, NOT only after a
// successful first sample: at start() time this plugin is attached to IOResources, before the
// pci1022,14e8@0 root complex is published, so the SMN window is legitimately absent for the first
// seconds of boot. sample() therefore retries findRootBridge() every second, and readAccess() answers
// SmcNotFound until the first valid decode; it never fabricates a 0 °C reading.
//
// The decoders and encoders live in phx_smc_math.h and are host-tested (tests/test_smcphx.cpp).

#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include <i386/proc_reg.h>  // rdmsr_carefully()

// Lilu's and VirtualSMC's headers carry their own sign-conversion/shadow warnings; ours stay checked.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wshadow"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wmismatched-tags"
#include <Headers/kern_time.hpp>
#include <Headers/kern_util.hpp>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#pragma clang diagnostic pop

#include "phx_smc_math.h"

// Lilu's SYSLOG/DBGLOG expand to ADDPR(debugEnabled); without plugin_start.cpp nothing else defines it.
bool ADDPR(debugEnabled) = false;
uint32_t ADDPR(debugPrintDelay) = 0;

// Diagnostic sysctls. `debug.phx_smc_*`, read-only: msysctl, never a knob.
static int gPhxSmcEnabled = 0;
static int gPhxSmcTempMc = 0;
static int gPhxSmcPkgMw = 0;
static int gPhxSmcGpuTempMc = -1;  // GPU die temperature from PhxBringup 1 Hz mirror (-1: unavailable)
static int gPhxSmcGpuMw = -1;      // GPU rail power from PhxBringup 1 Hz mirror (-1: unavailable)
static int gPhxSmcRootBound = 0;   // 1 once pci1022,14e8@0 has been bound (lazy, from sample())
static uint32_t gPhxSmcSmnRaw = 0; // last raw word read from SMN 0x00059800 (0 = not sampled yet)
static int gPhxSmcFanCount = 0;    // 0 = no read-only fan path / unavailable; 1 or 2 when sampled
static int gPhxSmcFan0Rpm = -1;    // last fan 0 RPM from GZFD.WMAE (-1: unavailable)
static int gPhxSmcFan1Rpm = -1;    // last fan 1 RPM from GZFD.WMAE (-1: unavailable / absent)
static uint64_t gPhxSmcFanSamples = 0;
static uint64_t gPhxSmcFanErrors = 0;
static uint64_t gPhxSmcSamples = 0;
static uint64_t gPhxSmcErrors = 0;

SYSCTL_INT(_debug, OID_AUTO, phx_smc_enabled, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcEnabled, 0,
           "SMCPhxSensor admitted the CPU and registered its keys (0 with -smcphxoff)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_temp_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcTempMc, 0,
           "last decoded CPU temperature in millidegrees Celsius");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_pkg_mw, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcPkgMw, 0,
           "last decoded RAPL package power in milliwatts");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_gpu_temp_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcGpuTempMc, 0,
           "GPU die temperature in millidegrees Celsius from PhxBringup mirror (-1: unavailable)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_gpu_mw, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcGpuMw, 0,
           "GPU rail power in milliwatts from PhxBringup mirror (-1: unavailable)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_root_bound, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcRootBound, 0,
           "1 once the pci1022,14e8@0 root complex is bound for SMN reads");
SYSCTL_UINT(_debug, OID_AUTO, phx_smc_smn_raw, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcSmnRaw, 0,
            "last raw word read from k10temp SMN 0x00059800 (0: no valid read yet)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_fan_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcFanCount, 0,
           "read-only fan count from ACPI GZFD.WMAE (0: unavailable)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_fan0_rpm, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcFan0Rpm, 0,
           "last fan 0 RPM from ACPI GZFD.WMAE (-1: unavailable)");
SYSCTL_INT(_debug, OID_AUTO, phx_smc_fan1_rpm, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcFan1Rpm, 0,
           "last fan 1 RPM from ACPI GZFD.WMAE (-1: unavailable)");
SYSCTL_QUAD(_debug, OID_AUTO, phx_smc_fan_samples, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcFanSamples,
            "successful read-only fan samples since load");
SYSCTL_QUAD(_debug, OID_AUTO, phx_smc_fan_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcFanErrors,
            "failed or invalid read-only fan samples since load");
SYSCTL_QUAD(_debug, OID_AUTO, phx_smc_samples, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcSamples,
            "successful sensor samples since load");
SYSCTL_QUAD(_debug, OID_AUTO, phx_smc_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &gPhxSmcErrors,
            "invalid or failed sensor samples since load");

namespace {

constexpr uint32_t kSampleIntervalMs = 1000;    // low frequency: one second is plenty for a sensor
constexpr uint32_t kFanSampleIntervalMs = 2000; // ACPI GZFD.WMAE can take seconds; poll politely
constexpr uint32_t kSysctlDelayMs = 20000;      // sysctl_register_oid is not usable this early in boot

constexpr uint32_t kSmnIndexRegister = 0x60;  // NB_SMN_INDEX: the read address is latched here
constexpr uint32_t kSmnDataRegister = 0x64;   // NB_SMN_DATA: read only, never written

constexpr uint32_t kRootBridgeVendor = 0x1022;  // AMD
constexpr uint32_t kRootBridgeDevice = 0x14e8;  // Family 19h root complex, pci1022,14e8@0

struct sysctl_oid *const kOids[] = {
    &sysctl__debug_phx_smc_enabled, &sysctl__debug_phx_smc_temp_mc,
    &sysctl__debug_phx_smc_pkg_mw,  &sysctl__debug_phx_smc_gpu_temp_mc,
    &sysctl__debug_phx_smc_gpu_mw,  &sysctl__debug_phx_smc_root_bound,
    &sysctl__debug_phx_smc_smn_raw, &sysctl__debug_phx_smc_samples,
    &sysctl__debug_phx_smc_errors,  &sysctl__debug_phx_smc_fan_count,
    &sysctl__debug_phx_smc_fan0_rpm, &sysctl__debug_phx_smc_fan1_rpm,
    &sysctl__debug_phx_smc_fan_samples, &sysctl__debug_phx_smc_fan_errors,
};

inline void cpuidLeaf(uint32_t leaf, uint32_t out[4]) {
    __asm__ __volatile__("cpuid"
                         : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                         : "a"(leaf), "c"(0));
}

// rdmsr_carefully() answers non-zero for an MSR the CPU does not implement (no #GP, no panic).
inline bool readMsr64(uint32_t msr, uint64_t &value) {
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(msr, &lo, &hi) != 0)
        return false;
    value = (static_cast<uint64_t>(hi) << 32) | lo;
    return true;
}

inline bool readMsrLow32(uint32_t msr, uint32_t &value) {
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(msr, &lo, &hi) != 0)
        return false;
    value = lo;
    return true;
}

// "vendor-id"/"device-id" are four-byte little-endian OSData properties on every IOPCIDevice.
uint32_t pciProperty32(IORegistryEntry *dev, const char *name) {
    OSData *data = OSDynamicCast(OSData, dev->getProperty(name));
    if (!data || data->getLength() < sizeof(uint32_t))
        return 0xFFFFFFFFu;
    return *static_cast<const uint32_t *>(data->getBytesNoCopy());
}

// Read a 32-bit OSNumber property via copyProperty() so concurrent setProperty() in PhxBringup
// cannot race or drop the object while we inspect it.
bool copyNumberPropU32(IORegistryEntry *entry, const char *name, uint32_t &out) {
    if (!entry || !name)
        return false;
    OSObject *obj = entry->copyProperty(name);
    if (!obj)
        return false;
    OSNumber *num = OSDynamicCast(OSNumber, obj);
    const bool ok = num != nullptr;
    if (ok)
        out = num->unsigned32BitValue();
    obj->release();
    return ok;
}

}  // namespace

// ---- AppleSMC key values ------------------------------------------------------------------------
//
// Both handlers are deliberately lock-free: VirtualSMC may invoke readAccess() from IOSimpleLock
// context, so they only copy a value the timer already decoded. The encoders write the exact
// big-endian sp78/sp96 byte pair an AppleSMC client expects (see phx_smc_math.h).

class SMCPhxSensor;

class CpuTempValue : public VirtualSMCValue {
public:
    explicit CpuTempValue(SMCPhxSensor *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
};

class CpuPowerValue : public VirtualSMCValue {
public:
    explicit CpuPowerValue(SMCPhxSensor *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
};

class GpuTempValue : public VirtualSMCValue {
public:
    explicit GpuTempValue(SMCPhxSensor *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
};

class GpuPowerFltValue : public VirtualSMCValue {
public:
    explicit GpuPowerFltValue(SMCPhxSensor *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
};

class FanCountValue : public VirtualSMCValue {
public:
    explicit FanCountValue(SMCPhxSensor *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
};

class FanRpmValue : public VirtualSMCValue {
public:
    FanRpmValue(SMCPhxSensor *owner, uint8_t fanIndex) : owner_(owner), fanIndex_(fanIndex) {}

protected:
    SMC_RESULT readAccess() override;

private:
    SMCPhxSensor *owner_;
    uint8_t fanIndex_;
};

class SMCPhxSensor : public IOService {
    OSDeclareDefaultStructors(SMCPhxSensor)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    // Written only by the sampling timer, read by the SMC key handlers with __atomic_load_n.
    int32_t tempMilliC {0};
    uint32_t pkgMilliW {0};
    // 0 until the first valid k10temp decode; the temperature keys answer SmcNotFound while 0.
    int32_t tempValid_ {0};
    // GPU telemetry mirrored read-only at 1 Hz from PhxBringup (no SMU mailbox / no WRMSR).
    int32_t gpuTempMilliC {0};
    uint32_t gpuMilliW {0};
    int32_t gpuTempValid_ {0};
    int32_t gpuPowerValid_ {0};
    // Read-only EC fan RPM sampled asynchronously from \_SB.GZFD.WMAE. fanCount_ is 0 until a valid
    // sample exists (fail closed when GZFD/WMAE is absent); fanValid_[i] gates F<i>Ac.
    int32_t fanCount_ {0};
    uint32_t fanRpm_[2] {0, 0};
    int32_t fanValid_[2] {0, 0};

private:
    static bool vsmcNotificationHandler(void *target, void *refCon, IOService *vsmc,
                                        IONotifier *notifier);
    static void sysctlLate(thread_call_param_t self, thread_call_param_t);
    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    static void fanTimerFired(OSObject *owner, IOTimerEventSource *sender);

    void sample();
    void sampleGpuMirror(uint64_t &samples, uint64_t &errors);
    void sampleFans();
    bool findRootBridge();
    bool findPhxBringup();
    bool findFanDevice();
    bool evalFanRaw(uint8_t fanType, uint32_t &rawRpm);
    bool smnRead32(uint32_t address, uint32_t &value);
    void addKeys();

    VirtualSMCAPI::Plugin vsmcPlugin_ {
        xStringify(PRODUCT_NAME),
        parseModuleVersion(xStringify(MODULE_VERSION)),
        VirtualSMCAPI::Version,
        {},
        {},
    };

    IONotifier *notifier_ {nullptr};
    IOWorkLoop *workloop_ {nullptr};
    IOTimerEventSource *timer_ {nullptr};
    IOWorkLoop *fanWorkloop_ {nullptr};
    IOTimerEventSource *fanTimer_ {nullptr};
    thread_call_t sysctlCall_ {nullptr};
    IOPCIDevice *root_ {nullptr};
    IOService *phxBringup_ {nullptr};
    IOACPIPlatformDevice *gzfd_ {nullptr};
    IOLock *smnLock_ {nullptr};
    bool sysctlsUp_ {false};
    bool haveTempKeys_ {false};
    bool havePowerKeys_ {false};
    bool havePrevEnergy_ {false};
    bool fanDeviceLogged_ {false};
    uint64_t prevNs_ {0};
    uint32_t prevEnergy_ {0};
    uint8_t energyExp_ {0};
    phxsmc::GpuMirrorFreshness gpuFreshness_ {};
};

OSDefineMetaClassAndStructors(SMCPhxSensor, IOService)

SMC_RESULT CpuTempValue::readAccess() {
    // Before the root complex is published there is no reading to report. SmcNotFound is the honest
    // answer; a fabricated 0 °C would look like a real (and impossibly cold) CPU temperature.
    if (!__atomic_load_n(&owner_->tempValid_, __ATOMIC_ACQUIRE))
        return SmcNotFound;
    phxsmc::encodeSp78(__atomic_load_n(&owner_->tempMilliC, __ATOMIC_RELAXED), data);
    return SmcSuccess;
}

SMC_RESULT CpuPowerValue::readAccess() {
    phxsmc::encodeSp96(__atomic_load_n(&owner_->pkgMilliW, __ATOMIC_RELAXED), data);
    return SmcSuccess;
}

SMC_RESULT GpuTempValue::readAccess() {
    if (!__atomic_load_n(&owner_->gpuTempValid_, __ATOMIC_ACQUIRE))
        return SmcNotFound;
    phxsmc::encodeSp78(__atomic_load_n(&owner_->gpuTempMilliC, __ATOMIC_RELAXED), data);
    return SmcSuccess;
}

SMC_RESULT GpuPowerFltValue::readAccess() {
    if (!__atomic_load_n(&owner_->gpuPowerValid_, __ATOMIC_ACQUIRE))
        return SmcNotFound;
    phxsmc::encodeGpuPowerFlt(__atomic_load_n(&owner_->gpuMilliW, __ATOMIC_RELAXED), data);
    return SmcSuccess;
}

SMC_RESULT FanCountValue::readAccess() {
    const int32_t count = __atomic_load_n(&owner_->fanCount_, __ATOMIC_ACQUIRE);
    data[0] = static_cast<SMC_DATA>(count < 0 ? 0 : (count > 2 ? 2 : count));
    return SmcSuccess;
}

SMC_RESULT FanRpmValue::readAccess() {
    const uint8_t idx = fanIndex_ < 2 ? fanIndex_ : 0;
    if (!__atomic_load_n(&owner_->fanValid_[idx], __ATOMIC_ACQUIRE))
        return SmcNotFound;
    phxsmc::encodeFpe2(__atomic_load_n(&owner_->fanRpm_[idx], __ATOMIC_RELAXED), data);
    return SmcSuccess;
}

// ---- hardware access ----------------------------------------------------------------------------

// Locate the PCI 0:0:0 root complex (pci1022,14e8) that carries the SMN index/data pair. Walking the
// published IOPCIDevice services keeps this independent of the device-tree path and of PhxBringup.
bool SMCPhxSensor::findRootBridge() {
    OSDictionary *matching = IOService::serviceMatching("IOPCIDevice");
    if (!matching)
        return false;
    OSIterator *iterator = IOService::getMatchingServices(matching);
    matching->release();
    if (!iterator)
        return false;

    IOPCIDevice *found = nullptr;
    while (OSObject *object = iterator->getNextObject()) {
        IOPCIDevice *device = OSDynamicCast(IOPCIDevice, object);
        if (!device)
            continue;
        if (device->getBusNumber() != 0 || device->getDeviceNumber() != 0 ||
            device->getFunctionNumber() != 0)
            continue;
        if (pciProperty32(device, "vendor-id") != kRootBridgeVendor ||
            pciProperty32(device, "device-id") != kRootBridgeDevice)
            continue;
        found = device;
        found->retain();
        break;
    }
    iterator->release();

    if (!found)
        return false;
    root_ = found;
    __atomic_store_n(&gPhxSmcRootBound, 1, __ATOMIC_RELAXED);
    return true;
}

// Lazy, non-blocking lookup of PhxBringup with zero OSBundleLibraries dependency. If PhxBringup is
// unloaded or booted with -phxoff, CPU sensors continue functioning and GPU keys return SmcNotFound.
bool SMCPhxSensor::findPhxBringup() {
    if (phxBringup_) {
        if (!phxBringup_->isInactive())
            return true;
        phxBringup_->release();
        phxBringup_ = nullptr;
        gpuFreshness_.reset();
    }
    OSDictionary *matching = IOService::serviceMatching("PhxBringup");
    if (!matching)
        return false;
    IOService *svc = IOService::copyMatchingService(matching);
    matching->release();
    if (!svc)
        return false;
    if (svc->isInactive()) {
        svc->release();
        return false;
    }
    phxBringup_ = svc;
    return true;
}

// Lazy, non-blocking lookup of \_SB.GZFD (PNP0C14 WMI device holding WMAE). Absent on non-Lenovo
// hosts; the fan keys then stay fail-closed (FNum = 0, F<i>Ac = SmcNotFound).
bool SMCPhxSensor::findFanDevice() {
    if (gzfd_) {
        if (!gzfd_->isInactive())
            return true;
        gzfd_->release();
        gzfd_ = nullptr;
    }
    IORegistryEntry *entry = IORegistryEntry::fromPath("/_SB/GZFD", gIOACPIPlane);
    if (!entry)
        return false;
    IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (!dev) {
        entry->release();
        return false;
    }
    gzfd_ = dev;  // owns the retain returned by fromPath()
    if (!fanDeviceLogged_) {
        IOLog("SMCPhxSensor: found \\_SB.GZFD for read-only fan RPM\n");
        fanDeviceLogged_ = true;
    }
    return true;
}

// Call the confirmed read-only WMAE branch: Arg1=0x11 (GetFeature), Arg2={TYP0,0,FEA0=3,DEV0=4}.
// The AML branch only reads EC0.FA1S/FA2S and returns FAxS * 100; it performs no EC writes.
bool SMCPhxSensor::evalFanRaw(uint8_t fanType, uint32_t &rawRpm) {
    if (!gzfd_)
        return false;
    OSNumber *arg0 = OSNumber::withNumber(static_cast<unsigned long long>(0), 32);
    OSNumber *arg1 = OSNumber::withNumber(
        static_cast<unsigned long long>(phxsmc::kFanWmiGetFeature), 32);
    uint8_t req[4] = {0, 0, 0, 0};
    phxsmc::encodeFanWmiRequest(fanType, req);
    OSData *arg2 = OSData::withBytes(req, sizeof(req));
    if (!arg0 || !arg1 || !arg2) {
        if (arg0)
            arg0->release();
        if (arg1)
            arg1->release();
        if (arg2)
            arg2->release();
        return false;
    }
    OSObject *params[3] = {arg0, arg1, arg2};
    OSObject *res = nullptr;
    const IOReturn kr = gzfd_->evaluateObject("WMAE", &res, params, 3);
    arg0->release();
    arg1->release();
    arg2->release();
    if (kr != kIOReturnSuccess) {
        if (res)
            res->release();
        return false;
    }
    OSNumber *num = OSDynamicCast(OSNumber, res);
    const bool ok = num != nullptr;
    if (ok)
        rawRpm = static_cast<uint32_t>(num->unsigned64BitValue() & 0xFFFFFFFFull);
    if (res)
        res->release();
    return ok;
}

void SMCPhxSensor::sampleFans() {
    uint64_t samples = 0, errors = 0;
    if (!findFanDevice()) {
        __atomic_store_n(&fanRpm_[0], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fanRpm_[1], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fanValid_[0], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&fanValid_[1], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&fanCount_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhxSmcFanCount, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&gPhxSmcFan0Rpm, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&gPhxSmcFan1Rpm, -1, __ATOMIC_RELAXED);
        return;
    }

    uint32_t raw0 = 0, raw1 = 0;
    const bool eval0 = evalFanRaw(phxsmc::kFanWmiTypeFan1, raw0);
    const bool eval1 = evalFanRaw(phxsmc::kFanWmiTypeFan2, raw1);
    const phxsmc::FanRpmSample fan0 =
        eval0 ? phxsmc::decodeFanRpm(raw0) : phxsmc::FanRpmSample{false, 0};
    const phxsmc::FanRpmSample fan1 =
        eval1 ? phxsmc::decodeFanRpm(raw1) : phxsmc::FanRpmSample{false, 0};

    if (!eval0 || !fan0.valid)
        errors++;
    else
        samples++;
    if (!eval1)
        errors++;
    else if (fan1.valid)
        samples++;
    // A valid 0xFF00 / 25500 (FAxS=0xFF) response on fan 2 is the single-fan "absent" sentinel,
    // not an error; a valid 0 RPM reading is an installed fan that is currently stopped.

    // Topology is independent of fan speed: both channels valid => 2 fans even at 0 RPM, so FNum
    // stays 2 and F1Ac stays readable (0x0000) when the fans idle down to a stop.
    const phxsmc::FanTopology topology =
        phxsmc::computeFanTopology(fan0.valid, fan0.rpm, fan1.valid, fan1.rpm);
    __atomic_store_n(&fanRpm_[0], fan0.rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&fanRpm_[1], fan1.rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&fanValid_[0], topology.fan0Valid ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&fanValid_[1], topology.fan1Valid ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&fanCount_, topology.count, __ATOMIC_RELEASE);

    __atomic_store_n(&gPhxSmcFanCount, topology.count, __ATOMIC_RELAXED);
    __atomic_store_n(&gPhxSmcFan0Rpm, topology.fan0Rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&gPhxSmcFan1Rpm, topology.fan1Rpm, __ATOMIC_RELAXED);
    if (samples)
        __atomic_add_fetch(&gPhxSmcFanSamples, samples, __ATOMIC_RELAXED);
    if (errors)
        __atomic_add_fetch(&gPhxSmcFanErrors, errors, __ATOMIC_RELAXED);
}

void SMCPhxSensor::fanTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    (void)sender;
    SMCPhxSensor *self = OSDynamicCast(SMCPhxSensor, owner);
    if (!self)
        return;
    self->sampleFans();
    if (self->fanTimer_)
        self->fanTimer_->setTimeoutMS(kFanSampleIntervalMs);
}

// One SMN read = latch the address at 0x60, read the data at 0x64, under one lock. There is no SMN
// write path in this kext: `address` is always phxsmc::kK10TempSmnOffset and 0x64 is never written.
//
// The two-argument IOPCIDevice accessors address THIS device's own configuration space (its own
// bus/device/function), which is exactly the pci1022,14e8@0 root complex the SMN pair lives on; the
// raw IOPCIAddressSpace form hard-coded 0:0:0 and would silently address the wrong function if the
// matched device ever differed. The accessor still performs one config cycle per call, so index and
// data stay serialized under smnLock_.
bool SMCPhxSensor::smnRead32(uint32_t address, uint32_t &value) {
    if (!root_ || !smnLock_)
        return false;

    IOLockLock(smnLock_);
    root_->configWrite32(static_cast<UInt8>(kSmnIndexRegister), address);
    value = root_->configRead32(static_cast<UInt8>(kSmnDataRegister));
    IOLockUnlock(smnLock_);
    return true;
}

// ---- sampling -----------------------------------------------------------------------------------

void SMCPhxSensor::sampleGpuMirror(uint64_t &samples, uint64_t &errors) {
    if (!findPhxBringup()) {
        __atomic_store_n(&gpuTempValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gpuPowerValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhxSmcGpuTempMc, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&gPhxSmcGpuMw, -1, __ATOMIC_RELAXED);
        return;
    }

    uint32_t updates = 0;
    if (!copyNumberPropU32(phxBringup_, "phx-pm-updates", updates) ||
        !gpuFreshness_.observe(updates)) {
        __atomic_store_n(&gpuTempValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gpuPowerValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhxSmcGpuTempMc, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&gPhxSmcGpuMw, -1, __ATOMIC_RELAXED);
        return;
    }

    uint32_t rawTempMc = 0;
    if (copyNumberPropU32(phxBringup_, "phx-pm-gfx-temp-mc", rawTempMc)) {
        const phxsmc::TempSample gpuTemp =
            phxsmc::decodeGpuTempMilliC(static_cast<int32_t>(rawTempMc));
        if (gpuTemp.valid) {
            __atomic_store_n(&gpuTempMilliC, gpuTemp.milliC, __ATOMIC_RELAXED);
            __atomic_store_n(&gpuTempValid_, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&gPhxSmcGpuTempMc, gpuTemp.milliC, __ATOMIC_RELAXED);
            samples++;
        } else {
            __atomic_store_n(&gpuTempValid_, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&gPhxSmcGpuTempMc, -1, __ATOMIC_RELAXED);
            errors++;
        }
    } else {
        __atomic_store_n(&gpuTempValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhxSmcGpuTempMc, -1, __ATOMIC_RELAXED);
    }

    uint32_t rawGpuMw = 0;
    if (copyNumberPropU32(phxBringup_, "phx-pm-gpu-mw", rawGpuMw)) {
        const phxsmc::PowerSample gpuPower = phxsmc::decodeGpuPowerMilliW(rawGpuMw);
        if (gpuPower.valid) {
            __atomic_store_n(&gpuMilliW, gpuPower.milliW, __ATOMIC_RELAXED);
            __atomic_store_n(&gpuPowerValid_, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&gPhxSmcGpuMw, static_cast<int>(gpuPower.milliW), __ATOMIC_RELAXED);
            samples++;
        } else {
            __atomic_store_n(&gpuPowerValid_, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&gPhxSmcGpuMw, -1, __ATOMIC_RELAXED);
            errors++;
        }
    } else {
        __atomic_store_n(&gpuPowerValid_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhxSmcGpuMw, -1, __ATOMIC_RELAXED);
    }
}

void SMCPhxSensor::sample() {
    uint64_t samples = 0, errors = 0;

    if (haveTempKeys_) {
        // Lazy bind: this plugin starts on IOResources, before PCI enumeration has necessarily
        // published pci1022,14e8@0. Keep looking once per second instead of giving up for the boot.
        if (!root_)
            findRootBridge();
        if (root_) {
            uint32_t raw = 0;
            if (smnRead32(phxsmc::kK10TempSmnOffset, raw)) {
                __atomic_store_n(&gPhxSmcSmnRaw, raw, __ATOMIC_RELAXED);
                const phxsmc::TempSample temp = phxsmc::decodeK10Temp(raw);
                if (temp.valid) {
                    __atomic_store_n(&tempMilliC, temp.milliC, __ATOMIC_RELAXED);
                    __atomic_store_n(&tempValid_, 1, __ATOMIC_RELEASE);
                    samples++;
                } else {
                    errors++;
                }
            } else {
                errors++;
            }
        }
    }

    if (havePowerKeys_) {
        const uint64_t nowNs = getCurrentTimeNs();
        uint32_t energy = 0;
        if (readMsrLow32(phxsmc::kMsrAmdPkgEnergyStatus, energy)) {
            if (havePrevEnergy_) {
                const phxsmc::PowerSample power = phxsmc::raplEnergyDeltaToMilliW(
                    prevEnergy_, energy, nowNs - prevNs_, energyExp_);
                if (power.valid) {
                    __atomic_store_n(&pkgMilliW, power.milliW, __ATOMIC_RELAXED);
                    samples++;
                } else {
                    errors++;
                }
            }
            prevEnergy_ = energy;
            prevNs_ = nowNs;
            havePrevEnergy_ = true;
        } else {
            errors++;
        }
    }

    sampleGpuMirror(samples, errors);

    __atomic_store_n(&gPhxSmcTempMc, tempMilliC, __ATOMIC_RELAXED);
    __atomic_store_n(&gPhxSmcPkgMw, static_cast<int>(pkgMilliW), __ATOMIC_RELAXED);
    __atomic_store_n(&gPhxSmcRootBound, root_ ? 1 : 0, __ATOMIC_RELAXED);
    if (samples)
        __atomic_add_fetch(&gPhxSmcSamples, samples, __ATOMIC_RELAXED);
    if (errors)
        __atomic_add_fetch(&gPhxSmcErrors, errors, __ATOMIC_RELAXED);
}

void SMCPhxSensor::timerFired(OSObject *owner, IOTimerEventSource *sender) {
    (void)sender;
    SMCPhxSensor *self = OSDynamicCast(SMCPhxSensor, owner);
    if (!self)
        return;
    self->sample();
    if (self->timer_)
        self->timer_->setTimeoutMS(kSampleIntervalMs);
}

void SMCPhxSensor::addKeys() {
    // Keys are appended in ascending SMC_KEY order and VirtualSMC's KeyStorage must stay sorted
    // (addKey() appends, it does not sort):
    //   F0Ac < F0ID < F0Md < F0Mn < F0Mx < F0Sf < F0Tg < F1Ac < F1ID < F1Md < F1Mn < F1Mx <
    //   F1Sf < F1Tg < FNum < PCPC < PCPG < PCPT < PG0R < PSTR < TC0D < TC0E < TC0F < TC0P <
    //   TG0D < TG0P.
    //
    // Fan RPM: FNum (ui8, 0/1/2) + per-fan F<i>Ac/Mn/Mx/Sf/Tg (fpe2) and F<i>Md (ui8, 0=auto) /
    //   F<i>ID ({fds) from read-only ACPI GZFD.WMAE. VirtualSMC's Generic provider ships FNum=0
    //   ("Total fan number, this should be put to a plugin"); loadPlugin() overrides that core key
    //   once. All fan keys are read-only (no SMC_KEY_ATTRIBUTE_WRITE): there is no fan-control path.
    // CPU Power: PCPC/PCPT/PSTR (sp96, scale 64) from RAPL.
    // GPU Power: PCPG and PG0R (flt , 4-byte IEEE-754 Watts) from PhxBringup's 1 Hz read-only
    //   IOReg mirror; answer SmcNotFound when PhxBringup is absent or stale. Stats.app decodes
    //   AppleSMC values by the advertised key type (SMC/smc.swift getValue()). flt  MUST use
    //   valueWithFlt() (4-byte uint32 payload); valueWithFp() is 2-byte fpXX/spXX only and would
    //   advertise dataSize=2, truncating the upper two bytes of the float.
    // CPU Temp:  TC0D/TC0E/TC0F/TC0P (sp78, scale 256) from k10temp SMN 0x00059800.
    // GPU Temp:  TG0D/TG0P (sp78, scale 256) from PhxBringup's 1 Hz read-only IOReg mirror.
    static_assert(sizeof(VirtualSMCAPI::encodeFlt(0.0f)) == 4,
                  "SmcKeyTypeFloat must be a 4-byte IEEE-754 single (valueWithFlt)");
    static constexpr SMC_KEY kF0Ac = SMC_MAKE_IDENTIFIER('F', '0', 'A', 'c');
    static constexpr SMC_KEY kF0ID = SMC_MAKE_IDENTIFIER('F', '0', 'I', 'D');
    static constexpr SMC_KEY kF0Md = SMC_MAKE_IDENTIFIER('F', '0', 'M', 'd');
    static constexpr SMC_KEY kF0Mn = SMC_MAKE_IDENTIFIER('F', '0', 'M', 'n');
    static constexpr SMC_KEY kF0Mx = SMC_MAKE_IDENTIFIER('F', '0', 'M', 'x');
    static constexpr SMC_KEY kF0Sf = SMC_MAKE_IDENTIFIER('F', '0', 'S', 'f');
    static constexpr SMC_KEY kF0Tg = SMC_MAKE_IDENTIFIER('F', '0', 'T', 'g');
    static constexpr SMC_KEY kF1Ac = SMC_MAKE_IDENTIFIER('F', '1', 'A', 'c');
    static constexpr SMC_KEY kF1ID = SMC_MAKE_IDENTIFIER('F', '1', 'I', 'D');
    static constexpr SMC_KEY kF1Md = SMC_MAKE_IDENTIFIER('F', '1', 'M', 'd');
    static constexpr SMC_KEY kF1Mn = SMC_MAKE_IDENTIFIER('F', '1', 'M', 'n');
    static constexpr SMC_KEY kF1Mx = SMC_MAKE_IDENTIFIER('F', '1', 'M', 'x');
    static constexpr SMC_KEY kF1Sf = SMC_MAKE_IDENTIFIER('F', '1', 'S', 'f');
    static constexpr SMC_KEY kF1Tg = SMC_MAKE_IDENTIFIER('F', '1', 'T', 'g');
    static constexpr SMC_KEY kFNum = SMC_MAKE_IDENTIFIER('F', 'N', 'u', 'm');
    static constexpr SMC_KEY kPCPC = SMC_MAKE_IDENTIFIER('P', 'C', 'P', 'C');
    static constexpr SMC_KEY kPCPG = SMC_MAKE_IDENTIFIER('P', 'C', 'P', 'G');
    static constexpr SMC_KEY kPCPT = SMC_MAKE_IDENTIFIER('P', 'C', 'P', 'T');
    static constexpr SMC_KEY kPG0R = SMC_MAKE_IDENTIFIER('P', 'G', '0', 'R');
    static constexpr SMC_KEY kPSTR = SMC_MAKE_IDENTIFIER('P', 'S', 'T', 'R');
    static constexpr SMC_KEY kTC0D = SMC_MAKE_IDENTIFIER('T', 'C', '0', 'D');
    static constexpr SMC_KEY kTC0E = SMC_MAKE_IDENTIFIER('T', 'C', '0', 'E');
    static constexpr SMC_KEY kTC0F = SMC_MAKE_IDENTIFIER('T', 'C', '0', 'F');
    static constexpr SMC_KEY kTC0P = SMC_MAKE_IDENTIFIER('T', 'C', '0', 'P');
    static constexpr SMC_KEY kTG0D = SMC_MAKE_IDENTIFIER('T', 'G', '0', 'D');
    static constexpr SMC_KEY kTG0P = SMC_MAKE_IDENTIFIER('T', 'G', '0', 'P');

    // VirtualSMC's KeyStorage sorts by OSSwapInt32(key) (i.e. ASCII lexicographical order
    // because SMC_MAKE_IDENTIFIER packs A..D as D<<24|C<<16|B<<8|A on x86_64).
    constexpr auto smcOrder = [](SMC_KEY k) constexpr -> uint32_t {
        return ((k & 0x000000FFu) << 24) | ((k & 0x0000FF00u) << 8) |
               ((k & 0x00FF0000u) >> 8) | ((k & 0xFF000000u) >> 24);
    };
    static_assert(smcOrder(kF0Ac) < smcOrder(kF0ID) && smcOrder(kF0ID) < smcOrder(kF0Md) &&
                      smcOrder(kF0Md) < smcOrder(kF0Mn) && smcOrder(kF0Mn) < smcOrder(kF0Mx) &&
                      smcOrder(kF0Mx) < smcOrder(kF0Sf) && smcOrder(kF0Sf) < smcOrder(kF0Tg) &&
                      smcOrder(kF0Tg) < smcOrder(kF1Ac) && smcOrder(kF1Ac) < smcOrder(kF1ID) &&
                      smcOrder(kF1ID) < smcOrder(kF1Md) && smcOrder(kF1Md) < smcOrder(kF1Mn) &&
                      smcOrder(kF1Mn) < smcOrder(kF1Mx) && smcOrder(kF1Mx) < smcOrder(kF1Sf) &&
                      smcOrder(kF1Sf) < smcOrder(kF1Tg) && smcOrder(kF1Tg) < smcOrder(kFNum) &&
                      smcOrder(kFNum) < smcOrder(kPCPC) && smcOrder(kPCPC) < smcOrder(kPCPG) &&
                      smcOrder(kPCPG) < smcOrder(kPCPT) && smcOrder(kPCPT) < smcOrder(kPG0R) &&
                      smcOrder(kPG0R) < smcOrder(kPSTR) && smcOrder(kPSTR) < smcOrder(kTC0D) &&
                      smcOrder(kTC0D) < smcOrder(kTC0E) && smcOrder(kTC0E) < smcOrder(kTC0F) &&
                      smcOrder(kTC0F) < smcOrder(kTC0P) && smcOrder(kTC0P) < smcOrder(kTG0D) &&
                      smcOrder(kTG0D) < smcOrder(kTG0P),
                  "VirtualSMC KeyStorage requires strictly ascending SMC_KEY order (OSSwapInt32)");

    bool ok = true;
    // Read-only fan keys first (F < P < T). FNum overrides VirtualSMC's Generic-provider default 0.
    uint8_t fan0Desc[phxsmc::kFanDescSize] = {};
    uint8_t fan1Desc[phxsmc::kFanDescSize] = {};
    phxsmc::encodeFanDesc(fan0Desc, "CPU Fan", phxsmc::kFanDescLocationLeftMidRear);
    phxsmc::encodeFanDesc(fan1Desc, "System Fan", phxsmc::kFanDescLocationRightMidRear);
    ok &= VirtualSMCAPI::addKey(
        kF0Ac, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, new FanRpmValue(this, 0),
                                   SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0ID, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithData(fan0Desc, phxsmc::kFanDescSize, SmcKeyTypeFds, nullptr,
                                     SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0Md, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithUint8(0, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0Mn, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0Mx, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0Sf, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF0Tg, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Ac, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, new FanRpmValue(this, 1),
                                   SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1ID, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithData(fan1Desc, phxsmc::kFanDescSize, SmcKeyTypeFds, nullptr,
                                     SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Md, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithUint8(0, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Mn, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Mx, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Sf, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kF1Tg, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr,
                                   SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    ok &= VirtualSMCAPI::addKey(
        kFNum, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithUint8(0, new FanCountValue(this),
                                      SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    if (havePowerKeys_) {
        ok &= VirtualSMCAPI::addKey(
            kPCPC, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp96, new CpuPowerValue(this)));
    }
    ok &= VirtualSMCAPI::addKey(
        kPCPG, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFlt(0.0f, new GpuPowerFltValue(this)));
    if (havePowerKeys_) {
        ok &= VirtualSMCAPI::addKey(
            kPCPT, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp96, new CpuPowerValue(this)));
    }
    ok &= VirtualSMCAPI::addKey(
        kPG0R, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithFlt(0.0f, new GpuPowerFltValue(this)));
    if (havePowerKeys_) {
        ok &= VirtualSMCAPI::addKey(
            kPSTR, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp96, new CpuPowerValue(this)));
    }
    if (haveTempKeys_) {
        ok &= VirtualSMCAPI::addKey(
            kTC0D, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new CpuTempValue(this)));
        ok &= VirtualSMCAPI::addKey(
            kTC0E, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new CpuTempValue(this)));
        ok &= VirtualSMCAPI::addKey(
            kTC0F, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new CpuTempValue(this)));
        ok &= VirtualSMCAPI::addKey(
            kTC0P, vsmcPlugin_.data,
            VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new CpuTempValue(this)));
    }
    ok &= VirtualSMCAPI::addKey(
        kTG0D, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new GpuTempValue(this)));
    ok &= VirtualSMCAPI::addKey(
        kTG0P, vsmcPlugin_.data,
        VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new GpuTempValue(this)));
    if (!ok)
        IOLog("SMCPhxSensor: one or more SMC keys were refused by VirtualSMC\n");
}

// ---- lifecycle ----------------------------------------------------------------------------------

bool SMCPhxSensor::start(IOService *provider) {
    if (!IOService::start(provider))
        return false;

    char flag[8];
    if (PE_parse_boot_argn("-smcphxoff", flag, sizeof flag)) {
        IOLog("SMCPhxSensor: -smcphxoff: not probing, no keys registered\n");
        return true;
    }

    // CPUID admission is by vendor + family only, and fails closed. CPUID leaf 0 gives the vendor
    // string, leaf 1 the family/model/stepping in AMD's extended encoding.
    uint32_t regs[4] = {0, 0, 0, 0};
    cpuidLeaf(0, regs);
    const uint32_t vendorEbx = regs[1], vendorEcx = regs[2], vendorEdx = regs[3];
    cpuidLeaf(1, regs);
    const phxsmc::CpuIdentity cpu =
        phxsmc::decodeCpuIdentity(vendorEbx, vendorEcx, vendorEdx, regs[0]);
    if (!phxsmc::cpuAdmitted(cpu)) {
        IOLog("SMCPhxSensor: CPU is not an admitted AMD Zen 3/4 part (vendorOK=%d family=%u model=%u); "
              "no hardware access\n",
              cpu.authenticAmd ? 1 : 0, cpu.family, cpu.model);
        return true;
    }
    IOLog("SMCPhxSensor: AMD family %u model %u stepping %u%s; read-only sensors enabled\n",
          cpu.family, cpu.model, cpu.stepping,
          cpu.knownMobileApu ? " (Phoenix/Hawk Point)" : "");

    smnLock_ = IOLockAlloc();
    if (!smnLock_)
        return false;

    // IOResources matches before PCI enumeration is guaranteed to have finished; wait, bounded, for
    // the bus to exist and scan again. The root complex is one of the first devices, so this
    // normally returns at once, and a machine without it still starts (power keys only).
    if (!findRootBridge()) {
        OSDictionary *anyPci = IOService::serviceMatching("IOPCIDevice");
        if (anyPci) {
            IOService *pciUp = IOService::waitForMatchingService(anyPci, 5000000000ull);
            if (pciUp)
                pciUp->release();
            anyPci->release();
        }
        if (!findRootBridge())
            IOLog("SMCPhxSensor: pci1022,14e8@0 not published yet; the sampling timer will keep retrying\n");
    }

    // RAPL units first: without a usable exponent there is no power to report.
    uint64_t powerUnit = 0;
    if (readMsr64(phxsmc::kMsrAmdRaplPowerUnit, powerUnit)) {
        const phxsmc::RaplUnit unit = phxsmc::decodeRaplPowerUnit(powerUnit);
        if (unit.valid)
            energyExp_ = unit.energyExp;
        else
            IOLog("SMCPhxSensor: RAPL energy exponent %u is not usable\n", unit.energyExp);
    } else {
        IOLog("SMCPhxSensor: MSR 0x%X unavailable\n", phxsmc::kMsrAmdRaplPowerUnit);
    }

    // Temperature keys exist as soon as an admitted Family 19h part is seen. A failed first sample (or a
    // root complex not published yet) must NOT delete them: sample() binds lazily and readAccess()
    // answers SmcNotFound until a valid decode, so a key is present but never lies.
    haveTempKeys_ = true;

    // One synchronous sample seeds the first reading when the root complex is already up. It no longer
    // decides whether the keys exist.
    if (root_) {
        uint32_t raw = 0;
        if (smnRead32(phxsmc::kK10TempSmnOffset, raw)) {
            __atomic_store_n(&gPhxSmcSmnRaw, raw, __ATOMIC_RELAXED);
            const phxsmc::TempSample temp = phxsmc::decodeK10Temp(raw);
            if (temp.valid) {
                tempMilliC = temp.milliC;
                __atomic_store_n(&tempValid_, 1, __ATOMIC_RELEASE);
            } else {
                IOLog("SMCPhxSensor: first k10temp sample 0x%08X is invalid\n", raw);
            }
        }
    }
    if (energyExp_ != 0) {
        uint32_t energy = 0;
        if (readMsrLow32(phxsmc::kMsrAmdPkgEnergyStatus, energy)) {
            prevEnergy_ = energy;
            prevNs_ = getCurrentTimeNs();
            havePrevEnergy_ = true;
            havePowerKeys_ = true;
        }
    }

    uint64_t initGpuSamples = 0, initGpuErrors = 0;
    sampleGpuMirror(initGpuSamples, initGpuErrors);

    __atomic_store_n(&gPhxSmcTempMc, tempMilliC, __ATOMIC_RELAXED);
    __atomic_store_n(&gPhxSmcPkgMw, static_cast<int>(pkgMilliW), __ATOMIC_RELAXED);

    // Sampling runs on a workloop thread, so a PCI configuration access may sleep there without
    // holding up anything else.
    workloop_ = IOWorkLoop::workLoop();
    timer_ = IOTimerEventSource::timerEventSource(this, timerFired);
    if (!workloop_ || !timer_ || workloop_->addEventSource(timer_) != kIOReturnSuccess) {
        IOLog("SMCPhxSensor: could not create the sampling timer\n");
        stop(provider);
        return false;
    }
    timer_->setTimeoutMS(kSampleIntervalMs);

    // Fan RPM uses its own workloop + timer: GZFD.WMAE is an ACPI call that can take seconds, and it
    // must never delay the 1 Hz CPU/GPU sampling or run inside an SMC key read callback.
    fanWorkloop_ = IOWorkLoop::workLoop();
    fanTimer_ = IOTimerEventSource::timerEventSource(this, fanTimerFired);
    if (!fanWorkloop_ || !fanTimer_ ||
        fanWorkloop_->addEventSource(fanTimer_) != kIOReturnSuccess) {
        IOLog("SMCPhxSensor: could not create the fan sampling timer\n");
        stop(provider);
        return false;
    }
    fanTimer_->setTimeoutMS(kFanSampleIntervalMs);

    addKeys();
    notifier_ = VirtualSMCAPI::registerHandler(vsmcNotificationHandler, this);
    if (notifier_) {
        __atomic_store_n(&gPhxSmcEnabled, (haveTempKeys_ || havePowerKeys_) ? 1 : 0,
                         __ATOMIC_RELAXED);
    } else {
        IOLog("SMCPhxSensor: VirtualSMC did not accept a plugin handler\n");
    }

    // sysctl_register_oid() is not usable this early; the boot-time oids go up after BSD is up.
    sysctlCall_ = thread_call_allocate(sysctlLate, this);
    if (sysctlCall_) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(kSysctlDelayMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(sysctlCall_, deadline);
    }

    IOLog("SMCPhxSensor: keys temp=%d power=%d fans=1(read-only), sampling %u ms, fan %u ms\n",
          haveTempKeys_ ? 1 : 0, havePowerKeys_ ? 1 : 0, kSampleIntervalMs, kFanSampleIntervalMs);
    return true;
}

bool SMCPhxSensor::vsmcNotificationHandler(void *target, void *refCon, IOService *vsmc,
                                           IONotifier *notifier) {
    (void)refCon;
    (void)notifier;
    if (target && vsmc) {
        SMCPhxSensor *self = static_cast<SMCPhxSensor *>(target);
        const IOReturn result = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true, self,
                                                           &self->vsmcPlugin_, nullptr, nullptr);
        if (result == kIOReturnSuccess) {
            IOLog("SMCPhxSensor: plugin submitted to VirtualSMC\n");
            return true;
        }
        if (result != kIOReturnUnsupported)
            IOLog("SMCPhxSensor: plugin submission failed 0x%X\n", result);
    }
    return false;
}

void SMCPhxSensor::sysctlLate(thread_call_param_t self, thread_call_param_t) {
    SMCPhxSensor *me = static_cast<SMCPhxSensor *>(self);
    if (!me || me->sysctlsUp_)
        return;
    for (struct sysctl_oid *oid : kOids)
        sysctl_register_oid(oid);
    me->sysctlsUp_ = true;
}

void SMCPhxSensor::stop(IOService *provider) {
    if (sysctlCall_) {
        thread_call_cancel_wait(sysctlCall_);
        thread_call_free(sysctlCall_);
        sysctlCall_ = nullptr;
    }
    if (sysctlsUp_) {
        for (struct sysctl_oid *oid : kOids)
            sysctl_unregister_oid(oid);
        sysctlsUp_ = false;
    }
    if (timer_) {
        timer_->cancelTimeout();
        if (workloop_)
            workloop_->removeEventSource(timer_);
        timer_->release();
        timer_ = nullptr;
    }
    OSSafeReleaseNULL(workloop_);
    if (fanTimer_) {
        fanTimer_->cancelTimeout();
        if (fanWorkloop_)
            fanWorkloop_->removeEventSource(fanTimer_);
        fanTimer_->release();
        fanTimer_ = nullptr;
    }
    OSSafeReleaseNULL(fanWorkloop_);
    if (gzfd_) {
        gzfd_->release();
        gzfd_ = nullptr;
    }
    if (notifier_) {
        notifier_->remove();
        notifier_->release();
        notifier_ = nullptr;
    }
    if (root_) {
        root_->release();
        root_ = nullptr;
    }
    if (phxBringup_) {
        phxBringup_->release();
        phxBringup_ = nullptr;
    }
    if (smnLock_) {
        IOLockFree(smnLock_);
        smnLock_ = nullptr;
    }
    __atomic_store_n(&gPhxSmcEnabled, 0, __ATOMIC_RELAXED);
    IOService::stop(provider);
}

// ---- Lilu plugin bootstrap ----------------------------------------------------------------------

EXPORT extern "C" kern_return_t SMCPhxSensor_kern_start(kmod_info_t *, void *) {
    char flag[8];
    if (PE_parse_boot_argn("-smcphxdbg", flag, sizeof flag))
        ADDPR(debugEnabled) = true;
    if (checkKernelArgument("-liludbgall"))
        ADDPR(debugEnabled) = true;
    return KERN_SUCCESS;
}

EXPORT extern "C" kern_return_t SMCPhxSensor_kern_stop(kmod_info_t *, void *) {
    // Keys already submitted to VirtualSMC cannot be withdrawn; never let the kext unload.
    return KERN_FAILURE;
}

extern "C" {
KMOD_EXPLICIT_DECL(com.nullarc.SMCPhxSensor, "1.2.1", SMCPhxSensor_kern_start,
                   SMCPhxSensor_kern_stop)
}