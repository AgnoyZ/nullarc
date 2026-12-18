# NullArc macOS Cross-Version Resilience & Private SPI Audit

> **Status:** Read-only audit of the macOS Tahoe 26 (`Darwin 25`, `x86_64`) codebase and engineering contract for safe degradation across macOS 26.x point updates and a future macOS 26 → 27 (`Darwin 25` → `Darwin 26`) transition.
>
> **Safety Principle:** Every kernel and userspace boundary that depends on undocumented Apple KPIs, private C++ vtable layouts, raw ivar offsets, or private frameworks MUST **fail closed** on an unrecognized Darwin/macOS version — declining to attach, route, or register so the machine falls back cleanly to stock macOS / GOP firmware framebuffer instead of panicking or crashing WindowServer.

---

## 1. Executive Risk Summary

| Risk Tier | Subsystem | Primary Fragility Across macOS Major/Minor Updates | Current Behavior on macOS 27 (`Darwin 26`) |
|---|---|---|---|
| **CRITICAL** | `PhxAccel.kext` (`IOAcceleratorFamily2` + `tahoe_fwd.h` + raw ivar offsets) | Hardcoded class sizes (`0xdd8`, `0x10a8`, `0x1338`, etc.), 68 naked-asm vtable byte-offset thunks (`tahoe_fwd.h`), and ~20 raw ivar byte offsets (`+0x30`, `+0x88`, `+0xb0`, `+0xc8`, `+0xe0`, `+0xc78`, `+0x11b0`). **No runtime Darwin-major or `OSMetaClass::getClassSize()` guard on `NMXAccel`.** | **High risk of kernel panic** if AuxKC loads `PhxAccel.kext` against a changed `IOAcceleratorFamily2` binary without an explicit Darwin/size guard. |
| **HIGH** | `PhxAccel.kext` (`PhxAGDC` / `AppleGraphicsDeviceControl`) | Subclasses private `AppleGraphicsDeviceControl` (`0x110` header + `0x300` pad) and answers undocumented vendor commands `0x980`, `0x921`, `0x711` with packed structs (`0x2c`, `0xdc`, `0x94`, `0xb0`, `0x196c`). | **Already checks `OSMetaClass::getClassSize()`** (`phxagdc.cpp:194-200`) and refuses if base > `sizeof(PhxDeviceControl)`; still vulnerable to vtable slot or AGDC struct layout changes. |
| **HIGH** | `NMTrust.kext` (Lilu AMFI hook) | Routes `_mac_file_check_library_validation` and `_mac_file_check_mmap` and resolves `_csfg_get_cdhash` / `_csfg_get_path`. | **Explicitly fail-closed on Darwin != 25**: Lilu `PluginConfiguration` pins `KernelVersion::Tahoe` (`25`..`25`) (`nmtrust.cpp:218`), and `onPatcherLoad()` leaves kernel untouched if symbols are missing (`nmtrust.cpp:179-183`). |
| **MEDIUM** | `PhxBringup.kext` v2 (`PhxSurfaceShare.cpp` & KPIs) | Imports private C++ mangled symbol `_ZN13IOSurfaceRoot13lookupSurfaceEjP4task` and `com.apple.kpi.unsupported`; `kKextBuild=36` invariant; `SYSCTL_PROC` must never return `EAGAIN`. | `MinKernel` in OpenCore (`25.0.0`) allows boot on Darwin 26; mangled `IOSurfaceRoot` signature drift would fail kext link (safe) or mismatch ABI if args change. |
| **MEDIUM** | `NVMTLDriver.bundle` (`NVMTLForward.m`, `NVMTLDevice.m`, `NVMTLGLVBlank.m`) | Subclasses `MTLIOAccelDevice`, forwards selectors from `MTLIOAccel*` / `_MTL*` private classes, swizzles `-[NSCGLSurface synchronize]` reading `_imageQueue` / `_windowID` ivars and `CAImageQueueGetVBLInfo`. | `NVMTLGLVBlank.m` probes every symbol/ivar dynamically and degrades cleanly (`NVMTLGLVBlank.m:133-153`). `NVMTLDevice` depends on `MTLIOAccelDevice` / `MTLDeviceSPI` selector parity. |
| **MEDIUM** | `libphxvcnvt.dylib` (CoreMedia / VideoToolbox SPI) | Uses `#pragma pack(4)` `CMBaseClass`, `VTVideoDecoderClass`, `VTVideoEncoderClass` vtables and `dlsym` for `VTRegisterVideoDecoderWithInfo` / `VTRegisterVideoEncoderWithInfo`. | Missing `VTRegister*` returns `-ENOSYS` cleanly (`phxvcnvt.m:377-379`), but a vtable slot shift in `CMBaseClass` / `VTVideoDecoderClass` would corrupt calls inside media processes unless version-gated. |
| **LOW** | `SMCPhxSensor.kext` (VirtualSMC + XNU `rdmsr_carefully`) | Uses `com.apple.kpi.unsupported`, `rdmsr_carefully()`, `sysctl_register_oid()`, and VirtualSMC `SubmitPlugin`. | Pure public-style IOKit + VirtualSMC API; CPUID-gated to AMD Family `0x19` and kill-switch `-smcphxoff`. |

