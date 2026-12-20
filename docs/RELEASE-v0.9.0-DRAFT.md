# NullArc v0.9.0 Release Notes (DRAFT)

> **Status: DRAFT — Wave 7 staging and release-pipeline preparation only.**
>
> This draft is based on `origin/main` at `07e018b5` (Wave 7A+7B landed offline: PR #156–#162,
> with active Wave 7C lanes P10-2, P10-3b, P11-2, P12-2b, and P13-E still in flight).
> **No git tag has been created and no GitHub Release has been published.** Final `v0.9.0` packaging
> and publication remain pending **Wave 7 live hardware acceptance & owner sign-off** (see
> [`WAVE7-ACCEPTANCE-RUNBOOK.md`](WAVE7-ACCEPTANCE-RUNBOOK.md)). Nothing in this document authorizes
> live EFI, AuxKC, NVRAM, SIP, AMFI, or GPU workload mutations; offline gates and synthetic fixtures
> never substitute for live hardware acceptance evidence.
>
> **Placeholders below are intentionally unpopulated.** Live acceptance results must be filled in
> only from actual owner-approved 780M runs — never fabricated or inferred from offline tests.

---

## 1. Wave 7A+7B Landed Offline Milestones (`PR #156`–`#162`)

### 1.1 Desktop UX & WindowServer 120 Hz Hot-Path (P12-1, PR `#156`)

- `NVMTLDriver.bundle` adds bounded WindowServer hot-path caches (IOSurface fast-key cache,
  normalized sampler fast-key cache), render-encoder state redundancy elision, and descriptor pools.
- Strictly opt-in/default-ON with an explicit kill-switch: `NVMTL_WS_HOTPATH_OPT=0` (or `off`/`false`/`no`)
  disables every hot-path optimization; default is ON.
- Offline suite: `tests/test_ws_hotpath.c` (ASan/UBSan) plus `nmplugin-ws-hotpath` in the unified
  offline CI catalog.
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A4 (`sample` A/B + Liquid Glass visual
  check, 7-fault guard delta 0).*

### 1.2 Compute P3 Live Dispatch, Private/UAV Routing & Probe Workloads (P10-1, PR `#157`)

- Wires Compute P3 quant GEMV, storage-texture UAVs, and `MTLStorageModePrivate` workloads into the
  opt-in native compute dispatch path (`NVMTL_COMPUTE_BACKEND=native`, `NVMTL_COMPUTE_P3=1`,
  `NVMTL_COMPUTE_WAVE_SIZE=32` + Wave32 `RADV_PERFTEST`).
- `tools/metal_native_compute_p3_probe.m` covers 4 workloads: `p3_rmsnorm_softmax`,
  `p3_quant_matmul_gemv`, `p3_moe_indirect_stage`, `p3_uav_image_filter`.
- `NVMTL_NO_NATIVE_COMPUTE=1` remains the kill-switch; default RADV path unchanged.
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A6 (RADV vs `native+P3+Wave32`
  4-workload bit-exact dispatch, 0 fault drift).*

### 1.3 IOSurface VMID-B Selector-23 Import & G1/G2 Shadow Diff (P10-3a, PR `#158`)

- Real IOSurface VMID-B import via selector 23 (`nvmtl_native_iosurface_vmidb.{h,c}`), G1/G2 runtime
  wiring, and live G1/G2 shadow pixel diff (`NVMTL_RENDER_SHADOW_DIFF=1`,
  `NVMTL_RENDER_SHADOW_DIFF_TOL`, bounded `NVMTL_RENDER_SHADOW_DIFF_MAX_LOGS`).
- Probes updated: `tools/metal_native_render_g1_probe.m`, `tools/metal_native_render_g2_probe.m`.
- Offline suite: `tests/test_native_iosurface_vmidb_shadowdiff.c` (ASan/UBSan).
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A7 (G1/G2 linear IOSurface VMID-B +
  shadow diff `compared > 0`, pixel-exact 4096/4096, 0 fault drift).*

### 1.4 VCN IOSurface Zero-Copy Direct Decode Output & 4K AV1 Fixtures (P12-2, PR `#159`)

- VCN 4.0.2 zero-copy direct decode output into IOSurface-backed `CVPixelBuffer`s with strict
  fail-closed eligibility checks (pitch/format/linearity/coherency/bounds), categorized fallback
  telemetry, and the `PHX_VCN_ZEROCOPY_OUT` kill-switch (`0` forces the copy path).
