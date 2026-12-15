# Known Issues & Current Boundaries (`main`, post-PR #33)

Verified baseline platform: **ThinkBook 16 G6 AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`, strict AMFI enabled via `NMTrust.kext` + `NMTrustList.kext`).
Repository: `AgnoyZ/nullarc` (forked from `luuumi-dev/nullarc`).

---

## 1. Active Technical Gaps & Tracked Optimizations

### [KI-03] Idle GFXOFF is opt-in and live verified under controlled SDMA0 unhalt
- **Status**: Implemented (P1); still opt-in, default boot stays gate-off / SDMA0 halted.
- **Detail**: PR #27 added opt-in `debug.phx_gfxoff` (default `0`, gate-off is a zero-traffic no-op), the fail-closed SDMA0-halt guard (`EBUSY` refusal instead of arming), and the refcounted submit/VCN/reset interlock. PR #31 corrected the `GRBM_STATUS` mask (`0x0DE3 -> 0x2004`), made `smu13 cgPolicy` parked-aware, added SDMA0 CGCG and RLC arm readback, and verified **17/17 real-silicon GFXOFF entries/wakes** (20 s A/B + 60 s soak, 0 faults, average socket power 16.45 W → 14.73 W, dip 1.87 W) with SDMA0 deliberately unhalted. This was a controlled, opt-in live run: the default boot path still leaves `debug.phx_gfxoff=0` and SDMA0 halted, so making unhalt/default-on a supported configuration remains follow-up work. Keep `kKextBuild=36`.

### [KI-04] VCN 4.0.2 codec, arena and VT boundaries
- **Status**: Partially implemented (P2).
- **Detail**: PR #28 landed zero-redundant-copy VT decode (direct-to-`CVPixelBuffer` output sink), VCN 4.0.2 VP9/AV1 decode pipelines with VideoToolbox registration, and HEVC Main10 10-bit P010 hardware encode. PR #33 landed the 128 MiB high-UMA coherent arena (`uma-wb-chunk`, `134,217,728 B`, `debug.phx_vcn_arena_source=1`), and Item #79 live-verified real AV1 8-bit and 10-bit 1080p hardware decode on 780M with exact source luma match and 0 faults (`vcn_media_probe --live --expect-pool-mib 128`). Remaining boundaries:
  - VP9 on macOS x86_64 hits a VT broker `-12906` quirk. Item #79 root-caused it: the plugin's
    `vp09` factory registers and appears in `VTCopyVideoDecoderList`, but VT's decoder selection
    only consults registered factories for codecs in the Intel platform codec set, so no factory
    is ever called. This is an OS framework boundary, not a plugin bug; the parser/decoder/VT
    registration and opt-out gates stay in place ([report](docs/VCN-AV1-VP9-AND-BENCH-REPORT.md)).
  - B-frame encode is audited and deferred; the encoder remains IPPP-only until the Mesa/VCN 4.0.2 deltas and VT reorder queue semantics can be verified on hardware ([docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md](docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md)).

### [KI-05] `phxdebug=1` boot-arg still required by boot-time `mesboot`
- **Status**: In progress (Item #77 Stage 1+2 offline complete; live acceptance pending owner approval).
- **Detail**: Even with strict AMFI enabled via `NMTrust.kext`, userspace `mesboot` initializes KIQ/MES at boot via `PhxDebugClient` selectors (`102`, `108–112`), which require both UID 0 and `phxdebug=1`. Do **not** remove `phxdebug=1` from OpenCore `boot-args` until MES bring-up moves in-kernel or uses a dedicated one-shot boot selector. Any `boot-args` edit on a v2-sealed host requires updating `boot_args_sha256` in both startup configs (see [docs/INSTALL.md](docs/INSTALL.md)).
- **Stage 1 (offline, done)**: selector 128 `PHXN_SEL_BOOT_BRINGUP` (`PhxNativeABI.h`, `PhxV2Tables.h`, `PhxNativeClient`, `PhxBringupService`) is root-only, boot-latched and independent of `phxdebug=1`; it runs the exact `mesboot.c` sequence from pure core/ code (`src/phxbringup/core/ip/mes11_bootstrap.{h,cpp}`) and adopts both queues. `tools/phxctl/phx_boot_bringup.c` and `tools/phx_v2_startup.py --in-kernel-boot` drive it; `--no-phxdebug-plan` prints the boot-args + reseal edit. See [docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md).
- **Stage 2 (offline, done)**: selector 129 `PHXN_SEL_BOOT_FW_STAGE` (`PhxNativeABI.h`, `PhxV2Tables.h`, `PhxNativeClient`, `PhxBringupService`) is root-only, boot-latched and independent of `phxdebug=1`; its pure core state machine (`src/phxbringup/core/ip/fw_stage_bootstrap.{h,cpp}`) replaces `bringup5.sh` with the fixed TOC + 17-entry table, `PRELUDE`, per-entry `LOAD_ENTRY`, `FINALIZE` and read-only `STATUS`, refusing every mutating op after `Done`/`Failed` with zero IO. `tools/phxctl/phx_boot_bringup.c` adds `stage-fw --fw-dir` (validates regular files/sizes before I/O) and `fw-status`; `tools/phx_v2_startup.py` runs `stage-fw` before `boot` and `claim` on the in-kernel path, never invoking `bringup5.sh`/`full.sh`/`mesboot`/`phxctl`, and `--no-phxdebug-plan` prints both selectors' steps, exact boot-args without `phxdebug=1`, both startup-config reseal commands and rollback steps. The boot-path audit (`docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md`) confirms the launchd scripts have no debug-selector dependency; `PHX_SDMA_UNHALT` defaults off/no unhalt and the historical `MESBOOT_SDMA=1` opt-in is legacy debug.
- **Still required before removing `phxdebug=1`**: owner-approved live deployment: install `phx_boot_bringup` + fixed firmware, verify selectors 129 then 128 and `phx_boot_bringup status`, apply the resealed OpenCore boot-args edit and startup config digests together, and retain the documented rollback. Offline tests never authorize a hardware acceptance claim.

### [KI-06] Upstream translator-blocked Metal paths (Vertex Amplification & MPSGraph)
- **Status**: `BLOCKED_BY_UPSTREAM_TRANSLATOR` (P2), narrowed by Item 76.
- **Detail**:
  - RADV exposes `VK_KHR_multiview` (`maxMultiviewViewCount=8`) and `nvmtl_vertex_amplification.h` is ready. Item 76's `tools/translator/patches/0003` exposes the translator's existing `[[amplification_id]]` → `BuiltIn ViewIndex` lowering through a new C ABI setter and is offline-verified (`OpCapability MultiView`, valid SPIR-V). The plugin still reports `supportsVertexAmplificationCount:2 = NO` until its render pass supplies the multiview `viewMask` ([docs/ITEM33-METAL-CAPABILITIES.md](docs/ITEM33-METAL-CAPABILITIES.md), [docs/TRANSLATOR-PIPELINE-B29-B36.md](docs/TRANSLATOR-PIPELINE-B29-B36.md)).
  - Geekbench 6 Metal (`MPSGraph` `depthwiseConv_3x3`, B-29) fails inside the same translator (`pointer merge storage mismatch Function vs Private`). Item 76's patch `0002` lowers the read-only form of that merge to valid SPIR-V; the cached module stores through the merge, which Vulkan cannot represent, so the app path stays blocked. Both remain translator limitations, not open `src/nmplugin` bugs.
  - Metal ray tracing end-to-end is **no longer open**: PR #26 + #29 added mutable acceleration-structure descriptors (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`, `nvmtl_rt_desc.h`) and live verification passed 512/512 hits @ 0.318 ms with 0 errors ([docs/ITEM70-RT-VA-AI-MATRIX.md](docs/ITEM70-RT-VA-AI-MATRIX.md)).

