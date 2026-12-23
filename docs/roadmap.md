# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, compute, render, compiler, video, and security milestone ships with offline regression tests (ASan/UBSan and Python suites), fail-closed default-OFF opt-in gates, reversible backup/rollback scripts, and owner-approved live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Shipped Baseline — `v0.12.0` (`4c3ab7fd`, Waves 10–14E — Native Metal Closure + Native PMF & Telemetry)

`v0.12.0` is the current Waves 10–14E baseline (`origin/main` at
`4c3ab7fdd96f16b5fa08d701b2cbf39fe2d68ec4`, landed through PR `#182`–`#204`; release-prep in
`docs/RELEASE-v0.12.0.md`, pending owner merge/tag/publication). Live acceptance evidence is
recorded in the external Wave 14E Stage S2B report; nothing in this
repository authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN mutations.

### Verified 780M Live Stack (`0` GPU / Display / VCN Faults, 21/21 Checkpoints)

- **Boot / Identity (`PhxBringup 3D16E706`, `kKextBuild=36`):** `phx-build=36`,
  `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`, `phx-vcn-fw=True`, **139/256 OIDs live**
  (unchanged from `v0.11.0`; `PhxBringup` not rebuilt); minimal runtime SIP `0x803`; strict AMFI via
  `NMTrust.kext` (`E5E800F4`) + 9-CDHash `NMTrustList.kext` (`a263d17e`, 9 unique CDHashes across 11
  trust images, `debug.nmtrust_hashes=9`, `elsewhere=0`); exact 5-kext AuxKC; zero `phxdebug=1`;
  `nullarc_health_check.py --strict` **8/8 PASS**; all 7 fault counters +
  `debug.phx_vcn_gpuvm_faults` = **0**; `WindowServer` PID **204** stable; `disk0s1` `Mounted: No`.
- **Native Metal — `NVMTLDriver 6730A68A` / `0d46e050` (`libnullarc_air_nir CEFD4E77` / `c619f884`):**
  - **W14-NM2 60-frame sustained native render + windowed present** (`PR #197`, `#204`): Case A
    `60/60` native G2 draws, `0` RADV fallbacks, `present_native_ok=60/60`,
    `air_nir_graphics_hits=120`, content-addressed 256-slot shader ISA pool dedup/reuse
    (0 `mask=0x100`), `surfshare_live_end=0` (`3/3`).
  - **W14-NM2 dynamic resize `256→384→128`:** `30/30` native, `0` fallbacks, `readback_ok=6/6`,
    `present_native_ok=30/30`, `surfshare_releases=9/9`, `live_end=0`.
  - **W14-NM2 4-stage Compute → Render → CP-DMA Blit → Windowed Present E2E** (`VMIDB_SHARED`
    TAKEOVER, KV + JSON): `1/1/1/1` stages, `exact=1/1`, `air_nir_compute_hits=1`,
    `g2_native_draws=1`, `air_nir_graphics_hits=2`, `bus_takeover_commits=2`,
    `bus_takeover_fallbacks=0`, `bus_blit_t2t_ops=1`, `present_native_ok=1`,
    `surfshare_live_end=0`.
  - **Native Render G2 20 scenes / 21 checks:** `4096/4096` exact on every scene, **17/17
    `shadow-diff[g2]` `status=exact mismatched=0 max_delta=0`**, Depth32F / Depth16 / Stencil8+MRT /
    sRGB / RGBA16F / RGBA32F / R8 / RG8 / indexed U16/U32 / instanced / multi-pipeline /
    `MTLVertexDescriptor` / same-CB G2→G2 RTT; **4x MSAA honestly fail-closed to RADV (`mask=0x800`)**
    pending GFX11 tiled addrlib geometry.
  - **SurfaceShare 64-slot lifecycle & process-exit closure** (`PR #185`, `#197`, `#204`):
    `nvmtl_surf_share_release_all_for_exit()` before `NVMTL_TELEMETRY_SUMMARY tag=exit`; zero stale
    exports (`live_end == 0` in Cases A/B/C/D1 and both present-probe modes).
  - **Unified native bus `VMIDB_SHARED` TAKEOVER** (`PR #186` + `#188` CP-DMA-only row-copy hang
    fix, 0-hang verified): `metal_native_bus_takeover_probe` `blit_ops=6 sync_ops=2`,
    `bus_takeover_commits=2 fallbacks=0`, `t2t=1`; `metal_native_compute_p3_probe` `4/4` workloads
    `max_abs_err=0`.
  - **Stage 3 AIR→NIR Graphics ABI v2** (`PR #182`, `#187`): multi-buffer (`≤8`) / inline-scalar
    (`≤8`) / multi-texture (`≤32`) layout validation + Function Constants persistent ISA cache;
    exact 6 exports / 3 `/usr/lib` deps.