---

## 2. Comprehensive Codebase Audit (`file:line`)

### 2.1 `src/phxbringup/` (Kernel Bring-up, GPUVM, SurfaceShare, VCN)

| File & Line | Symbol / KPI / Struct Assumption | Category | Risk on macOS 26.x → 27 |
|---|---|---|---|
| `src/phxbringup/v2/Info.plist:41-57` | `OSBundleLibraries`: links `com.apple.kpi.unsupported` (`19.0`), `com.apple.iokit.IOSurface` (`1.0`), `com.apple.iokit.IOPCIFamily` (`2.9`). | Private/Unsupported KPI | **Medium.** Apple periodically removes symbols from `com.apple.kpi.unsupported` across major XNU releases. |
| `src/phxbringup/v2/PhxSurfaceShare.cpp:30-39,79,96` | Hand-declared `class IOSurface` (`getMemoryDescriptor`, `getWidth`, `getHeight`, `getBytesPerRow`, `getPixelFormat`) and raw C++ mangled symbol `_ZN13IOSurfaceRoot13lookupSurfaceEjP4task`. | Private IOKit C++ ABI | **Medium.** If `IOSurfaceRoot::lookupSurface` changes signature or `IOSurface` changes method linkage, `PhxBringup.kext` fails to link at boot or mismatches ABI. |
| `src/phxbringup/v2/PhxV2Tables.h:26` | `kKextBuild = 36` invariant checked by host startup contracts (`startup-config.{m2,trial}.json`). | Internal ABI Contract | **Low (OS-independent).** Must stay `36`; never bump for isolated OS-resilience changes. |
| `src/phxbringup/core/backend_iokit.cpp:462` | Calls `sysctl_register_oid()` / `SYSCTL_PROC` handlers. | XNU BSD KPI | **Medium.** `SYSCTL_PROC` handlers MUST return `EBUSY` (16), never `EAGAIN` (35), because XNU `sysctl_root()` retries `EAGAIN` in an infinite loop (`src/phxbringup/core/phx_ip.h:260`, `src/phxbringup/core/ip/smu13.cpp:489`). |
| `src/phxbringup/v2/PhxAccelBridge.cpp:20` | `extern "C" void proc_selfname(char *buf, int size);` from `com.apple.kpi.bsd`. | XNU BSD KPI | **Low.** Stable across Darwin versions, but verify export in `BootKernelExtensions.kc` before macOS 27 boot. |

---

### 2.2 `src/phxaccel/` (IOAcceleratorFamily2, PhxAMDFB, PhxAGDC) — Highest Fragility

#### A. Hardcoded `IOAcceleratorFamily2` Class Sizes (`src/phxaccel/accel/re/` & `iofam/`)

Every subclass of `IOAcceleratorFamily2` embeds an `_opaque` byte array sized to match the macOS 15/26 kernel binary. If macOS 27 enlarges ANY of these parent classes by even 8 bytes, `NMXAccel`'s subclass member fields will overlap the parent class's tail and corrupt kernel memory.

