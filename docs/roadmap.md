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

All work remains strictly **offline-first** (ASan/UBSan + Python suites + privacy audit) with default-OFF opt-in flags before any owner-approved 780M live acceptance run.

### Track A — Native Compute & Render Live Closure
- **P10-1 — Compute P3 Live Dispatch & Private/UAV**: Promote Compute P3 quant GEMV, storage-texture UAVs, and `MTLStorageModePrivate` workloads from compiled-only staging to full live 780M bit-exact execution under opt-in native compute.
- **P10-2 — Native Blit / ICB / Query Live Opt-In**: Wire opt-in live 780M execution paths for CP-DMA blit/copy/mipmap, Indirect Command Buffer replay, and occlusion/timestamp query resolution with zero-regression RADV fallback.
- **P10-3a — IOSurface VMID-B Import & Live G1/G2 Shadow-Diff**: Complete VMID-B IOSurface backing import and enable live 780M G1/G2 Shadow-Diff pixel verification (`NVMTL_RENDER_SHADOW_DIFF=1`) against the RADV reference output.
- **P10-3b — G1/G2 780M Live Parity**: Close pixel-exact live 780M acceptance for Native Render G1 (2D compositor) and G2 (3D VBO/IBO, D32F depth, 2-MRT) under explicit opt-in flags.

### Track B — Stage 3 AIR → NIR → ACO Promotion
- **P11-1 — Phase 15 Loader Unblocking (FC / ArgBuf / 3D-Cube) & Live API Wiring**:
  - Unblock `nvmtl_air_nir_loader.c` pre-dlopen guards behind explicit Phase 15 opt-ins (`NVMTL_AIR_COMPILER_PHASE15=1`, or granular `NVMTL_AIR_COMPILER_FC=1`, `NVMTL_AIR_COMPILER_ARGBUF=1`, `NVMTL_AIR_COMPILER_TEX3D=1`) while keeping default behavior strictly unchanged and preserving the exact **6-export / 3-`/usr/lib`-dep** dylib ABI.
  - Marshal real Metal `MTLFunctionConstantValues` across the versioned extended options ABI into `libnullarc_air_nir.dylib` with transparent fail-closed fallback to `nvmtl_translate_with_fc_cached` (translator SPIR-V) on unsupported types or compile errors.
  - Validate end-to-end compute & graphics round-trip compilation for Function Constants, Argument Buffers / Bindless, and `texture3d` / `texturecube` shaders in Release + Debug Mesa parity.
- **P11-2 — Phase 16 Graphics PS/VS Live Parity & Pipeline Cache / Warm-Start**:
  - Expand Graphics ABI v2 VS/PS coverage and live 780M parity, and connect compiled AIR→NIR→ACO GFX11 ISA into the persistent atomic ISA disk cache (`nvmtl_native_isa_cache`) for fast warm-start pipeline creation.

### Track C — Desktop UX & VCN Media
- **P12-1 — WindowServer 120 Hz `NVMTLDriver` CPU Hot-Path Optimization**: Profile and trim per-frame CPU overhead in `NVMTLDriver` compositor/WindowServer submission paths to sustain smooth 120 Hz desktop responsiveness under load.
- **P12-2 — VCN VP9 `-12906` Root-Cause Fix & Real-World 4K AV1/VP9 Fixture Suite**: Diagnose and resolve the macOS x86_64 VideoToolbox broker `-12906` (`kVTCouldNotFindVideoDecoderErr`) boundary for VP9 and add conformant real-world 4K AV1 8/10-bit & VP9 test fixtures.
- **P12-3 — VCN Dynamic GPUVM Opt-In Live Validation & Perf Benchmarks**: Complete live 780M stress/soak validation and throughput/memory-footprint benchmarks for `debug.phx_vcn_gpuvm=1` across concurrent 4K decode/encode sessions.

### Track D — Release Hygiene & CI
- **Roadmap & Documentation Sync**: Keep `docs/roadmap.md`, release notes, and live acceptance records synchronized with the verified `main` baseline.
- **Offline CI Expansion**: Keep every Wave 7 track gated in `tools/nullarc_offline_ci.py` (strictly offline, `nice -n 15`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and `.github/scripts/privacy_audit.py` (0 violations).
- **Live Acceptance Automation**: Expand deterministic post-merge staging, health-check, and benchmark-dashboard automation for repeatable 780M acceptance runs.

---

## Explicitly Out of Scope / Deferred

- **External display bring-up** (HDMI / USB-C DisplayPort hotplug and multi-pipe DCN 3.1.4): not currently targeted on this single-panel hardware baseline.
- **S3 / S0ix system sleep/wake & S4 hibernation**: not currently targeted on this hardware baseline.
- **VCN 4.0.2 B-frame hardware encode**: audited and deferred; IPPP remains default.
- **Hardware generalization beyond `gfx1103` (Radeon 780M)**: remains future community work.
