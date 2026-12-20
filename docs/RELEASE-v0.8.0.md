# NullArc v0.8.0 Release Notes

> **Status: release notes prepared for `v0.8.0` (Stage 3A closeout).**
>
> This document describes the `v0.7.0` (`e0531298`) → `v0.8.0` (`0642e840` + release closeout PR
> `#155`, PR `#64`–`#155`) release line and the owner-approved Wave 6 Final live acceptance baseline
> on Radeon 780M (`gfx1103`). The closeout PR changes only offline CI tests, benchmark-dashboard
> classification, and release/acceptance documentation — runtime source directories and the
> live-verified binaries are unchanged from `0642e840`.
>
> **No git tag has been created and no GitHub Release has been published yet.** Stage 3B packaging,
> tagging, and publication happen only after the closeout PR is merged, against the merged `main`
> HEAD. See [`RELEASE-PROCESS.md`](RELEASE-PROCESS.md) and
> [`WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md). Nothing in this document
> authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, or GPU workload mutations.

---

## 1. Highlights Since v0.7.0

### 1.1 Native Metal Execution Stack (PR `#135`–`#153`)

A complete, standalone, default-OFF Native Metal execution path was merged alongside the existing
RADV pipeline:

- **Native Compute P0–P3:** P0 zero-copy shared BOs and depth-16 async multi-CB pipeline; P1 MEC
  4-dword 64-bit VA indirect dispatch; **P2** GFX11 dynamic LDS, atomics gate, batched indirect
  dispatch and Metal P2 probe; **P3** quant GEMV / storage-texture UAV workloads, AIR P2/P3 bridge,
  and llama.cpp/MLX patterns (PR `#131`, `#138`, `#154`).
- **Native Blit / Copy / Mipmap:** standalone native Metal blit, texture copy, buffer copy and
  mipmap generation engine (PR `#145`), plus Native Render Present IOSurface, MSAA/resolve and
  indirect PM4 extensions (PR `#144`).
- **Native Render G1 / Compositor / Shadow Diff:** G1 compositor 2D scene expansion and opt-in
  shadow pixel diff (`NVMTL_RENDER_SHADOW_DIFF=1`, PR `#130`), G1 Metal runtime opt-in and API probe
  (PR `#127`).
- **Native Render G2 3D:** standalone GFX11 3D pipeline with VBO/IBO, D32F depth and 2-MRT (PR
  `#124`), plus independent default-OFF Metal G2 3D opt-in (`NVMTL_RENDER_G2=1`, PR `#129`).
- **Unified multi-pass & RT-to-texture:** native render P6-2 multi-pass coordinator (PR `#140`).
- **ICB & Occlusion/Timestamp Queries:** native indirect command buffer execution and
  occlusion/timestamp/pipeline-stat query resolution (PR `#147`).
- **Bindless Argument Buffers & Function Constants:** standalone native Metal Argument Buffers
  (Tier 1/2) and Function Constants runtime (PR `#146`).
- **Dynamic Scratch / MTLHeap / Cross-Queue Sync:** native Metal scratch, `MTLHeap` and cross-queue
  synchronization foundations (PR `#142`).
- **Device Layer & Command Scheduler:** standalone native Metal device layer and command scheduler
  (PR `#143`), plus the standalone core runtime orchestrator (PR `#148`).
- **GFX11 ISA Disk Cache:** persistent, atomic, integrity-checked GFX11 ISA disk cache and prewarm
  engine (PR `#141`).
- **Direct PhxBringup Kernel Transport:** pure-C11 direct `'N48N'` kernel transport adapter and
  IOKit ABI validator (ABI 1.12, `kKextBuild=36`, PR `#151`).
- **Unified Opt-In Bus:** `NVMTL_BACKEND=native` execution bus with structured routing verdicts,
  quarantine, and zero-regression default: when `NVMTL_BACKEND` is unset or `radv`, every hook
  returns immediately and the default RADV path is untouched (PR `#153`).

### 1.2 Stage 3 AIR→NIR→ACO Direct Compiler (Phase 6 → Phase 14)

- **Phase 6–11:** Graphics ABI v2 (`NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION == 2u`), opt-in 2D texture
  frontend (`NVMTL_AIR_COMPILER_TEX=1`), 2D texture coverage rising to **665/744 (89.4%) Release /
  663/744 (89.1%) Debug** with 0 crashes and pure-2D **574/576 (99.7%) Release / 572/576 (99.3%)
  Debug** (PR `#116`, `#118`, `#122`, `#126`).
- **Phase 12–13:** `texture2d_array` runtime opt-in, graphics VS/PS corpus expansion, `texture3d`
  and `texturecube` lowering, residual hardening, and fail-closed runtime guards (PR `#133`, `#149`).
- **Phase 14:** Function Constants metadata parsing/specialization/folding, Argument
  Buffer/bindless descriptor frontend lowering, and graphics coverage sprint to **91/113 (80.5%)
  Release / 86/113 (76.1%) Debug** graphics VS/PS, **711/744 (95.6%) Release / 695/744 (93.4%)
  Debug** bounded texture window, and **896/900 (99.6%) Release / 887/900 (98.6%) Debug**
  pure-buffer with 0 crashes (PR `#152`).
- **Packaging & parity:** `libnullarc_air_nir.dylib` Release/Debug parity with exact **6** exported
  symbols and exact **3** `/usr/lib` dependencies (`libc++.1.dylib`, `libSystem.B.dylib`,
  `libz.1.dylib`), `MAX_LABELS=8192`.
- **Live 780M verification:** bit-exact 2D texture probe (`tex_copy_f32` / `tex_sample_f32`,
  4096/4096, `max_delta=0.000000`) and bit-exact native compute P0–P3 probes (Step 2a–2d of the
  Wave 6 Final acceptance).

### 1.3 VCN 4.0.2 VideoToolbox Hardening & Dynamic GPUVM

- **Dynamic GPUVM BO mode:** opt-in `debug.phx_vcn_gpuvm=1` (default `0` coherent fallback) lifts
  the fixed 128 MiB coherent arena ceiling while keeping bounded fragmentation (PR `#67`, `#69`,
  `#86`, `#139`).
- **1080p & 4K UHD encode/decode:** H.264 8-bit, HEVC 8-bit and HEVC Main10 P010 hardware
  encode+decode verified at both 1080p and 3840x2160 (`0x78343230` P010), 0 errors and clean GPUVM
  BO drain (PR `#81`, `#90`, `#121`).
- **AV1 8-bit / 10-bit hardware decode:** real-fixture 1080p AV1 8-bit/10-bit decode and synthetic
  AV1 8-bit/10-bit submit verified; fail-closed pre-submission OBU/tile/`av1C` validation plus the
  PR `#154` synthetic AV1 10-bit timeout fix (`phx-vcn-timeout-status=0`, errors/resets/GPUVM
  faults `0→0`) (PR `#139`, `#154`).
- **Browser & sandbox hardening:** `PhxVcnVideoDecoder.bundle` cold-start CoreMedia plug-in with 5
  clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`) and zero DRM/FairPlay fourccs; `avc3`/`hev1`
  registration, in-band parameter sets, and `NMXAccel`-first fail-closed service opens (PR `#104`,
  `#109`, `#121`).