- **Power & Telemetry — `PhxCPPC 1.0.4 ECE7997D`, `PhxAccel 0.3 FCEA4C07`, `SMCPhxSensor 1.2.1 C2B91AF3`:**
  - **Runtime native ACPI PMF + load-gated `phx-power-tune --watch`** (`PR #193`, `#196`):
    `VPC0.DYTC` + `ALIB 0x0C`; cached `dytc_status` **3.7–9.96 ms** (vs 0.27–3.63 s live ACPI),
    **0 idle false heals** (`applies_delta=0`, `cppc_max=160`).
  - **Native macOS telemetry** (`PR #198`, `#200`, `#201`): `IOAccelerator` VRAM /
    `iogpu.wired_limit_mb=4096` / per-process `AppUsage` + `IOUserClientCreator`; `PCPG`/`PG0R`
    4-byte `flt ` exact mW parity; `TG0D`/`TG0P`/`TG0D/TG0P`; dual ThinkBook EC fans
    (`FNum=2` stable at 0 RPM, 15 read-only fan keys, 0 `wrmsr`); zero-patch **Stats.app 3.1.5** +
    Activity Monitor.
- **Release Gates:** `libphxvcnvt.dylib` `23C46695` (18 exports); `PhxVcnVideoDecoder.bundle`
  `65EF6591` (exact 5 clear default codecs, 0 DRM); `libnvmtl_translate.dylib` `0B6419BA`
  (19 exports); `tools/nullarc_offline_ci.py --jobs 1` **0 FAIL / 0 TIMEOUT / 0 SKIPPED**;
  privacy audit **0 violations**; `build_release_bundle.py` v0.12.0 profile enforces the
  `SMCPhxSensor 1.2.1` 26-key contract (11 telemetry + 15 fan).

### Prior Shipped Baseline — `v0.11.0` (`a354477c`, Wave 9A — W9-WS + W9-NATIVE + W9-GFXOFF)

`v0.11.0` was the Wave 9A baseline (`origin/main` at
`a354477c21d0f126b9c9dea84e55342c29593684`, PR `#178`–`#180`; release notes in
`docs/RELEASE-v0.11.0.md`). Live-verified highlights: `NVMTLDriver C5AD9EDF` (W9-WS shared root
backing per IOSurface plane + W9-NATIVE AIR→NIR Graphics ABI v2 bridge), `PhxBringup 3D16E706`
with 139/256 OIDs live, `debug.phx_mem_ref_host=0`, G2 render `11/11` exact `4096/4096`, and
`phx_gfxoff_soak.sh` honest no-entry (`entries_delta=0`, `edc_gfx_max_consec=4 > 2`; `PHX_GFXOFF=0`
/ `PHX_SDMA_UNHALT=0` default-OFF). The prior `v0.8.0` baseline shipped at **39/39** offline CI;
`v0.11.0` merged-main offline CI was **54 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED** with privacy
audit 0 violations.

### Prior Shipped Baseline — `v0.10.0` (`eb582242`, Wave 8 + Wave 8B + Wave 8C Final)

`v0.10.0` was the Wave 8 full-stack baseline (`origin/main` at
`eb58224271f14f4d8764cb6d6f55bd11f2620947`, PR `#171`–`#176`; release notes in
`docs/RELEASE-v0.10.0.md`). Live-verified highlights: `PhxBringup EF2AD9F4` (`134/256` OIDs),
`NVMTLDriver E97BF87A` (Wave 8B RC1/RC2/RC3 120 Hz stutter root-fix + Wave 8C per-root
surface-keep byte accounting), `debug.phx_mem_ref_host` `38,760+ → 0`, `debug.phx_mem_bytes`
`5.46 GiB → 588 MiB`, `nvmtl_vk_image_write` `21.3 % → 0.0 %`, G2 render `11/11` exact
`4096/4096`, and `libnullarc_air_nir.dylib` Phase 17 + GEMV Set-0 fix. Full record:
`docs/RELEASE-v0.10.0.md`.

### Prior Shipped Baseline — `v0.9.0` (`e0dd0ce7`, Wave 7 Final)

