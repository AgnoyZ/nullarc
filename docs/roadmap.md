# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, compute, render, compiler, video, and security milestone ships with offline regression tests (ASan/UBSan and Python suites), fail-closed default-OFF opt-in gates, reversible backup/rollback scripts, and owner-approved live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Shipped Baseline — `v0.8.0` (`46927cb5`, Wave 6 Final)

Full release record: [`docs/RELEASE-v0.8.0.md`](RELEASE-v0.8.0.md) and [`docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md).

### Verified 780M Live Stack (`0` GPU / Display / VCN Faults)
- **Kernel & Hardware Telemetry (`kKextBuild=36`)**:
  - `PhxBringup.kext` v2 + `PhxAccel.kext` running **zero-`phxdebug=1`** in-kernel boot (`phx-build=36`, `phx-boot-state=2`, `phx-startup=31`), 4 GiB UMA VRAM heap, DCN 3.1.4 async zero-copy display + BAR0 double-buffered HW cursor + Gamma-2.2 logarithmic backlight (`debug.phxfb_bl_gamma=1`), opt-in idle GFXOFF, and direct `'N48N'` kernel transport (ABI 1.12).
  - `SMCPhxSensor.kext` publishing **11/11** native AppleSMC power/thermal keys alongside `PhxCPPC.kext`.
- **Security & Trust**:
  - **SIP `0x803`** with strict AMFI enforced via `NMTrust.kext` + AuxKC `NMTrustList.kext` (**9** unique CDHashes across 11 trust images, all existing AuxKC kexts preserved, zero `AMFIPass` / `amfi_get_out_of_my_way`).
- **Metal Runtime & Native Execution Foundation**:
  - `NVMTLDriver.bundle` with RADV Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, scoped `NVMTL_ALLOW_NN`), live-verified Metal ray tracing (512/512 hits, 0 errors), tessellation synthesis (SceneKit 4x MSAA PBR + shadow 45.2 fps / 226 frames), and persistent shader caches.
  - Complete standalone, default-OFF **Native Metal** subsystem (`NVMTL_BACKEND=native` unified opt-in bus): Compute P0–P3 (zero-copy shared BOs, depth-16 async ring, MEC 64-bit indirect dispatch, dynamic LDS, storage UAVs), Native Blit/Copy/Mipmap, Render G0/G0.5/G1/G2 + multi-pass + Present IOSurface + MSAA/resolve, Argument Buffers (Tier 1/2), Function Constants, ICB/Queries, `MTLHeap`/Scratch/Timeline Sync, and persistent GFX11 ISA disk cache.
- **Stage 3 AIR → NIR → ACO Direct Compiler (`libnullarc_air_nir.dylib`)**:
  - Exact **6** exported symbols (Compute ABI v1 + Graphics ABI v2), exact **3** `/usr/lib` dependencies (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), `MAX_LABELS=8192`, Release/Debug parity.
  - Phase 14 offline coverage: **896/900 (99.6%)** pure-buffer compute, **711/744 (95.6%)** bounded texture window, **91/113 (80.5%)** graphics VS/PS, with 0 crashes; live 780M bit-exact 2D texture & compute P0–P3 execution.
- **VCN 4.0.2 VideoToolbox Media**:
  - `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle` cold-start CoreMedia plug-in (5 clear codecs: `avc1`, `avc3`, `hvc1`, `hev1`, `av01`; 0 DRM/FairPlay fourccs).
  - Live-verified 1080p & 4K H.264 / HEVC 8-bit / HEVC Main10 (P010) encode+decode, 1080p AV1 8/10-bit decode (including PR `#154` synthetic AV1 10-bit timeout fix), and opt-in dynamic GPUVM (`debug.phx_vcn_gpuvm=1`).
- **CI & Health Gates**:
  - Unified offline CI runner (`tools/nullarc_offline_ci.py`): **39/39 PASS** (0 FAIL, 0 TIMEOUT, 0 SKIPPED); live `nullarc_health_check.py --strict`: **8/8 PASS**; all 7 kernel/VCN fault counters `0 → 0`.

---

## Active Roadmap — `v0.9.0 / Wave 7` Dual-Track Plan

All work remains strictly **offline-first** (ASan/UBSan + Python suites + privacy audit) with default-OFF opt-in flags before any owner-approved 780M live acceptance run. **Wave 7A+7B is landed offline on `main` (PR `#156`–`#162`: P10-1, P10-3a, P11-1, P12-1, P12-2, P12-3, P13-D) and is awaiting Wave 7 live acceptance** via [`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md); **Wave 7C** closes the remaining lanes (P10-2, P10-3b, P11-2, P12-2b, P13-E) and the `v0.9.0` release gates.

### Landed Offline on `main` (`PR #156`–`#162`, Awaiting Wave 7 Live Acceptance)
- **P10-1 — Compute P3 Live Dispatch & Private/UAV (PR `#157`)**: wires quant GEMV, storage-texture UAVs, and `MTLStorageModePrivate` workloads into the opt-in native compute path (`NVMTL_COMPUTE_BACKEND=native`, `NVMTL_COMPUTE_P3=1`, Wave32 interlock) with 4-workload `metal_native_compute_p3_probe` live path; offline ASan/UBSan + probe tests pass.
- **P10-3a — IOSurface VMID-B Import & Live G1/G2 Shadow-Diff (PR `#158`)**: real IOSurface VMID-B selector-23 import, G1/G2 runtime wiring, and opt-in `NVMTL_RENDER_SHADOW_DIFF=1` shadow pixel diff; offline suite passes.
- **P11-1 — Stage 3 Phase 15 Opt-In Loader Unblocking (PR `#161`)**: unblocks FC / ArgBuf / 3D-Cube loader guards behind `NVMTL_AIR_COMPILER_PHASE15=1` (granular `NVMTL_AIR_COMPILER_FC=1`, `NVMTL_AIR_COMPILER_ARGBUF=1`, `NVMTL_AIR_COMPILER_TEX3D=1`) with Metal `MTLFunctionConstantValues` marshaling and unchanged exact 6-export / 3-`/usr/lib`-dep dylib ABI.
- **P12-1 — WindowServer 120 Hz `NVMTLDriver` CPU Hot-Path (PR `#156`)**: bounded hot-path caches, state elision, and pools with `NVMTL_WS_HOTPATH_OPT` kill-switch; offline suite passes.
- **P12-2 — VCN IOSurface Zero-Copy Direct Decode & 4K AV1 Fixtures (PR `#159`)**: `PHX_VCN_ZEROCOPY_OUT`-controlled zero-copy output, fail-closed eligibility checks, and conformant 4K AV1 8/10-bit fixtures; offline ASan/UBSan suite passes.
- **P12-3 — SDMA6 Recovery & `CPPC_EPP=160` Soak Compatibility (PR `#160`)**: SDMA6 full stop/resume/recovery and `phx_gfxoff_soak.sh` golden `CPPC_EPP=160`/`128` support with `< 96` fail-closed; offline suites pass.
- **P13-D — Translator B-29/B-36 Offline Fixes & `compute_metal_e2e` Probe (PR `#162`)**: mixed-storage pointer merge + vertex-amplification ABI/JSON updates (19 translator exports) and compat-matrix `compute_metal_e2e` offline probe.

### Track A — Native Compute & Render Live Closure
- **P10-2 (Wave 7C, active)** — Native Blit / ICB / Query live opt-in and unified `NVMTL_BACKEND=native` bus smoke with zero-regression RADV fallback.
- **P10-3b (Wave 7C, active)** — G1/G2 780M live pixel-exact parity closure under explicit opt-in flags (linear IOSurface VMID-B + shadow diff).

### Track B — Stage 3 AIR → NIR → ACO Promotion
- **P11-2 (Wave 7C, active)** — Phase 16 Graphics PS/VS live parity and persistent GFX11 ISA disk cache (`nvmtl_native_isa_cache`) warm-start wiring, building on landed P11-1 (`NVMTL_AIR_COMPILER_PHASE15=1`).

### Track C — Desktop UX & VCN Media
- **P12-2b (Wave 7C, active)** — `debug.phx_vcn_gpuvm=1` live 4K AV1/VP9 decode validation, VP9 `-12906` broker boundary documentation, and `WebKit.GPU` pool-bytes verification.

### Track D — Release Hygiene & CI
- **P13-E (Wave 7C, this lane)** — Wave 7 staging/acceptance automation (`tools/release/verify_wave7_staging.py`, `docs/WAVE7-ACCEPTANCE-RUNBOOK.md`), `v0.9.0` release bundle gates (`tools/build_release_bundle.py`), `docs/RELEASE-v0.9.0-DRAFT.md`, and documentation sync (`BUGS.md` B-35, `KNOWN_ISSUES.md` KI-05, this roadmap).
- **Offline CI Expansion**: Keep every Wave 7 track gated in `tools/nullarc_offline_ci.py` (strictly offline, `nice -n 15`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and `.github/scripts/privacy_audit.py` (0 violations).
- **Live Acceptance Automation**: Wave 7 runbook separates Phase A (user-land-only atomic swap, no reboot) from Phase B (`PhxBringup.kext` build 36 + AuxKC + controlled reboot); live acceptance remains owner-approved and is not claimed until observed.

---

## Explicitly Out of Scope / Deferred

- **External display bring-up** (HDMI / USB-C DisplayPort hotplug and multi-pipe DCN 3.1.4): not currently targeted on this single-panel hardware baseline.
- **S3 / S0ix system sleep/wake & S4 hibernation**: not currently targeted on this hardware baseline.
- **VCN 4.0.2 B-frame hardware encode**: audited and deferred; IPPP remains default.
- **Hardware generalization beyond `gfx1103` (Radeon 780M)**: remains future community work.