- **VP9 broker boundary:** documented macOS x86_64 VideoToolbox codec-set behavior returns
  `-12906 kVTCouldNotFindVideoDecoderErr` before the plugin factory is called; 1080p and 4K broker
  checks pass with 0 plugin calls and 0 faults (PR `#81`, `#90`).

### 1.4 Kernel & Hardware Telemetry (Wave 5)

- **Native GPU sensors:** `SMCPhxSensor.kext` publishes **11/11 AppleSMC keys** (`PCPC`, `PCPG`,
  `PCPT`, `PG0R`, `PSTR`, `TC0D`, `TC0E`, `TC0F`, `TC0P`, `TG0D`, `TG0P`) alongside `IOAccelerator`
  clocks/temperature/power telemetry (PR `#87`, `#102`).
- **Display & backlight:** Gamma-2.2 logarithmic backlight (`debug.phxfb_bl_gamma=1`, boot-arg
  `-phxbllinear` override), hardware cursor VRAM double-buffer, and asynchronous zero-copy
  presentation (PR `#87`, `#102`).
- **Winsys & context recovery resilience:** RADV winsys hardening, upload-ring wrap fix, hang
  diagnostics, single-context hang isolation, watchdog stages, and context recovery policy (PR `#82`,
  `#95`, `#137`).
