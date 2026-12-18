# VCN Cold-Start `avc1` Pass-1 Race Root-Cause & `/Library/Video/Plug-Ins` Static Bundle Prototype (Item 153)

Status: **100% offline prototype, build script, unit tests, and architecture design.** Zero live files
were installed in `/Library/Video/Plug-Ins/`, zero `NMTrustList` / `AuxKC` mutations were performed,
and **0 GPU / VCN hardware submissions** were dispatched.

---

## 1. Exact Root-Cause Diagnosis: Wave 4 `cold_process pass1 avc1=False`

### 1.1 Wave 4 Live Observation

During Wave 4 post-reboot live verification (PR #90 deployed, `NVMTL_VCNVT=1` in
`/Library/GPUBundles/nvmtl/nvrm610.conf`, `debug.phx_vcn_vt=1`), `tools/vcn_vt_takeover_audit.py --query-vt`
reported:

| Scenario | Query Pass | `avc1` | `avc3` | `hvc1` | `hev1` | `av01` | `vp09` |
|---|---|---:|---:|---:|---:|---:|---:|
| **`after_metal_init`** (`MTLCreateSystemDefaultDevice()` first) | Pass 1 | **`True`** | **`True`** | **`True`** | **`True`** | **`True`** | `False` |
| **`after_metal_init`** | Pass 2 | **`True`** | **`True`** | **`True`** | **`True`** | **`True`** | `False` |
| **`cold_process`** (no prior `MTLDevice`) | **Pass 1** | **`False`** | **`True`** | **`True`** | **`True`** | **`True`** | `False` |
| **`cold_process`** | Pass 2 | **`True`** | **`True`** | **`True`** | **`True`** | **`True`** | `False` |

PR #90 fixed two major pieces of VCN-TAKEOVER-01 and VCN-TAKEOVER-04:
1. `NMXVT_Register()` now registers `avc3` and `hev1` alongside `avc1`, `hvc1`, `av01` (5/5 `True`
   after Metal init).
2. `NVMTLDevice.m` added a synchronous `__attribute__((constructor))` (`nvmtl_nmxvt_register_at_load`)
   that calls `NMXVT_Register(1100)` as soon as `NVMTLDriver.bundle` is mapped into a process.

### 1.2 Why `cold_process pass1` STILL Returned `avc1=False`

Even with a synchronous constructor inside `NVMTLDriver.bundle`, a cold process calling
`VTIsHardwareDecodeSupported('avc1')` **before** creating any `MTLDevice` executes in this exact order:

```text
1. Cold process calls VTIsHardwareDecodeSupported('avc1')
2. VideoToolbox / CoreMedia initializes its codec registry from static plug-ins in:
     - /System/Library/Video/Plug-Ins/*.bundle
     - /Library/Video/Plug-Ins/*.bundle   (currently empty!)
   At this moment, NVMTLDriver.bundle is NOT mapped yet.
3. VideoToolbox snapshots the candidate hardware decoders for 'avc1' from its codec table
   (finds none for AMD 780M -> result for this query is locked in as False).
4. During the same first VideoToolbox call, macOS internally probes Metal/graphics capabilities,
   which lazily maps /Library/GPUBundles/NVMTLDriver.bundle.
5. NVMTLDriver.bundle's constructor nvmtl_nmxvt_register_at_load() runs synchronously and calls
   NMXVT_Register(1100) -> VTRegisterVideoDecoderWithInfo() for avc1, avc3, hvc1, hev1, av01.
6. The first call ('avc1') STILL returns False (its snapshot happened at step 3).
7. Subsequent queries in the same process ('avc3', 'hvc1', 'hev1', 'av01', and Pass-2 'avc1')
   see the newly registered dynamic entries and return True.
```

**Why this matters in real applications:** Chromium/Chrome's GPU info collector probes `'avc1'`
first (`kCMVideoCodecType_H264`) and caches `VTIsHardwareDecodeSupported('avc1')` for the process
lifetime if it runs before ANGLE initializes Metal. No constructor inside `NVMTLDriver.bundle` can
beat step 3, because `NVMTLDriver.bundle` is only mapped **during** step 4!

---

## 2. CoreMedia `CMClassImplementations` Static Bundle Design (`src/vcn_plugin_bundle/`)

### 2.1 Why `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` Eliminates the Race

- CoreMedia scans `/System/Library/Video/Plug-Ins/*.bundle` at framework initialization time —
  **step 2 above, BEFORE step 3 snapshots the candidate list for `'avc1'`**.