| File & Line | Private Base Class | Hardcoded Size |
|---|---|---|
| `src/phxaccel/accel/re/IOAccelerator.h:82` | `IOAccelerator` | `136` bytes (`0x88`) |
| `src/phxaccel/accel/re/IOGraphicsAccelerator2.h:74,195` | `IOGraphicsAccelerator2` | `0xdd8` (`3544` bytes) + 84 virtual slots (`268..351`) |
| `src/phxaccel/accel/iofam/IOAccelSubmitter2.h:10,33` | `IOAccelSubmitter2` | `0x568` bytes |
| `src/phxaccel/accel/iofam/IOAccelContext2.h:10,66` | `IOAccelContext2` | `0x10a8` bytes |
| `src/phxaccel/accel/iofam/IOAccel2DContext2.h:10,25` | `IOAccel2DContext2` | `0x1100` bytes |
| `src/phxaccel/accel/iofam/IOAccelGLContext2.h:10,30` | `IOAccelGLContext2` | `0x1238` bytes |
| `src/phxaccel/accel/iofam/IOAccelCLContext2.h:10,23` | `IOAccelCLContext2` | `0x10e8` bytes |
| `src/phxaccel/accel/iofam/IOAccelVideoContext2.h:10,23` | `IOAccelVideoContext2` | `0x10e8` bytes |
| `src/phxaccel/accel/iofam/IOAccelSurface.h:10,44` | `IOAccelSurface` | `0x1338` bytes |
| `src/phxaccel/accel/iofam/IOAccelLegacySurface.h:10,24` | `IOAccelLegacySurface` | `0x13b0` bytes |
| `src/phxaccel/accel/iofam/IOAccelDisplayMachine.h:10,37` | `IOAccelDisplayMachine` | `0x178` bytes |
| `src/phxaccel/accel/iofam/IOAccelLegacyDisplayMachine.h:10,38` | `IOAccelLegacyDisplayMachine` | `0x1f8` bytes |
| `src/phxaccel/accel/iofam/IOAccelDisplayPipe.h:10,57` | `IOAccelDisplayPipe` | `0x318` bytes |
| `src/phxaccel/accel/iofam/IOAccelLegacyDisplayPipe.h:10,29` | `IOAccelLegacyDisplayPipe` | `0x380` bytes |
| `src/phxaccel/accel/iofam/IOAccelEventMachine2.h:10,66` | `IOAccelEventMachine2` | `0xf0` bytes |
| `src/phxaccel/accel/iofam/IOAccelEventMachineFast2.h:9,63` | `IOAccelEventMachineFast2` | `0xd30` bytes |
| `src/phxaccel/accel/iofam/IOAccelResource2.h:10,61` | `IOAccelResource2` | `0x180` bytes |
| `src/phxaccel/accel/iofam/IOAccelShared2.h:10,27` | `IOAccelShared2` | `0x138` bytes |
| `src/phxaccel/accel/iofam/IOAccelMemory.h:10,42` | `IOAccelMemory` | `0xb0` bytes |
| `src/phxaccel/accel/iofam/IOAccelSysMemory.h:10,34` | `IOAccelSysMemory` | `0x198` bytes |
| `src/phxaccel/accel/iofam/IOAccelVidMemory.h:10,36` | `IOAccelVidMemory` | `0x110` bytes |
| `src/phxaccel/accel/iofam/IOAccelMemoryMap.h:10,39` | `IOAccelMemoryMap` | `0x118` bytes |
| `src/phxaccel/accel/iofam/IOAccelTask.h:10,33` | `IOAccelTask` | `0x258` bytes |
| `src/phxaccel/accel/iofam/IOAccelStatistics2.h:12,34` | `IOAccelStatistics2` | `0x68` bytes |

#### B. Naked-Assembly Vtable Byte-Offset Thunks (`tahoe_fwd.h`)

| File & Line | Assumption | Risk |
|---|---|---|
| `src/phxaccel/accel/tahoe_fwd.h:88-157` | **68 `__attribute__((naked))` x86_64 jump thunks** indexing directly into Apple's `__ZTV16IOAccelResource2`, `__ZTV16IOAccelSysMemory`, `__ZTV16IOAccelVidMemory`, `__ZTV20IOAccelLegacySurface`, `__ZTV24IOAccelLegacyDisplayPipe`, `__ZTV17IOAccel{GL,2D,CL}Context2`, `__ZTV20IOAccelVideoContext2`, `__ZTV24IOAccelEventMachineFast2`, `__ZTV27IOAccelLegacyDisplayMachine`, `__ZTV16IOAccelMemoryMap`, and `__ZTV22IOGraphicsAccelerator2` at hardcoded byte offsets (e.g. `*448(%r11)`, `*2592(%r11)`, `*2944(%r11)`, `*2160(%r11)`). | **CRITICAL.** Any single virtual method added or reordered in `IOAcceleratorFamily2` shifts these offsets and causes an immediate jump to the wrong function / kernel panic. Must be regenerated per macOS release from the target `IOAcceleratorFamily2` binary via `gen_tahoe_fwd.py` and gated at load time. |

#### C. Raw Private Object Byte Offsets & Mangled C++ Symbols (`nvrm-accel.cpp`, `nvaccel_stubs.h`)