`v0.9.0` was the Wave 7 baseline (`origin/main` at `e0dd0ce7`, PR `#156`–`#170`, published
as the GitHub Release `v0.9.0`). Live acceptance evidence is recorded in
[`docs/RELEASE-v0.9.0-DRAFT.md`](RELEASE-v0.9.0-DRAFT.md),
[`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md), and the external
owner-approved Phase A + Phase B evidence archive.

### Prior Shipped Baseline — `v0.8.0` (`46927cb5`, Wave 6 Final)

Full release record: [`docs/RELEASE-v0.8.0.md`](RELEASE-v0.8.0.md) and
[`docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md).

---

## Wave 10–14E Historical Record (`v0.12.0`, PR `#182`–`#204`)

The Waves 10–14E lanes landed offline first and were live-verified in the Wave 14E Stage S2B
post-reboot run (2026-12-23, `NVMTLDriver 6730A68A` / `0d46e050`, `NMTrustList a263d17e`,
`SMCPhxSensor 1.2.1 C2B91AF3`, `PhxAccel 0.3 FCEA4C07`, `PhxCPPC 1.0.4 ECE7997D`, 0 faults,
21/21 checkpoints, `WindowServer` PID 204):

- **W10-NM1/NM2/NM3 (`PR #182`–`#184`):** G2 multi-pipeline/per-draw state deltas, multi-slot
  buffers + `MTLVertexDescriptor`; unified-bus TAKEOVER blit/sync closure + windowed
  `CAMetalLayer` present probe; AIR→NIR multi-buffer/scalar/multi-texture layout + Function
  Constants persistent ISA cache.
- **W11-NM1/NM2/NM3 (`PR #185`–`#187`):** SurfaceShare 64-entry cap saturation fix
  (consumer-only exports, lifecycle counters); submit-capable `VMIDB_SHARED` transport; G2 PS
  `air.arg_unused` compile fix, opt-in depth/MSAA VMID-B backing, `NVMTL_RENDER_G2_LOG=1`.
- **W12-NM1/NM2 (`PR #188`, `#189`):** `VMIDB_SHARED` TAKEOVER hang root cause — CP-DMA-only
  row-copy fix (no compute-blitz `DISPATCH_DIRECT` on the MEC) and headless present gate; G2
  depth/stencil host plane clear + `TILE_STENCIL_DISABLE` parity + MSAA fail-closed.
- **W13-NM1/NM2 + W13-PMF + W13c-PMF (`PR #191`–`#193`, `#196`):** G2 depth/stencil deep fix
  (`DB_RENDER_CONTROL` normal-render `0x60`, `PA_SC_MODE_CNTL_0=0x22`,
  `TILE_STENCIL_DISABLE=0`); windowed first-frame present attach (`NSApp` window/`NSView` layer
  tree); runtime native ACPI PMF (`VPC0.DYTC` + `ALIB 0x0C`) with load-gated
  `phx-power-tune --watch` and cached `dytc_status` (3.7–9.96 ms, 0 idle false heals).
  The experimental `#194` `NullArcStatus.app` port was reverted in `#195`.
- **W14-NM1/NM2 + W14C/D/E (`PR #197`–`#204`):** multi-frame windowed present/resize lifecycle,
  4-stage unified-bus E2E (KV + JSON), per-app opt-in gate, structured exit telemetry; native
  `Stats.app`/Activity Monitor/iStat Menus interfaces (`PhxAccel 0.3` + `SMCPhxSensor 1.2.1`);
  G2 expanded formats + Depth16 + indexed/instanced draws + same-CB RTT; fail-closed 4x MSAA
  resolve (`mask=0x800`) + `shadow-diff[g2]` span fix; host-backed IOSurface present gate +
  multiframe stride + 4-stage closure; 256-slot content-addressed shader ISA pool dedup/reuse +
  process-exit SurfaceShare `release_all_for_exit()`.
