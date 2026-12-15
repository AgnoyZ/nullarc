# Bug Tracker (`v0.4.0`)

Active and resolved defect ledger for `AgnoyZ/nullarc` on AMD Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2).

**Severity**
- **S1 — Critical**: System hang, panic, boot failure, or unusable desktop.
- **S2 — Major**: Core driver feature broken, missing, or materially degraded.
- **S3 — Moderate**: Noticeable issue with a workaround or narrow scope.
- **S4 — Minor**: Telemetry, UX polish, or cosmetic defect.

**Statuses**: `open` · `in progress` · `mitigated` · `deferred` · `fixed` · `wontfix`

## Active / Tracked

| ID | Sev | Area | Summary | Status | Notes |
|---|---|---|---|---|---|
| B-42 | S3 | Power / PM | v2 `PhxBringup` has opt-in `debug.phx_gfxoff` (default `0`) with a fail-closed SDMA0-halt guard and refcounted interlock; real idle GFXOFF entries need SDMA0 unhalt. | in progress | PR #27: gate off is a zero-traffic no-op; halted SDMA0 refuses with `EBUSY`. PR #31: `GRBM_STATUS` corrected, parked-aware `cgPolicy`, SDMA0 CGCG/RLC arm readback; live verified 17/17 real-silicon entries/wakes under controlled SDMA0 unhalt (0 faults). Default boot remains `debug.phx_gfxoff=0` / SDMA0 halted; keep `kKextBuild=36`. |
| B-44 | S3 | Video (VCN) | VCN 4.0.2 has zero-redundant-copy VT decode, VP9/AV1 decode + VT registration, and HEVC Main10 P010 encode; remaining boundaries are the VP9 macOS x86_64 VT broker `-12906` quirk (Item #79: Intel macOS VT codec-set gate, not a plugin bug) and B-frame encode (audited/deferred). | in progress | PR #28: live H.264/HEVC/HEVC-Main10 verified with 0 faults; IPPP remains the encoder default. PR #33 + Item #79: 128 MiB high-UMA coherent arena live verified with `vcn_media_probe --live --expect-pool-mib 128`, including real AV1 8/10-bit 1080p hardware decode with exact source luma match and 0 faults. |
| B-29 | S2 | Metal / Translator | Geekbench 6 Metal (`MPSGraph` `depthwiseConv_3x3`) fails inside closed-source `libnvmtl_translate.dylib` (`pointer merge storage mismatch Function vs Private`). | deferred | Item 76: read-only mixed-storage pointer merges now lower to valid SPIR-V with `tools/translator/patches/0002`; a merge stored through stays refused (no Vulkan pointer storage class). The cached Geekbench module stores through the merge, so the app path stays blocked. Offline only; no plugin change. |
| B-35 | S3 | Security | `phxdebug=1` remains required in `boot-args` by the legacy userspace bring-up (`bringup5.sh`/`mesboot` debug selectors) until the resealed in-kernel startup is live-accepted. | in progress | Item #77 Stage 1+2 offline complete: selector 128 `PHXN_SEL_BOOT_BRINGUP` (MES/KIQ/GART/queue bring-up + claim) and selector 129 `PHXN_SEL_BOOT_FW_STAGE` (bounded PSP firmware staging replacing `bringup5.sh`, fixed 17-entry table, root-only, boot-latched, neither behind `phxdebug=1`) are implemented with pure core state machines (`mes11_bootstrap`, `fw_stage_bootstrap`). `phx_boot_bringup stage-fw --fw-dir`/`fw-status`, `phx_v2_startup.py --in-kernel-boot/--in-kernel-fw-stage`, boot-path audit and `--no-phxdebug-plan` reseal/rollback output are wired; offline tests pass (`docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md`). Live deployment and boot-args removal await owner approval. |
| B-36 | S3 | Metal | `supportsVertexAmplificationCount:2` returns `NO` until `libnvmtl_translate.dylib` lowers `[[amplification_id]]` to `ViewIndex`. | deferred | Item 76: translator patch `0003` adds `nvmtl_translate_set_vertex_amplification_count` and the candidate emits `OpCapability MultiView` + `BuiltIn ViewIndex`, offline-verified. Plugin stays fail-closed until the multiview render-pass `viewMask` wiring lands. RADV `VK_KHR_multiview` (8 views) and `nvmtl_vertex_amplification.h` are ready (PR #6, #15). |
| B-11 | S3 | Display | External HDMI / USB-C DP monitors not enabled. | deferred | DCN 3.1.4 / DMUB headers present in `src/amd/`; deferred without external monitor hardware. |
| B-08 | S3 | Power / Sleep | Full system S4 hibernation/wake under zero-copy not validated. | deferred | Phoenix firmware lacks S3 (`XS3`); S4 sleep workstream currently deferred. |
| B-31 | S4 | Shutdown | Occasional macOS `shutdownStall` reports from Apple audio/HID/Safari daemons on reboot. | wontfix | Upstream macOS daemon shutdown behavior; outside nullarc stack. |

## Fixed after `v0.4.0` (PR #24–#33)

| ID | Sev | Area | What was broken | Fix |
|---|---|---|---|---|
| B-40 | S2 | Installer / AMFI | `tools/installer/` predated `v0.4.0`: `kmutil_create_aux()` omitted `NMTrustList.kext`, `step_nvmtl` did not refresh CDHashes, and OTA `PhxGPU` recovery was missing. | PR #24: unified installer v0.4.0 preserves and regenerates `NMTrustList.kext`, version-controls the v0.4.0 launchd plists/scripts, preserves all existing AuxKC kexts, and adds sealed-snapshot OTA `PhxGPU` recovery (`restore-phxgpu`). |
| B-41 | S3 | Kernel Telemetry | `debug.phx_vram_used_bytes` stayed `0` on v2 `PhxBringup` because `BoTable`/`UmaPool` alloc/free deltas were not forwarded to `PhxTelemetryTracker`. | PR #27: `BoTable` exposes per-client `MemoryObserver` deltas for visible VRAM/high-UMA, GTT, and host imports, with exactly one negative on free/fence retirement/teardown and no double-count for shared IOSurface BOs; fixed and live verified. |
| B-43 | S3 | Metal Sync | Global `NVMTL_WS_WAIT_INTERNAL` / `NVMTL_SURFACE_COMMIT_WAIT` / `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES` stalled non-camera apps unnecessarily. | PR #25: per-app runtime sync profiles (`nvmtl_app_profile.h`, `nvmtl_runtime_options`) override global environment/config per process while preserving cache-invariant profile keys, and the `NVMTL_VCNVT` / `NVMTL_VCN_VT` gate is unified. |
| B-45 | S2 | Metal / Ray Tracing | Metal ray-query dispatch bound acceleration structures as storage buffers, causing no hits and watchdog kills on traversal. | PR #26 + #29: `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` acceleration-structure descriptors (`nvmtl_rt_desc.h`, fail-closed `supportsRaytracing`, mutable AS pool band); fixed and live verified 512/512 hits @ 0.318 ms with 0 errors. |
| B-46 | S4 | Docs / CI | `AGENTS.md` and repository drift tests no longer matched `main`, so the documented baseline and the offline gate disagreed. | PR #30: `AGENTS.md` realigned with `main`, drift tests repaired, full `make test` green, and a macOS Intel offline CI job added. Offline/CI validated. |
| B-47 | S3 | Power / PM | GFXOFF sampled the wrong `GRBM_STATUS` bits (`0x0DE3`), and `smu13 cgPolicy` could touch raw GC registers while GFX was parked. | PR #31: corrected the mask to `0x2004`, made `cgPolicy` parked-aware, added SDMA0 CGCG and RLC arm readback. Live 780M verified 17/17 real-silicon GFXOFF entries/wakes (20 s A/B + 60 s soak, 0 faults, average socket 16.45 W → 14.73 W, dip 1.87 W) under controlled SDMA0 unhalt; default boot remains gate-off/halted. |
| B-48 | S2 | Memory / VM | 14 real UMA/BO/GPUVM/SurfaceShare/SoftReset/Watchdog/ClientTeardown/NVMTL `DeviceRemoved` defects, including teardown paths that could strand VRAM. | PR #32: all 14 fixed, plus 3 ASan+UBSan stress suites (`test-core` 34/34). Live 5-process concurrent Metal+IOSurface + abrupt `_exit(0)` stress verified a 0-byte VRAM leak (`+138.4 MiB -> delta 0`) and 0 faults. |
| B-49 | S3 | Video (VCN) | AV1 1080p could not fit the legacy 58 MiB VCN coherent arena and failed closed to software fallback. | PR #33: 128 MiB high-UMA coherent arena (`uma-wb-chunk`, `134,217,728 B`; `debug.phx_vcn_arena_source=1` default, `/Users/Shared/gpu/phxvcn-arena-bar0` kill-switch). Live `vcn_media_probe --live --expect-pool-mib 128` passed 0 failures; 12-bit SIP audit documented (`0x87F` live, `0x803`/`0x843` candidates). |
| B-50 | S3 | Metal Sync | `nvmtl_profile_parse()` tokenized a line before checking for `#`, so any comment with more than 7 words — including the documented preset's 14-word header — returned `-1` and silently rejected the entire `app-profiles.conf`. | Item #80: skip leading whitespace and `#`/empty lines before tokenizing; the over-long-comment path is retained, and malformed non-comment directives still fail closed. Offline tests cover 15+ word and indented comments plus the exact documented preset. The live A/B had already measured ~55× `-commit` latency reduction for ordinary apps while preserving `strict_sync`/`compositor`. |

## Mitigated

| ID | Sev | Area | Summary | Mitigation |
|---|---|---|---|---|
| B-15 | S1 | Metal / AI | Apple `MPSNeuralNetwork` / `Espresso` kernels assume 32-lane simdgroup barriers and hard-lock RDNA 3 under Wave64. | Hard Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32` auto-injecting `RADV_PERFTEST=cswave32`) + scoped `NVMTL_ALLOW_NN` + Wave32-audited RADV Vulkan wrapper (`tools/ai/nullarc-ai.sh`, PR #14). |
| B-30 | S1 | Compute / Watchdog | Hung compute kernels previously froze WindowServer until reboot. | `PhxBringup` fence watchdog (`debug.phx_hang_ms=3000`) kills offending VMID waves via RLC safe mode `SQ_CMD` without killing WindowServer; Metal device-loss recovery added in PR #2. |

## Fixed in `v0.4.0` (Highlights)

| ID | Sev | Area | What was broken | Fix |
|---|---|---|---|---|
| B-39 | S1 | Security / AMFI | Running WindowServer with ad-hoc signed `NVMTLDriver.bundle` required disabling AMFI system-wide (`amfi=0x80`, `AMFIPass.kext`). | PR #21: `NMTrust.kext` 1.0.0 (Lilu plugin) + AuxKC `NMTrustList.kext` per-CDHash + root-directory allow-list, plus v2 CSPRNG 64-bit `SurfaceShare` cookie, overflow-safe `BoTable`/`WiredBudget`, and `nvmtl_safe_fopen`. |
| B-38 | S2 | Display / Cursor | DCN 3.1.4 hardware cursor displayed as a solid white square/bar when backed in DCN VM system memory. | PR #12 & #16: dedicated BAR0 128 KiB physical VRAM double-buffer (`0x80_00FC_0000` / `0x80_00FD_0000`), CNVC/HUBP gamut-bit clear, and HUBP cursor TTU programming (`PhxAccel 4D7997F1`+). |
| B-37 | S2 | Display / Backlight | Display sleep or transient `brightness=0` overwrote user eDP brightness across wake/mode rebinds. | PR #19: `phx::backlight::PowerState` + `fBlLock` separating persistent user brightness from transient dim/sleep (`PhxAccel 96594E77`). |
| B-10 | S2 | Video (VCN) | No hardware video decode or encode; all playback/encoding ran on CPU. | PR #17, #18, #20: v2 `PhxBringup` coherent-MC VCN 4.0.2 transport + Linux `vcn_v4_0_stop_dpg_mode` fix + `libphxvcnvt.dylib` H.264/HEVC decode & encode + `NVMTLDriver.bundle` automatic GUI injection (`NVMTL_VCNVT=1`). |
| B-34 | S1 | GPU / PM | Idle `GfxActivity=99%` / `GRBM=0x0000302c` and unsafe live `mesboot` experiments causing fence hangs. | Upgraded `mesboot` (`b44b785`, SDMA unhalt) + standalone `local.nullarc.phx-power-tune` (`cg=1`, `mode=1`, `PhxCPPC EPP=128`). |
| B-32 | S1 | Memory / UMA | High-UMA (>=256 MiB) 64 B zero-corruption and runaway per-client wired memory sprawl. | `clflush+mfence` in `zeroUmaRange()`, 4 GiB UMA VRAM pool (`phx_uma_vram=2`), v2 `WiredBudget` (`6144 MiB` cap), and dynamic RADV descriptor pools. |
| B-06 | S2 | Display / FPS | WindowServer CPU stall and 65–70 fps cap during drags / HiDPI scaling. | Layer-3 async zero-copy scan-out (PR #9), HiDPI `NVMTL_PHX_SURFSHARE` (PR #10), verified `NVC1`/`ag1`/`vkpipe1` shader caches (PR #1), and hardware cursor eliminating full-frame mouse redraws (PR #16). |
| B-33 | S3 | Metal / Simulator | `MercuryPosterExtension` SIGFPE divide-by-zero in `MTLSimDriver`. | Implemented `-minimumTextureBufferAlignmentForPixelFormat:` returning `256` in `NVMTLDevice.m`. |
| B-28 | S3 | Display / Night Shift | Cursor hitching for 2–3 s during Night Shift transitions. | Implemented `getGammaTableCapabilities` and `getGammaTable` in `src/phxaccel/accel/phxfb.cpp`. |
| B-01 | S3 | ACPI / USB-C | 20–30 s lag when plugging USB-C devices (`\_SB.ALIB(0x0C)` AML stack error). | Fixed in `hardware/acpi/SSDT-ALIB.dsl`. |
| B-07 | S3 | Wi-Fi / AirDrop | Intel AX210 lacked AirDrop / proper Wi-Fi status under `AirportItlwm`. | Migrated ThinkBook EFI to `ForbiddenItlwm 0.7.0` + `BTLEAdvFixup 0.9.13` + `-btleadv` (`thinkbook-16-g6-ahp-hackintosh` PR #3). |