| File & Line | Raw Offset / Mangled Symbol | What It Accesses | Risk |
|---|---|---|---|
| `src/phxaccel/accel/nvaccel_stubs.h:26-43` | `NVResource` (`IOAccelResource2`) `+0xae`, `+0xb8`, `+0xc0`, `+0xd0` | Base mip level, row pitch, backing pitch, total allocation size. | **CRITICAL** |
| `src/phxaccel/accel/nvaccel_stubs.h:92` | `NVVidMemory` (`IOAccelVidMemory`) `+0x40` | Total VRAM allocation size. | **CRITICAL** |
| `src/phxaccel/accel/nvaccel_stubs.h:116,121,134` | `NVSurface` (`IOAccelLegacySurface`) `+0x1160`, `+0x11b0`, `+0x11c0` | Surface mode bits (`smode`) and 32-slot `IOAccelResource2*` buffer array. | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:159` | `IOAccelMemoryMap` `+0x80` | Alignment field. | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:349-373` | `IOAccelConfig` struct offsets `+0x00..+0x64` (`+0x28` max FB, `+0x2c`, `+0x30..+0x58`, `+0x64`) | `populateAccelConfig()` hardware capabilities block. | **HIGH** |
| `src/phxaccel/accel/nvrm-accel.cpp:518-575,641,1046` | `IOGraphicsAccelerator2` `+0xc78` (flags), `+0xcb0`; `IOAccelDisplayMachine` `+0x88` (pipe array), `+0x108` (pipe count), `+0x10c`; `IOAccelDisplayPipe` `+0x98` (FB pointer), `+0x282`, `+0x298`. | Display machine / pipe discovery and accelerator enablement (`acceleratorWaitEnabled()`). | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:1079,1149-1221` | `IOAccelVidMemory` `+0x40` (want bytes), `+0xc8` (physical address). | VRAM physical backing registration. | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:1090,1446-1454,3138-3263` | `IOAccelResource2` `+0x88` (memory obj), `+0xb0` (width), `+0xb2` (height), `+0xb8` (pitch), `+0xc0` (backing pitch). | Resource geometry & display-pipe scan-out resolution. | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:1985-1992` | Mangled C++ symbols: `_ZN13IOSurfaceRoot13lookupSurfaceEjP4task`, `_ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej`, `_ZN16IOAccelVidMemory4wireEv`, `_ZN20IOSurfaceDeviceCache10setCurrentEv`, `_ZNK9IOSurface19getMemoryDescriptorEv`, `_ZNK9IOSurface12getSurfaceIDEv`, `_ZN22IOGraphicsAccelerator29lock_busyEv`, `_ZN22IOGraphicsAccelerator211unlock_busyEv`. | Direct calls into `IOSurface` and `IOAcceleratorFamily2` internal methods. | **HIGH** |
| `src/phxaccel/accel/nvrm-accel.cpp:1997-2013` | `IOGraphicsAccelerator2` `+0x88` (`IOLock*`), `+0x90` (waiter count `SInt32`). | Family lock acquisition (`nvFamLock` / `nvFamUnlock`). | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:2065-2302,2847-2979` | `IOAccelResource2` `+0xc` (flags), `+0x14` (type `0xc0`), `+0x30` (`valid*`), `+0xe0` (`IOSurfaceDeviceCache*`); `IOSurfaceDeviceCache` `+0x10` (`IOSurface*`), `+0x20` (`ctx`). | IOSurface VRAM coherence and zero-copy dirty tracking. | **CRITICAL** |
| `src/phxaccel/accel/nvrm-accel.cpp:65-74` | Hand-declared XNU KPIs (`thread_call_*`, `clock_interval_to_deadline`, `mach_absolute_time`, `absolutetime_to_nanoseconds`, `proc_selfname`). | XNU Mach/BSD KPI | **Low** |

#### D. `AppleGraphicsDeviceControl` (`phxagdc.cpp`, `nvrm-agdc-k5.h`, `AppleGraphicsDeviceControl_re.h`)