- `VTDecoderSandboxProfile.sb:20` (and `VTEncoderSandboxProfile.sb`, `com.apple.WebKit.GPUProcess.sb`)
  explicitly allow `(allow file-read* (subpath "/Library/Video/Plug-Ins"))`.
- Unlike dynamic `VTRegisterVideoDecoderWithInfo()`, a static `CMClassImplementations` bundle makes
  VideoToolbox aware of NullArc's hardware decoders even in cold headless/CLI processes and
  `VTDecoderXPCService` instances that never touch Metal.
- It is also the cleanest, Apple-native way to test whether statically declaring `'vp09'` in
  `CMClassImplementations` (without faking `IOGVAXDecode` / `IOAVDHEVCDecodeCapabilities`) admits
  VP9 into macOS `x86_64` VideoToolbox's active codec table (`-12906` broker evaluation).

### 2.2 Verified macOS 26 Stock Schema Parity

Read-only inspection of `/System/Library/Video/Plug-Ins/AV1DecoderSW.bundle/Contents/Info.plist`,
`AppleH264SW.bundle`, `AppleGVAVPXDecoder.bundle`, `AppleVideoDecoder.bundle`, and `VCPHEVC.bundle`
on macOS 26.x confirms the exact schema CoreMedia expects:

- Top-level keys: `CFBundleDevelopmentRegion`, `CFBundleExecutable`, `CFBundleIdentifier`,
  `CFBundleInfoDictionaryVersion` (`6.0`), `CFBundleName`, `CFBundlePackageType` (`BNDL`),
  `CFBundleShortVersionString`, `CFBundleSupportedPlatforms` (`["MacOSX"]`), `CFBundleVersion`,
  `CMClassImplementations`, `LSMinimumSystemVersion`.
- Per-entry `CMClassImplementations` dictionary:
  - `CMClassID`: `"com.apple.videotoolbox.videodecoder"`
  - `CMClassImplementationID`: unique reverse-DNS ID per FourCC (`org.nullarc.phxvcnvt.plugin.{avc1,avc3,hvc1,hev1,av01}` and opt-in `vp09`)
  - `CMClassImplementationName`, `CMClassImplementationVersion` (`1`), `CMCopyright`, `CMManufacturer`
  - `CMExecutableArchitectures`: `["x86_64"]`
  - `CMFactoryFunction`: `"PhxVcnVideoDecoder_CreateInstance"` (exact C ABI matching `AV1Decoder_CreateInstance`, `H264VideoDecoder_CreateInstance`, and `VTVideoDecoderFunction_CreateInstance`: `OSStatus (FourCharCode codecType, CFAllocatorRef allocator, void **instanceOut)`)
  - `CMMatchingInfo`: `VTCodecType` (FourCC string), `VTIsHardwareAccelerated = true`, `VTRating = 1100`
  - **No `CMDependencies`**: avoids gating on Apple-only `IOGVAXDecode` / `IOAVDHEVCDecodeCapabilities` keys.
  - **No FairPlay DRM FourCCs**: never declares `drmi`, `zavc`, `cavc`, `qavc`, `qhvc`, `chvc`, `ohvc`, `qvp9`, or `qav1`.

### 2.3 Thin Shim Delegation & Prerequisite Export (`src/vcn_plugin_bundle/phx_vcn_cm_plugin.c`)

To guarantee **zero code duplication** with `src/nmplugin/phxvcnvt*.{m,mm}` and `src/vcn/*`:

- `PhxVcnVideoDecoder` is a minimal Mach-O `MH_BUNDLE` linking only `CoreFoundation`,
  `VideoToolbox`, and `libSystem.B.dylib` (never links `libphxvcnvt.dylib`, `Metal`, or `IOKit`).
- **Process safety:** `PhxVcnPluginProcessAllowed()` strictly excludes `WindowServer` (returns `0` /
  declines with `kVTCouldNotFindVideoDecoderErr = -12906`).
- **Unified kill switch:** `PhxVcnPluginEvaluateGateWithConf()` shares `src/nmplugin/nvmtl_video_decode_gate.h`:
  1. Process environment (`NVMTL_VCNVT` -> `NVMTL_VCN_VT` -> `NMXVT` -> `PHXVCNVT_REAL`) wins if any
     key is set; `NVMTL_VCNVT=0` always disables.
  2. In cold processes before `NVMTLDriver.bundle`'s `nvmtl_conf_knobs()` has run, falls back to
     reading `NVMTL_VCNVT` / `NVMTL_VCN_VT` from root-owned `/Library/GPUBundles/nvmtl/nvrm610.conf`
     (read-only, without mutating process `environ`).
