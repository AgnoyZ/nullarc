# Known Issues & Current Boundaries (`v0.4.0`)

Verified baseline platform: **ThinkBook 16 G6 AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`, strict AMFI enabled via `NMTrust.kext` + `NMTrustList.kext`).
Repository: `AgnoyZ/nullarc` (forked from `luuumi-dev/nullarc`).

---

## 1. Active Technical Gaps & Tracked Optimizations

### [KI-01] `tools/installer/` lags behind `v0.4.0` strict-AMFI & VCN layout
- **Status**: In progress (P0).
- **Detail**: The PR #11 unified installer (`tools/installer/`) predates PR #17–#21. Its `kmutil_create_aux()` does not yet preserve `/Library/Extensions/NMTrustList.kext`, `step_nvmtl()` does not automatically regenerate CDHashes into `NMTrustList.kext`, its daemon list still references retired `local.phxboot.plist` instead of `local.phxv2startup.plist` / `local.nullarc.phx-vcn.plist`, and it lacks automatic macOS OTA `PhxGPU` restore.
- **Mitigation**: Until the installer upgrade lands, always pass `NMTrustList.kext` explicitly when rebuilding AuxKC and run `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` after any `NVMTLDriver.bundle` or GPU dylib rebuild.

### [KI-02] v2 `PhxBringup` VRAM telemetry (`debug.phx_vram_used_bytes`) reports `0`
- **Status**: In progress (P0).
- **Detail**: `PhxBringupService` wires `clientOpen`/`clientClose`/`noteSubmit`/`addGpuTime` into `PhxTelemetryTracker` (`src/phxbringup/v2/PhxBringupService.cpp`), but does not forward `BoTable`/`UmaPool` allocation/free byte deltas. `debug.phx_uma_vram_bytes` and `debug.phx_mem_bytes` reflect real usage while `debug.phx_vram_used_bytes` stays `0`.

### [KI-03] Idle GFXOFF not yet implemented in v2 `PhxBringup`
- **Status**: In progress (P1).
- **Detail**: `src/phxbringup/core/ip/sdma6.cpp` is currently a placeholder and v2 only exposes debug SMU `AllowGfxOff`/`DisallowGfxOff` opcodes. Without automatic idle GFXOFF, GFX clock sits at its 800 MHz DPM floor during desktop idle. Opt-in `debug.phx_gfxoff` (default off, with submit/VCN/reset interlocks) is planned based on upstream PR #25.

### [KI-04] VCN 4.0.2 currently covers H.264 / HEVC only (no AV1 / VP9 yet; extra decode CPU copy)
- **Status**: In progress (P2).
- **Detail**: `libphxvcnvt.dylib` implements H.264, HEVC Main, and HEVC Main10 (P010) hardware decode plus 8-bit H.264 / HEVC hardware encode. VCN 4.0.2 silicon natively supports AV1 (8/10-bit) and VP9 decode, as well as 10-bit HEVC Main10 encode and B-frames, which are not yet wired. Additionally, decoded frames currently copy through an intermediate `std::vector<uint8_t>` before copying into locked `CVPixelBuffer` planes.

### [KI-05] `phxdebug=1` boot-arg still required by boot-time `mesboot`
- **Status**: Open architectural constraint.
- **Detail**: Even with strict AMFI enabled via `NMTrust.kext`, userspace `mesboot` initializes KIQ/MES at boot via `PhxDebugClient` selectors (`102`, `108–112`), which require both UID 0 and `phxdebug=1`. Do **not** remove `phxdebug=1` from OpenCore `boot-args` until MES bring-up moves in-kernel or uses a dedicated one-shot boot selector.

### [KI-06] Metal Vertex Amplification `count=2` & Metal-layer Ray Tracing end-to-end validation
- **Status**: Tracked (P2).
- **Detail**:
  - RADV exposes `VK_KHR_multiview` (`maxMultiviewViewCount=8`), and `nvmtl_vertex_amplification.h` is in place, but the prebuilt `libnvmtl_translate.dylib` lacks `[[amplification_id]] → ViewIndex` lowering; `supportsVertexAmplificationCount:2` therefore stays safely `NO` ([docs/ITEM33-METAL-CAPABILITIES.md](docs/ITEM33-METAL-CAPABILITIES.md)).
  - RDNA 3 hardware ray tracing (`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`) is proven bit-exact on live 780M via `tools/rtprobe/`, while end-to-end Metal API (`MTLAccelerationStructure` + AIR→SPIR-V `ray_query`) readback validation is still queued.

### [KI-07] RDNA 3 Wave32 constraint for Apple Neural Network / MPS kernels
- **Status**: Mitigated by hard interlock.
- **Detail**: Apple `MPSNeuralNetwork` / `Espresso` shaders assume 32-lane simdgroup barriers and hard-lock RDNA 3 (`gfx1103`) under Wave64. `NVMTL_COMPUTE_WAVE_SIZE=32` (which auto-injects `RADV_PERFTEST=cswave32`) and scoped `NVMTL_ALLOW_NN` prevent Wave64 hangs. Some closed-source `metal2vulkan` AIR translation edge cases (such as Geekbench 6 Metal `MPSGraph` `depthwiseConv_3x3` pointer-storage merges) remain upstream translator limitations.

### [KI-08] System Integrity Protection (SIP) remains disabled
- **Status**: Platform constraint.
- **Detail**: While AMFI / Library Validation is now strictly enforced via `NMTrust.kext`, AuxKC management and `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` still require `csr-active-config = 7F080000`.

### [KI-09] macOS OTA updates can wipe `PhxGPU`
- **Status**: Mitigation queued in P0 (`tools/installer/`).
- **Detail**: macOS point updates (e.g. `26.7.2 → 26.7.3`) rebuild `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/`, deleting `PhxGPU` and causing `WindowServer` to fall back to the firmware framebuffer until restored (cf. upstream PR #43).

---

## 2. Intentionally Deferred / Out of Scope on Current Hardware

- **External displays (HDMI / USB-C DP)**: DCN 3.1.4 / DMUB headers exist in `src/amd/`, but multi-head / hotplug bring-up is deferred until external monitor test hardware is available.
- **System Sleep / S4 Hibernation**: Phoenix laptops disable legacy S3 (`XS3`) in favor of S0ix; full S4 hibernate/wake validation with zero-copy is currently deferred.
- **HDR10 on ThinkBook eDP**: The built-in CSOT `MNG007DA1-J` panel supports 10-bit SDR (`ARGB2101010`) @ 120 Hz natively, but has no HDR10 static metadata EDID block ([docs/ITEM47-10BIT-HDR10-BOUNDARY.md](docs/ITEM47-10BIT-HDR10-BOUNDARY.md)).

---

## 3. Major Historical Issues Resolved in `v0.4.0`

| Legacy ID | Issue | Resolution in `AgnoyZ/nullarc:main` |
|---|---|---|
| **B-10** | No hardware video decode/encode | Fixed in PR #17, #18, #20: VCN 4.0.2 coherent-MC kernel transport, Linux `vcn_v4_0_stop_dpg_mode` fix, `libphxvcnvt.dylib` H.264/HEVC decode & encode, zero-`dlopen` GUI auto-injection. |
| **B-32** | UMA memory sprawl / 4 GiB UMA zero-corruption | Fixed via 4 GiB UMA pool + `clflush+mfence` in `zeroUmaRange()`, v2 `WiredBudget` (`6144 MiB` global cap) & overflow-safe quotas (PR #21). |
| **B-15** | Apple NN / Preview PDF GPU hangs | Mitigated via dual-layer Wave32 + `RADV_PERFTEST=cswave32` hard interlock, scoped `NVMTL_ALLOW_NN`, and `nmplugin` set-0 descriptor array fix. |
| **HW Cursor** | Hardware cursor rendered as solid white square | Fixed in PR #12 & PR #16: dedicated BAR0 128 KiB physical VRAM double-buffer (`0x80_00FC_0000` / `0x80_00FD_0000`), CNVC/HUBP gamut-bit clearing, and HUBP cursor TTU programming. |
| **Brightness** | eDP brightness reset/clamped after display sleep or mode rebind | Fixed in PR #19: independent `phx::backlight::PowerState` + `fBlLock` separating user brightness from transient zero/dimming. |
| **AMFI** | System-wide AMFI disabled (`amfi=0x80`, `AMFIPass`) | Fixed in PR #21: `NMTrust.kext` + AuxKC `NMTrustList.kext` per-CDHash + root-directory allow-list; strict AMFI restored system-wide. |
| **B-07** | Intel AX210 Wi-Fi status / no AirDrop | Resolved on ThinkBook EFI (`AgnoyZ/thinkbook-16-g6-ahp-hackintosh` PR #3) via `ForbiddenItlwm 0.7.0` + `BTLEAdvFixup 0.9.13` + `-btleadv`. |