| File & Line | Private SPI / Struct Assumption | Risk |
|---|---|---|
| `src/phxaccel/accel/AppleGraphicsDeviceControl_re.h:12-30` | Private `AppleGraphicsDeviceControl` base class sized `0x110` (measured on macOS 15.7.9) + two `vendor_doDeviceAttribute` overloads + 8 `_RESERVED` vtable slots. | **HIGH.** `PhxDeviceControl` adds `uint8_t _pad[0x300]` (`phxagdc.cpp:46`) and checks `base->getClassSize() <= sizeof(PhxDeviceControl)` at runtime (`phxagdc.cpp:194-200`) — good model to replicate for `IOAcceleratorFamily2`! |
| `src/phxaccel/accel/phxagdc.cpp:19-35` | Packed `PhxAGDCVendorInfo` (`0x2c`) and `PhxAGDCGPUCapability` (`0xdc`) answered for AGDC commands `0x980` etc. | **HIGH.** Verified by `inSize`/`outSize` equality checks (`phxagdc.cpp:122,129`) — fails closed with `kIOReturnBadArgument` if WindowServer/CoreDisplay changes struct size! |
| `src/phxaccel/accel/nvrm-agdc-k5.h:32-60,278` | Packed `NVAGDCTiming` (`0x94`), `NVAGDCLinkConfig` (`0xb0`, `port` at `+0xa4`), `NVAGDCFBExtCap` (`0x196c`) for AGDC `0x921` / `0x711`. | **HIGH.** Size-checked before write (`nvrm-agdc-k5.h:278`). |
| `src/phxaccel/PhxHardwarePolicy.hpp:6-8` | `allowDevice()` explicitly gates `darwinMajor == 25`. | **Safe (fail-closed)** on Darwin 26, though currently only tested/applied where `PhxHardwarePolicy` is invoked. |
| `src/phxaccel/Info.plist:13-24,36,50` | Links `com.apple.AppleGraphicsDeviceControl`, `IOAcceleratorFamily2`, `IOGraphicsFamily`, `IOSurface`; `PhxAMDFB` `IOProbeScore=60000`; `MetalPluginName=../../../Library/GPUBundles/NVMTLDriver`. | **Medium.** Verify `MetalPluginName` relative path resolution and `IOFramebuffer` probing still work on macOS 27. |

---

### 2.3 `src/nmtrust/` (Lilu AMFI Library-Validation Hook)

| File & Line | Private SPI / Kernel Hook | Risk & Existing Guard |
|---|---|---|
| `src/nmtrust/nmtrust.cpp:175-193` | Lilu `KernelPatcher::solveSymbol` for `_csfg_get_cdhash` and `_csfg_get_path`; `KernelPatcher::routeMultiple` on `_mac_file_check_library_validation` (5 args) and `_mac_file_check_mmap` (6 args). | **HIGH (ABI sensitive, well-guarded).** Deliberately avoids `fileglob`/`vnode` struct offsets by calling `_csfg_get_cdhash`/`_csfg_get_path`. Fails closed (leaves kernel untouched) if either symbol is missing. **Caveat:** If XNU adds/reorders arguments on `mac_file_check_library_validation` or `mac_file_check_mmap` in Darwin 26 without renaming the symbol, `wrapCheckLV`/`wrapCheckMmap` prototypes (`nmtrust.cpp:161,169`) must be audited via disassembly before bumping the version cap. |
| `src/nmtrust/nmtrust.cpp:215-219` | Lilu `PluginConfiguration` pins min/max kernel version strictly to `[KernelVersion::Tahoe (25), 25]` (overridable only with `-nmtrustbeta`). | **SAFE (fail-closed).** On macOS 27 (`Darwin 26`), `NMTrust` will NOT patch XNU by default, preventing a boot panic. |
| `src/nmtrust/nmtrust_policy.h:29-68` | Allow-listed root prefixes: `/Library/GPUBundles/`, `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`, and `/System/Volumes/Preboot/<uuid>/Library/GPUBundles/`. | **Low–Medium.** Verify WebKit GPUProcess sandbox rules (`com.apple.WebKit.GPUProcess.sb`) and CoreTypes firmlink path remain unchanged on macOS 27. |
| `src/nmtrust/Info.plist:28-37` | Depends on `as.vit9696.Lilu` and `com.apple.kpi.dsep`, `com.apple.kpi.unsupported`. | **Medium.** Requires a macOS 27-compatible `Lilu.kext` release first. |

---

### 2.4 `src/smcphx/` (`SMCPhxSensor.kext` — Read-Only CPU Thermal/Power)

| File & Line | Kernel / Framework Interface | Risk & Existing Guard |
|---|---|---|
| `src/smcphx/SMCPhxSensor.cpp:48,118-133` | Uses XNU `<i386/proc_reg.h>` `rdmsr_carefully()` (from `com.apple.kpi.unsupported`). | **Low.** `rdmsr_carefully` handles `#GP` faults cleanly without panicking. |
| `src/smcphx/SMCPhxSensor.cpp:58,199-205,517,544` | `VirtualSMCAPI::registerHandler` + `callPlatformFunction(VirtualSMCAPI::SubmitPlugin)` + `VirtualSMCValue` subclassing. | **Low.** Tied to `VirtualSMC.kext` ABI (not Apple private SPI); verify `VirtualSMC` compatibility on macOS 27. |
| `src/smcphx/SMCPhxSensor.cpp:418,431-436,526-531` | `-smcphxoff` kill-switch, strict CPUID Family `0x19` gate, delayed 20 s `sysctl_register_oid()`. | **Safe.** Fails closed to no-op if CPU is not Family `0x19` or `-smcphxoff` is passed. |
| `src/smcphx/Info.plist:43-63` | Links `as.vit9696.Lilu`, `as.vit9696.VirtualSMC`, `com.apple.kpi.unsupported`, `com.apple.kpi.dsep`. | **Low.** No `KernelVersion` cap needed unless `rdmsr_carefully` or `Lilu`/`VirtualSMC` changes. |