### [KI-07] RDNA 3 Wave32 constraint for Apple Neural Network / MPS kernels
- **Status**: Mitigated by hard interlock.
- **Detail**: Apple `MPSNeuralNetwork` / `Espresso` shaders assume 32-lane simdgroup barriers and hard-lock RDNA 3 (`gfx1103`) under Wave64. `NVMTL_COMPUTE_WAVE_SIZE=32` (which auto-injects `RADV_PERFTEST=cswave32`) and scoped `NVMTL_ALLOW_NN` prevent Wave64 hangs. Some closed-source `metal2vulkan` AIR translation edge cases remain upstream translator limitations classified `BLOCKED_BY_UPSTREAM_TRANSLATOR` (see KI-06).

### [KI-08] System Integrity Protection (SIP) remains disabled
- **Status**: Platform constraint.
- **Detail**: While AMFI / Library Validation is now strictly enforced via `NMTrust.kext`, AuxKC management and `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` still require `csr-active-config = 7F080000`. PR #33 audited the 12-bit SIP mask: live hosts report `0x87F`, while `0x803` / `0x843` are documented as minimal runtime candidates. The audit changed no live SIP/NVRAM value.

---

## 2. Resolved After `v0.4.0` (PR #24–#33)

| Item | Resolution |
|---|---|
| **KI-01** Installer `v0.4.0` strict-AMFI/daemon/OTA gap | PR #24: unified installer preserves and regenerates `NMTrustList.kext` in AuxKC, version-controls all v0.4.0 launchd plists/scripts, preserves existing AuxKC kexts, and adds sealed-snapshot OTA `PhxGPU` recovery (`restore-phxgpu`). |
| **KI-02** `debug.phx_vram_used_bytes` reported `0` | PR #27: `BoTable`/`UmaPool` byte deltas forward to `PhxTelemetryTracker` and per-PID telemetry; shared IOSurface BOs are accounted once; fixed and live verified. |
| **KI-09** macOS OTA updates could wipe `PhxGPU` | PR #24: OTA snapshot + atomic `restore-phxgpu` recovery validates signatures, repairs GPUBundles aliases and the `nvrm610.conf` hardlink, and cross-checks CDHashes. |
| **Metal RT end-to-end (B-45)** | PR #26 + #29: mutable AS descriptor band with fail-closed `supportsRaytracing`; live verified 512/512 hits @ 0.318 ms, 0 errors. |
| **Per-app sync stalls (B-43)** | PR #25: runtime-only per-app sync profiles and unified `NVMTL_VCNVT` gate; see [docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md](docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md). |
| **Baseline/CI drift (PR #30)** | `AGENTS.md` aligned with `main`, drift tests repaired, full `make test` green, and a macOS Intel offline CI job active. Offline/CI validated, not a hardware acceptance run. |
| **GFXOFF telemetry + interlock (PR #31)** | `GRBM_STATUS` corrected (`0x0DE3 -> 0x2004`), parked-aware `smu13 cgPolicy`, SDMA0 CGCG and RLC arm readback; live 780M verified 17/17 real-silicon GFXOFF entries/wakes (20 s A/B + 60 s soak, 0 faults, 16.45 W → 14.73 W average socket, 1.87 W dip) under controlled SDMA0 unhalt. Default boot remains `debug.phx_gfxoff=0` / SDMA0 halted. |
| **UMA/BO/GPUVM/reset hardening (PR #32)** | 14 real UMA/BO/GPUVM/SurfaceShare/SoftReset/Watchdog/ClientTeardown/NVMTL `DeviceRemoved` fixes plus 3 ASan+UBSan stress suites (`test-core` 34/34). Live 5-process concurrent Metal+IOSurface + abrupt `_exit(0)` stress verified a 0-byte VRAM leak (`+138.4 MiB -> delta 0`) and 0 faults. |
| **AV1 1080p coherent arena (PR #33)** | 128 MiB high-UMA VCN coherent arena (`uma-wb-chunk`, `134,217,728 B`; `phx-vcn.sh` default `debug.phx_vcn_arena_source=1`, `/Users/Shared/gpu/phxvcn-arena-bar0` kill-switch). Live `vcn_media_probe --live --expect-pool-mib 128` passed 0 failures (H.264/HEVC/Main10 dual-path encode+decode plus AV1 8/10-bit 1080p hardware VT preflight); 12-bit SIP audit documented (`0x87F` live, `0x803`/`0x843` minimal runtime candidates). |
| **App-profile file rejected by comments (Item #80)** | `nvmtl_profile_parse()` skipped `#` lines before the 8-token tokenizer, so a long comment (including the documented preset's own 14-word header) returned `-1` and silently disabled every profile. Fixed and covered offline; live `app-profiles.conf` A/B had verified ~55× `-commit` latency reduction for ordinary apps while preserving `strict_sync` for camera/video-call/VT/UURemote and `compositor` for WindowServer. |

---

## 3. Intentionally Deferred / Out of Scope on Current Hardware

- **External displays (HDMI / USB-C DP)**: DCN 3.1.4 / DMUB headers exist in `src/amd/`, but multi-head / hotplug bring-up is deferred until external monitor test hardware is available.
- **System Sleep / S4 Hibernation**: Phoenix laptops disable legacy S3 (`XS3`) in favor of S0ix; full S4 hibernate/wake validation with zero-copy is currently deferred.
- **VCN 4.0.2 B-frame encode**: audited and deferred (IPPP remains the default); see KI-04.
- **HDR10 on ThinkBook eDP**: The built-in CSOT `MNG007DA1-J` panel supports 10-bit SDR (`ARGB2101010`) @ 120 Hz natively, but has no HDR10 static metadata EDID block ([docs/ITEM47-10BIT-HDR10-BOUNDARY.md](docs/ITEM47-10BIT-HDR10-BOUNDARY.md)).

---

## 4. Major Historical Issues Resolved in `v0.4.0`

| Legacy ID | Issue | Resolution in `AgnoyZ/nullarc:main` |
|---|---|---|
| **B-10** | No hardware video decode/encode | Fixed in PR #17, #18, #20: VCN 4.0.2 coherent-MC kernel transport, Linux `vcn_v4_0_stop_dpg_mode` fix, `libphxvcnvt.dylib` H.264/HEVC decode & encode, zero-`dlopen` GUI auto-injection; extended in PR #28 with direct VT output, VP9/AV1 decode, and HEVC Main10 encode. |
| **B-32** | UMA memory sprawl / 4 GiB UMA zero-corruption | Fixed via 4 GiB UMA pool + `clflush+mfence` in `zeroUmaRange()`, v2 `WiredBudget` (`6144 MiB` global cap) & overflow-safe quotas (PR #21). |
| **B-15** | Apple NN / Preview PDF GPU hangs | Mitigated via dual-layer Wave32 + `RADV_PERFTEST=cswave32` hard interlock, scoped `NVMTL_ALLOW_NN`, and `nmplugin` set-0 descriptor array fix. |
| **HW Cursor** | Hardware cursor rendered as solid white square | Fixed in PR #12 & PR #16: dedicated BAR0 128 KiB physical VRAM double-buffer (`0x80_00FC_0000` / `0x80_00FD_0000`), CNVC/HUBP gamut-bit clearing, and HUBP cursor TTU programming. |
| **Brightness** | eDP brightness reset/clamped after display sleep or mode rebind | Fixed in PR #19: independent `phx::backlight::PowerState` + `fBlLock` separating user brightness from transient zero/dimming. |
| **AMFI** | System-wide AMFI disabled (`amfi=0x80`, `AMFIPass`) | Fixed in PR #21: `NMTrust.kext` + AuxKC `NMTrustList.kext` per-CDHash + root-directory allow-list; strict AMFI restored system-wide. |
| **B-07** | Intel AX210 Wi-Fi status / no AirDrop | Resolved on ThinkBook EFI (`AgnoyZ/thinkbook-16-g6-ahp-hackintosh` PR #3) via `ForbiddenItlwm 0.7.0` + `BTLEAdvFixup 0.9.13` + `-btleadv`. |