- **Tessellation synthesis & SceneKit Metal verification:** PR `#128` fixed 5 GPU-path tessellation
  defects (TCS factor sanitization, per-patch factor indexing, overflow-safe bounds validation,
  direct patch draws, NaN-safe factor clamping; offline synth 84 checks + wiring 5 tests PASS), and
  the SceneKit 4x MSAA PBR + shadow probe passed live on 780M at 45.2 fps / 226 frames with 0 faults.

### 1.5 Tooling, CI & Release Automation

- **Offline CI 39/39:** unified offline CI runner (`tools/nullarc_offline_ci.py`) with 39 suites
  across nmplugin, native-metal, render, compute, stage3-air-nir, vcn, winsys, security, and privacy;
  closeout fixes `tests/test_vcn_browser_hardening.py` to allowlist the audited direct PhxBringup
  kernel transport site (`src/nmplugin/nvmtl_native_phx_transport.c`, PR `#151`), yielding **39/39
  PASS, 0 FAIL, 0 TIMEOUT, 0 SKIPPED** (PR `#135`, `#150`, closeout `#155`).
- **Benchmark dashboard SKIPPED classification:** `tools/nullarc_bench_dashboard.py` now maps
  SKIPPED/PLANNED compatibility-matrix rows to `bit_exact=None` (informational) instead of
  `bit_exact=False`; the raw Wave 6 Final `wave6_compat_live.json` now exits `0`, `passed: true`,
  0 regressions, while FAIL/ABORTED rows, fault-counter drift, WindowServer PID changes, and real
  bit-exact mismatches still gate (PR `#123`, `#134`, closeout `#155`).
- **Release bundler & health gate:** `tools/build_release_bundle.py` enforces `kKextBuild=36`, exact
  9-CDHash `NMTrustList.kext` parity, 6/3 AIR-NIR ABI, 18 VCN exports, 5 clear codecs, deterministic
  packaging and round-trip SHA-256; `tools/nullarc_health_check.py --strict` passes 8/8 on live 780M
  (PR `#120`, `#134`, `#135`).

---

## 2. Verified 780M Live Acceptance Baseline (`0642e840`)

Full Wave 6 Final r2 live acceptance summary:
[`WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md).

- **Result:** PASS — 11 PASS / 0 FAIL / 9 SKIPPED / 0 ABORTED compatibility matrix; all live probe
  suites PASS; **all 7 fault counters `0 → 0`** (`pm_errors`, `hang_kills`, `soft_resets`,
  `uma_vram_faults`, `phxfb_zc_faults`, `vcn_errors`, `vcn_resets`), `phx_vcn_gpuvm_faults 0 → 0`,
  WindowServer PID unchanged, `nvrm610.conf` inode unchanged, no reboot during the run.
- **Health check:** `nullarc_health_check.py --strict` **8 PASS / 0 WARN / 0 FAIL**.
- **Host baseline:** zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`), macOS Tahoe 26.7.2 (`25G332`), `x86_64`, Radeon 780M
  (`gfx1103`), Wave32 compute interlock intact.
- **Exact live identities:**