---

### 2.5 `src/nmplugin/` (Metal `NVMTLDriver.bundle` & CoreMedia/VideoToolbox `libphxvcnvt.dylib`)

| File & Line | Private Framework / SPI / Runtime Hook | Risk & Current Guard |
|---|---|---|
| `src/nmplugin/NVMTLDevice.m:159-163,187,601-603,629,1686,1727` | Subclasses private `MTLIOAccelDevice`, conforms to private `MTLDeviceSPI`, hooks `MTLIOAccelResourcePool` / `MTLIOAccelPooledResource`, implements `newLibraryWithStitchedDescriptorSPI:` and `newLibraryWithImageFilterFunctionsSPI:`. | **HIGH.** `MTLIOAccelResourcePool` lookup checks `if (!POOL || !RES)` (`NVMTLDevice.m:603`), which degrades cleanly, but Metal major releases frequently add required `MTLDeviceSPI` methods or alter `MTLIOAccelDevice` ivars/initializers. |
| `src/nmplugin/NVMTLForward.m:31-53,101-125,218` | Dynamic ObjC selector forwarding table mapping `NVMTL*` classes to private `MTLIOAccel*` and `_MTL*` classes (`objc_copyClassList`, `class_copyMethodList`). | **Medium.** Resilient by design (introspects live runtime classes), but new Metal 4/5 SPIs returning non-id structs or requiring real state rather than zero-stub returns can break apps on macOS 27. |
| `src/nmplugin/NVMTLObjects.h:337,365-369` | Declares categories on private `MTLSharedTextureHandle (NVMTLSPI)` and `MTLIOAccelDevice (NVMTLApps1)`. | **Medium.** Depends on selector names in `Metal.framework`. |
| `src/nmplugin/NVMTLGLVBlank.m:27-49,130-163,172-177` | Runtime swizzle of `-[NSCGLSurface synchronize]`; reads private ivars `_imageQueue` and `_windowID` via `class_getInstanceVariable` + `ivar_getOffset`; calls private QuartzCore symbols `CAImageQueueGetUnconsumedImageCount` and `CAImageQueueGetVBLInfo` (`struct nvglvbl_info { uint64_t host_time; double seconds; float rate; }`). | **Medium (well-guarded).** Probes every class, method, ivar, and `dlsym` symbol dynamically (`NVMTLGLVBlank.m:133-153`); if any is missing it logs and skips swizzling. **Caveat:** If `struct nvglvbl_info` changes layout while `CAImageQueueGetVBLInfo` keeps its name, add a macOS major version guard + `NVMTL_NO_GL_VBLANK_FIX=1` fallback. |
| `src/nmplugin/phxvcnvt_spi.h:66-91,123-156,177-201` | `#pragma pack(4)` private `CMBaseClass`, `VTVideoDecoderClass`, `VTVideoEncoderClass` vtables; private CoreMedia/VideoToolbox exports `CMDerivedObjectCreate`, `CMBaseObjectGetDerivedStorage`, `VTVideoDecoderGetClassID`, `VTDecoderSession*`, `VTVideoEncoderGetClassID`, `VTRegisterVideoEncoderWithInfo`, `VTEncoderSession*`. | **HIGH.** Structs are read positionally by VideoToolbox (`phxvcnvt_spi.h:13-14`). `phxvcnvt_decoder.mm:1110-1160` and `phxvcnvt_encoder.mm` construct 4-byte-offset packed static vtables. |
| `src/nmplugin/phxvcnvt.m:371-413,439-444` | Resolves `VTRegisterVideoDecoderWithInfo` via `dlsym(RTLD_DEFAULT, ...)` and registers `avc1`/`hvc1`/`vp09`/`av01` with `CMClassImplementationID`, `VTRating=1000`, `VTIsHardwareAccelerated=@YES`. | **Medium.** Returns `-ENOSYS` if `dlsym` fails; VideoToolbox falls back to software decode cleanly. Still needs Darwin-major version gate before calling `VTRegister*` on unknown macOS 27 unless `NVMTL_VCNVT_FORCE_UNVERIFIED=1`. |
| `src/nmplugin/NVMTLDevice.m:279,307,430,497` | Legacy `dlsym` lookups for `VTRegisterVideoDecoderWithInfo` / `VTRegisterVideoEncoderWithInfo` in `NVMTLDevice.m`. | **Medium.** Same fallback and version-gate requirement as `phxvcnvt.m`. |
| `src/nmplugin/NVMTLLibraryLoad.m:242-270,801-842` | `dlopen`/`dlsym` into `libnvmtl_translate.dylib` and bundled `air-runtime/libLLVM.dylib`; parses Apple AIR bitcode container header offsets (`+0x18`, `+0x20` at `NVMTLLibraryLoad.m:1071,2163`). | **Medium.** Apple Metal shader AIR bitcode/LLVM version upgrades between macOS 26 and 27 can introduce new LLVM intrinsics or bitcode wrapper fields; must fail compilation gracefully (`NSError`) rather than crashing. |