- Conformant 4K AV1 8-bit/10-bit fixture generator (`tools/vcn/gen_av1_4k_fixtures.py`) and fixture
  suite (`tests/fixtures/av1/av1_4k_{8,10}bit_3840x2160.ivf`).
- Offline suite: `tests/test_vcn_iosurface_zerocopy.mm` (ASan/UBSan).
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A5 (`PHX_VCN_ZEROCOPY_OUT=1` vs `0`
  bit-identical output) and Phase B Step B4 (4K AV1 decode with `debug.phx_vcn_gpuvm=1`).*

### 1.5 SDMA6 Full Stop/Resume/Recovery & `CPPC_EPP=160` Soak Compatibility (P12-3, PR `#160`)

- `PhxBringup` v2 SDMA6 full stop/resume/recovery state machine (`kKextBuild=36` unchanged).
- `tools/power/phx_gfxoff_soak.sh` now accepts the golden `CPPC_EPP=160` baseline alongside `128`,
  while still refusing unsafe values `< 96` (including `64`) fail-closed.
- Offline suites: `tests/test_sdma6_recovery.cpp`, `tests/test_gfxoff_soak_compat.py`.
- **Live acceptance evidence:** *PENDING — fill from Phase B Step B3 (SDMA6 recovery + 1800 s soak,
  `CPPC_EPP=160` compatible, 0 faults).*

### 1.6 Stage 3 AIR→NIR Phase 15 Opt-In Loader Unblocking (P11-1, PR `#161`)

- Unblocks Function Constants, Argument Buffers/Bindless, and `texture3d`/`texturecube` loader guards
  behind `NVMTL_AIR_COMPILER_PHASE15=1` (or granular `NVMTL_AIR_COMPILER_FC=1`,
  `NVMTL_AIR_COMPILER_ARGBUF=1`, `NVMTL_AIR_COMPILER_TEX3D=1`); default behavior strictly unchanged.
- Metal `MTLFunctionConstantValues` marshaling across the versioned extended options ABI with
  fail-closed fallback; preserves the exact **6-export / 3-`/usr/lib`-dep** `libnullarc_air_nir.dylib`
  ABI (Graphics ABI v2).
- Offline suite: `tests/test_stage3_phase15_loader_unblock.py` + `test_air_nir_loader` ASan/UBSan.
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A8 (`NVMTL_AIR_COMPILER_PHASE15=1`
  live compute/graphics round-trip; Phase 16 warm-start ISA cache pending P11-2).*

### 1.7 Translator B-29/B-36 Offline Fixes & `compute_metal_e2e` Probe (P13-D, PR #162)

- Translator patches `0002`/`0003` update B-29 mixed-storage pointer-merge handling and B-36
  vertex-amplification ABI/JSON (`nvmtl_translate_set_vertex_amplification_count`, 19 exports =
  live 18 + setter).
- `tools/native_compute_metal_e2e.mm` offline probe + compat-matrix rows
  (`compute_metal_e2e_radv`, `compute_metal_e2e_native`, `compute_metal_e2e_air_nir`).
- Offline suites: `tests/test_translator_pipeline.py`, `tests/test_native_compute_metal_e2e.py`.
- **Live acceptance evidence:** *PENDING — fill from Phase A Step A9 (compat matrix `compute`
  suite including `compute_metal_e2e`, 0 unexpected failures).*

---

## 2. Active Wave 7C Lanes (Pending Merge & Live Acceptance)

| Lane | Scope | Status | Placeholder for PR / Evidence |
|---|---|---|---|
| **P10-2** | Native Blit / ICB / Query live opt-in + `NVMTL_BACKEND=native` unified-bus smoke | Active | PR: *TBD*; live evidence: *PENDING Phase A Step A10* |
| **P10-3b** | G1/G2 780M live pixel-exact parity closure | Active | PR: *TBD*; live evidence: *PENDING Phase A Step A7* |
| **P11-2** | Stage 3 Phase 16 Graphics PS/VS live parity + persistent GFX11 ISA cache warm-start | Active | PR: *TBD*; live evidence: *PENDING Phase A Step A8 cold-vs-warm ISA cache* |
| **P12-2b** | `debug.phx_vcn_gpuvm=1` 4K AV1/VP9 decode + `WebKit.GPU` pool-bytes verification | Active | PR: *TBD*; live evidence: *PENDING Phase B Step B4* |
| **P13-E** | Wave 7 staging/acceptance automation, `v0.9.0` release bundle gates, docs sync | This PR | `tools/release/verify_wave7_staging.py`, `docs/WAVE7-ACCEPTANCE-RUNBOOK.md`, `tests/test_wave7_staging.py`, `tests/test_build_release_bundle.py` |