- **Root-owned load check:** `PhxVcnPluginPathIsRootOwnedSafe()` rejects `".."` path segments,
  symlinks for the dylib itself, non-root ownership, and group/world-writable files or parent
  directories before calling `dlopen("/Library/GPUBundles/nvmtl/libphxvcnvt.dylib", RTLD_NOW | RTLD_LOCAL)`.
- **Factory delegation & fail-closed behavior:**
  - Resolves `PhxVcnVtCreateInstance` and `NMXVT_Register` via `dlsym`.
  - Calls `NMXVT_Register(1100)` once per process to keep dynamic decoder + encoder registrations
    synchronized.
  - **Export status (resolved in source; live deployment still pending Wave 5):** `src/nmplugin/phxvcnvt.h`
    now exports `PHXVCNVT_EXPORT int32_t PhxVcnVtCreateInstance(...)` so freshly built
    `libphxvcnvt.dylib` exposes `_PhxVcnVtCreateInstance` (`T`) alongside existing exports (verified
    offline by `tests/test_vcn_video_plugin_bundle.py`). Against older live builds that do not yet
    export the symbol, the shim still **fails closed** cleanly (`-12906`) so VideoToolbox falls back
    to dynamic `NMXVT_Register` entries or Apple SW decoders without crashing.

---

## 3. Strict AMFI / `NMTrust.kext` / `NMTrustList.kext` Integration Plan

Inspecting `src/nmtrust/nmtrust_policy.h` (`inDriverFolder()`) and `tools/security/gen-cdhash-manifest.py`
reveals **two** strict-AMFI requirements for a bundle under `/Library/Video/Plug-Ins/` to load inside
Apple-signed platform processes (such as `VTDecoderXPCService`, `QuickTime Player`, `com.apple.WebKit.GPU`)
with strict AMFI enabled:

1. **CDHash allow-list (`NMTrustList.kext`) — ALREADY WIRED (OPT-IN) IN THIS PR:**
   - `tools/security/gen-cdhash-manifest.py` now supports `--include-video-plugin` and
     `--video-plugin-bundle <path>`, appending `PhxVcnVideoDecoder` to the CDHash manifest and
     `--emit-trust-list-kext` output **only when explicitly requested**.
   - Default behavior (no flag) is **100% unchanged** (`TRUST_IMAGES` remains the exact 9 paths /
     8 unique live CDHashes).
2. **Resolved path allow-list (`NMTrust.kext` `inDriverFolder()`) — TWO CLEAN OPTIONS:**
   - Today `nmtrust::inDriverFolder()` (`src/nmtrust/nmtrust_policy.h:68-86`) permits only:
     - `/Library/GPUBundles/`
     - `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`
     - `/System/Volumes/Preboot/<UUID>/Library/GPUBundles/`
   - Because `NMTrust` checks the kernel-resolved vnode path (`csfg_get_path()` / `vn_getpath()`),
     installing the bundle as a regular directory at `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle`
     would hit `debug.nmtrust_elsewhere` unless **one** of two clean designs is chosen:
     - **Option A (Zero-kext-change symlink pattern — RECOMMENDED FIRST):** Place the real
       root-owned bundle under
       `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/PhxVcnVideoDecoder.bundle`
       (or `/Library/GPUBundles/nvmtl/PhxVcnVideoDecoder.bundle`) and place a root-owned symlink at
       `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle -> /Library/GPUBundles/nvmtl/PhxVcnVideoDecoder.bundle`
       — identical to how `/Library/GPUBundles/NVMTLDriver.bundle` already resolves into `PhxGPU/`!
       Verify in Stage 2 that (i) `VTDecoderSandboxProfile.sb` permits traversing the symlink into
       `/Library/GPUBundles` (both `/Library/Video/Plug-Ins` and `/Library/GPUBundles` are allowed by
       `VTDecoderSandboxProfile.sb` + `(system-graphics)`!) and (ii) `csfg_get_path()` resolves into
       an existing `inDriverFolder()` prefix, requiring **zero changes to `NMTrust.kext`**!
     - **Option B (Scoped `NMTrust` prefix addition):** If CoreMedia's bundle scanner skips symlinks
       under `/Library/Video/Plug-Ins/`, add a tightly scoped exact path prefix
       `kVideoPlugin[] = "/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/"` to
       `src/nmtrust/nmtrust_policy.h` (never the entire `/Library/Video/Plug-Ins/` directory),
       rebuild `NMTrust.kext` + AuxKC with explicit owner approval, and keep strict CDHash matching.

