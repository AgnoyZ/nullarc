# VCN 4.0.2 Browser & System Media Hardware Decode Takeover Audit (Item 130)

Status: **100% read-only audit, diagnostic tool, and offline tests.** No live kext, plugin bundle,
`nvrm610.conf`, EFI, NVRAM, SIP, or `sysctl` value was modified, and **0 GPU / VCN submissions**
were dispatched.

Target baseline audited: NullArc v0.4.0+ (`PhxBringup` v2 `kKextBuild = 36`, `PhxAccel` / `NMXAccel`,
`NVMTLDriver.bundle` + `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib`) on AMD Radeon
780M (`gfx1103`, VCN 4.0.2), macOS Tahoe 26.x (`x86_64`), strict AMFI (`NMTrust.kext` + AuxKC
`NMTrustList.kext`), minimal SIP target `0x803`.

---

## 1. Executive Summary

VCN 4.0.2 hardware decode already works end-to-end in isolated probes for H.264, HEVC Main/Main10
(1080p coherent; 4K Main10 implemented in Stage 2 dynamic GPUVM BO mode), and AV1 Main 8/10-bit
(1080p verified on live hardware in Item #79). Yet real browsers and system media players (Chrome,
Safari, IINA, QuickTime, UU Remote) frequently miss VCN 4.0.2 hardware decode or silently fall back
to CPU software decoders.

This audit identifies **six distinct root causes**, ranked by real-world impact:

| ID | Severity | Root Cause | Affected Processes / Codecs |
|---|---|---|---|
| **VCN-TAKEOVER-01** | **Critical** | `NVMTLDevice.m` constructor (`nvmtl_nvdec_in_decode_service`) is **NVIDIA-only (`0x10de`)**. For AMD (`0x1002`), `nvmtl_nmxvt_register()` only fires inside `-[NVMTLDevice initWithAcceleratorPort:]` — causing BOTH (a) a **first-query false negative** on `VTIsHardwareDecodeSupported('avc1')` / first `VTCopyVideoDecoderList()` call, and (b) **zero registration** in any `VTDecoderXPCService` instance that never creates a Metal device. | Chrome (`VTDecoderXPCService` + GPU helper), Safari (`WebKit.GPU` / `VTDecoderXPCService`), QuickTime, IINA, UU Remote |
| **VCN-TAKEOVER-02** | **High** | **Sandbox denial `deny(1) iokit-open-user-client IOAccelPhxNativeClient`** inside `VTDecoderXPCService` (and `WebKit.GPU`). `VTDecoderSandboxProfile.sb` denies `PhxBringup` (`IOAccelPhxNativeClient`) and allows only `(iokit-connection "IOAccelerator")` (`NMXAccel` -> `IOAccelNMXNativeProxy`). While `PhxBringupVcnTransport` tries `NMXAccel` first, **three other call sites** still open `PhxBringup` directly (`nvmtl_phx_mark_open()` in `src/nmplugin/nvmtl_vk.c`, `libvulkan_radeon.dylib` fallback / `PhxBringup`-first opens, and `nvmtl_pm4_phxn_c.c`), producing real sandbox denials inside `VTDecoderXPCService` whenever Metal/RADV initializes. | `VTDecoderXPCService`, `com.apple.WebKit.GPU`, Chrome GPU Helper |
| **VCN-TAKEOVER-03** | **High** | **4K / High-Ref Coherent Arena Cap (`debug.phx_vcn_gpuvm = 0` live):** Live kernel still runs with `debug.phx_vcn_gpuvm = 0` (128 MiB contiguous coherent arena). `decoderStartSession()` fails closed (`kVTVideoDecoderUnsupportedDataFormatErr`) on **4K AV1 8/10-bit** (162–287 MiB), **4K VP9 8/10-bit** (136–262 MiB), and **4K HEVC Main10 refs >= 3** (127–255 MiB) — dropping every 4K YouTube/streaming AV1 & HDR10 stream to CPU. | All browsers/players on 4K AV1, 4K HEVC Main10 (`refs>=3`) |
| **VCN-TAKEOVER-04** | **Medium** | **Missing in-band FourCC registrations (`avc3`, `hev1`)** in `src/nmplugin/phxvcnvt.m::NMXVT_Register()`. `PhxVcnVtCreateInstance()` already normalizes `avc3 -> avc1` and `hev1 -> hvc1`, but `NMXVT_Register()` only calls `VTRegisterVideoDecoderWithInfo` for `avc1`, `hvc1`, `vp09`, `av01`. HLS / fragmented-MP4 (fMP4) web streams using `avc3`/`hev1` sample entries bypass VCN. | Safari HLS, Chrome MSE fMP4 (`avc3` / `hev1`), IINA |
| **VCN-TAKEOVER-05** | **OS Boundary (Documented)** | **macOS `x86_64` VideoToolbox VP9 (`vp09`) Broker Rejection (`-12906`)**: Apple's Intel macOS VideoToolbox decoder broker only consults dynamically registered factories for codec types present in its built-in platform codec table (`avc1`, `hvc1`, `av01`). On `x86_64` without `IOGVAXDecode` / `IOAVDHEVCDecodeCapabilities` IORegistry keys, `VTIsHardwareDecodeSupported('vp09') == false` and `VTDecompressionSessionCreate('vp09')` returns `-12906` **before** calling `libphxvcnvt`. | All VideoToolbox consumers for `vp09` (Chrome falls back to libvpx/dav1d; Safari/IINA fall back to SW VP9) |
| **VCN-TAKEOVER-06** | **Medium (WebKit.GPU)** | **`com.apple.WebKit.GPUProcess.sb` IOKit restrictions**: (a) `(deny iokit-get-properties)` blocks `queryCoherentPoolBytes()` / `queryGpuVmPoolBytes()` from reading `phx-vcn-*-pool-bytes` on `PhxBringup` (falling back to quota defaults), and (b) when `ENABLE_SANDBOX_MESSAGE_FILTER == YES`, the `IOAccelerator` message filter statically lists only legacy Metal/GL selectors (`0,1,2,4..12,14..17,20,24,28..31,39,40,256..267`), omitting VCN selectors `120..127, 130..131` (currently relying on Apple's `(allow (with report) (with telemetry) iokit-external-method)` fallback). | `com.apple.WebKit.GPU` (Safari in-process VT path) |

### Implemented Fixes (Item 163 Hardening Status — Offline Verified)

- **VCN-TAKEOVER-04 (Fixed, offline-verified — `avc3` / `hev1` registration):**
  - `src/nmplugin/phxvcnvt.m::NMXVT_Register()` registers all six clear FourCCs
    (`avc1`, `avc3`, `hvc1`, `hev1`, `vp09`, `av01`) with consistent
    `CMClassImplementationID` metadata (`org.nullarc.phxvcnvt.{avc,avc3,hevc,hev1,vp9,av1}`),
    `VTIsHardwareAccelerated = YES`, matching `VTRating`, and fail-closed status return.
  - `PhxVcnVtProfileSupported()`, `phxvcnvtIsSupportedCodec()`, `PhxVcnVtFactoryCalls()` and
    `PhxVcnVtCreateInstance()` handle `avc3` (H.264 8-bit 4:2:0) and `hev1` (HEVC
    Main/Main10) identically to `avc1`/`hvc1`, while keeping fail-closed rejection of 10-bit
    H.264, 4:2:2/4:4:4/12-bit HEVC and unknown profiles.
  - `src/vcn_plugin_bundle/Info.plist.in` exposes the matching default sample entries
    (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`; no FairPlay/DRM FourCCs) and
    `phx_vcn_cm_plugin.c` allows `avc3`/`hev1`.
  - `src/vcn/phx_vt_routing.{h,cpp}` now models `Codec::Avc3` / `Codec::Hev1` (in-band
    parameter sets or out-of-band `avcC`/`hvcC`) with dedicated registrations
    (`org.nullarc.vt.vcn.avc3`, `org.nullarc.vt.vcn.hev1`, `org.nullarc.vt.vcn.hev1.main10`),
    P010/NV12 pixel plans, and canonical `'avc1'`/`'hvc1'` mapping onto the VCN transport.
- **VCN-TAKEOVER-02 (Fixed, offline-verified — `NMXAccel`-first sandbox-safe opens):**
  - `src/nmplugin/nvmtl_vk.c::nvmtl_phx_mark_open()`,
    `src/nmplugin/nvmtl_pm4_phxn_c.c::nvmtl_phxn_c_open()` and
    `src/vcn/phx_vcn_userclient_transport.cpp::openFirstService()` try
    `IOServiceMatching("NMXAccel")` first and fall back to `"PhxBringup"` only when
    `NMXAccel` is absent. If `NMXAccel` exists and `IOServiceOpen` fails (including
    `kIOReturnNotPermitted` inside `VTDecoderXPCService` / `WebKit.GPU`), they fail closed
    instead of issuing a doomed direct `PhxBringup` open.
  - Why this removes the denial: MACF Sandbox evaluates `iokit-open-user-client` against the
    service being opened. `NMXAccel` inherits `IOAccelerator` (allowed by
    `VTDecoderSandboxProfile.sb` and `com.apple.WebKit.GPUProcess.sb`); the kernel then creates
    `IOAccelNMXNativeProxy`/`IOAccelPhxNativeClient` in kernel space without re-running the
    userspace sandbox check. Direct `PhxBringup` opens were what produced
    `Sandbox: VTDecoderXPCService deny(1) iokit-open-user-client IOAccelPhxNativeClient`.
  - Audit of remaining `IOServiceMatching("PhxBringup")` sites in `src/nmplugin/` and
    `src/vcn/`: `src/vcn/phx_vcn_userclient_transport.cpp` uses it only for best-effort,
    read-only `IOServiceGetMatchingService` property reads (`phx-vcn-*-pool-bytes`), never
    `IOServiceOpen`; `src/nmplugin/nvmtl_pm4_phxn_transport.h` still opens `PhxBringup`
    directly, but is used only by the standalone offline tool `tools/native_compute_probe.cpp`
    (not by the driver bundle or sandboxed decode paths); `src/nmplugin/NVMTLObjects.m` has no
    direct `PhxBringup` open. No live binaries, kexts, configs or sysctls were touched.
- **VCN-TAKEOVER-06 (Fixed, offline-verified — additive selector pool-bytes exposure, Wave 7C / P12-2b):**
  - `src/phxbringup/PhxVcnABI.h` adds `PHXN_VCN_POOLS_ABI` (1) with **no wire-struct size change**
    (`phxn_info` stays 192 B, `phxn_vcn_stats_out` stays 48 B). `src/phxbringup/v2/PhxNativeClient.cpp`
    sets `phxn_info.reserved[1] = PHXN_VCN_POOLS_ABI` and carries the coherent all-MC arena pool bytes
    (`phx-vcn-arena-pool-bytes`, uint32 saturated) in `reserved[0]` while the VCN gate is on; the
    device-wide `PHXN_SEL_VCN_STATS` (handle 0) reply carries the dynamic GPUVM pool bytes
    (`phx-vcn-gpuvm-pool-bytes`, uint64) in its previously unused `reserved` tail. An older kext leaves
    both zero; older userland ignores them. `kKextBuild` remains **36**.
  - `src/vcn/phx_vcn_userclient_transport.{h,cpp}` reads both budgets over the already-permitted
    user-client connection (`readSelectorPoolBudgets` / `querySelectorPoolBudgets`) and prefers them
    whenever `PHXN_VCN_POOLS_ABI` is advertised; `PhxBringupVcnTransport::open()` caches them
    (`poolBudgetsFromSelector()`, `coherentPoolBytes()`, `gpuVmPoolBytes()`). Only a pre-pools kext
    falls back to the IORegistry property seam (`UserClientOps::query*PoolBytes()`); when neither
    is readable the value is 0 and the planners use their bounded defaults (`PHXN_VCN_MAX_MC_ARENA` /
    dynamic GPUVM quotas). Inside `WebKit.GPU`, `(deny iokit-get-properties)` therefore no longer
    zeroes the pool budgets.
  - Offline verification: `tests/test_phx_vcn_abi.cpp` (ABI/offset/version invariants),
    `tests/test_phx_vcn_userclient_transport.cpp` (`testSelectorPoolBudgetsAndWebKitSandboxFallback`:
    new-kext selector hit, WebKit.GPU property-denied simulation, old-kext property fallback, stale
    property authority, close() reset), and `tests/test_vcn_browser_hardening.py` source gates.
- **Offline verification:** `tests/test_phx_vcn_vt_registration.m` (six-FourCC metadata,
  fail-closed profile checks), `tests/test_phx_vt_routing.cpp` (`avc3`/`hev1` routing, pixel
  plans, 4K HEVC Main10 and 4K AV1 coherent-vs-GPUVM budget checks),
  `tests/test_vcn_browser_hardening.py` (source-level registration/open-order gates plus
  offline compile-and-run of the routing test), and `tests/test_phx_vcn_vt_backend.mm` /
  `tests/test_phx_vcn_vt_real_pipeline.mm` (mock backend and real-opener
  `PhxVcnVtCreateInstance` for `avc3`/`hev1`, fake-kernel dynamic GPUVM 4K preflight). Live
  verification remains gated on owner approval (Stage 3 dynamic GPUVM enablement,
  `debug.phx_vcn_gpuvm=1`).

---

## 2. Deep Root-Cause Analysis: `VTDecoderXPCService` Sandbox Denial & IOKit Class Rules

### 2.1 The Observed Denial

During Stage 3C-2 live testing, unified logs recorded:

```text
Sandbox: VTDecoderXPCService(7371) deny(1) iokit-open-user-client IOAccelPhxNativeClient
```

### 2.2 Exact macOS Sandbox Profile Allowlists (Read-Only Verified on macOS 26.x)

Direct inspection of Apple's shipped `.sb` profiles (parsed automatically by
`tools/vcn_vt_takeover_audit.py`) yields the exact kernel-enforced IOKit rules:

1. **`VTDecoderXPCService`**
   (`/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb`,
   identical to `VTDecoderXPCServiceZonto.xpc`):
   - Default policy: `(deny default)`
   - Imports `system.sb` and invokes `(system-graphics)`:
     - **`(allow iokit-open-service (iokit-registry-entry-class "IOAccelerator" "IOSurfaceRoot"))`**
     - **`(allow iokit-open-user-client (iokit-connection "IOAccelerator"))`**
     - `(allow iokit-open-user-client (iokit-user-client-class "IOAccelerationUserClient" "IOSurfaceAcceleratorClient" "IOSurfaceRootUserClient" "IOSurfaceSendRight" "IOFramebufferSharedUserClient" "AppleIntelMEUserClient" "AppleSNBFBUserClient" "AGPMClient" "AppleGraphicsControlClient" "AppleGraphicsPolicyClient" "AppleMGPUPowerControlClient"))`
     - `(allow file-read* file-test-existence (subpath "/Library/GPUBundles"))`
   - Explicit VideoToolbox user-client allowlist in `VTDecoderSandboxProfile.sb`:
     - `AppleAVDUserClient`, `AppleProResUserClient`, `AppleJPEGDriverUserClient`,
       `com_apple_AthenaUserClient`, `AppleAfterburnerUserClient`,
       `AppleVideoToolboxParavirtualizationUserClient`
   - Explicit file read paths:
     - `/System`, `/Library/Video/Plug-Ins`, `/Library/Video/Professional Video Workflow Plug-Ins`,
       `/Library/GPUBundles` (via `system-graphics`)
   - Entitlements (`codesign -d --entitlements -`):
     - `com.apple.security.cs.disable-library-validation = true`
     - `com.apple.private.codec-registry = true`
     - `com.apple.developer.hardened-process = true`
   - **No `apply-message-filter`** on `(iokit-connection "IOAccelerator")` in `VTDecoderSandboxProfile.sb`!
     That means **every external method selector (including VCN selectors `120..127` and `130..131`)
     passes freely through an `IOAccelerator` (`NMXAccel`) connection inside `VTDecoderXPCService`!**
   - **No `(deny iokit-get-properties)`**: reading `phx-vcn-arena-pool-bytes` and
     `phx-vcn-gpuvm-pool-bytes` from `PhxBringup` in IORegistry is permitted inside
     `VTDecoderXPCService`.

2. **`VTEncoderXPCService`** (`VTEncoderSandboxProfile.sb`):
   - Same `(system-graphics)` rules -> `(iokit-connection "IOAccelerator")` is **ALLOWED** with no
     message filter; `IOAccelPhxNativeClient` direct open is **DENIED**.
   - Explicit encoder user-clients: `com_apple_AVEBridgeUserClient`, `AppleProResUserClient`,
     `AppleJPEGDriverUserClient`, `AppleAVE2UserClient`,
     `AppleVideoToolboxParavirtualizationUserClient`.

3. **`com.apple.WebKit.GPU`** (`com.apple.WebKit.GPUProcess.sb`):
   - Allows `(iokit-open-service (iokit-connection "IOAccelerator"))` and
     `(iokit-open-user-client (iokit-connection "IOAccelerator"))`.
   - Denies `IOAccelPhxNativeClient` (direct open on `PhxBringup`).
   - Applies `(apply-message-filter ...)` when `ENABLE_SANDBOX_MESSAGE_FILTER == "YES"`:
     - Explicitly listed x86_64 external-method selectors:
       `0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 20, 24, 28, 29, 30, 31, 39, 40, 256, 257, 258, 261, 263, 264, 267`.
     - Selector `3` (`PHXN_SEL_BOCREATE`) is NOT listed; `IOAccelNMXNativeProxy` already remaps
       selector `15 -> 3` and `16 -> 21`, and `PhxBringupVcnTransport::ensureStaging()` retries
       selector `15` on `kIOReturnNotPermitted`.
     - VCN selectors `120..127, 130..131` are NOT in the static allowlist; on macOS 26.x they
       currently fall into `(allow (with report) (with telemetry) iokit-external-method)` (permitted
       with telemetry log noise, NOT hard-denied — though a future macOS tightening could turn that
       into a deny).
   - `(deny iokit-get-properties)` blocks reading `phx-vcn-arena-pool-bytes` and
     `phx-vcn-gpuvm-pool-bytes` from `PhxBringup` inside `WebKit.GPU` (only allowlisted keys like
     `IOGVA*`, `MetalPluginName`, `IOAVDHEVCDecodeCapabilities` are readable).

### 2.3 Why `deny(1) iokit-open-user-client IOAccelPhxNativeClient` Happened Anyway

Live IORegistry inspection on the running 780M system confirms that `VTDecoderXPCService` **already
successfully opens `IOAccelNMXNativeProxy` via `NMXAccel`**:

```text
+-o IOAccelNMXCarrier
  +-o IOAccelNMXNativeProxy  ("IOUserClientCreator" = "pid ..., VTDecoderXPCServ")
```

Why then does `Sandbox: VTDecoderXPCService(...) deny(1) iokit-open-user-client IOAccelPhxNativeClient`
still fire? Because **three non-VCN code paths** in the same process attempt a direct
`IOServiceOpen("PhxBringup", ..., 'N48N')` (whose `IOUserClientClass` in `PhxBringup`'s
`Info.plist` is `IOAccelPhxNativeClient`), which MACF Sandbox evaluates **before** `newUserClient`:

1. **`src/nmplugin/nvmtl_vk.c:2382-2388` (`nvmtl_phx_mark_open`)**:
   Opens `IOServiceMatching("PhxBringup")` directly with zero `NMXAccel` fallback. Any Metal
   surface commit in `VTDecoderXPCService` (or `WebKit.GPU`) triggers a hard sandbox denial on
   `IOAccelPhxNativeClient`.
2. **RADV Darwin winsys (`libvulkan_radeon.dylib`)**:
   Tries `PhxBringup` before falling back to `NMXAccel` (`IOAccelNMXNativeProxy`). On every
   sandboxed process startup (`VTDecoderXPCService`, `WebKit.GPU`, Chrome GPU Helper, Zen GPU
   Helper), the first `IOServiceOpen("PhxBringup")` attempt emits a kernel sandbox denial log before
   the fallback to `NMXAccel` succeeds.
3. **`src/nmplugin/nvmtl_pm4_phxn_c.c:203` & `nvmtl_pm4_phxn_transport.h:109`**:
   Direct `PhxBringup` open only (not currently used by VCN, but unsafe inside any sandboxed host).
4. **`PhxBringupVcnTransport::openFirstService()` (`src/vcn/phx_vcn_userclient_transport.cpp:122-130`)**:
   Correctly tries `NMXAccel` **first**, then `PhxBringup`. However, if `NMXAccel` is transiently
   unavailable or rejects `'N48N'` (e.g. carrier exhaustion or early race), falling through to
   `PhxBringup` inside `VTDecoderXPCService` immediately triggers the `IOAccelPhxNativeClient`
   denial.

### 2.4 Critical Nuance: Why `IOAccelNMXNativeProxy` Passes Sandbox Even Though It Wraps `IOAccelPhxNativeClient`

Inside `src/phxaccel/accel/nvrm-accel.cpp:789-814`:
- Userspace calls `IOServiceOpen(NMXAccel, task, 'N48N', &conn)`.
- XNU's MACF sandbox hook `iokit-open-user-client` checks the **service being opened** (`NMXAccel`,
  which inherits `IOGraphicsAccelerator2 -> IOAccelerator`, matching `(iokit-connection "IOAccelerator")`).
- Inside the kernel, `NMXAccel::newNativeProxy()` calls `fNative->newUserClient(owningTask, ...)` in
  kernel space (which does **not** re-invoke the userspace MACF sandbox check) and returns
  `IOAccelNMXNativeProxy` attached to an `IOAccelNMXCarrier`.
- Therefore, **`NMXAccel` (`IOAccelerator`) with type `'N48N'` IS ALREADY THE SANDBOX-SAFE IOKIT
  USER-CLIENT PATH** across `VTDecoderXPCService`, `VTEncoderXPCService`, `com.apple.WebKit.GPU`,
  and Chromium's GPU sandbox — without requiring any entitlement hack, SIP weakening, or Apple
  private user-client spoofing (`AppleAVDUserClient` is unnecessary and risky).

---

## 3. Critical Finding #2: The `VTDecoderXPCService` & `VTIsHardwareDecodeSupported()` Registration Race

### 3.1 Live Read-Only Reproduction (0 GPU Submits)

Running `tools/vcn_vt_takeover_audit.py --query-vt` on the live system (strictly read-only metadata
queries, zero decode sessions, `debug.phx_vcn_decodes` unchanged at `27 -> 27`) proves two dramatic
bugs in how `NVMTLDriver.bundle` registers `libnmxvt.dylib`:

| Scenario | Query Order | `avc1` | `avc3` | `hvc1` | `hev1` | `vp09` | `av01` |
|---|---|---:|---:|---:|---:|---:|---:|
| **Cold process (no prior `MTLDevice`)** | Pass 1 (`avc1` first) | **`False`** | `False` | `True` | `False` | `False` | `True` |
| **Cold process (no prior `MTLDevice`)** | Pass 2 (`avc1` second) | **`True`** | `False` | `True` | `False` | `False` | `True` |
| **Cold process (`hvc1` queried first)** | Pass 1 (`hvc1` first) | `True` | `False` | **`False`** | `False` | `False` | `True` |
| **After `MTLCreateSystemDefaultDevice()`** | Pass 1 (any order) | **`True`** | `False` | **`True`** | `False` | `False` | **`True`** |
| **With `NVMTL_VCNVT=0`** | Pass 1 & 2 | `False` | `False` | `False` | `False` | `False` | `False` |

### 3.2 Exact Mechanism of the Race

1. When a browser or player process (or `VTDecoderXPCService`) calls `VTIsHardwareDecodeSupported('avc1')`
   or `VTCopyVideoDecoderList()` **before** creating an `MTLDevice`:
   - VideoToolbox internally initializes Metal/CoreMedia during that **first** call, which loads
     `NVMTLDriver.bundle` and runs `-[NVMTLDevice initWithAcceleratorPort:]`.
   - `nvmtl_nmxvt_register()` runs **inside `initWithAcceleratorPort:`** — **after** VideoToolbox has
     already snapshotted the decoder list for that first query!
   - Result: the **very first codec queried** (`avc1` in Chrome's startup capability probe!) gets
     **`False`** and is cached by Chrome's GPU info collector (`VTVideoDecodeAccelerator` /
     `VideoToolboxVideoDecoder` supported-profiles cache) for the **entire lifetime of the browser
     process**!
   - Worse: inside `VTDecoderXPCService`, Apple's VideoToolbox framework often loads `NVMTLDriver.bundle`
     via Metal bundle mapping **without ever instantiating an `NVMTLDevice`**. Look at
     `src/nmplugin/NVMTLDevice.m:447-485`:
     ```objc
     // GH #175: with Chrome's GPU sandbox on, decoding runs in VTDecoderXPCService.
     // Metal maps this bundle there (the process holds the bundle's mappings but never
     // creates a Metal device), but the decoders were registered only when a Metal device
     // came up...
     __attribute__((constructor)) static void nvmtl_nvdec_in_decode_service(void) {
         const char *me = getprogname();
         if (!me || strcmp(me, "VTDecoderXPCService") || getenv("NVMTL_NO_NVDEC")) return;
         dispatch_async(..., ^{
             // ONLY checks PCI vendor 0x10de (NVIDIA)!
             if (!dev) { nvlog("nvdec: no NVIDIA GPU ... - not registering in %s", me); return; }
             ...
         });
     }
     ```
     NullMoth solved this exact problem for **NVIDIA** (`0x10de`), and `src/nmplugin/phxvcnvt.m:439`
     added a load-time constructor in `libphxvcnvt.dylib` itself — **but nothing ever `dlopen`s
     `libnmxvt.dylib` inside `VTDecoderXPCService` unless `-[NVMTLDevice initWithAcceleratorPort:]`
     runs!** And even when `NVMTLDevice` *is* loaded, `dispatch_async` in a constructor races against
     the first `VTDecompressionSessionCreate()` if registration isn't synchronous.
2. Similarly, `VTCopyVideoDecoderList()` returns **34 entries** on Call 1 (only indirect wrappers like
   DolbyVision/Depth/Muxed Alpha referencing `org.nullarc.phxvcnvt.*`) and **38 entries** on Call 2
   (finally showing the four direct `org.nullarc.phxvcnvt.{avc,hevc,vp9,av1}` entries).

### 3.3 Additional Registration Gap: `avc3` & `hev1` + `VTRegisterVideoDecoderWithInfo` Keys

In `src/nmplugin/phxvcnvt.m:376-413`:
- `NMXVT_Register()` registers only four FourCCs: `'avc1'`, `'hvc1'`, `'vp09'`, `'av01'`.
- `PhxVcnVtCreateInstance()` (`phxvcnvt_decoder.mm:1172-1175`) and `phxvcnvtIsSupportedCodec()`
  (`phxvcnvt.m:304-315`) already accept `'avc3'` (in-band SPS/PPS H.264) and `'hev1'` (in-band
  VPS/SPS/PPS HEVC), **yet `NMXVT_Register()` never registers `'avc3'` or `'hev1'`** and
  `PhxVcnVtProfileSupported()` (`phxvcnvt.m:282-295`) only checks `avc1` and `hvc1`!
- Consequence: `VTIsHardwareDecodeSupported('avc3') == False` and
  `VTIsHardwareDecodeSupported('hev1') == False`, and HLS/fMP4 streams tagged `avc3`/`hev1` fail
  back to software decode.

---

## 4. AV1 & VP9 End-to-End Readiness Audit (`src/vcn/` + `libphxvcnvt` + `PhxBringup`)

### 4.1 AV1 (`av01`) Readiness

| Capability | Status in Codebase | Live Hardware Status | Gaps / Blockers |
|---|---|---|---|
| **OBU Parser** (`src/vcn/phx_av1_parser.cpp`, 1,415 lines) | Implemented: Sequence Header, Frame Header, Frame OBU, Tile Group, Tile List, CDEF, Loop Restoration, Segmentation, Global Motion, Film Grain, Superres, Order Hint, `show_existing_frame` & hidden alt-ref frames. | Verified 1080p 8-bit & 10-bit 3-frame lossless IVF fixtures (exact luma mean/min/max, 0 errors, Item #79). | Long-GOP / real-world YouTube AV1 streams (adaptive superres, film-grain synthesis, dynamic resolution change mid-stream, 8-ref complex pyramid) not yet soak-tested live. |
| **VCN 4.0.2 Message & Probs** (`phx_av1_vcn.cpp`, `phx_av1_probs.cpp`) | Implemented: `MessageAv1`, `Av1SegmentFg` (20,736 B), default CDF / probability tables, film-grain LUT (`initAv1FilmGrainBuffer`), P010 & NV12 output modes. | Verified on 780M VCN 4.0.2 (1080p 8/10-bit). | `Av1Decoder::ensureSession()` (`phx_av1_decoder.cpp:43-45`) rejects mid-stream resolution growth (`width > codedWidth_`); VT handles resolution change via `canAcceptFormatDescription` returning `false` -> new session, which works when container emits a new `CMFormatDescription`, but intra-stream AV1 scalable/SVC frames without a new `CMFormatDescription` would fail closed. |
| **`av1C` Format Description Parsing** (`phxvcnvt_decoder.mm:385-437`) | Implemented: validates `0x81` header, Main profile (`seqProfile == 0`), 8-bit & 10-bit 4:2:0, rejects monochrome/4:2:2/4:4:4/12-bit cleanly. | Works when `av1C` is present. | Some demuxers/players pass `CMFormatDescription` with sequence-header OBU embedded in `av1C` `configOBUs` or minimal 4-byte `av1C` — both are accepted because `av1Description()` only requires `>= 4` bytes. |
| **VT Broker & `VTIsHardwareDecodeSupported('av01')`** | **WORKS** on macOS 26.x `x86_64`! Apple ships `AV1DecoderSW.bundle` (`av01`), so `av01` is in the platform codec table. Once `NMXVT_Register()` runs, `VTIsHardwareDecodeSupported('av01')` returns **`True`** and `VTDecompressionSessionCreate` selects `org.nullarc.phxvcnvt.av1` (`hw=1`). | Verified live (Item #79 + this audit's read-only VT query). | Blocked in cold processes by **VCN-TAKEOVER-01** if `av01` is the first query before Metal init, or if `VTDecoderXPCService` never creates an `MTLDevice`. |
| **1080p 8-bit & 10-bit Memory Budget** | 1080p 8-bit = 70.1 MiB; 1080p 10-bit = 99.4 MiB. Fits 128 MiB coherent arena (`debug.phx_vcn_arena_source=1`). | Live arena is `134,217,728 B` (128 MiB `uma-wb-chunk`). Fits! | — |
| **4K (3840x2160) 8-bit & 10-bit Memory Budget** | 4K 8-bit (`refs=8`) = 162.0 MiB; 4K 10-bit (`refs=8`) = 287.4 MiB. **Refused by coherent 128 MiB planner; ACCEPTED by Stage 2 Dynamic GPUVM BO planner** (`phx_vcn_gpuvm_budget.h`, live pool ~2.9–3.15 GiB). | **Blocked live** because `debug.phx_vcn_gpuvm = 0` (`phx-vcn-gpuvm = No`). | Requires authorized Stage 3 enablement of `debug.phx_vcn_gpuvm = 1` (Option C dynamic BO mode). |
| **Per-Frame Reorder / Hidden Frames in VT** | `decoderDecodeFrame()` emits `kVTDecodeInfo_FrameDropped` when `Av1Decoder` consumes a hidden (`show_frame=0`) frame and emits the decoded frame on `show_existing_frame` or `show_frame=1`. | Offline verified in `test_phx_vcn_vt_real_pipeline.mm`. | Chrome/Safari expect hidden AV1 frames inside a single temporal unit (TU) to produce 1 output frame per TU; `Av1Parser::parseSample()` parses OBUs sequentially in a TU — verify multi-frame TU (hidden alt-ref + `show_existing_frame` in one `CMSampleBuffer`) on real YouTube AV1 clips in Stage 2. |

### 4.2 VP9 (`vp09`) Readiness & The macOS `x86_64` OS Broker Boundary

| Layer | Status | Detail |
|---|---|---|
| **Parser / VCN Msg / Decoder** (`phx_vp9_{parser,vcn,probs,decoder}.cpp`) | **Implemented & offline-verified** | Profile 0 (8-bit 4:2:0) & Profile 2 (10-bit 4:2:0), segmentation, loop filter deltas, tiling, 8-slot ref map, `show_existing_frame`, NV12/P010 output. 1080p 8-bit (44.6 MiB) & 10-bit (73.9 MiB) fit 128 MiB coherent arena; 4K 8-bit (136.5 MiB) & 10-bit (261.9 MiB) require dynamic GPUVM (`debug.phx_vcn_gpuvm=1`). |
| **`vpcC` Parsing & VT Registration** (`phxvcnvt_decoder.mm:335-381`, `phxvcnvt.m:409`) | **Implemented** | Registers `org.nullarc.phxvcnvt.vp9` for `'vp09'` (`VTIsHardwareAccelerated = YES`, rating `1100`). Appears in `VTCopyVideoDecoderList()`. |
| **macOS `x86_64` VideoToolbox Broker** | **BLOCKED BY OS FRAMEWORK (`-12906`)** | Confirmed definitively in Item #79 (`docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` §2) and re-verified here: `VTIsHardwareDecodeSupported('vp09')` returns **`False`** even *after* `NMXVT_Register(1500)`, and `VTDecompressionSessionCreate('vp09')` returns `kVTCouldNotFindVideoDecoderErr (-12906)` with **0 factory calls**. |
| **Why `vp09` is blocked while `av01` works** | **Apple's `Info.plist` / IORegistry gate** | Inspection of `/System/Library/Video/Plug-Ins/` explains the exact asymmetry: `AV1DecoderSW.bundle` has **no** `CMDependencies`, so `av01` is always in VideoToolbox's active codec table on Intel macOS. By contrast, `vp09` only exists in `AppleGVAVPXDecoder.bundle` (requires `CMDependencies.IORegistryRequiredKey = "IOGVAXDecode"`) and `AppleVideoDecoder.bundle` (requires `IOAVDHEVCDecodeCapabilities`). Because neither Apple GVA nor Apple AVD is present on a 780M Hackintosh, VideoToolbox's broker excludes `'vp09'` from its supported codec table entirely! |

**Actionable implication for VP9:**
- **Do NOT fake `IOGVAXDecode` or `IOAVDHEVCDecodeCapabilities` in `NMXAccel` without extreme caution**: publishing `IOGVAXDecode` would cause Apple's `AppleGVAVPXDecoder.bundle` to activate and try to open Apple's GVA/Intel/AMD private kext APIs (crashing or hanging `VTDecoderXPCService`).
- **Two viable paths for VP9 hardware decode** (documented clearly as separate future options):
  1. **System Video Plug-In Bundle (`/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle`)**: Notice `VTDecoderSandboxProfile.sb:20` explicitly allows `(allow file-read* (subpath "/Library/Video/Plug-Ins"))` and CoreMedia scans `CMClassImplementations` in `/Library/Video/Plug-Ins/` at codec-registry initialization time (using the exact `Info.plist` schema seen in `AV1DecoderSW.bundle`, with `CMClassID = com.apple.videotoolbox.videodecoder`, `VTCodecType = vp09`, `VTIsHardwareAccelerated = true`, and no Apple GVA dependency). **Offline hypothesis to verify in a dedicated follow-up:** whether a static `CMClassImplementations` bundle in `/Library/Video/Plug-Ins/` causes CoreMedia's codec registry to admit `'vp09'` into the active codec table (and also solves **VCN-TAKEOVER-01** cleanly across *all* processes without relying on `NVMTLDevice` load order!).
  2. **Player-level direct / VAAPI / Vulkan Video / FFmpeg hwaccel** (for IINA/mpv or Chromium): bypasses macOS VideoToolbox's `vp09` gate completely; alternatively, Chrome/YouTube on macOS already prefers **AV1** over VP9 when `VTIsHardwareDecodeSupported('av01') == True` (which **works** once **VCN-TAKEOVER-01** + `debug.phx_vcn_gpuvm=1` are landed!).

---

## 5. Browser & System Player Capability Matrix (App × Codec)

### 5.1 Current Live State vs Post-Fix Target

Legend:
- **HW-1080p**: Hardware VCN 4.0.2 works at <=1080p once registered; 4K needs `debug.phx_vcn_gpuvm=1`.
- **RACE**: Vulnerable to **VCN-TAKEOVER-01** (cold-start false negative or `VTDecoderXPCService` unregistered).
- **SW (OS -12906)**: VideoToolbox rejects `vp09` before plugin (`-12906`); app falls back to CPU.
- **N/A (DRM)**: Hardware FairPlay root-of-trust boundary (see §6).

| Application | Decode Process & Sandbox | H.264 (`avc1`/`avc3`) | HEVC 8-bit (`hvc1`/`hev1`) | HEVC 10-bit HDR (`hvc1`) | VP9 (`vp09`) | AV1 8/10-bit (`av01`) | FairPlay DRM |
|---|---|---|---|---|---|---|---|
| **Google Chrome / Chromium** | `Google Chrome Helper (GPU)` + out-of-process `VTDecoderXPCService` | **Today:** RACE (`avc1` 1st-query returns `False`, cached for session; `avc3` unregistered). **After Fix:** HW 1080p & 4K. | **Today:** RACE in `VTDecoderXPCService`; `hev1` unregistered. **After Fix:** HW 1080p & 4K. | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **Today:** SW (`libvpx`) due to VT `-12906`. **After Fix:** SW unless `/Library/Video/Plug-Ins` bundle lifts `-12906` (YouTube auto-selects HW AV1 instead). | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K (YouTube/Twitch AV1). | **N/A** (Chrome uses Widevine L3 SW CDM on macOS; unencrypted / L3 clear-output frames decode via VT/VCN). |
| **Safari** | `com.apple.WebKit.GPU` (in-process VT or `VTDecoderXPCService`) | **Today:** RACE + `avc3` HLS gap + `WebKit.GPU` sandbox message-filter telemetry on `120..131` + `phx-vcn-*` IORegistry denied. **After Fix:** HW 1080p & 4K. | **Today:** RACE + `hev1` HLS gap. **After Fix:** HW 1080p & 4K. | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **Today:** SW (`WebKit` libvpx / VT `-12906`). **After Fix:** Same unless Plug-In bundle lifts `-12906`. | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **N/A (DRM)** — Safari FairPlay (Apple TV+, Netflix 4K, Disney+ 4K) cannot route through VCN (see §6). |
| **IINA (`mpv --hwdec=videotoolbox`)** | In-process `IINA` (unsandboxed) -> `VTDecompressionSession` | **Today:** Works if Metal/OpenGL view initialized before VT; RACE if VT queried first; `avc3` missing. **After Fix:** HW 1080p & 4K. | **Today:** Works after Metal init; `hev1` missing. **After Fix:** HW 1080p & 4K. | **Today:** 1080p works; 4K `refs>=3` refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **Today:** SW (`dav1d`/`ffvp9`) due to VT `-12906`. **After Fix:** SW unless Plug-In bundle lifts `-12906`. | **Today:** 1080p works after Metal init; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **N/A** (local/clear media player). |
| **QuickTime Player / AVFoundation** | `QuickTime Player` -> `VTDecoderXPCService` (`com.apple.coremedia.videodecoder`) | **Today:** RACE in `VTDecoderXPCService` (frequently falls to `AppleH264SW`). **After Fix:** HW 1080p & 4K. | **Today:** RACE in `VTDecoderXPCService`. **After Fix:** HW 1080p & 4K. | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **Today:** Unsupported in QT / VT `-12906`. | **Today:** 1080p RACE; 4K refused (128 MiB cap). **After Fix (+GPUVM):** HW 1080p & 4K. | **N/A (DRM)** for FairPlay-protected `.mov`/TV app assets. |
| **UU Remote (`UURemote` / `UURemoteServer`)** | Unsandboxed app (`app-profiles.conf`: `strict_sync`) -> `VTDecompressionSession` / `VTCompressionSession` | **Today:** Works once Metal device is created before VT; RACE if VT session opens first. **After Fix:** HW low-latency decode & encode. | **Today:** Works after Metal init (both decode & encode). **After Fix:** HW low-latency decode & encode. | **Today:** 1080p works; 4K `refs>=3` needs GPUVM. **After Fix (+GPUVM):** HW 1080p & 4K. | **Today:** SW (rarely used by UU Remote). | **Today:** 1080p works after Metal init; 4K needs GPUVM. **After Fix (+GPUVM):** HW 1080p & 4K. | **N/A** (custom remote-desktop stream). |

### 5.2 How Chrome Checks Hardware Decode Support (and Why Timing Is Everything)

Chromium's macOS video decode pipeline (`media/gpu/mac/video_toolbox_decompression_interface.cc` /
`vt_config_util.mm` / `video_toolbox_video_decoder.cc` + `gpu_info_collector_mac.mm`) performs:

1. **Startup capability probe** in the GPU process (`Google Chrome Helper (GPU)`):
   - Calls `VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)`, `..._HEVC`, `..._VP9`, `..._AV1`
     (and checks profile support).
   - Because Chrome's ANGLE/Metal backend initializes `MTLCreateSystemDefaultDevice()` in the GPU
     process, `NVMTLDevice` loads there — **unless** the GPU capability probe runs before Metal
     device creation, in which case the first `VTIsHardwareDecodeSupported()` call triggers
     **VCN-TAKEOVER-01** and returns **`False`** for `avc1`!
2. **Decode session creation**:
   - Chromium sets `kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder = true` (and
     for VP9/AV1 checks `VTIsHardwareDecodeSupported` before even attempting VT; if `False`, Chrome
     routes straight to software `dav1d` / `libvpx` without ever calling
     `VTDecompressionSessionCreate`).
   - With macOS sandbox enabled, `VTDecompressionSessionCreate` delegates decoding to
     **`VTDecoderXPCService`**. If `libnmxvt.dylib` was not registered inside `VTDecoderXPCService`
     at load time, `VTDecoderXPCService` only sees Apple's built-in software decoders
     (`AppleH264SW`, `VCPHEVC`, `AV1DecoderSW`), so `UsingHardwareAcceleratedVideoDecoder` comes back
     `false` and Chrome treats hardware decode as unavailable.
3. **Why `NVMTL_VCNVT=1` alone was insufficient**:
   - `/Library/GPUBundles/nvmtl/nvrm610.conf` already has `NVMTL_VCNVT=1` and `NVMTL_VCN_VT=1`.
   - `libphxvcnvt.dylib`, `libnmxvt.dylib`, and `libnvencvt.dylib` are all installed, root-owned,
     and byte-identical (`sha256` parity verified).
   - The gap is **when and where `NMXVT_Register()` is invoked**, not whether the dylibs are
     installed!

---

## 6. FairPlay DRM Boundary (Plain Statement of Scope)

It is important to separate **clear / Widevine-L3 / standard web media** from **Apple FairPlay
Streaming (FPS) hardware-protected media**:

- **Out of scope (cannot be hardware-decoded on VCN 4.0.2):**
  - **Apple TV+**, **Safari Netflix 4K HDR**, **Safari Disney+ 4K**, **iTunes/TV app FairPlay
    rentals**, and any stream using protected VideoToolbox FourCCs (`drmi`, `zavc`, `cavc`, `qavc`,
    `qhvc`, `chvc`, `ohvc`, `qvp9`, `qav1`) or `kCMFormatDescriptionExtension_ProtectedContentOriginalFormat`.
  - **Why:** Apple FairPlay hardware playback requires an Apple-signed hardware root-of-trust
    (Apple T2 Security Chip or Apple Silicon Secure Enclave + `AppleAVD` / `AppleFDE` protected
    memory carve-out + HDCP 2.2 hardware link enforcement through Apple's closed-source display
    pipeline). On an AMD Radeon 780M Hackintosh, macOS FairPlay refuses to release hardware
    decryption keys to third-party VideoToolbox decoders, and `libphxvcnvt` must **never** claim
    or register protected FourCCs (`drmi`/`chvc`/etc.) so playback fails cleanly or falls back to
    software DRM where the service permits it.
- **In scope (fully achievable with VCN 4.0.2 hardware decode):**
  - **YouTube** (H.264, AV1 8-bit & 10-bit HDR up to 4K60 in Chrome/Safari/Zen)
  - **Bilibili / Twitch / Vimeo / X / Discord / WebRTC** (H.264, HEVC, AV1)
  - **Widevine L3** in Chrome/Chromium/Zen (Netflix 720p/1080p, Prime Video, etc., where CDM
    decrypts in userspace and feeds clear H.264/HEVC/AV1 samples to VideoToolbox)
  - **Local & NAS playback** in IINA / QuickTime / mpv / Plex / Jellyfin (H.264, HEVC Main/Main10
    4K HDR, AV1 8/10-bit 4K)
  - **Remote Desktop & Screen Sharing** (UU Remote, Parsec, Moonlight, Sunshine, FaceTime/Zoom
    clear streams: H.264 & HEVC encode + decode)

---

## 7. Concrete Step-by-Step Patch Plan (Strict AMFI + SIP `0x803` Compatible)

All fixes preserve `kKextBuild = 36`, strict AMFI (`NMTrust.kext` + AuxKC `NMTrustList.kext`),
minimal SIP `0x803`, the Wave32 compute interlock, and fail-closed safety. Execute one step per PR,
offline-test first, and stage/swap live binaries only with explicit owner approval.

### Step 1 (Highest Leverage — Fixes VCN-TAKEOVER-01): Synchronous Load-Time AMD VT Registration
- **Target file:** `src/nmplugin/NVMTLDevice.m`
- **Design:**
  1. Extend the constructor (or add a dedicated `__attribute__((constructor))` right after
     `nvmtl_conf_knobs` priority, e.g. `__attribute__((constructor(101)))` for `nvmtl_conf_knobs`
     and `__attribute__((constructor(200)))` for VT registration):
     - In **`VTDecoderXPCService`** (and `VTDecoderXPCServiceZonto`), detect AMD GPU (`0x1002`)
       via `IOPCIDevice` (or `NMXAccel` IORegistry match — zero IOKit open needed, pure read-only
       property match!) and call **`nvmtl_nmxvt_register()` synchronously** at image load time (not
       `dispatch_async`!). Synchronous `dlopen` of `libnmxvt.dylib` + `NMXVT_Register(1100)` takes
       < 2 ms, runs before VideoToolbox's first `VTDecompressionSessionCreate()` or
       `VTIsHardwareDecodeSupported()` query, and requires **no `MTLDevice` creation**.
     - In **all non-`WindowServer` GUI/browser/player processes**, also invoke
       `nvmtl_nmxvt_register()` synchronously during `NVMTLDriver` bundle load (or immediately when
       `VideoToolbox` is already loaded in the image via `dlsym(RTLD_DEFAULT,
       "VTRegisterVideoDecoderWithInfo")`), eliminating the Pass-1 `VTIsHardwareDecodeSupported('avc1')
       == False` race!
  2. Guard strictly with `nvmtl_nmxvt_registration_allowed(0x1002, me, enable)` (honoring
     `NVMTL_VCNVT=0` kill switch, excluding `WindowServer`, requiring `nvmtl_loadable_root_only`).
  3. Keep `nvmtl_nmxvt_register()`'s `dispatch_once` so `initWithAcceleratorPort:` remains an
     idempotent no-op if the constructor already registered.
- **Expected result:** `VTIsHardwareDecodeSupported('avc1'/'hvc1'/'av01')` returns `True` on Pass 1
  in Chrome, Safari, IINA, QuickTime, and UU Remote, and `VTDecoderXPCService` always has
  `libnmxvt.dylib` registered before its first decode request.

### Step 2 (Fixes VCN-TAKEOVER-02): Eliminate All Direct `PhxBringup` Opens in Sandboxed Paths
- **Target files:** `src/nmplugin/nvmtl_vk.c`, `src/nmplugin/nvmtl_pm4_phxn_c.c`, and RADV Darwin
  winsys (`libvulkan_radeon.dylib` build source)
- **Design:**
  1. Update `nvmtl_phx_mark_open()` (`src/nmplugin/nvmtl_vk.c:2382-2388`) to try
     `IOServiceMatching("NMXAccel")` **first**, and only fall back to `"PhxBringup"` if `NMXAccel`
     is absent (matching `PhxBringupVcnTransport::openFirstService()`).
  2. Update `nvmtl_pm4_phxn_c.c:203` to try `"NMXAccel"` first, then `"PhxBringup"`.
  3. In RADV Darwin winsys (`libvulkan_radeon.dylib`), reverse the `'N48N'` open order to
     **`NMXAccel` first, `PhxBringup` fallback** (or when `sandbox_check` / non-root indicates
     sandboxed process, open `NMXAccel` first).
  4. In `PhxBringupVcnTransport::openFirstService()`, if `NMXAccel` exists in IORegistry and
     `IOServiceOpen("NMXAccel", ..., 'N48N')` fails with `kIOReturnNotPermitted`, do not spam a
     doomed `PhxBringup` retry inside `VTDecoderXPCService` / `WebKit.GPU`.
- **Expected result:** Zero `Sandbox: VTDecoderXPCService(...) deny(1) iokit-open-user-client
  IOAccelPhxNativeClient` denials in unified logs.

### Step 3 (Fixes VCN-TAKEOVER-04): Register `avc3` and `hev1` In-Band FourCCs
- **Target files:** `src/nmplugin/phxvcnvt.m`, `tests/test_phx_vcn_vt_registration.m`
- **Design:**
  1. In `NMXVT_Register()`, also call `VTRegisterVideoDecoderWithInfo` for `0x61766333u` (`'avc3'`,
     ID `org.nullarc.phxvcnvt.avc3`) and `0x68657631u` (`'hev1'`, ID `org.nullarc.phxvcnvt.hev1`),
     reusing `phxvcnvtCreateAvc` / `phxvcnvtCreateHevc`.
  2. In `PhxVcnVtProfileSupported()` (`phxvcnvt.m:282-295`), treat `avc3` identically to `avc1` and
     `hev1` identically to `hvc1`.
- **Expected result:** Safari HLS and Chrome MSE fMP4 streams using `avc3`/`hev1` hit VCN 4.0.2
  hardware decode instead of software fallback.

### Step 4 (Fixes VCN-TAKEOVER-03): Authorized Stage 3 Enablement of Dynamic VCN GPUVM (`debug.phx_vcn_gpuvm=1`)
- **Prerequisite:** Already implemented & offline-verified in Stage 1 + Stage 2
  (`docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md`).
- **Design:**
  1. After explicit owner approval and Stage 3A live 4K HEVC Main10 + 4K AV1 validation, enable
     `debug.phx_vcn_gpuvm=1` in `tools/launchd/phx-vcn.sh` (with a file kill switch analogous to
     `/Users/Shared/gpu/phxvcn-arena-bar0`).
  2. For `WebKit.GPU` (**VCN-TAKEOVER-06**): since `com.apple.WebKit.GPUProcess.sb` denies
     `iokit-get-properties` for `phx-vcn-*-pool-bytes`, expose the live coherent/GPUVM pool byte
     budgets inside `PHXN_SEL_QUERYINFO` (`phxn_info` reserved/additive fields) or `PHXN_SEL_VCN_STATS`
     so `PhxBringupVcnTransport` never needs an IORegistry property read inside `WebKit.GPU`.
- **Wave 7C / P12-2b status (offline-verified, default OFF):**
  - `tools/launchd/phx-vcn.sh` now has an explicit opt-in trigger
    (`/Users/Shared/gpu/phxvcn-gpuvm-on` or `PHX_VCN_GPUVMB=1`), an independent kill switch
    (`/Users/Shared/gpu/phxvcn-gpuvm-off`), and a readiness guard (`gpuvm_decide`): it only writes
    `debug.phx_vcn_gpuvm=1` when the kernel build is 36, the sysctl exists, and all 7 fault sysctls
    (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
    `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`,
    `debug.phx_vcn_resets`) plus `debug.phx_vcn_gpuvm_faults` (when present) are 0. Any refusal logs
    WARN and keeps 0 without breaking standard VCN bring-up. `--self-test` runs the offline decision
    self-test; `tests/test_phx_vcn_launchd_gpuvm.py` exercises the full mocked script.
  - 4K VP9 offline fixtures live in `tests/fixtures/vp9/` (`vp9_4k_{8,10}bit_3840x2160.ivf`,
    `vp9_keyframes_4k.inc`, `README.md`) and are generated deterministically by
    `tools/vcn/gen_vp9_4k_fixtures.py`; `tests/test_phx_vp9.cpp` covers parser/DPB/stride/bounds
    and fail-closed corrupted-bitstream rejection. They carry a complete spec-shaped uncompressed
    header with deterministic filler tile data (not decodable pictures; header/bounds tests only).
  - `src/vcn_plugin_bundle/build_bundle.sh` keeps the default release bundle at exactly 5 codecs
    (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`); `--enable-vp09` adds exactly one static
    `CMClassImplementations` `vp09` entry (6 codecs) and is verified offline by
    `tests/test_vcn_video_plugin_bundle.py` (plist schema, Mach-O exports, codesign).
