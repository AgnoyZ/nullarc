# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, compute, render, compiler, video, and security milestone ships with offline regression tests (ASan/UBSan and Python suites), fail-closed default-OFF opt-in gates, reversible backup/rollback scripts, and owner-approved live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Shipped Baseline — `v0.11.0` (`a354477c`, Wave 9A — W9-WS + W9-NATIVE + W9-GFXOFF)

`v0.11.0` is the current Wave 9A baseline (`origin/main` at
`a354477c21d0f126b9c9dea84e55342c29593684`, landed through PR `#178`–`#180`; release-prep
in `docs/RELEASE-v0.11.0.md`, pending owner merge/tag/publication). Live acceptance evidence
is recorded in the external Wave 9B Stage S2 report; nothing in this repository authorizes
live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN mutations.

### Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

- **Kernel & Power (`kKextBuild=36`, `PhxBringup 3D16E706`)**:
  - Stage S2 Gate 1: `phx-build=36`, `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`,
    `phx-vcn-fw=True`, **139/256 OIDs live** (7 PM rows + 5 new SMU13 throttler diagnostics
    + 5 `debug.phx_wait_timeout_last_*` rows + `debug.phx_vcn_gpuvm=1`).
  - W9-GFXOFF (PR `#180`): 5 read-only SMU13 `ThrottlerStatus` OIDs + pure classifier,
    bounded opt-in `--allow-transient-edc-gfx[=N]`, `--baseline-sec` A/B report, build-36 key
    reconciliation (`debug.phx_gfxoff_sdma_*` + ioreg `phx-sdma0-halted`; no
    `debug.phx_sdma6_*`). Gate 4 completed safely (`exit_code=0`, `abort_reason=""`,
    `hard_bit_samples=0`, 0 faults, `WindowServer` PID 204 stable, `debug.phx_gfxoff=0`
    restored) but `pass=false`: active desktop load (`busy=26.5%`, `zc_flips_delta=2403`)
    prevented `500 ms` idle GFXOFF entry (`entries_delta=0`) and kernel
    `edc_gfx_max_consec=4 > 2` (temps `33.1–38.8 °C`, 0 hard bits); `PHX_GFXOFF=0` /
    `PHX_SDMA_UNHALT=0` remain default-OFF.
- **WindowServer W9-WS (PR `#178`, `NVMTLDriver C5AD9EDF`)**:
  - Shared root backing per `(IOSurfaceID, plane)` across compatible `fbo` / `ropt` /
    sRGB-twin variants, `_vramOn` weak cache, `_retiredBackings` byte accounting, lock-scoped
    alias/root imports, lock-free `nvmtl_ss_epoch()`, kill switch
    `NVMTL_WS_SHARE_ROOT_BACKING=0`.
  - Stage S2 Gate 2: `surface root sharing: ON (hotpath=1)`, `debug.phx_mem_ref_host=0` and
    `debug.phx_mem_ref_cap=0` across 15/15 samples, `debug.phx_mem_bytes=819–866 MiB`
    (post-check `820.7 MiB`), `nvmtl_vk_image_write=0`, `nvmtl_vk_image_destroy=0`,
    `waitUntilScheduled` `3.0–3.4%` of `CGXUpdateDisplay`, live `nvmtl_surface_make_alias`
    observed. Active desktop churn (~35% WindowServer CPU) is normal active compositing,
    bounded at ~821 MiB.
- **Native Metal W9-NATIVE (PR `#179`)**:
  - Opt-in `NVMTL_RENDER_G2_AIR_NIR=1` Graphics ABI v2 bridge (5 GFX11 NGG-VS/PS invariants +
    fixed binding layout, fail-closed to RADV), structured `shadow-diff[g2]` sink, and pure
    headless-vs-windowed `CAMetalLayer` present contract (`present_headless_rejects`).
  - Stage S2 Gate 3: all live probe runs passed `11/11` / `4096/4096` exact / 0 faults; live
    `libnullarc_air_nir.dylib` (`CD31CFEF`, Graphics ABI v2) compiled and cached 4 real
    `.nmisa` entries. Honest runtime notes: `metal_native_render_g2_probe` fell back
    fail-closed to RADV (no `shadow-diff[g2]: status=exact` line emitted yet) and
    `metal_native_present_probe` fell back cleanly to RADV with headless drawable
    `va=0x0 cookie=0`.
- **Security, VCN & Release Gates**:
  - SIP `0x803` with strict AMFI (`NMTrust` + `NMTrustList`, **9** unique CDHashes across 11
    images, regenerated for `C5AD9EDF`, `debug.nmtrust_hashes=9`, `elsewhere=0`), exact 5-kext
    AuxKC, zero `phxdebug=1`; `tools/nullarc_health_check.py --strict` **8/8 PASS**; all 7
    fault counters + `debug.phx_vcn_gpuvm_faults` = `0`.
  - Merged `main` `a354477c` offline CI **54 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED**; privacy
    audit **0 violations** (1853 tracked files). `libnullarc_air_nir.dylib` unchanged
    (exact 6 exports / 3 `/usr/lib` deps, Graphics ABI v2); `libphxvcnvt.dylib` `23C46695`
    (18 exports); `PhxVcnVideoDecoder.bundle` `65EF6591` (exact 5 clear default codecs);
    `phx-vcn.sh` PR `#172` quote fix (the prior `v0.8.0` baseline shipped at **39/39**
    offline CI).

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

### Active Roadmap — Wave 10 (offline-first, owner-approved live only)

- **W10-WS:** capture the standalone P12-1 `NVMTL_WS_HOTPATH_OPT=0` vs `=1` `sample
  WindowServer` A/B plus Liquid Glass visual check with the fixed
  `tools/bench/p12_ws_hotpath_ab.py`; add `post_settle_sec`/pre-warm settling for the
  observer-only `render_tessellation_safety_gate` VRAM-delta cap.
- **W10-NATIVE:** live windowed WindowServer drawable native present; diagnostic logging for
  the exact `g2_runtime` refusal mask bit so the live `shadow-diff[g2]: status=exact N/N`
  line can be captured.
- **W10-GFXOFF:** quiet-desktop GFXOFF entry/idle-power A/B and policy review of the kernel
  `edc_gfx_max_consec` counter; keep the soak gate fail-closed and `PHX_GFXOFF=0` /
  `PHX_SDMA_UNHALT=0` default-OFF until owner-approved PMFW evidence exists.
- **Cross-track hygiene:** keep every lane gated in `tools/nullarc_offline_ci.py` (strictly
  offline, `nice -n 15 --jobs 2`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and
  `.github/scripts/privacy_audit.py --diff origin/main` at 0 violations; `kKextBuild` MUST
  remain `36`; W8-E2 EFI/AuxKC/NMTrustList sync and release records stay owner-approved only.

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