| Artifact | Mach-O UUID | CDHash (20-byte SHA-256) |
| --- | --- | --- |
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `88CF7B6B-0C23-39E3-8C4C-23A338FE9231` | `b374afda5bfa488357b55ce6d4214e0b09aee59d` |
| `nvmtl/libnullarc_air_nir.dylib` | `3841A77D-B284-34B9-BD0D-13524867E15E` | `f60692b0e904c8dfb2c9d1a07e8cfc4629f5e6ce` |
| `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` | `BAD2A66A-6DB3-35D1-A5E5-F9E15C8F89A1` | `db9542823f9790d82fb6157d67e30dd5dfef5040` |
| `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` |
| `NMTrustList.kext` (9 unique CDHashes / 11 trust images) | — | `8debcaebb1eb4ee2cb8e5f165933768bfbab8be3` |

| Kext | Mach-O UUID |
| --- | --- |
| `NMTrust` | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` |
| `SMCPhxSensor` | `5425B172-CAFB-32D7-846C-59A060F2F3CF` |
| `PhxCPPC` | `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD` |
| `PhxBringup` (`kKextBuild=36`) | `A3FE3DB6-91C1-3EA8-831A-405A738EAFF6` |
| `PhxAccel` | `F7775D61-CFF7-3610-B018-D196DB13732B` |

- **AuxKC:** rebuilt with all 5 kexts preserved (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`,
  `PhxAccel`, `NMTrustList`).
- **Honest boundaries:**
  - **4K AV1 fixtures:** 4K AV1 8-bit/10-bit fixtures were not run because no valid 4K AV1 fixture
    exists (the r1 synthetic 4K files are withdrawn non-conformant bitstreams; no local AV1 encoder).
    1080p AV1 8-bit/10-bit is live-verified via real and synthetic fixtures.
  - **VP9:** macOS x86_64 VideoToolbox returns `-12906 kVTCouldNotFindVideoDecoderErr` before the
    plugin factory is called; documented broker boundary, 0 plugin calls, 0 faults.
  - **P3 live probe:** the staged `--live` path compiles the 4-kernel MSL library (`state=compiled`);
    workload correctness is verified offline (`--self-test` 6/6, `--validate-source`).
  - **Skipped matrix rows:** 9 SKIPPED rows are missing optional external prerequisites (MPS,
    llama.cpp/model, MLX, ffmpeg, Chrome) or the interactive `video_uuremote_vcn_observer` with no
    active remote stream; all are informational and 0 faults.
  - **Default backend:** `NVMTL_BACKEND` remains unset/`radv` by default; the native bus is strictly
    opt-in and offline/controlled-live verified as described in
    [`NATIVE-METAL-UNIFIED-BUS.md`](NATIVE-METAL-UNIFIED-BUS.md).

---

## 3. Release Bundle Inventory & MANIFEST Gates (`v0.8.0`)

`tools/build_release_bundle.py` packages and verifies the following required artifacts:

| Artifact | Stage path highlights | Verification gate |
|---|---|---|
| `PhxBringup.kext` | `EFI/OC/Kexts/PhxBringup.kext` | `kKextBuild=36`; 4-token PCI ID match; codesign deep/strict |
| `PhxAccel.kext` | `Library/Extensions/PhxAccel.kext` | PCI ID match; `phxfb_bl_gamma` invariant; codesign |
| `SMCPhxSensor.kext` | `EFI/OC/Kexts/SMCPhxSensor.kext` | 11 SMC keys; Lilu/VirtualSMC/IOPCIFamily deps; codesign |
| `NMTrust.kext` + `NMTrustList.kext` | `EFI/OC/Kexts/NMTrust.kext`, `Library/Extensions/NMTrustList.kext` | exact **9-CDHash** parity across 11 trust images, 0 missing/stale/duplicates |
| `NVMTLDriver.bundle` | `PhxGPU/NVMTLDriver.bundle` | codesign deep/strict; every Mach-O CDHash trust-listed; no unlisted Mach-O |
| `libnullarc_air_nir.dylib` | `PhxGPU/nvmtl/libnullarc_air_nir.dylib` | exact **6** exports; exact **3** `/usr/lib` dylibs; Graphics ABI v2; trust-listed |
| `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle` | `PhxGPU/nvmtl/`, `Library/Video/Plug-Ins/` | exact **18** exports incl. `_PhxVcnVtCreateInstance`; 5 clear codecs, 0 DRM; trust-listed |
| `phx_boot_bringup`, `SSDT-DYTC-50W.aml`, recovery, `install/` | `gpu/phxctl/`, `extras/firebat-u6c/`, `tools/`, `install/` | signed Mach-O; ACPI signature/checksum; zero-dep recovery tokens; install scripts |

