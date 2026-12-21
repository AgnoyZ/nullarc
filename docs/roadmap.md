# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, compute, render, compiler, video, and security milestone ships with offline regression tests (ASan/UBSan and Python suites), fail-closed default-OFF opt-in gates, reversible backup/rollback scripts, and owner-approved live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Shipped Baseline — `v0.10.0` (`eb582242`, Wave 8 + Wave 8B + Wave 8C Final)

`v0.10.0` is the current Wave 8 full-stack baseline (`origin/main` at
`eb58224271f14f4d8764cb6d6f55bd11f2620947`, landed through PR `#171`–`#176`; release-prep
in `docs/RELEASE-v0.10.0.md`, pending owner merge/tag/publication). Live acceptance evidence
is recorded in the external Stage S2 + Wave 8C post-reboot reports; nothing in this repository
authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN mutations.

### Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

- **Kernel & Power (`kKextBuild=36`, `PhxBringup EF2AD9F4`)**:
  - W8-K1 raised the v2 sysctl OID cap `oids[128]` → `oids[256]`; **134/256 OIDs live**,
    restoring the 7 PM power-limit/STAPM rows (`debug.phx_pm_power_limit_{mw,hold,applied,errors,rejected}`,
    `debug.phx_pm_stapm_opn_mw=54`, `debug.phx_pm_stapm_cur_mw=50`) plus the 5
    `debug.phx_wait_timeout_last_{pid,queue,seq,fence,count}` rows (KI-11 fixed live).
  - W8-K2 SMU 13.0.4 `EDC_GFX` diagnosis kept the GFXOFF soak gate fail-closed; Stage S2
    observed `debug.phx_gfxoff=0` throughout (only `SPL` toggled), GFXOFF parked safely for
    Wave 9A.
- **WindowServer 120 Hz (Wave 8B + Wave 8C)**:
  - RC1/RC2/RC3 root-fix (PR `#175`): `waitUntilScheduled` on the compositor main thread
    `37.4 % → 2.07 %` of `CGXUpdateDisplay`; `CoreDisplay::DisplayPipe::RunFullDisplayPipe`
    wait branch `98 → 0`; `IOSurfaceCopyValue` tag-bump `8 → 0`.
  - Wave 8C (PR `#176`, `NVMTLDriver E97BF87A`): per-root surface-keep byte accounting and
    WindowServer-scoped 128 / 512 MiB caps. `debug.phx_mem_ref_host` `38,760+ → 0`,
    `debug.phx_mem_bytes` `5.46 GiB → 588 MiB`, WindowServer CPU `68–83 % → 7.7–11.2 %`,
    `nvmtl_vk_image_write` `21.3 % → 0.0 %`, `newTextureWithDescriptor:iosurface:plane:`
    `20.3 % → 1.9 %`, `waitUntilScheduled` `2.2 % → 0.9 %` (KI-14 fixed live).
- **Native Metal (W8-N1 / W8-N2)**:
  - `NVMTL_BACKEND=native` live `transport_source=1 bus_created=1 failures=0` (borrowed/owned
    `'N48N'` transport init).
  - G2 render probe **11/11 exact** `4096/4096` (incl. selector-23 VMID-B IOSurface scenes);
    headless `CAMetalLayer` present closure exact `4096/4096` `state=ok` with documented
    `va=0x0` RADV present fallback (windowed native present → Wave 9A).
- **Stage 3 AIR → NIR → ACO (W8-C1 / W8-C1b)**:
  - Phase 17 post-tessellation VS lowering (direct + argument-table layouts) and `tg 32x2x1`
    GEMV native Set-0 PC-mask fix (native AIR/ISA hit, 552 B ISA, 4/4 workloads bit-exact);
    live-dylib direct compile 25/25 (`s_endpgm 0xBFB00000`).
  - `libnullarc_air_nir.dylib` `CD31CFEF`, exact **6 exports / 3 `/usr/lib` deps**
    (Graphics ABI v2).
- **VCN 4.0.2 Media & Release Gates**:
  - `libphxvcnvt.dylib` `23C46695` (18 exports), `PhxVcnVideoDecoder.bundle` `65EF6591`
    (exact 5 clear default codecs), `phx-vcn.sh` PR `#172` `/usr/sbin/ioreg` + quote-strip
    (post-reboot unquoted `backing=uma-wb-chunk`, 0 false quote-WARNs).
  - SIP `0x803` with strict AMFI (`NMTrust` + `NMTrustList`, **9** unique CDHashes across 11
    images, `debug.nmtrust_hashes=9`, `elsewhere=0`); `tools/nullarc_health_check.py --strict`
    **8/8 PASS**; compat matrix effective **PASS=11 / FAIL=0 / SKIPPED=9**; all 7 fault
    counters + `debug.phx_vcn_gpuvm_faults` = `0` (the prior `v0.8.0` baseline shipped at
    **39/39** offline CI).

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