- **Historical documents:** [`docs/WAVE10-NM1-G2-MULTIPIPELINE-VDESC.md`](WAVE10-NM1-G2-MULTIPIPELINE-VDESC.md),
  [`docs/WAVE10-NM2-BUS-TAKEOVER-WINDOWED-PRESENT.md`](WAVE10-NM2-BUS-TAKEOVER-WINDOWED-PRESENT.md),
  [`docs/WAVE10-NM3-AIR-NIR-MULTIBUF-FC-CACHE.md`](WAVE10-NM3-AIR-NIR-MULTIBUF-FC-CACHE.md),
  [`docs/WAVE11-NM1-SURFSHARE-LIFECYCLE.md`](WAVE11-NM1-SURFSHARE-LIFECYCLE.md),
  [`docs/WAVE11-NM2-BUS-TAKEOVER-TRANSPORT.md`](WAVE11-NM2-BUS-TAKEOVER-TRANSPORT.md),
  [`docs/WAVE11-NM3-G2-PS-DEPTH-PROBES.md`](WAVE11-NM3-G2-PS-DEPTH-PROBES.md),
  [`docs/wave12-nm1-bus-takeover-hang-root-cause.md`](wave12-nm1-bus-takeover-hang-root-cause.md),
  [`docs/wave12-nm2-g2-depth-stencil-msaa-root-cause.md`](wave12-nm2-g2-depth-stencil-msaa-root-cause.md),
  [`docs/wave13-nm1-g2-depth-stencil-deep-root-cause.md`](wave13-nm1-g2-depth-stencil-deep-root-cause.md),
  [`docs/wave13-nm2-windowed-present-attach-fix.md`](wave13-nm2-windowed-present-attach-fix.md),
  [`docs/wave14-nm1-g2-msaa-formats-indexed-rtt.md`](wave14-nm1-g2-msaa-formats-indexed-rtt.md),
  [`docs/wave14-nm2-multiframe-present-e2e-telemetry.md`](wave14-nm2-multiframe-present-e2e-telemetry.md),
  [`docs/wave14c-fix-g2-msaa4x-resolve-hang.md`](wave14c-fix-g2-msaa4x-resolve-hang.md),
  [`docs/wave14d-fix-nm2-iosurface-present-and-multiframe.md`](wave14d-fix-nm2-iosurface-present-and-multiframe.md),
  [`docs/wave14e-fix-shader-pool-reuse-and-surfshare-exit.md`](wave14e-fix-shader-pool-reuse-and-surfshare-exit.md),
  [`docs/ITEM251-NATIVE-TELEMETRY.md`](ITEM251-NATIVE-TELEMETRY.md),
  [`docs/ITEM252-SMCPHX-FAN-RPM.md`](ITEM252-SMCPHX-FAN-RPM.md).

---

## Wave 9A Historical Record (`v0.11.0`, PR `#178`–`#180`)

The Wave 9A lanes landed offline first and were live-verified in Wave 9B Stage S2 on the
780M (`PhxBringup 3D16E706`, `NVMTLDriver C5AD9EDF`, 0 faults, `nullarc_health_check.py
--strict` 8/8 PASS):

- **W9-WS (PR `#178`, Item 226):** shared root backing per `(IOSurfaceID, plane)` across
  compatible `fbo` / `ropt` / sRGB-twin variants, `_vramOn` weak cache, `_retiredBackings`
  byte accounting in `nvmtl_surface_keep_size`, lock-scoped alias/root imports, lock-free
  `nvmtl_ss_epoch()`, kill switch `NVMTL_WS_SHARE_ROOT_BACKING=0`. Live: root sharing
  `ON (hotpath=1)`, `mem_ref_host=0`, `mem_ref_cap=0`, `mem_bytes=819–866 MiB`,
  `nvmtl_vk_image_write=0`, `nvmtl_vk_image_destroy=0`, `waitUntilScheduled` `3.0–3.4%`,
  `nvmtl_surface_make_alias` observed.
- **W9-NATIVE (PR `#179`, Item 227):** opt-in `NVMTL_RENDER_G2_AIR_NIR=1` AIR→NIR Graphics
  ABI v2 bridge with five GFX11 NGG-VS/PS invariants + fixed binding layout (fail-closed to
  RADV), canonical `shadow-diff[g2]` sink, and headless-vs-windowed `CAMetalLayer` present
  contract; see [`docs/WAVE9A-W9-NATIVE-AIR-NIR-G2.md`](WAVE9A-W9-NATIVE-AIR-NIR-G2.md).
  Live: all probe runs `11/11` / `4096/4096` exact / 0 faults, real dylib compiled/cached 4
  `.nmisa` entries; honest fail-closed notes: no `shadow-diff[g2]: status=exact` line emitted
  live (G2 capture fell back to RADV) and present probe fell back to RADV on headless
  `va=0x0 cookie=0`.
- **W9-GFXOFF (PR `#180`, Item 228):** pure SMU13 `ThrottlerStatus` classifier, 5 read-only
  OIDs (139/256, `kKextBuild=36`), bounded opt-in `--allow-transient-edc-gfx[=N]`,
  `--baseline-sec` A/B report, build-36 key reconciliation; see
  [`docs/WAVE9-GFXOFF-AB-RUNBOOK.md`](WAVE9-GFXOFF-AB-RUNBOOK.md). Live: `--check-keys` PASS,
  SDMA0 unhalt PASS, bounded 20 s + 30 s A/B soak `exit_code=0` / `abort_reason=""` /
  `hard_bit_samples=0` / 0 faults / `debug.phx_gfxoff=0` restored, but `pass=false`:
  `entries_delta=0` under active desktop load (`busy=26.5%`, `zc_flips_delta=2403`) and
  kernel `edc_gfx_max_consec=4 > 2` (temps `33.1–38.8 °C`, 0 hard bits). `PHX_GFXOFF=0` /
  `PHX_SDMA_UNHALT=0` remain default-OFF.