---

## 3. Wave 7 Live Acceptance Evidence (Placeholders — Do Not Fabricate)

Record actual observed values only after the owner-approved runbook steps pass on Radeon 780M
(`gfx1103`, macOS Tahoe 26.7.2):

| Runbook Step | Probe / Check | Observed Result | Evidence File |
|---|---|---|---|
| Phase A Step 0 / A3 | 7-fault baseline & post-swap guard | *PENDING* | *TBD* |
| Phase A Step A4 (P12-1) | WindowServer 120 Hz hot-path A/B | *PENDING* | *TBD* |
| Phase A Step A5 (P12-2) | VCN IOSurface zero-copy `PHX_VCN_ZEROCOPY_OUT=1` vs `0` | *PENDING* | *TBD* |
| Phase A Step A6 (P10-1) | Compute P3 4-workload live dispatch | *PENDING* | *TBD* |
| Phase A Step A7 (P10-3a/b) | G1/G2 VMID-B + `NVMTL_RENDER_SHADOW_DIFF=1` | *PENDING* | *TBD* |
| Phase A Step A8 (P11-1/2) | Phase 15 opt-in + cold-vs-warm ISA cache | *PENDING* | *TBD* |
| Phase A Step A9 (P13-D) | Compat matrix `compute` (`compute_metal_e2e`) | *PENDING* | *TBD* |
| Phase A Step A10 (P10-2) | `NVMTL_BACKEND=native` opt-in smoke | *PENDING* | *TBD* |
| Phase B Step B3 (P12-3) | SDMA6 recovery + 1800 s GFXOFF soak (`CPPC_EPP=160`) | *PENDING* | *TBD* |
| Phase B Step B4 (P12-2b) | `debug.phx_vcn_gpuvm=1` 4K AV1/VP9 + `WebKit.GPU` pool-bytes | *PENDING* | *TBD* |

- **Live binary identities (UUID / CDHash / SHA-256):** *PENDING — record only from the actual
  accepted staging candidate.*
- **Health check:** *PENDING — `tools/nullarc_health_check.py --strict` expected 8/8 on acceptance.*
- **Offline vs hardware:** offline gates and synthetic fixtures never authorize a GPU/VCN hardware
  acceptance claim.

---

## 4. Release Bundle Gates (`v0.9.0` Profile)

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

---

## 5. Known Boundaries & Safety Invariants

- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37.
- **Boot baseline:** zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`) is the verified baseline since Wave 3 / `v0.7.0` and `v0.8.0`;
  legacy `mesboot` hosts must keep `phxdebug=1` synchronized with sealed `boot_args_sha256`.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the Wave32 `RADV_PERFTEST`
  token, and scoped `NVMTL_ALLOW_NN` with exact bounded process names only.
- **Atomic swap only:** never overwrite or `codesign` live `NVMTLDriver.bundle` in place; preserve
  `nvrm610.conf` hardlink inode; never auto-reboot or mutate EFI/NVRAM/SIP/AMFI automatically.
- **VP9 boundary:** macOS x86_64 VideoToolbox broker returns `-12906` before plugin dispatch; `vp09`
  remains experimental and opt-in only (excluded from the default 5-codec bundle).
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm` remains opt-in (default `0` coherent fallback).
- **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP) and S3/S0ix/S4 sleep/wake
  remain deferred on this hardware baseline; hardware generalization beyond `gfx1103` remains future
  community work.

---

## 6. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Wave 7 staging unit suite | `nice -n 15 python3 -B tests/test_wave7_staging.py` | PASS |
| Wave 7 staging self-test | `nice -n 15 python3 -B tools/release/verify_wave7_staging.py --self-test --json` | PASS, 0 live reads |
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS |
| v0.9.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.9.0 --synthetic-fixture --dry-run --json` | exit 0, `release_profile=v0.9.0`, `kext_build=36`, `trust_cdhash_count=9` |
| Privacy audit | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py` | 100% PASS, 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