---

## 4. Offline Build & Verification Commands

All commands below are **100% offline** (zero live system writes, zero GPU/VCN submits):

```sh
# 1. Build default 5-codec signed prototype into a temporary staging dir
nice -n 15 src/vcn_plugin_bundle/build_bundle.sh --out-dir build/vcn_plugin_bundle

# 2. Optional: build experimental vp09 diagnostic variant
nice -n 15 src/vcn_plugin_bundle/build_bundle.sh --out-dir build/vcn_plugin_bundle_vp09 --enable-vp09

# 3. Run offline unit test suite (Info.plist schema parity, Mach-O symbols, codesign,
#    WindowServer exclusion, NVMTL_VCNVT=0 kill switch, root-only checks, CDHash parser)
nice -n 15 python3 -m unittest -v tests/test_vcn_video_plugin_bundle.py

# 4. Run privacy audit on diff against origin/main (must report 0 violations)
python3 .github/scripts/privacy_audit.py --diff origin/main
```

---

## 5. Safe Staged Live Rollout & Rollback Checklist (Future Owner-Approved Trial ONLY)

> **Do NOT execute during offline development.** Requires explicit owner approval before mutating
> `/Library/Video/Plug-Ins`, `NMTrustList.kext`, or AuxKC.

### Prerequisites
1. **Resolved in source (Item 155):** `src/nmplugin/phxvcnvt.h` exports
   `PHXVCNVT_EXPORT int32_t PhxVcnVtCreateInstance(...)` (verified offline via `nm -gU` and
   `dlopen`/`dlsym` resolution in `tests/test_vcn_video_plugin_bundle.py`). Before Wave 5 live
   deployment, rebuild and stage `libphxvcnvt.dylib` + `libnmxvt.dylib` + `libnvencvt.dylib`
   (atomic swap, never in-place overwrite of live `NVMTLDriver.bundle`).
2. Confirm `kKextBuild == 36`, `phxdebug=1` boot-arg invariant, and Wave32 compute interlock intact.

### Staged Rollout (Single Variable — Default 5 Codecs First, Then Separate `vp09` Trial)
1. Build and sign `PhxVcnVideoDecoder.bundle` into a staging directory (5 clear codecs, no `vp09`).
2. Verify `plutil -lint`, `nm -gU`, `otool -L`, and `codesign --verify --deep --strict`.
3. Install root-owned (`root:wheel`, `0755`/`0644`) into `/Library/GPUBundles/nvmtl/PhxVcnVideoDecoder.bundle`
   and create root-owned symlink `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` (Option A).
4. Regenerate `NMTrustList.kext` via:
   ```sh
   python3 tools/security/gen-cdhash-manifest.py \
       --video-plugin-bundle /Library/GPUBundles/nvmtl/PhxVcnVideoDecoder.bundle \
       --emit-trust-list-kext <staged-NMTrustList.kext>
   ```
   and rebuild AuxKC preserving **all** existing AuxKC kexts (`PhxBringup`, `PhxAccel`, `NMTrust`,
   `NMTrustList`, `SMCPhxSensor`, `PhxCPPC`).
5. Reboot (owner-approved) and run read-only verification first:
   - `python3 -B tools/vcn_vt_takeover_audit.py --query-vt --json`
   - **Pass criterion:** `cold_process.pass1` reports **`avc1=True, avc3=True, hvc1=True, hev1=True, av01=True` (5/5 True)**,
     `WindowServer` PID unchanged, `debug.nmtrust_elsewhere` unchanged, `0` sandbox denials.
   - Verify `NVMTL_VCNVT=0` kill switch still disables cleanly in a cold child process.
6. Only after the 5-codec baseline passes, run a separate isolated trial with `--enable-vp09` and
   `tools/vcn/vp9_broker_diag.sh` to measure whether static `CMClassImplementations` lifts macOS
   `x86_64`'s `vp09` `-12906` broker rejection.

### Exact Rollback
1. Remove `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` (and
   `/Library/GPUBundles/nvmtl/PhxVcnVideoDecoder.bundle` if Option A was used).
2. Regenerate `NMTrustList.kext` with default flags (no `--include-video-plugin`, restoring the exact
   8-CDHash list) and rebuild AuxKC preserving all existing kexts.
3. Reboot and confirm `nullarc-ctl doctor` passes and `/Library/Video/Plug-Ins/` is clean.