- **Expected result:** 4K AV1 8/10-bit (162–287 MiB), 4K HEVC Main10 `refs>=3` (127–255 MiB), and
  concurrent multi-tab browser streams all run on VCN 4.0.2 hardware.

### Step 5 (Long-Term Architectural Option — Evaluates VP9 `-12906` + Zero-Race Global Registration): `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle`
- **Rationale:**
  - `VTDecoderSandboxProfile.sb:20` explicitly grants `(allow file-read* (subpath "/Library/Video/Plug-Ins"))`,
    and `VTDecoderXPCService` has `com.apple.security.cs.disable-library-validation = true` plus
    `NMTrust.kext` / `NMTrustList.kext` CDHash allowlisting (add the bundle binary to
    `tools/security/gen-cdhash-manifest.py` and rebuild AuxKC).
  - Unlike dynamic `VTRegisterVideoDecoderWithInfo()` (which depends on `NVMTLDriver.bundle` being
    mapped into the process first), a standard CoreMedia `CMClassImplementations` bundle in
    `/Library/Video/Plug-Ins/` is discovered automatically by VideoToolbox at framework startup in
    **every** process (even headless CLI tools, `QuickTime`, `VTDecoderXPCService`, `IINA`, Chrome,
    and Safari) — and is the cleanest candidate to test whether registering `vp09` statically in
    `CMClassImplementations` lifts the macOS `x86_64` `-12906` VP9 broker rejection without touching
    `/System` or faking Apple GVA keys.