## Active Roadmap — `v0.11.0 / Wave 9A` Three-Track Plan

All Wave 9A work remains strictly **offline-first** (ASan/UBSan + Python suites + privacy
audit, `nice -n 15`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) with default-OFF opt-in flags and
fail-closed gates before any owner-approved 780M live acceptance run. `kKextBuild` MUST
remain `36`; never bump it for an isolated change.

### Track W9-WS — WindowServer 120 Hz residual & P12-1 A/B closure
- **P12-1 standalone env A/B:** capture owner-approved `NVMTL_WS_HOTPATH_OPT=0` vs `=1`
  `sample WindowServer` dumps plus the Liquid Glass visual check; evaluate with the fixed
  read-only `tools/bench/p12_ws_hotpath_ab.py` (`:` tree-art prefix + `Total number in stack`
  terminator regression-tested in the v0.10.0 release-prep PR).
- **Descriptor-variant root sharing / `_retiredBackings`:** implemented (Wave 9A, default ON). One root backing
  (Host Bo import + selector-23 export + `nvk_image`) is shared per `(IOSurfaceID, plane)` across compatible
  `fbo` / `ropt` / sRGB-twin pixel-format variants; incompatible dimensions/pitch/format/element size or
  ShaderWrite on a non-storage root falls back to a dedicated root. `_retiredBackings` bytes are now included in
  `nvmtl_surface_keep_size` (in-place upgrades can no longer undercount wired memory), and the
  `NVMTL_WS_SHARE_ROOT_BACKING=0` kill switch (or `NVMTL_WS_HOTPATH_OPT=0`) restores per-variant roots for
  isolation. `_vramOn` roots are weakly cached/shared (still never pinned by the keep table), and alias creation
  runs outside the device monitor with a lock-free `nvmtl_ss_epoch()` / cached grant-generation probe.
- **Observer settling:** add a `post_settle_sec`/pre-warm segment so observer-only rows such as
  `render_tessellation_safety_gate` do not trip their VRAM-delta cap on prior-case settling.

### Track W9-NATIVE — Native Metal present & G2 shadow-diff closure
- **AIR→NIR Graphics ABI v2 → Native Render G2 bridge (offline landed):** opt-in `NVMTL_RENDER_G2_AIR_NIR=1`
  routes G2 VS/PS through the Stage 3 dylib, fail-closed to RADV, enforcing the five GFX11 NGG-VS/PS invariants
  and fixed USER_DATA binding layout; see [`docs/WAVE9A-W9-NATIVE-AIR-NIR-G2.md`](WAVE9A-W9-NATIVE-AIR-NIR-G2.md).
- **Windowed drawable present:** close the native `objc.present` path with a live windowed
  WindowServer drawable (headless `CAMetalLayer` `va=0x0` falls back to RADV; forced unified
  bus fail-closes `reason 6 / INVALID_ARG`). Offline headless-vs-windowed contract + probe checks landed;
  live windowed acceptance remains.
- **G2 shadow-diff telemetry:** wire a probe log sink (or sysctl counter) so
  `NVMTL_RENDER_SHADOW_DIFF=1` emits an explicit `shadow-diff[g2]: status=exact N/N` line. Offline release-log
  filter + default stderr sink + plugin stderr mirror landed; live probe capture remains.
- **OID naming reconciliation:** document/align SDMA observability (`phx-sdma0-halted` ioreg
  plus `debug.phx_gfxoff` / `debug.phx_gfxoff_entries`; `debug.phx_sdma6_*` do not exist on
  build 36).

### Track W9-GFXOFF — SMU13 `EDC_GFX` / P12-3 GFXOFF soak closure
- **W8-K2 follow-through:** root-cause PMFW `EDC_GFX` (`ThrottlerStatus` bit 12, `4096`)
  assertion on this 780M and determine with owner-approved PMFW/SDMA6 evidence whether the
  asserted bit is benign for GFXOFF entry/exit. Keep `phx_gfxoff_soak.sh` fail-closed and
  `debug.phx_gfxoff=0` (safely parked) until that proof exists; no live soak acceptance is
  claimed.

### Cross-Track Hygiene
- Keep every Wave 9A lane gated in `tools/nullarc_offline_ci.py` (strictly offline,
  `nice -n 15 --jobs 2`, 0 FAIL / 0 TIMEOUT / 0 SKIPPED) and
  `.github/scripts/privacy_audit.py --diff origin/main` at 0 violations.
- W8-E2 EFI/AuxKC/NVTrustList sync and release records stay owner-approved only.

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