---

## Active Roadmap — Wave 15 (offline-first, owner-approved live only)

- **W15-NM1 — Tiled 4x MSAA research (honest boundary):** model GFX11 tiled MSAA surface geometry
  (`SW_64KB_R_X`/`S_X`/`D_X` + `SQ_RSRC_IMG_2D_MSAA` T#) in `nmplugin` before lifting the
  fail-closed `NVMTL_G2_REJECT_MSAA_UNSUPPORTED` / `mask=0x800` RADV fallback. Until then, 4x
  MSAA stays RADV-fail-closed with `4096/4096` exact and 0 faults.
- **W15-NM2 — Real-app dynamic state, blend and multi-texture G2 expansion:** broaden G2
  per-draw blend/state deltas and multi-texture/sampler layouts against real SceneKit/CoreImage
  workloads while keeping `native_optin` default-OFF and critical processes hard-guarded.
- **W15-NM3 — Same-CB multi-pass RTT hardening:** validate the opt-in
  `NVMTL_RENDER_MULTIPASS=1` path across 2-encoder command buffers and multipass shadow-diff;
  keep single-pass capture refused fail-closed by default.
- **W15-PM — Quiet-desktop GFXOFF idle A/B + PMF policy:** rerun `phx_gfxoff_soak.sh` on a true
  quiet desktop for real GFXOFF entry/idle power evidence and review the kernel
  `edc_gfx_max_consec` counter policy; keep `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` default-OFF.
- **W15-WS — Remaining v0.11 residual items:** standalone `NVMTL_WS_HOTPATH_OPT=0` vs `=1`
  `sample WindowServer` A/B plus Liquid Glass visual check with `tools/bench/p12_ws_hotpath_ab.py`;
  `post_settle_sec`/pre-warm settling for the observer-only `render_tessellation_safety_gate`
  VRAM-delta cap.
- **Cross-track hygiene:** keep every lane gated in `tools/nullarc_offline_ci.py` (strictly
  offline, `nice -n 15 --jobs 1`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and
  `.github/scripts/privacy_audit.py --diff origin/main` at 0 violations; `kKextBuild` MUST
  remain `36`; EFI/AuxKC/NMTrustList sync and release records stay owner-approved only.

---

## Wave 8 Historical Record (`v0.10.0`, PR `#171`–`#176`)

The Wave 8 full-stack lanes were landed offline first, then accepted live in Stage S2 and
Wave 8C and shipped on `main` through PR `#171`–`#176`:

- **W8-K1 / W8-K2 (PR `#171`)**: `PhxBringup` sysctl OID cap `oids[128]` → `oids[256]` (new
  kext UUID `EF2AD9F4`; `kKextBuild=36` unchanged), restoring the 7 PM STAPM/power-limit OIDs;
  SMU 13.0.4 `EDC_GFX` root-cause diagnosis in
  [`docs/WAVE8-K2-SMU13-EDC-GFX-DIAGNOSIS.md`](WAVE8-K2-SMU13-EDC-GFX-DIAGNOSIS.md) with the
  fail-closed soak gate unchanged.
- **W8-E1 (PR `#172`)**: `phx-vcn.sh` quote-WARN fix, Safari liveness rate threshold,
  `tools/bench/p12_ws_hotpath_ab.py` sample A/B harness, roadmap sync.
- **W8-N1 / W8-N2 (PR `#173`)**: unified `NVMTL_BACKEND=native` transport init, G2 IOSurface
  VMID-B shadow-diff coverage, and headless `CAMetalLayer` present closure + probe.
- **W8-C1 / W8-C1b (PR `#174`)**: Stage 3 Phase 17 post-tessellation VS lowering + GEMV
  native Set-0 PC-mask fix; unchanged exact 6-export / 3-system-lib ABI.
- **Wave 8B RC1/RC2/RC3 (PR `#175`)**: 120 Hz WindowServer stutter root-fix and
  `debug.phx_wait_timeout_last_*` attribution (KI-13).
- **Wave 8C (PR `#176`)**: surface-keep per-root byte accounting + WindowServer-scoped caps
  (KI-14 fixed live on `E97BF87A`).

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
  supported offline by `tools/bench/p12_ws_hotpath_ab.py` (W8-E1; parser fix in v0.10.0 prep).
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
