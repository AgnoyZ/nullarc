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
| B-40 | S2 | Installer / AMFI | `tools/installer/` predates `v0.4.0`: `kmutil_create_aux()` omits `NMTrustList.kext`, `step_nvmtl` does not refresh CDHashes, and OTA `PhxGPU` recovery is missing. | in progress | Tracked as P0; do not run legacy installer AuxKC rebuild without preserving `NMTrustList.kext`. |
| B-41 | S3 | Kernel Telemetry | `debug.phx_vram_used_bytes` stays `0` on v2 `PhxBringup` because `BoTable`/`UmaPool` alloc/free deltas are not forwarded to `PhxTelemetryTracker`. | in progress | Tracked as P0 (`debug.phx_uma_vram_bytes` and `debug.phx_mem_bytes` remain accurate). |
| B-42 | S3 | Power / PM | v2 `PhxBringup` does not yet enable idle GFXOFF (`sdma6.cpp` is stubbed); GPU sits at 800 MHz DPM floor at idle. | in progress | Tracked as P1; opt-in `debug.phx_gfxoff=0` default-off implementation planned (cf. upstream PR #25). |
| B-43 | S3 | Metal Sync | Global `NVMTL_WS_WAIT_INTERNAL` / `NVMTL_SURFACE_COMMIT_WAIT` / `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES` stall non-camera apps unnecessarily. | in progress | Tracked as P1; scoping via runtime `nvmtl_app_profile` options + 120 Hz latency profiling. |
| B-44 | S3 | Video (VCN) | VCN 4.0.2 hardware decode lacks AV1/VP9, encode lacks 10-bit Main10/B-frames, and decode performs an extra full-frame `std::vector` CPU copy before `CVPixelBuffer`. | in progress | Tracked as P2. |
| B-29 | S2 | Metal / Translator | Geekbench 6 Metal (`MPSGraph` `depthwiseConv_3x3`) fails inside closed-source `libnvmtl_translate.dylib` (`pointer merge storage mismatch Function vs Private`). | open | Upstream translator limitation; OpenCL & RADV Vulkan compute paths work. |
| B-35 | S3 | Security | `phxdebug=1` remains required in `boot-args` because userspace `mesboot` calls root-gated debug selectors (`102`, `108–112`) during boot. | open | Requires moving MES bootstrap in-kernel or to a one-shot boot-latch selector. |
| B-36 | S3 | Metal | `supportsVertexAmplificationCount:2` returns `NO` until `libnvmtl_translate.dylib` lowers `[[amplification_id]]` to `ViewIndex`. | open | RADV `VK_KHR_multiview` (8 views) and `nvmtl_vertex_amplification.h` planner are ready (PR #6, #15). |
| B-11 | S3 | Display | External HDMI / USB-C DP monitors not enabled. | deferred | DCN 3.1.4 / DMUB headers present in `src/amd/`; deferred without external monitor hardware. |
| B-08 | S3 | Power / Sleep | Full system S4 hibernation/wake under zero-copy not validated. | deferred | Phoenix firmware lacks S3 (`XS3`); S4 sleep workstream currently deferred. |
| B-31 | S4 | Shutdown | Occasional macOS `shutdownStall` reports from Apple audio/HID/Safari daemons on reboot. | wontfix | Upstream macOS daemon shutdown behavior; outside nullarc stack. |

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