- **Safety gate:** Must be tested as an isolated Stage 2 experiment with exact rollback (remove
  `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` + regenerate `NMTrustList.kext`).

### Step 6 (Strict AMFI + SIP `0x803` Deployment Checklist for Any Future Live Candidate)
Whenever Steps 1–3 are built into a live candidate (never in-place):
1. Stage, sign, and validate `NVMTLDriver.bundle` and `libphxvcnvt.dylib` / `libnmxvt.dylib` /
   `libnvencvt.dylib` offline (`make test-vt test-vcn test-vcn-browser-audit`).
2. Atomically swap with `renamex_np(..., RENAME_SWAP)` (never overwrite live `NVMTLDriver.bundle`
   in-place).
3. Regenerate `NMTrustList.kext` via `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`
   and rebuild AuxKC preserving all existing AuxKC kexts (`PhxAccel.kext`, `NMTrustList.kext`, etc.).
4. Keep `nvrm610.conf` written strictly in-place (preserving hardlink inode) with
   `NVMTL_COMPUTE_WAVE_SIZE=32`, `NVMTL_VCNVT=1`, and scoped `NVMTL_ALLOW_NN`.

---

## 8. Diagnostic Tool & Offline Verification

- **Read-only diagnostic CLI:** `tools/vcn_vt_takeover_audit.py` (Python stdlib only; 0 live
  mutations, 0 GPU submits):
  - `python3 -B tools/vcn_vt_takeover_audit.py --offline` — static source + config + sandbox check.
  - `python3 -B tools/vcn_vt_takeover_audit.py` — adds read-only `sysctl` and `ioreg` inspection.
  - `python3 -B tools/vcn_vt_takeover_audit.py --query-vt` — adds non-submitting
    `VTIsHardwareDecodeSupported()` Pass 1 vs Pass 2 race detection.
  - `--json` — emits privacy-scrubbed machine-readable JSON.
- **Offline unit tests:** `tests/test_vcn_vt_takeover_audit.py`
  - Run via: `nice -n 15 make -j2 test-vcn-browser-audit` (12/12 unit tests + CLI `--offline --json`
    smoke check, 0 GPU submissions, 0 live mutations).