Additional gates enforced by the bundler:

- **Source invariants:** `kKextBuild == 36`, 11 `SMC_MAKE_IDENTIFIER` keys, `phxfb_bl_gamma`,
  Graphics ABI v2 + 6 ABI declarations, `NVMTL_AIR_COMPILER_TEX`, tessellation patch-draw
  bounds/direct-draw validators, and default-OFF G1/G2 opt-in gate tokens. Optional
  `--check-privacy-audit` fails closed on any non-zero privacy violation count.
- **Trust parity:** 11 staged trust images yield exactly **9 unique CDHashes** (`libnmxvt.dylib`,
  `libnvencvt.dylib`, and `libphxvcnvt.dylib` share one signed-binary CDHash).
- **Manifest schema:** `nullarc-release-manifest/2` with verified file count, CDHash count,
  `kKextBuild=36` header, deterministic sorted tar members, and full round-trip SHA-256 verification
  of tarball, `MANIFEST.txt`, `SHA256SUMS.txt`, and `RELEASE_NOTES.md`.

Offline verification (no root, no live EFI, no `codesign` needed for the synthetic fixture):

```sh
nice -n 15 bash -n tools/release/build_release.sh
nice -n 15 python3 -m py_compile tools/build_release_bundle.py tools/release/check_pci_matches.py
nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json
nice -n 15 python3 -B tools/build_release_bundle.py --version v0.8.0 \
    --stage-dir <staged-release-tree> --out-dir <out-dir> --expect-trust-cdhashes 9 \
    --check-privacy-audit --json
nice -n 15 python3 -m unittest -v tests/test_recovery_and_release.py \
    tests/test_release_pci_matches.py tests/test_release_v080_pipeline.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

---

## 4. Upgrade Instructions (Owner-Approved, Offline-First)

> These steps are documentation for a future owner-approved release. Do not run live mutations from
> CI or automated tests.

1. **Inspect live state read-only** (`kextstat`, `ioreg -rn PhxBringup`, `ioreg -rn PhxAccel`,
   `sysctl debug.phx*`) and record the live build identity and fault counters.
2. **Prepare a staged tree** outside every live path (EFI, `/Library`, `/System`, AuxKC, NVRAM) and
   run `tools/build_release_bundle.py` in `--dry-run` then full mode. Confirm `kKextBuild=36`, PCI
   matches, exact 9-CDHash parity, 6/3 AIR-NIR ABI, 18 VCN exports, 5 video codecs, SSDT checksum,
   recovery tokens, and round-trip SHA-256 all pass.
3. **Back up rollback state** (EFI `OpenCore` tree, `NMTrustList.kext`, `AuxiliaryKernelExtensions.kc`,
   prior driver bundle/dylibs) and retain the rollback scripts.
4. **Install with atomic replacement** under explicit owner approval: never overwrite or run
   `codesign` in place on the live `NVMTLDriver.bundle`; stage, sign, validate, then swap atomically
   with `renamex_np(..., RENAME_SWAP)`. Write `nvrm610.conf` strictly in place to preserve its
   hardlink inode.
5. **Regenerate `NMTrustList.kext`** with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` including the exact staged images
   (`--extra-binary` for `libnullarc_air_nir.dylib`, and `--video-plugin-bundle` or `--extra-binary`
   for `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder`), then rebuild AuxKC preserving
   all existing AuxKC kexts.
6. **Reboot and validate** only after a fresh rollback point exists; verify all 7 fault sysctls
   remain `0` and `nullarc_health_check.py --strict` reports 8/8 PASS.

