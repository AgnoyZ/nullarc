# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, compute, render, compiler, video, and security milestone ships with offline regression tests (ASan/UBSan and Python suites), fail-closed default-OFF opt-in gates, reversible backup/rollback scripts, and owner-approved live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Shipped Baseline — `v0.9.0` (`e0dd0ce7`, Wave 7 Final)

`v0.9.0` is the current shipped Wave 7 baseline (`origin/main` at `e0dd0ce7`, landed through PR `#156`–`#170`, and published as the GitHub Release `v0.9.0`). Live acceptance evidence is recorded in
[`docs/RELEASE-v0.9.0-DRAFT.md`](RELEASE-v0.9.0-DRAFT.md),
[`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md), and the external
owner-approved Phase A + Phase B evidence archive; nothing in this repository authorizes
live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN mutations.

### Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

- **Kernel & Hardware Telemetry (`kKextBuild=36`)**:
  - `PhxBringup.kext` v2 + `PhxAccel.kext` running the zero-`phxdebug=1` in-kernel boot
    (`phx-build=36`, `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`), 4 GiB UMA VRAM heap,
    DCN 3.1.4 async zero-copy display + BAR0 double-buffered HW cursor + Gamma-2.2 logarithmic
    backlight (`debug.phxfb_bl_gamma=1`), opt-in idle GFXOFF, and direct `'N48N'` kernel transport
    (ABI 1.12).
  - `SMCPhxSensor.kext` publishing **11/11** native AppleSMC power/thermal keys alongside `PhxCPPC.kext`.
  - SDMA6 full stop/resume/recovery and `CPPC_EPP=160` soak-harness compatibility (PR `#160`).
- **Security & Trust**:
  - **SIP `0x803`** with strict AMFI enforced via `NMTrust.kext` + AuxKC `NMTrustList.kext`
    (**9** unique CDHashes across 11 trust images, all existing AuxKC kexts preserved, zero
    `AMFIPass` / `amfi_get_out_of_my_way`).
- **Metal Runtime & Native Execution Foundation**:
  - `NVMTLDriver.bundle` with RADV Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`,
    scoped `NVMTL_ALLOW_NN`), WindowServer 120 Hz CPU hot-path caches/elision
    (`NVMTL_WS_HOTPATH_OPT`, PR `#156`), Compute P3 live dispatch + Private/UAV routing (PR `#157`),
    IOSurface VMID-B selector-23 import + G1/G2 shadow diff (`NVMTL_RENDER_SHADOW_DIFF=1`, PR `#158`),
    unified default-OFF `NVMTL_BACKEND=native` bus, and persistent shader caches.
  - Native Blit/ICB/Query opt-in and G1/G2 780M live pixel-exact parity closure (PR `#165`, `#167`).
- **Stage 3 AIR → NIR → ACO Direct Compiler (`libnullarc_air_nir.dylib`)**:
  - Exact **6** exported symbols (Compute ABI v1 + Graphics ABI v2), exact **3** `/usr/lib`
    dependencies (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), `MAX_LABELS=8192`.
  - Phase 15 opt-in FC/ArgBuf/3D-Cube loader unblocking (`NVMTL_AIR_COMPILER_PHASE15=1`, PR `#161`)
    and Phase 16 graphics PS/VS live parity + persistent GFX11 ISA disk cache warm-start
    (PR `#167`; P3 GEMV 2.70x / UAV 1.67x, G2 graphics 1.20x cold→warm, byte-identical ISA).
  - Translator B-29/B-36 offline fixes and the 19-export translator ABI (PR `#162`).
- **VCN 4.0.2 VideoToolbox Media**:
  - `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle` cold-start CoreMedia plug-in (exact 5 clear
    default codecs: `avc1`, `avc3`, `hvc1`, `hev1`, `av01`; 0 DRM/FairPlay fourccs; `vp09` opt-in only).
  - 4K H.264 8-bit / HEVC 8-bit / HEVC Main10 encode+decode with `PHX_VCN_ZEROCOPY_OUT=1` vs `0`
    bit-identical hashes (PR `#159`), and `debug.phx_vcn_gpuvm=1` 4K decode + `WebKit.GPU`
    pool-bytes verification (PR `#164`).
- **CI, Release & Health Gates**:
  - Unified strictly-offline CI runner (`tools/nullarc_offline_ci.py`) with `security-release-and-bench`,
    `vcn-browser-and-bundle`, Wave 7 staging (`tools/release/verify_wave7_staging.py`), and privacy audit
    gates (the prior `v0.8.0` baseline shipped at **39/39 PASS**; `v0.9.0` adds the Wave 7 suites);
    live `tools/nullarc_health_check.py --strict` **8/8 PASS**; all 7 kernel/VCN fault counters
    `0 → 0`; release bundle `tools/build_release_bundle.py --version v0.9.0` real archive round-trip PASS.

### Prior Shipped Baseline — `v0.8.0` (`46927cb5`, Wave 6 Final)

Full release record: [`docs/RELEASE-v0.8.0.md`](RELEASE-v0.8.0.md) and
[`docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md).

---

## Active Roadmap — `v0.10.0 / Wave 8` Four-Track Plan

All Wave 8 work remains strictly **offline-first** (ASan/UBSan + Python suites + privacy audit,
`nice -n 15`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) with default-OFF opt-in flags and fail-closed gates
before any owner-approved 780M live acceptance run. `kKextBuild` MUST remain `36`; never bump it for
an isolated change.

### Track 1 — Kernel / Power (`W8-K1`, `W8-K2`)
- **W8-K1 — `PhxBringup` sysctl OID cap (`oids[128]` → `oids[256]`)**: planned next-kext revision
  (new UUID; `kKextBuild=36` unchanged) restoring the 7 dropped PM STAPM/power-limit OIDs
  (`debug.phx_pm_power_limit_mw`, `_hold`, `_applied`, `_errors`, `_rejected`,
  `debug.phx_pm_stapm_opn_mw`, `debug.phx_pm_stapm_cur_mw`). Compose increment in reproducible
  staging scripts; live deployment only with owner approval.
- **W8-K2 — SMU13 `EDC_GFX` / P12-3 GFXOFF soak investigation**: root-cause `debug.phx_pm_throttler=4096`
  (`ThrottlerStatus` bit 12 `THROTTLER_STATUS_BIT_EDC_GFX`) blocking `phx_gfxoff_soak.sh --live`
  after SDMA0 unhalt. Keep the fail-closed gate intact until PMFW/SDMA6 proof exists; no live soak
  acceptance is claimed yet.

### Track 2 — Native Metal & WindowServer (`W8-N1`, `W8-N2`)
- **W8-N1 — Unified `NVMTL_BACKEND=native` transport & present closure**: establish the live
  `NVMTL_BACKEND=native` bus transport (`bus_created=0 failures=1` clean RADV fallback today) and
  close drawable-backed native present + G2 offscreen shadow-diff coverage under explicit opt-in flags.
- **W8-N2 — P12-1 standalone WindowServer 120 Hz A/B closure**: capture owner-approved
  `NVMTL_WS_HOTPATH_OPT=0` vs `=1` `sample WindowServer` dumps plus the Liquid Glass visual check,
  and evaluate them with the read-only `tools/bench/p12_ws_hotpath_ab.py` report helper.

### Track 3 — Stage 3 AIR → NIR → ACO (`W8-C1`, `W8-C2`)
- **W8-C1 — Phase 17 compiler coverage expansion**: extend AIR→NIR→ACO loader/graphics parity
  coverage for remaining MSL edge cases while preserving the exact **6 exports / 3 `/usr/lib` deps**
  `libnullarc_air_nir.dylib` ABI (Graphics ABI v2) and opt-in isolation.
- **W8-C2 — Live parity & persistent GFX11 ISA cache validation**: validate Phase 17 parity probes
  and `.nmisa` warm-start telemetry under explicit opt-in, keeping the RADV fallback and
  `NVMTL_NO_NATIVE_*` kill-switches unchanged.

### Track 4 — Engineering Hygiene & EFI Sync (`W8-E1`, `W8-E2`)
- **W8-E1 (Item 220, this lane)** — `v0.9.0` roadmap/KNOWN_ISSUES sync, `phx-vcn.sh` quoted
  `ioreg` backing WARN fix (a genuine `bar0` or short pool still warns), rate-based + segmented
  zero-copy liveness threshold for `browser_safari_webgl_vt_observer` (fixes the 52-flips/5 s
  marginal cadence without masking 0-flip regressions or freezes), and the read-only
  `tools/bench/p12_ws_hotpath_ab.py` `sample` A/B harness with offline fixture tests wired into
  `tools/nullarc_offline_ci.py`.
- **W8-E2 — EFI/AuxKC/NVTrustList sync**: synchronize the EFI snapshot, AuxKC `NMTrustList.kext`,
  `/usr/sbin/ioreg` `phx-vcn.sh` redeploy, and release records with the next owner-approved kext
  revision, preserving strict AMFI, atomic `RENAME_SWAP` swaps, and the `nvrm610.conf` hardlink inode.
- **Cross-track hygiene**: keep every Wave 8 lane gated in `tools/nullarc_offline_ci.py` (strictly
  offline, `nice -n 15`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and
  `.github/scripts/privacy_audit.py --diff origin/main` at 0 violations.

---

## Wave 7 Historical Record (`v0.9.0`, PR `#156`–`#170`)

The Wave 7A+7B lanes were landed offline first, then accepted live and shipped in `v0.9.0`
through PR `#156`–`#170` (including the Wave 7C lanes and P13-E release gates):

- Historical status note: *Wave 7A+7B is landed offline on `main`* (PR `#156`–`#162`: P10-1, P10-3a,
  P11-1, P12-1, P12-2, P12-3, P13-D), originally recorded as awaiting Wave 7 live acceptance via
  [`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md); Phase A + Phase B evidence is now
  backfilled in [`docs/RELEASE-v0.9.0-DRAFT.md`](RELEASE-v0.9.0-DRAFT.md).
- **P10-1 — Compute P3 Live Dispatch & Private/UAV (PR `#157`)**: quant GEMV, storage-texture UAVs,
  and `MTLStorageModePrivate` workloads via `NVMTL_COMPUTE_BACKEND=native`, `NVMTL_COMPUTE_P3=1`,
  and the Wave32 interlock; live 4/4 workloads bit-exact.
- **P10-3a — IOSurface VMID-B Import & Live G1/G2 Shadow-Diff (PR `#158`)**: selector-23 VMID-B
  import, G1/G2 runtime wiring, and `NVMTL_RENDER_SHADOW_DIFF=1` shadow pixel diff.
- **P11-1 — Stage 3 Phase 15 Opt-In Loader Unblocking (PR `#161`)**: FC / ArgBuf / 3D-Cube loader
  guards behind `NVMTL_AIR_COMPILER_PHASE15=1` with unchanged exact 6-export / 3-`/usr/lib`-dep ABI.
- **P12-1 — WindowServer 120 Hz `NVMTLDriver` CPU Hot-Path (PR `#156`)**: bounded hot-path caches,
  state elision, and pools with `NVMTL_WS_HOTPATH_OPT` kill-switch; standalone `sample` A/B now
  supported offline by `tools/bench/p12_ws_hotpath_ab.py` (W8-E1).
- **P12-2 — VCN IOSurface Zero-Copy Direct Decode & 4K AV1 Fixtures (PR `#159`)**: `PHX_VCN_ZEROCOPY_OUT`
  zero-copy output, fail-closed eligibility checks, and 4K AV1 8/10-bit fixtures.
- **P12-3 — SDMA6 Recovery & `CPPC_EPP=160` Soak Compatibility (PR `#160`)**: SDMA6 full
  stop/resume/recovery and `phx_gfxoff_soak.sh` golden `CPPC_EPP=160`/`128` support (`< 96` fail-closed).
- **P13-D — Translator B-29/B-36 Offline Fixes & `compute_metal_e2e` Probe (PR `#162`)**: mixed-storage
  pointer merge, vertex-amplification ABI/JSON (19 translator exports), and compat-matrix probe.

### Wave 7C Tracks (Shipped in `v0.9.0`)
- **Track A — Native Compute & Render Live Closure**: **P10-2** (PR `#166`, native bus smoke) and
  **P10-3b** (PR `#165`, `#167`, G1/G2 780M pixel-exact parity closure).
- **Track B — Stage 3 AIR → NIR → ACO Promotion**: **P11-2** (PR `#167`, Phase 16 graphics parity +
  persistent GFX11 ISA cache warm-start; P3 GEMV 2.70x / UAV 1.67x, G2 graphics 1.20x).
- **Track C — Desktop UX & VCN Media**: **P12-2b** (PR `#164`, `debug.phx_vcn_gpuvm=1` 4K
  decode/WebKit.GPU pool-bytes verification).
- **Track D — Release Hygiene & CI**: **P13-E** (PR `#163`, `#169`, staging/release automation,
  `tools/release/verify_wave7_staging.py`, `v0.9.0` release bundle gates).

---

## Explicitly Out of Scope / Deferred

- **External display bring-up** (HDMI / USB-C DisplayPort hotplug and multi-pipe DCN 3.1.4): not currently targeted on this single-panel hardware baseline.
- **S3 / S0ix system sleep/wake & S4 hibernation**: not currently targeted on this hardware baseline.
- **VCN 4.0.2 B-frame hardware encode**: audited and deferred; IPPP remains default.
- **Hardware generalization beyond `gfx1103` (Radeon 780M)**: remains future community work.
