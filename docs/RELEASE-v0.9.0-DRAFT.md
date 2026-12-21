# NullArc v0.9.0 Release Notes (DRAFT)

> **Status update:** `v0.9.0` has since shipped as the current Wave 7 baseline (`origin/main`
> `e0dd0ce7`, PR `#156`–`#170`) and was published as the GitHub Release `v0.9.0`; this DRAFT is
> retained as the historical Wave 7 evidence record. The original draft status note follows.
>
> **Status: DRAFT — Wave 7 Stage S3 live acceptance backfilled from owner-approved 2026-12-21 Phase A + Phase B runs.**
>
> This draft is based on `origin/main` at `8885a710899f6e9ba0c55b70d5151eeb7365b32a` (PR #169
> `verify_wave7_staging.py` full-mode kext/NMTrustList trust-coverage fix) plus the unmerged follow-up
> PR `AgnoyZ/release-v0.9.0-phx-vcn-ioreg-and-notes` (`tools/launchd/phx-vcn.sh` `/usr/sbin/ioreg`
> fix, live zero-reboot script hot-update, release-notes/KNOWN_ISSUES backfill, and real `v0.9.0`
> archive pre-flight).
> **No git tag has been created and no GitHub Release has been published.** Final `v0.9.0` tagging,
> PR merge, and publication remain **pending** explicit owner sign-off (see
> [`WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md)). Nothing in this document authorizes
> live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN mutations.
>
> All live-observed values below were recorded from the actual owner-approved Radeon 780M (`gfx1103`,
> macOS Tahoe 26.7.2) Phase A + Phase B runs; none were inferred from offline tests or **never fabricated**.
> Offline gates and synthetic fixtures never authorize a hardware acceptance claim.
>
> **One live gate remains PENDING:** P12-3 live SDMA6/GFXOFF soak (`phx_gfxoff_soak.sh --live`) was
> **not** accepted live — the harness failed closed before arming GFXOFF because SMU13
> `ThrottlerStatus` bit 12 (`EDC_GFX`, `4096`) asserted after SDMA0 unhalt. See §6.1.

---

## 1. Wave 7A+7B Landed Offline Milestones (`PR #156`–`PR #162`)

### 1.1 Desktop UX & WindowServer 120 Hz Hot-Path (P12-1, PR `#156`)

- `NVMTLDriver.bundle` adds bounded WindowServer hot-path caches (IOSurface fast-key cache,
  normalized sampler fast-key cache), render-encoder state redundancy elision, and descriptor pools.
- Strictly opt-in/default-ON with an explicit kill-switch: `NVMTL_WS_HOTPATH_OPT=0` (or `off`/`false`/`no`)
  disables every hot-path optimization; default is ON.
- Offline suite: `tests/test_ws_hotpath.c` (ASan/UBSan) plus `nmplugin-ws-hotpath` in the unified
  offline CI catalog.
- **Live acceptance evidence:** **PARTIAL / PENDING** — the Phase B compat matrix ran
  `render_windowserver_120hz_soak` to **PASS** (5.0 s) with `WindowServer` PID `204` unchanged,
  0 fault-counter deltas, and no `SIGBUS`/`hang_diag` events across the Phase A + Phase B unified log
  scans. The standalone Runbook A4 `sample` A/B and Liquid Glass visual check were not separately
  captured in the Phase A/B evidence archive and remain **PENDING**.

### 1.2 Compute P3 Live Dispatch, Private/UAV Routing & Probe Workloads (P10-1, PR `#157`)

- Wires Compute P3 quant GEMV, storage-texture UAVs, and `MTLStorageModePrivate` workloads into the
  opt-in native compute dispatch path (`NVMTL_COMPUTE_BACKEND=native`, `NVMTL_COMPUTE_P3=1`,
  `NVMTL_COMPUTE_WAVE_SIZE=32` + Wave32 `RADV_PERFTEST`).
- `tools/metal_native_compute_p3_probe.m` covers 4 workloads: `p3_rmsnorm_softmax`,
  `p3_quant_matmul_gemv`, `p3_moe_indirect_stage`, `p3_uav_image_filter`.
- `NVMTL_NO_NATIVE_COMPUTE=1` remains the kill-switch; default RADV path unchanged.
- **Live acceptance evidence:** **PASS** — control RADV `metal_native_compute_p3_probe --live
  --workload all`: `workloads=4 passed=4 failed=0`, every `max_abs_err=0.000000e+00` (rmsnorm 17.717 ms,
  quant GEMV 7.405 ms, MoE indirect 2.520 ms, UAV image filter 8.198 ms; summary 857.614 ms).
  Opt-in `NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1` + Wave32: `workloads=4 passed=4 failed=0`,
  all bit-exact `max_abs_err=0` (rmsnorm 17.951 ms, GEMV 8.267 ms, MoE 2.158 ms, UAV 12.480 ms;
  summary 460.617 ms), zero fault deltas. Honest note: `quant_matmul_gemv` (tg 32x2x1) logged
  `native Set-0 ISA compile/extract REFUSED -- radv fallback` inside the native run; result remained
  bit-exact. Evidence: `/Users/Shared/nullarc-wave7-phasea-repair-20261221/live-evidence/`.

### 1.3 IOSurface VMID-B Selector-23 Import & G1/G2 Shadow Diff (P10-3a, PR `#158`)

- Real IOSurface VMID-B import via selector 23 (`nvmtl_native_iosurface_vmidb.{h,c}`), G1/G2 runtime
  wiring, and live G1/G2 shadow pixel diff (`NVMTL_RENDER_SHADOW_DIFF=1`,
  `NVMTL_RENDER_SHADOW_DIFF_TOL`, bounded `NVMTL_RENDER_SHADOW_DIFF_MAX_LOGS`).
- Probes updated: `tools/metal_native_render_g1_probe.m`, `tools/metal_native_render_g2_probe.m`.
- Offline suite: `tests/test_native_iosurface_vmidb_shadowdiff.c` (ASan/UBSan).
- **Live acceptance evidence:** **PASS** — `metal_native_render_g2_probe --live` native opt-in
  (`NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe NVMTL_RENDER_G2=1
  NVMTL_AIR_GRAPHICS_COMPILER=nir`): `passed=9 failed=0` (9 checks / 8 scenes; includes `textured_quad`,
  `msaa4x_resolve`, `multipass_two_pass`, `failclosed_d16_depth`, each `pixels=4096 exact=4096/4096`),
  427.476 ms; control RADV `passed=9 failed=0`, 608.590 ms. Shadow diff (`NVMTL_RENDER_SHADOW_DIFF=1
  NVMTL_RENDER_SHADOW_DIFF_TOL=1`) was exercised live via the G1 compositor probe:
  `mode=live status=PASS`, `shadow-diff[g1]: status=exact roi=0,0+64x64 pixels=4096 exact=4096
  within_tol=4096 mismatched=0 tol=1 max_delta=0 ch_delta=0,0,0,0`. G2 offscreen scenes produced no
  `shadow-diff[g2]` session log (requires non-zero color0 original VA); present closure caveat in §6.
  Evidence: `/Users/Shared/nullarc-wave7-phasea-repair-20261221/live-evidence/`.

### 1.4 VCN IOSurface Zero-Copy Direct Decode Output & 4K AV1 Fixtures (P12-2, PR `#159`)

- VCN 4.0.2 zero-copy direct decode output into IOSurface-backed `CVPixelBuffer`s with strict
  fail-closed eligibility checks (pitch/format/linearity/coherency/bounds), categorized fallback
  telemetry, and the `PHX_VCN_ZEROCOPY_OUT` kill-switch (`0` forces the copy path).
- Conformant 4K AV1 8-bit/10-bit fixture generator (`tools/vcn/gen_av1_4k_fixtures.py`) and fixture
  suite (`tests/fixtures/av1/av1_4k_{8,10}bit_3840x2160.ivf`).
- Offline suite: `tests/test_vcn_iosurface_zerocopy.mm` (ASan/UBSan).
- **Live acceptance evidence:** **PASS** — 4K (3840×2160, 15 frames) H.264 8-bit, HEVC 8-bit and
  HEVC Main10 `vcn_media_probe --live --expect-pool-mib 128` passed (`live OK (0 failures)`) for both
  `PHX_VCN_ZEROCOPY_OUT=0` and `=1`, with **bit-identical** decoded frame hashes:
  `h264_8bit 0000000077ce47b1`, `hevc_8bit 00000000613d70e9`, `hevc_main10 00000000233bb23b`
  (meanY 125.3 / 125.5 / 501.4; formats `420v`/`420v`/`x420`), `errors 0→0`, `resets 0→0`,
  `gpuvm_bos=0`, `gpuvm_bytes=0`, `gpuvm_faults=0`, `ctx_active=0`, arena pool `134217728`
  (`uma-wb-chunk`). Re-verified in Phase B at both `debug.phx_vcn_gpuvm=0` and `=1` (same hashes).
  VP9 remains the documented macOS x86_64 broker `-12906` boundary (not claimed live hardware).
  Evidence: `vcn-4k-zc1-gpuvm{0,1}.log` under
  `/Users/Shared/nullarc-wave7-phaseb-evidence-20261221/`.

### 1.5 SDMA6 Full Stop/Resume/Recovery & `CPPC_EPP=160` Soak Compatibility (P12-3, PR `#160`)

- `PhxBringup` v2 SDMA6 full stop/resume/recovery state machine (`kKextBuild=36` unchanged).
- `tools/power/phx_gfxoff_soak.sh` now accepts the golden `CPPC_EPP=160` baseline alongside `128`,
  while still refusing unsafe values `< 96` (including `64`) fail-closed.
- Offline suites: `tests/test_sdma6_recovery.cpp`, `tests/test_gfxoff_soak_compat.py`.
- **Live acceptance evidence:** **PENDING / NOT ACCEPTED LIVE** — offline suites PASS
  (`tests/test_gfxoff_soak_compat.py` 6 tests, `build/core/test_sdma6_recovery` pass), but
  `phx_gfxoff_soak.sh --live` did not arm GFXOFF on the 780M: the booted baseline fails closed with
  SDMA0 halted as designed; after the kernel's opt-in `debug.phx_gfxoff_sdma_unhalt=1`, SDMA0 unhalt
  succeeded (`sdma_ok=1`, `F32=0x08084000`, `CNTL=0x10002440`, `CGCG=0x00400002`) and
  `CPPC_EPP=160` was accepted, but the preflight refused on `debug.phx_pm_throttler=4096`
  (SMU13 `ThrottlerStatus` bit 12 = `THROTTLER_STATUS_BIT_EDC_GFX`). `debug.phx_gfxoff` stayed `0`,
  entries=0/wakes=0, 0 faults; no `summary.json`/`soak.csv` exists. Deferred to Wave 8 PMFW/SDMA6
  investigation; the fail-closed gate was not loosened. See §6.1.

### 1.6 Stage 3 AIR→NIR Phase 15 Opt-In Loader Unblocking (P11-1, PR `#161`)

- Unblocks Function Constants, Argument Buffers/Bindless, and `texture3d`/`texturecube` loader guards
  behind `NVMTL_AIR_COMPILER_PHASE15=1` (or granular `NVMTL_AIR_COMPILER_FC=1`,
  `NVMTL_AIR_COMPILER_ARGBUF=1`, `NVMTL_AIR_COMPILER_TEX3D=1`); default behavior strictly unchanged.
- Metal `MTLFunctionConstantValues` marshaling across the versioned extended options ABI with
  fail-closed fallback; preserves the exact **6 exports / 3 `/usr/lib` deps** `libnullarc_air_nir.dylib`
  ABI (Graphics ABI v2).
- Offline suite: `tests/test_stage3_phase15_loader_unblock.py` + `test_air_nir_loader` ASan/UBSan.
- **Live acceptance evidence:** **PASS** — `metal_air_tex_probe` control (`NVMTL_AIR_COMPILER=nir
  NVMTL_AIR_COMPILER_TEX=1 NVMTL_AIR_COMPILER_PHASE15=0`) and opt-in (`NVMTL_AIR_COMPILER_PHASE15=1`)
  both PASS 2/2 kernels `4096/4096 exact max_delta=0.000000` (control 376.419 ms; opt-in cold
  375.026 ms, warm 364.047 ms). Honest note: the simple 2D texture probe was served by the existing
  SPIR-V translate/refl cache; live AIR→NIR→ACO was proven via the P3 compute and G2 graphics runs in
  §3 (Phase 16 cold→warm `.nmisa` cache telemetry, byte-identical ISA). Phase 15/16 live acceptance
  PASS; standalone Phase 16 disk-cache numbers:
  P3 compute cold→warm 404.940→379.252 ms (GEMV 13.549→5.015 ms = 2.70x; UAV 14.570→8.702 ms = 1.67x),
  G2 graphics cold→warm 437.948→366.378 ms (1.20x), exact cache hit/miss/store counts.

### 1.7 Translator B-29/B-36 Offline Fixes & `compute_metal_e2e` Probe (P13-D, PR `#162`)

- Translator patches `0002`/`0003` update B-29 mixed-storage pointer-merge handling and B-36
  vertex-amplification ABI/JSON (`nvmtl_translate_set_vertex_amplification_count`, 19 exports =
  live 18 + setter).
- `tools/native_compute_metal_e2e.mm` offline probe + compat-matrix rows
  (`compute_metal_e2e_radv`, `compute_metal_e2e_native`, `compute_metal_e2e_air_nir`).
- Offline suites: `tests/test_translator_pipeline.py`, `tests/test_native_compute_metal_e2e.py`.
- **Live acceptance evidence:** **PASS** — staged `libnvmtl_translate.dylib`
  (UUID `0B6419BA-D4DF-314D-8DEF-76353CA75FCA`, CDHash `931f1cfe65e080cc0e168db409ae659f97db40b7`,
  exact **19-export** B-36 ABI) validated by `build_release_bundle.py --version v0.9.0`;
  live compat-matrix `compute` rows all PASS: `compute_metal_e2e_radv` (0.9064 s),
  `compute_metal_e2e_native` (0.5278 s), `compute_metal_e2e_air_nir` (0.5336 s),
  `compute_air_nir_tex_probe` (0.4305 s), all VRAM delta 0.0 MiB, VCN delta 0.
  Full Phase B matrix: PASS=14 FAIL=0 SKIPPED=6 at `gpuvm=0`; at `gpuvm=1` 13 PASS + 1 transient
  observer-threshold flake (2/2 PASS on immediate rerun).

---

## 2. Wave 7C Lanes (Merged, Live-Verified & Deferred Findings)

| Lane | Scope | Status | PR / Evidence |
|---|---|---|---|
| **P10-2** | Native Blit / ICB / Query live opt-in + `NVMTL_BACKEND=native` unified-bus smoke | **Merged (PR #166); live smoke PASS with caveat** | `NVMTL_BACKEND=native` probe: 2/2 kernels `4096/4096 exact max_delta=0.000000`, exit 0, 0 faults; log `native bus: NVMTL_BACKEND=native (transport_source=0 bus_created=0 failures=1)` and clean RADV fallback (see §6.3) |
| **P10-3b** | G1/G2 780M live pixel-exact parity closure | **Merged (PR #165, #167); live PASS with present-closure caveat** | Native G2 `passed=9 failed=0` (all 4096/4096 exact), MSAA4x + multipass + `failclosed_d16_depth` exact; shadow diff G1 `status=exact` 4096/4096; drawable-backed present path deferred (§6.4) |
| **P11-2** | Stage 3 Phase 16 Graphics PS/VS live parity + persistent GFX11 ISA cache warm-start | **Merged (PR #167); live PASS** | P3 AIR→NIR→ACO cold→warm `.nmisa` cache telemetry + byte-identical ISA; GEMV 2.70x / UAV 1.67x; G2 graphics 1.20x; §3 rows A8 |
| **P12-2b** | `debug.phx_vcn_gpuvm=1` 4K AV1/VP9 decode + `WebKit.GPU` pool-bytes verification | **Merged (PR #164); live PASS (post-fix `phx-vcn.sh`)** | `PHXN_SEL_QUERYINFO` `reserved[0]=134217728` / `reserved[1]=1`, `PHXN_SEL_VCN_STATS` `reserved` == live `phx-vcn-gpuvm-pool-bytes`; `sandbox-exec (deny iokit-get-properties)` selector bypass proof; live `debug.phx_vcn_gpuvm=1` via fixed `phx-vcn.sh`; 4K zero-copy decode identical hashes at `gpuvm=0` and `=1` |
| **P13-E** | Wave 7 staging/acceptance automation, `v0.9.0` release bundle gates, docs sync | **Merged PR #163 + PR #169 verifier fix; real v0.9.0 archive pre-flight PASS (this PR)** | `tools/release/verify_wave7_staging.py` (`--mode userland`/`full` PASS, 9-CDHash userspace trust), `tools/build_release_bundle.py --version v0.9.0` real archive round-trip PASS; evidence in external pre-flight report |

---

## 3. Wave 7 Live Acceptance Evidence (Owner-Approved 780M Runs)

Recorded from the actual owner-approved staging runs on Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2):
- **Phase A:** 2026-12-21 09:11–09:23 CST (user-land atomic hot-swap + 5-kext AuxKC rebuild, zero reboot).
- **Phase B:** 2026-12-21 09:56–10:57 CST after the single controlled reboot (09:49:07 CST), zero further reboot.

| Runbook Step | Probe / Check | Observed Result | Evidence File |
|---|---|---|---|
| Phase A Step 0 / A3 | 7-fault baseline & post-swap guard | **PASS** — `debug.phx_pm_errors/hang_kills/soft_resets/uma_vram_faults/phxfb_zc_faults/vcn_errors/vcn_resets` = all `0` before/after; `WindowServer=204`; `nvrm610.conf` inode `7384478`; `app-profiles.conf` inode `14954851`; `PhxBringup` build 36 | `WAVE7-PHASEA-LIVE-REPORT.md` §0/§4 |
| Phase A Step A4 (P12-1) | WindowServer 120 Hz hot-path A/B | **PARTIAL / PENDING** — `render_windowserver_120hz_soak` PASS (5.0 s), WS PID 204 stable, 0 faults, 0 `hang_diag`; standalone `sample` A/B + Liquid Glass visual check not separately captured | `WAVE7-PHASEB-LIVE-REPORT.md` §4.1 |
| Phase A Step A5 (P12-2) | VCN IOSurface zero-copy `PHX_VCN_ZEROCOPY_OUT=1` vs `0` | **PASS** — 4K H.264 8-bit / HEVC 8-bit / HEVC Main10, 15 frames, 96 decodes + 51 encodes, `errors=0 resets=0 gpuvm_bos=0`; identical hashes `0000000077ce47b1` / `00000000613d70e9` / `00000000233bb23b` | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 6 |
| Phase A Step A6 (P10-1) | Compute P3 4-workload live dispatch | **PASS** — RADV control 4/4 `max_abs_err=0`; native+P3+Wave32 4/4 `max_abs_err=0`; zero fault drift | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 2 |
| Phase A Step A7 (P10-3a/b) | G1/G2 VMID-B + `NVMTL_RENDER_SHADOW_DIFF=1` | **PASS** — native G2 9/9 PASS (4096/4096 exact incl. MSAA4x/multipass/failclosed depth); G1 compositor shadow diff `status=exact pixels=4096 exact=4096 max_delta=0 ch_delta=0,0,0,0`; present drawable path caveat | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 4 |
| Phase A Step A8 (P11-1/2) | Phase 15 opt-in + cold-vs-warm ISA cache | **PASS** — Phase 15 probe 2/2 4096/4096 exact; P3 compute cold→warm 404.940→379.252 ms (GEMV 2.70x, UAV 1.67x), G2 437.948→366.378 ms (1.20x), cache hit/miss/store exact, ISA byte-identical | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 5 |
| Phase A Step A9 (P13-D) | Compat matrix `compute` (`compute_metal_e2e`) | **PASS** — `compute_metal_e2e_radv/native/air_nir` + `compute_air_nir_tex_probe` PASS (VRAM delta 0.0 MiB); full matrix PASS=14 FAIL=0 SKIPPED=6 | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 1; `WAVE7-PHASEB-LIVE-REPORT.md` §4.1 |
| Phase A Step A10 (P10-2) | `NVMTL_BACKEND=native` opt-in smoke | **PASS with caveat** — 2/2 kernels 4096/4096 exact, exit 0, 0 faults; `native bus: ... bus_created=0 failures=1`, clean RADV fallback | `WAVE7-PHASEA-LIVE-REPORT.md` §4 Group 3 |
| Phase A Step 2 | User-land atomic swap + 5-kext AuxKC rebuild | **PASS** — `renamex_np(RENAME_SWAP)` swaps for driver/dylibs/NMTrustList, `kmutil create` preserved all 5 AuxKC bundles; live `PhxVcnVideoDecoder` untouched; `nvrm610.conf`/`app-profiles.conf` inodes preserved | `WAVE7-PHASEA-LIVE-REPORT.md` §3 |
| Phase B Group 1 | Post-reboot boot identity, strict AMFI/NMTrust, loaded image proof | **PASS** — kexts `PhxBringup` `50B241DD`, `PhxAccel` `F7775D61`, `SMCPhxSensor` `5425B172`, `NMTrust` `E5E800F4`, `PhxCPPC` `C21B84A9`; `phx-build=36`, `phx-boot-state=2`, `phx-debug=No`, 0 `phxdebug=1` in `boot-args`; `debug.nmtrust_hashes=9`, `elsewhere=0`; `WindowServer` PID 204 lsof maps on-disk `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` inode `18579808` (`0AA7F576`, CDHash `16590e60…`); `debug.phx_cppc_epp=160`, `debug.phx_pm_target=50`; `health_check --json` 8 PASS / 0 FAIL | `WAVE7-PHASEB-LIVE-REPORT.md` §1 |
| Phase B Group 2 | `phx-vcn.sh` boot-log diagnosis + P12-2b selector pool-bytes & sandbox proof | **PASS** — root-caused hard-coded `/usr/bin/ioreg` (absent) → fixed to `/usr/sbin/ioreg` in this PR; `PHXN_SEL_QUERYINFO` `reserved[0]=134217728`, `reserved[1]=1`, `flags=0x306`/`0x706`; `PHXN_SEL_VCN_STATS reserved` matched live `ioreg` `phx-vcn-gpuvm-pool-bytes`; `sandbox-exec (deny iokit-get-properties)`: property seam `0` but selector still returns exact `134217728` / live GPUVM bytes and `PhxBringupVcnTransport::open()` → `poolBudgetsFromSelector=true`, `fault=0` | `WAVE7-PHASEB-LIVE-REPORT.md` §2 |
| Phase B Step B3 (P12-3) | SDMA6 recovery + 1800 s GFXOFF soak (`CPPC_EPP=160`) | **PENDING — NOT ACCEPTED LIVE** — offline tests pass; live preflight failed closed on SDMA0-halted baseline, and after `debug.phx_gfxoff_sdma_unhalt=1` on `debug.phx_pm_throttler=4096` (`ThrottlerStatus` bit 12 `EDC_GFX`); `debug.phx_gfxoff=0`, entries=0/wakes=0; GFXOFF never armed | `WAVE7-PHASEB-LIVE-REPORT.md` §3; `gfxoff-soak-live-attempts.md` |
| Phase B Step B4 (P12-2b) | `debug.phx_vcn_gpuvm=1` 4K AV1/VP9 + `WebKit.GPU` pool-bytes | **PASS (with documented boundaries)** — `gpuvm=0` matrix 14 PASS/0 FAIL/6 SKIPPED; `gpuvm=1` matrix 13 PASS + 1 flaky 5 s Safari observer threshold (2/2 PASS rerun); 4K H.264 8-bit / HEVC 8-bit / HEVC Main10 `PHX_VCN_ZEROCOPY_OUT=1` PASS at both `gpuvm=0` and `=1` with identical hashes, `errors=0 resets=0 gpuvm_bos=0 ctx_active=0`; AV1 8/10-bit 1080p preflight sessions hardware+plugin selected; VP9 remains macOS x86_64 broker `-12906` (not claimed hardware) | `WAVE7-PHASEB-LIVE-REPORT.md` §2.2, §4 |
| Phase B Group 5 | Post-reboot unified log & final invariants | **PASS** — 0 `SIGBUS` (one unrelated SoftwareUpdateNotificationManager `SIGSEGV`), 0 `hang_diag`, 0 `nvk-reason` warnings, 0 AMFI denials, 0 `res2`/`sdma`/watchdog GPU faults; final inodes `7384478` / `14954851`; all 7 fault counters `0`; `disk0s1 Mounted: No`; no pending markers | `WAVE7-PHASEB-LIVE-REPORT.md` §5 |
| **S3 hot-update (this PR)** | Live zero-reboot `phx-vcn.sh` `/usr/sbin/ioreg` fix + DRY_RUN and real run | **PASS** — backup `phx-vcn.sh.pre-ioreg-fix` SHA `d73a4395…`; live/staged fixed script SHA `6bd6dc2b79f5cb26a7e445f9c24a221b3f591da84af26f6ea90ef5823ba369da` (root:wheel 0755, inode `18647152`); DRY_RUN: `VCN GPUVM opt-in accepted: build=36 fault_counters=0`, `DRY_RUN: sysctl -w debug.phx_vcn_gpuvm=1`, `fw_loaded=Yes`, `backing="uma-wb-chunk"`, `pool=134217728`; real run set `debug.phx_vcn_gpuvm=1`, `ioreg` `phx-vcn-gpuvm = Yes`, `phx-vcn-fw-loaded = Yes`, log `VCN OK: gate=1 powerdown_mode=0 fw_loaded=Yes arena_source=1 gpuvm=1 backing="uma-wb-chunk" pool=134217728 ws=204`; `WindowServer=204`; `nvrm610.conf` inode `7384478`; 11/11 fault sysctls = `0` | Live verification output recorded in `/Users/Shared/nullarc-v0.9.0-release-20261221/V0.9.0-RELEASE-PREFLIGHT.md` |

- **Health check:** live Phase B `tools/nullarc_health_check.py --json` → `overall: PASS` (8 PASS / 0 WARN / 0 FAIL).
- **Live binary identities (UUID / CDHash / SHA-256):** recorded in §4 below from the actual live
  installed/staged binaries.
- **Offline vs hardware:** offline gates and synthetic fixtures never authorize a GPU/VCN hardware
  acceptance claim; §6 lists every remaining limitation honestly.

---

## 4. Live-Verified Binary Identities (`v0.9.0` Package Candidates)

| Component | Mach-O UUID | CDHash (20B SHA-256) | Notes |
|---|---|---|---|
| `NVMTLDriver.bundle` `NVMTLDriver` | `0AA7F576-F288-36EE-8D83-2A5A18041DEE` | `16590e604a39d3338459b637d3f4169f3ba4a0fd` | Repaired complete bundle incl. `air-runtime`; SHA-256 `55097a001389709631225817492f4eb4c58b687c9cd81c26a3334919c8748012`, 2,641,696 B; live inode `18579808` mapped by `WindowServer` PID 204 |
| `libnvmtl_translate.dylib` | `0B6419BA-D4DF-314D-8DEF-76353CA75FCA` | `931f1cfe65e080cc0e168db409ae659f97db40b7` | ABI **19-export** (incl. `_nvmtl_translate_set_vertex_amplification_count`), install name `@rpath/libnvmtl_translate.dylib`; SHA-256 `620d20749a296be50e2481cc10e62b24197798ed9c6d1a5cfcc6d8e5f6803181` |
| `libnmxvt.dylib` / `libnvencvt.dylib` / `libphxvcnvt.dylib` | `23C46695-70CB-3B71-8FE5-B2B5465F5C1B` | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | Same signed bytes (3 images → 1 unique CDHash); exact **18 exports** incl. `_PhxVcnVtCreateInstance`; SHA-256 `6a0add619f563c4cfb8df8448fa690e5026b98c44f27203e3dd05ab1fac81a82`, 626,480 B |
| `air-runtime/libLLVM.dylib` | `5A4BA5B9-8C96-3773-AEF4-E91B8AC7A708` | `cc6e91c737330392ed8e5c111495866d2b4975c4` | Unchanged live; trusted in 9-CDHash set |
| `air-runtime/libzstd.1.dylib` | `A349ACD6-7693-3C78-B0E9-5B6950599D4F` | `eb0b2195688537171afec10e8442b0beca54f516` | Unchanged live; trusted in 9-CDHash set |
| `libvulkan.1.4.362.dylib` | `FD3F9488-8D71-3BF6-83D9-D08A42E1A601` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | Unchanged live; SHA-256 `dc81d04917bd1aad88b2ec150ff3150f44dd24b786b227874492aae62e7c9c6e`, 604,064 B |
| `libvulkan_radeon.dylib` | `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | Unchanged live; SHA-256 `4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef`, 20,875,408 B |
| `libnullarc_air_nir.dylib` | `590C1A71-D5C6-39DE-B210-37ECE964D5D0` | `5dedeaf4dcad9e285f48faa5030aecd4c5b5c029` | Exact **6 exports / 3 `/usr/lib` deps** (Graphics ABI v2); install name `@rpath/libnullarc_air_nir.dylib`; SHA-256 `a21fae18779a8e569094832f9141bf2da541f29949f13d37b0f0a4e06fc21b82`, 14,398,800 B |
| `PhxVcnVideoDecoder.bundle` binary | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | Exact 5-codec default bundle (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM fourccs, `vp09` excluded; SHA-256 `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63`, 36,480 B |
| `PhxBringup.kext` binary | `50B241DD-60FA-39B9-8FF8-CB64F6B473EB` | `4d5759c8c6befe035a7a8d4368b75325283a3d47` | `kKextBuild=36`; SHA-256 `ee7acd1a688a98015757c88b65bd7c77d2f33c86eb45d00613a0558155627e44`, 338,352 B; live kextstat idx 99 UUID `50B241DD…` |
| `PhxAccel.kext` binary | `F7775D61-CFF7-3610-B018-D196DB13732B` | `601a2436e64d941d75303d7348a28db6517be116` | Live unchanged; SHA-256 `9682888f61749dc7875c8fa5491f2001cba64f20c619f46a3d854a70d63cc3a4`, 569,712 B |
| `SMCPhxSensor.kext` binary | `5425B172-CAFB-32D7-846C-59A060F2F3CF` | `449d1c87e68562060f30c8b8c2b4d54abed1695a` | Read-only EFI snapshot; SHA-256 `e74f5b290fbef558a1a76a9018e6f5765d9999d9b39df44b495b1844a5760ec3`, 61,792 B |
| `NMTrust.kext` binary | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | Read-only EFI snapshot; SHA-256 `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b`, 55,056 B |
| `NMTrustList.kext` | bundle CDHash `ed30586fb6a31cddedcfba2a15287678e4a7d2b9` | **9 unique CDHashes across 11 userspace images** | `Info.plist` SHA-256 `18ec47c3f8b43d557b25f5b8f1e23b21226d7cda9ec9f82117ff7871d4584947`; exact hashes in working tree below |
| `PhxCPPC.kext` (live baseline) | `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD` | `60d68e36feb86fa9890178d37ea0a11866375b5b` | Live kextstat idx 61; not rebuilt |

**`NMTrustList.kext` 9 unique CDHashes (11 userspace images, 0 stale/missing/duplicate):**
`16590e604a39d3338459b637d3f4169f3ba4a0fd` (NVMTLDriver),
`e29a90fe7135528213861a4d5a4f3eb6e76a23e4` (libphxvcnvt / libnmxvt / libnvencvt),
`931f1cfe65e080cc0e168db409ae659f97db40b7` (libnvmtl_translate),
`5dedeaf4dcad9e285f48faa5030aecd4c5b5c029` (libnullarc_air_nir),
`cc6e91c737330392ed8e5c111495866d2b4975c4` (air-runtime/libLLVM),
`eb0b2195688537171afec10e8442b0beca54f516` (air-runtime/libzstd),
`76382ae84de9b3f51308d889e47f38c6d50ede2f` (libvulkan.1.4.362),
`8b3c737ffbab111c3f9c95ba81c14a5f0c985219` (libvulkan_radeon),
`ed3251db5b7808d59254887acfb0166a6d5e67c0` (PhxVcnVideoDecoder).

**Other live baseline identities:** `phx_boot_bringup` UUID
`EA9EDA32-0D36-3558-B228-C782A77FAE91` (read-only EFI snapshot SHA-256
`1bde8a0a4cb4cbfdaeebcd8f8afa67a2f4f60ff35af68c22936d35ad26555ec2`; staged release copy ad-hoc signed
for the codesign gate — see pre-flight report); `SSDT-DYTC-50W.aml` SHA-256
`c689f091632e11cf307a81565b165a190eab45f7a85b9c8c85fc42dd75282d05` (425 B, ACPI signature/length/checksum
verified); `phx-vcn.sh` fixed SHA-256 `6bd6dc2b79f5cb26a7e445f9c24a221b3f591da84af26f6ea90ef5823ba369da`
(20,056 B); `nvrm610.conf` inode `7384478`, SHA-256 `e4b8ce8c11b3df264d7850eb127b12157c6e5c9a79684546728fa07452e8c23f`;
`app-profiles.conf` inode `14954851`, SHA-256 `a624cce8b8f8adcabdf1576973c3d3d510660ce5a7314ee035678648d45174b8`.

---

## 5. Release Bundle Gates (`v0.9.0` Profile) & Pre-Flight

`tools/build_release_bundle.py` keeps full backward compatibility with `v0.8.0` manifests
(`nullarc-release-manifest/2`) and adds a `v0.9.0` release profile (auto-selected when
`--version >= v0.9.0` or explicit `--release-profile v0.9.0`):

- `kKextBuild=36` source invariant, 4-token PCI ID match, and exact **9-CDHash** `NMTrustList.kext`
  parity (`--expect-trust-cdhashes 9`).
- `libnullarc_air_nir.dylib` exact **6 exports / 3 `/usr/lib` deps** (Phase 15/16 ABI unchanged).
- `libphxvcnvt.dylib` exact **18 exports** incl. `_PhxVcnVtCreateInstance`.
- `PhxVcnVideoDecoder.bundle` strict **5-codec default** bundle (`avc1`, `avc3`, `hvc1`, `hev1`,
  `av01`), 0 DRM fourccs, `vp09` rejected from the default bundle.
- Optional staged `libnvmtl_translate.dylib` exact **19-export** ABI validation (incl.
  `_nvmtl_translate_set_vertex_amplification_count`).
- Wave 7 runbook/release-notes/roadmap inventory gate (`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`,
  `docs/RELEASE-v0.9.0-DRAFT.md`, `docs/roadmap.md`) and Wave 7 source opt-in gates
  (`NVMTL_WS_HOTPATH_OPT`, `PHX_VCN_ZEROCOPY_OUT`, `NVMTL_RENDER_SHADOW_DIFF`,
  `NVMTL_AIR_COMPILER_PHASE15`, `NVMTL_BACKEND`).

**Real `v0.9.0` archive pre-flight (outside the repo):** assembled in
`/Users/Shared/nullarc-v0.9.0-release-20261221/` and packaged with
`tools/build_release_bundle.py --version v0.9.0 --stage-dir … --out-dir …/dist`. Exact archive
byte size, SHA-256, file/Mach-O count, manifest counts, round-trip verification and full command
output are recorded in the external pre-flight report
`/Users/Shared/nullarc-v0.9.0-release-20261221/V0.9.0-RELEASE-PREFLIGHT.md` (binary release artifacts
are kept outside the repository; nothing is tagged or published).

---

## 6. Known Limitations, Deferred Items & Honest Boundaries

### 6.1 P12-3 live SDMA6/GFXOFF soak — **PENDING** (blocked by SMU13 `EDC_GFX`)
- Offline unit tests and the `CPPC_EPP=160` soak harness compatibility suite PASS, and the kernel's
  `debug.phx_gfxoff_sdma_unhalt=1` live unhalt succeeds (`sdma_ok=1`, `F32=0x08084000`,
  `CNTL=0x10002440`, `CGCG=0x00400002`).
- However `phx_gfxoff_soak.sh --live` fails closed **before arming GFXOFF** because SMU13
  `ThrottlerStatus` bit 12 (`THROTTLER_STATUS_BIT_EDC_GFX`, value `4096`) asserts after SDMA0 unhalt on
  this 780M (oscillating `0`/`1`/`4096`/`4097` with memory clock). `debug.phx_gfxoff` stays `0`,
  entries=0, wakes=0, errors=0; 0 fault counters. Deferred to Wave 8 PMFW/SDMA6 investigation; do not
  loosen the fail-closed gate without proof the asserted bits are benign. Residual: SDMA0 stays
  unhalted until the next reboot (`phx-power-tune.conf` remains `PHX_SDMA_UNHALT=0 PHX_GFXOFF=0`).

### 6.2 `PhxBringup 50B241DD` 128-OID sysctl table cap drops 7 PM STAPM/power-limit OIDs
- `src/phxbringup/core/backend_iokit.cpp` hard-caps per-context OIDs at `oids[128]`; the requested
  total is 129 (66 base + 1 gate + 19 power-notify + 15 VCN + 4 VCN-GPUVM + 16 GFXOFF + 1 PM floor +
  7 final PM power-limit rows) so the whole 7-row PM table is rejected atomically on `50B241DD`.
- Absent (`unknown oid`): `debug.phx_pm_power_limit_mw`, `_hold`, `_applied`, `_errors`, `_rejected`,
  `debug.phx_pm_stapm_opn_mw`, `debug.phx_pm_stapm_cur_mw`.
- `debug.phx_pm_target=50` and `debug.phx_cppc_epp=160` remain intact; the soak harness skips the
  optional STAPM check gracefully; 0 runtime faults. Planned fix (`oids[256]`) in the next kext
  revision (new UUID; `kKextBuild=36` unchanged).

### 6.3 `NVMTL_BACKEND=native` live probe caveat
- `NVMTL_BACKEND=native` live `metal_air_tex_probe` logged
  `native bus: NVMTL_BACKEND=native (transport_source=0 bus_created=0 failures=1)` and fell back
  cleanly to RADV; output remained 2/2 kernels `4096/4096 exact max_delta=0.000000`, exit 0, 0 faults.
  Unified-bus transport establishment in this probe context is deferred to Wave 8.

### 6.4 Present closure & shadow-diff probe coverage
- `NVMTL_RENDER_PRESENT=1` was accepted with all 9 G2 checks exact and zero faults, but the staged
  offscreen probes allocate no `CAMetalLayer`/drawable, so the native drawable-backed present path
  and its telemetry counters were not triggered; full drawable live verification is deferred to Wave 8.
- G2 offscreen scenes produced no `shadow-diff[g2]` log (requires non-zero color0 original VA); the
  live diff engine was exercised via the G1 compositor probe (`status=exact`, 4096/4096 exact,
  `max_delta=0`, `ch_delta=0,0,0,0`).

### 6.5 Additional honest caveats
- **P12-1 visual A/B pending:** standalone `sample` A/B + Liquid Glass visual check not separately
  captured; 120 Hz WindowServer soak PASS and WS PID 204 stability observed.
- **Phase 15 simple texture probe:** `metal_air_tex_probe` hit the existing SPIR-V translate/refl
  cache; live AIR→NIR→ACO was proven by P3 compute and G2 graphics `.nmisa` cache telemetry.
- **VCN zero-copy counters:** `ZeroCopyStats` are plugin-instance-local and not exposed via sysctl
  or probe stdout; verified behaviorally via identical 4K hashes, zero error/reset deltas and
  `gpuvm_bos=0` drain.
- **Safari observer flake:** `browser_safari_webgl_vt_observer` 5 s threshold `min_zc_flips_delta=60`
  observed 52 once at `gpuvm=1` (unrelated to VCN/compute; 0 faults); two targeted reruns PASSED 2/2.
  Addressed offline in Wave 8A (W8-E1 / Item 220) with a window-normalized `min_zc_flip_rate_hz=5.0`
  floor and 3-segment freeze guard; live re-verification remains pending.
- **`phx-vcn.sh` cosmetically quotes the ioreg backing value** (`backing="uma-wb-chunk"`): the final
  post-run check logs a benign `WARN: high-UMA arena unavailable; kernel fell back to "uma-wb-chunk"
  pool=134217728` even though `pool=134217728` equals the expected 128 MiB (`134217728`) — the actual
  backing and pool are correct. Addressed offline in Wave 8A (W8-E1 / Item 220) by stripping one
  surrounding quote pair in `ioreg_prop`; genuine `bar0` / short-pool fallbacks still WARN, and live
  `/Library/Application Support/Nullarc/phx-vcn.sh` stays untouched until owner-approved W8-E2 sync.
- **VP9 boundary:** macOS x86_64 VideoToolbox broker returns `-12906` before plugin dispatch; `vp09`
  remains experimental and opt-in only (excluded from the default 5-codec bundle).
- **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP), S3/S0ix/S4 sleep/wake, and
  VCN 4.0.2 B-frame encode remain deferred on this hardware baseline.

---

## 7. Known Boundaries & Safety Invariants

- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37.
- **Boot baseline:** zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`) is the verified baseline since Wave 3 / `v0.7.0` and `v0.8.0`;
  legacy `mesboot` hosts must keep `phxdebug=1` synchronized with sealed `boot_args_sha256`.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the Wave32 `RADV_PERFTEST`
  token, and scoped `NVMTL_ALLOW_NN` with exact bounded process names only.
- **Atomic swap only:** never overwrite or `codesign` live `NVMTLDriver.bundle` in place; preserve
  `nvrm610.conf` hardlink inode; never auto-reboot or mutate EFI/NVRAM/SIP/AMFI automatically.
- **VP9 boundary:** `vp09` remains experimental and opt-in only (excluded from the default 5-codec bundle).
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm` is now live-verified `1` after the fixed `phx-vcn.sh`
  run, still guarded by build 36 + 7 fault counters + `debug.phx_vcn_gpuvm_faults` + kill switch.
- **Do not merge/tag/publish:** this DRAFT is informational; merge, tag creation, and GitHub Release
  publication require fresh explicit owner approval.

---

## 8. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| launchd GPUVM unit suite (incl. `ioreg` default-path regression) | `nice -n 15 python3 -B tests/test_phx_vcn_launchd_gpuvm.py` | PASS (11 tests) |
| Wave 7 staging unit suite | `nice -n 15 python3 -B tests/test_wave7_staging.py` | PASS |
| Wave 7 staging self-test | `nice -n 15 python3 -B tools/release/verify_wave7_staging.py --self-test --json` | PASS, 0 live reads |
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS |
| v0.9.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.9.0 --synthetic-fixture --dry-run --json` | exit 0, `release_profile=v0.9.0`, `kext_build=36`, `trust_cdhash_count=9` |
| Privacy audit | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py` | 100% PASS, 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