See [`INSTALL.md`](INSTALL.md), [`SEAMLESS-UPGRADE-AND-OTA.md`](SEAMLESS-UPGRADE-AND-OTA.md), and
[`ITEM48-SECURITY-AUDIT-AND-NMTRUST.md`](ITEM48-SECURITY-AUDIT-AND-NMTRUST.md).

---

## 5. Rollback & Recovery

- `tools/recovery-rescue.sh` is zero-dependency (no Python, network, curl, wget, or brew on any code
  path) and defaults to dry-run unless `--apply` is passed:
  - `sh tools/recovery-rescue.sh --safe-mode [--volume <vol>] [--apply]` writes all NullArc
    kill-switches and disables non-essential NullArc launch daemons.
  - `sh tools/recovery-rescue.sh --restore-backup [--volume <vol>] [--backup-dir <dir>] [--apply]`
    restores `NVMTLDriver.bundle`, `libphxvcnvt.dylib`, `libnullarc_air_nir.dylib`,
    `NMTrustList.kext`, and AuxKC from the latest complete snapshot.
  - `sh tools/recovery-rescue.sh --restore-efi <disk> [--apply]` mounts EFI, restores the backed-up
    OpenCore configuration, and unmounts cleanly.
- Retain the prior EFI `OpenCore` backup, prior `NMTrustList.kext` / AuxKC snapshot, and rollback
  scripts.

---

## 6. Known Boundaries & Safety Invariants

- **SIP boundary:** documented minimal SIP value `0x803`; this release does not weaken SIP, AMFI, or
  Library Validation further. Strict AMFI remains enabled via `NMTrust.kext` + AuxKC
  `NMTrustList.kext`.
- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37.
- **Boot arguments:** `phxdebug=1` remains required for legacy `mesboot` setups and must stay
  synchronized with sealed `boot_args_sha256` startup configs; zero-`phxdebug=1` in-kernel boot
  hosts are unaffected.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the wave32 `RADV_PERFTEST`
  token, and scoped `NVMTL_ALLOW_NN` with exact bounded process names only.
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm` remains opt-in (default `0` coherent fallback).
  Long-GOP / film-grain / complex-pyramid AV1 streams remain soak-test items; 4K AV1 fixtures remain
  unavailable.
- **VP9 boundary:** macOS x86_64 VideoToolbox broker returns `-12906` before plugin dispatch; `vp09`
  remains experimental and opt-in only. FairPlay/DRM fourccs are excluded.
- **Native Metal bus:** default remains RADV with zero regression; opt-in `NVMTL_BACKEND=native`
  requires an explicit transport configuration. Unsupported operations fall back or fail closed
  according to the documented strictness gate.
- **Deferred work:** S0ix sleep and external-display validation remain roadmap items; hardware
  generalization beyond Phase 1 (non-780M APUs / dGPUs) remains planned.
- **Offline vs hardware:** offline gates and synthetic fixtures never authorize a GPU/VCN hardware
  acceptance claim; live acceptance is recorded separately in
  [`WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md).

---

## 7. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py` | **39/39 PASS**, 0 FAIL, 0 TIMEOUT, 0 SKIPPED |
| Privacy audit | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Shell syntax | `nice -n 15 bash -n tools/release/build_release.sh` | exit 0 |
| Python compile | `nice -n 15 python3 -m py_compile tools/build_release_bundle.py tools/release/check_pci_matches.py` | exit 0 |
| Synthetic v0.8.0 stage | `nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9`, `verified_roundtrip=true` |
| Release suites | `nice -n 15 python3 -m unittest -v tests/test_recovery_and_release.py tests/test_release_pci_matches.py tests/test_release_v080_pipeline.py` | all pass |
| Raw Wave 6 dashboard | `nice -n 15 python3 -B tools/nullarc_bench_dashboard.py --inputs wave6_compat_live.json --out-json /tmp/wave6.json` | exit 0, `passed: true`, 0 regressions |