---

## 3. Runtime Probing & Unknown-OS Fail-Closed Degradation Contract

To guarantee that upgrading from **macOS 26.x → 26.y** or **macOS 26 → 27 (`Darwin 25 → 26`)** NEVER panics the kernel or brick-loops WindowServer, every NullArc layer MUST enforce the following 5-point contract:

### Rule 1: Explicit Darwin Major Version Gate (Fail-Closed by Default)
- **Supported ceiling:** `kMaxVerifiedDarwinMajor = 25` (macOS Tahoe 26.x).
- **Kernel kexts (`PhxAccel`, `PhxBringup`, `NMTrust`):**
  - `NMTrust.kext`: Keep `PluginConfiguration` max kernel at `KernelVersion::Tahoe` (`25`). Only `-nmtrustbeta` overrides it during controlled developer bring-up.
  - `PhxAccel.kext` (`NMXAccel::probe()` / `start()` and `PhxAMDFB::start()`): Check `version_major` (XNU `<libkern/version.h>`) against `25` (overridable ONLY via an explicit opt-in boot-arg such as `-phxbetaos` / `phx_allow_unknown_os=1`). On `version_major > 25` without opt-in, return `false` from `start()` so macOS stays on the firmware GOP framebuffer cleanly.
  - `PhxBringup.kext`: In OpenCore `config.plist`, set `MinKernel = 25.0.0` and `MaxKernel = 25.99.99` for production EFIs so an accidental macOS 27 boot skips injection automatically until a macOS 27-verified build is installed.
- **Userspace (`NVMTLDriver.bundle`, `libphxvcnvt.dylib`):**
  - Query `sysctlbyname("kern.osrelease", ...)` (or `NSProcessInfo.operatingSystemVersion.majorVersion`) once at constructor/init time.
  - On macOS `> 26` without an explicit developer override (`NVMTL_ALLOW_UNKNOWN_OS=1`):
    - `libphxvcnvt.dylib` MUST NOT call `VTRegisterVideoDecoderWithInfo` / `VTRegisterVideoEncoderWithInfo` (VideoToolbox transparently falls back to CPU decode/encode).
    - `NVMTLGLVBlank.m` MUST NOT swizzle `-[NSCGLSurface synchronize]`.

### Rule 2: Mandatory Runtime `OSMetaClass::getClassSize()` Guard Before Subclassing Private Apple Classes
Replicate the proven `phxagdc.cpp:194-200` guard for **every** `IOAcceleratorFamily2` base class before `NMXAccel::start()` constructs any accelerator object:

```cpp
// Required runtime class-size verification table (all must match exact compiled header sizes)
struct BaseSizeExpectation {
    const char *className;
    uint32_t expectedBytes;
};
static constexpr BaseSizeExpectation kExpectedSizes[] = {
    { "IOAccelerator",              136u    },
    { "IOGraphicsAccelerator2",     0xdd8u  },
    { "IOAccelSubmitter2",          0x568u  },
    { "IOAccelContext2",            0x10a8u },
    { "IOAccel2DContext2",          0x1100u },
    { "IOAccelGLContext2",          0x1238u },
    { "IOAccelCLContext2",          0x10e8u },
    { "IOAccelVideoContext2",       0x10e8u },
    { "IOAccelSurface",             0x1338u },
    { "IOAccelLegacySurface",       0x13b0u },
    { "IOAccelDisplayMachine",      0x178u  },
    { "IOAccelLegacyDisplayMachine",0x1f8u  },
    { "IOAccelDisplayPipe",         0x318u  },
    { "IOAccelLegacyDisplayPipe",   0x380u  },
    { "IOAccelEventMachine2",       0xf0u   },
    { "IOAccelEventMachineFast2",   0xd30u  },
    { "IOAccelResource2",           0x180u  },
    { "IOAccelShared2",             0x138u  },
    { "IOAccelMemory",              0xb0u   },
    { "IOAccelSysMemory",           0x198u  },
    { "IOAccelVidMemory",           0x110u  },
    { "IOAccelMemoryMap",           0x118u  },
    { "IOAccelTask",                0x258u  },
    { "IOAccelStatistics2",         0x68u   },
};
```

If **any** class is missing or its live `OSMetaClass::getClassSize() != expectedBytes`, log the exact mismatch (`class`, `live`, `compiled`), refuse to start `NMXAccel`, and return `false` cleanly.

### Rule 3: Vtable & Symbol Pre-Flight Verification Before Enabling `tahoe_fwd.h`
- Never ship a `PhxAccel.kext` across a major macOS release without regenerating `tahoe_fwd.h` against the new OS's `IOAcceleratorFamily2` binary (from `/System/Library/KernelCollections/BootKernelExtensions.kc` or KDK) and diffing all 68 vtable byte offsets.
- Record the verified `IOAcceleratorFamily2` Mach-O UUID / build string in the release manifest (`MANIFEST.txt`) alongside `PhxAccel.kext`.

### Rule 4: Dynamic Runtime Probing in Userspace (Zero Unchecked Hard Links to Private SPIs)
- Resolve private framework symbols (`VTRegisterVideoDecoderWithInfo`, `VTRegisterVideoEncoderWithInfo`, `CAImageQueueGetUnconsumedImageCount`, `CAImageQueueGetVBLInfo`) strictly via `dlsym(RTLD_DEFAULT, ...)` and fail closed if `NULL`.
- Validate Objective-C classes, methods, and ivars (`objc_getClass`, `class_getInstanceMethod`, `class_getInstanceVariable`) before swizzling or reading ivar offsets.
- Guard every `NVMTL` `MTLDeviceSPI` selector probe with `[obj respondsToSelector:]` and never crash if an optional private property is absent.

### Rule 5: Pre-Upgrade & Post-Upgrade Operational Checklist (macOS 26.x → 26.y and 26 → 27)

#### Minor Point Update (macOS 26.x → 26.y, same Darwin 25):
1. Run `sudo tools/nullarc-ctl.sh ota-prepare --efi-device disk0s1 --park` (captures OS/EFI/AuxKC state, refreshes verified `PhxGPU` snapshot, arms `local.nullarc.ota-finish`, and parks `phx-off` + `phxboot-off`).
2. Keep a verified rollback snapshot under `/private/var/db/nullarc-*` and a bootable backup USB EFI.
3. Install the macOS point update.
4. Before unparking, verify `IOAcceleratorFamily2` class sizes and `NMTrust` symbols did not drift (in Recovery or safe boot).
5. Run `sudo tools/nullarc-ctl.sh ota-finish --dry-run` then `--apply` to restore `PhxGPU`, regenerate `NMTrustList.kext`, and rebuild AuxKC preserving all 5 required kexts.

#### Major macOS Upgrade (macOS 26 → 27, Darwin 25 → 26):
1. **Park all NullArc services first** (`tools/recovery-rescue.sh --safe-mode --apply` or `ota-prepare --park`) and set `MaxKernel = 25.99.99` on `PhxBringup.kext`, `NMTrust.kext`, and `SMCPhxSensor.kext` in OpenCore `config.plist`.
2. Upgrade macOS on the firmware GOP framebuffer with NullArc disabled.
3. Offline-inspect the new macOS 27 `BootKernelExtensions.kc` / KDK:
   - Check `OSMetaClass` sizes for all 24 `IOAcceleratorFamily2` classes and `AppleGraphicsDeviceControl`.
   - Re-run `gen_tahoe_fwd.py` and audit all 68 vtable offsets + raw ivar offsets in `nvrm-accel.cpp` and `nvaccel_stubs.h`.
   - Disassemble `_mac_file_check_library_validation`, `_mac_file_check_mmap`, `_csfg_get_cdhash`, and `_csfg_get_path` to confirm argument/return ABI before raising `NMTrust`'s `KernelVersion` ceiling.
   - Verify `IOSurfaceRoot::lookupSurface` and `com.apple.kpi.unsupported` exports for `PhxBringup` and `SMCPhxSensor`.
   - Test `VTVideoDecoderClass` / `VTVideoEncoderClass` vtables in an isolated CLI harness (`VTDecompressionSessionCreate` / `VTCompressionSessionCreate`) before enabling `libphxvcnvt.dylib` system-wide.
   - Audit new `MTLDeviceSPI` selectors and AIR bitcode version changes in `NVMTLDriver.bundle`.
4. Package the macOS 27 build via `tools/build_release_bundle.py` (enforcing `codesign --verify --deep --strict`, exact `NMTrustList.kext` CDHash parity, and round-trip SHA-256 verification) before any live hardware trial.
