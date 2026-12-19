# NullArc v0.8.0 Release Notes (DRAFT)

> **Status: DRAFT — release pipeline preparation only.**
>
> This draft is based on `origin/main` at `9770450` (56 merged PRs, `#64`–`#119`, since `v0.7.0`).
> **No git tag has been created and no GitHub Release has been published.** Final `v0.8.0` packaging and
> publication remain pending **Wave 6 live packaging sign-off** by the project owner. Nothing in this
> document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, or GPU workload mutations; offline gates never
> substitute for hardware acceptance evidence.

---

## 1. Highlights Since v0.7.0

### 1.1 VCN 4.0.2 4K GPUVM Dynamic BO + Cold-Start Video Plugin

PRs: `#67`, `#69`, `#81`, `#86`, `#90`, `#104`, `#109`, `#110`.

- **Dynamic GPUVM BO mode (`debug.phx_vcn_gpuvm=1`, opt-in; default `0` coherent fallback)** lifts the
  fixed 128 MiB coherent arena ceiling for high-ref 4K streams while keeping bounded fragmentation.
- **4K HEVC Main10 P010 acceptance:** `0` errors and `BO drain=0` with dynamic GPUVM BOs.
- **`PhxVcnVideoDecoder.bundle`** cold-start CoreMedia VideoToolbox decoder plug-in under
  `/Library/Video/Plug-Ins/`: 5 default clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`),
  hardware-accelerated, **zero DRM/FairPlay fourccs** (`drmi`, `zavc`, `cavc`, `qavc`, `qhvc`, `chvc`,
  `ohvc`, `qvp9`, `qav1` forbidden). Experimental `vp09` remains opt-in only.
- **`libphxvcnvt.dylib`** exports the exact 18-symbol VCN factory surface including
  `_PhxVcnVtCreateInstance` (Item 155).
- References: [`VCN-GPUVM-DYNAMIC-BO-DESIGN.md`](VCN-GPUVM-DYNAMIC-BO-DESIGN.md),
  [`VCN-COLD-START-VIDEO-PLUGIN.md`](VCN-COLD-START-VIDEO-PLUGIN.md),
  [`VCN-BROWSER-MEDIA-TAKEOVER.md`](VCN-BROWSER-MEDIA-TAKEOVER.md).

### 1.2 Stage 3 AIR→NIR Compiler Phases 6–10 & Graphics ABI v2

PRs: `#65`, `#74`, `#94`, `#97`, `#108`, `#116`, `#118`.

- **Self-contained pure-buffer coverage:** **894 / 900 (99.3%)** compile cleanly through G1 validation and
  G2 ACO Wave32 with **0 crashes** in both Debug and Release builds.
- **Opt-in 2D texture frontend (`NVMTL_AIR_COMPILER_TEX=1`):** coverage rose from `492 / 744` to
  **541 / 744 (72.7%, +6.6 pp)** with **0 crashes** over the bounded texture corpus.
- **Graphics ABI v2 (`NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION == 2u`):** VS/PS AIR→GFX11 Wave32 ISA
  compilation with GFX11 register metadata, plus the original Compute ABI v1 surface.
- **`libnullarc_air_nir.dylib` packaging contract:** exact **6** exported symbols (`nm -gU`) and exact
  **3** `/usr/lib` system dependencies (`otool -L`: `libc++.1.dylib`, `libSystem.B.dylib`,
  `libz.1.dylib`), verified offline by the release bundler.
- References: [`STAGE3-AIR-NIR-PHASE6.md`](STAGE3-AIR-NIR-PHASE6.md),
  [`STAGE3-AIR-NIR-PHASE7.md`](STAGE3-AIR-NIR-PHASE7.md),
  [`STAGE3-AIR-NIR-PHASE8.md`](STAGE3-AIR-NIR-PHASE8.md),
  [`STAGE3-AIR-NIR-GRAPHICS-VS-PS.md`](STAGE3-AIR-NIR-GRAPHICS-VS-PS.md),
  [`STAGE3-AIR-NIR-PHASE10-TEX-COV85.md`](STAGE3-AIR-NIR-PHASE10-TEX-COV85.md),
  [`STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md`](STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md),
  [`STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`](STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md).

### 1.3 Native Render G0.5 → G1 Live 780M Multi-Layer Compositor Breakthrough & G2 3D Prototype

PRs: `#72`, `#73`, `#76`, `#80`, `#98`, `#101`, `#105`, `#107`, `#113`, `#114`, `#115`, `#117`, `#119`.

- **G0 → G0.5 → G1 progression:** solid fills, textured quads, rounded-rect SDF clips, and multi-layer
  WindowServer-style compositor scenes on `IP_GFX`.
- **G1 live 780M compositor breakthrough:** **3/3 × 4/4 live 780M pixel pass, 0 faults** across the
  multi-layer compositor suite (see [`NATIVE-RENDER-G1C-PROBE.md`](NATIVE-RENDER-G1C-PROBE.md)).
- **Pre-live hardening and cold-state fixes:** PR #113 VRS 1x1 cold-state reset / attribute-ring base,
  PR #114 pre-live hardening, PR #115 G2 3D pipeline prototype, PR #117 hardware ABI fixes, PR #119 scene-3 SPI fix.
- **G1b read-only shadow profiler** wired into `NVMTLDriver.bundle` for non-intrusive scene capture.
- **G2 3D prototype:** depth/stencil (`D32F`, `D24S8`, `D32F+S8`), compare ops, stencil, and 3D pipeline
  state foundations, verified offline under ASan/UBSan; live 3D deployment remains pending sign-off.
- References: [`NATIVE-RENDER-G05-TEXTURED-QUAD.md`](NATIVE-RENDER-G05-TEXTURED-QUAD.md),
  [`NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md`](NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md),
  [`NATIVE-RENDER-G1A-EXECUTOR.md`](NATIVE-RENDER-G1A-EXECUTOR.md),
  [`NATIVE-RENDER-G1B-SHADOW-WIRING.md`](NATIVE-RENDER-G1B-SHADOW-WIRING.md),
  [`NATIVE-RENDER-G1C-PROBE.md`](NATIVE-RENDER-G1C-PROBE.md),
  [`NATIVE-RENDER-G2-3D-PIPELINE.md`](NATIVE-RENDER-G2-3D-PIPELINE.md).

### 1.4 Native Compute P1/P2B + P3B Native Blit & SPV Prewarm Cache

PRs: `#64`, `#70`, `#71`, `#77`, `#85`, `#99`, `#100`, `#103`, `#106`, `#111`, `#112`.

- **Native Compute P1/P2B:** indirect dispatch, texture sampling, bindless Set-0 fix, and `-nb` backend
  routing in `NVMTLDriver.bundle`.
- **P3B Native Blit:** **7/7** blit cases wired with compute-ring coherency barriers and RADV
  before/after sync; unaligned fill fallback fix (`#111`).
- **3D SPV prewarm cache index:** persistent, integrity-checked `nvmtl_prewarm_index.bin`, atomic rename,
  bounded LRU eviction, and background prewarm workers (`#103`, `#106`, `#112`).
- References: [`NATIVE-COMPUTE-P1-INDIRECT.md`](NATIVE-COMPUTE-P1-INDIRECT.md),
  [`NATIVE-COMPUTE-P2-TEXTURES.md`](NATIVE-COMPUTE-P2-TEXTURES.md),
  [`NATIVE-COMPUTE-P2B-BINDLESS-FIX.md`](NATIVE-COMPUTE-P2B-BINDLESS-FIX.md),
  [`NATIVE-COMPUTE-P3B-WIRING.md`](NATIVE-COMPUTE-P3B-WIRING.md),
  [`NVMTL-3D-CACHE-PREWARM.md`](NVMTL-3D-CACHE-PREWARM.md).

### 1.5 Hardware UX & Reliability

PRs: `#82`, `#83`, `#84`, `#87`, `#89`, `#95`, `#102`, `#110`.

- **`SMCPhxSensor.kext`:** 11 AppleSMC keys (`PCPC`, `PCPG`, `PCPT`, `PG0R`, `PSTR`, `TC0D`, `TC0E`,
  `TC0F`, `TC0P`, `TG0D`, `TG0P`) providing GPU temperature/power alongside CPU telemetry, plus
  `IOAccelerator` telemetry; requires Lilu, VirtualSMC, and IOPCIFamily.
- **`PhxAccel.kext`:** Gamma-2.2 logarithmic backlight (`debug.phxfb_bl_gamma=1`, boot-arg
  `-phxbllinear` override), hardware cursor VRAM double-buffer, and asynchronous zero-copy presentation.
- **Hang isolation & resilience:** single-context hang isolation, watchdog stages, and context recovery
  policy (PR #82, PR #95; [`GPU-HANG-ISOLATION-RESILIENCE.md`](GPU-HANG-ISOLATION-RESILIENCE.md)).
- **Recovery & version resilience:** zero-dependency `tools/recovery-rescue.sh` (`--safe-mode`,
  `--restore-backup`, `--restore-efi`) and XNU/SPI version guard (PR #89;
  [`MACOS-VERSION-RESILIENCE.md`](MACOS-VERSION-RESILIENCE.md), [`HCL.md`](HCL.md)).
- **Reliability controls:** SDMA0 unfreeze and GFXOFF-gated residency (`debug.phx_gfxoff` default `0`;
  [`GFXOFF-SDMA0-RESIDENCY.md`](GFXOFF-SDMA0-RESIDENCY.md)), Compatibility Matrix harness (PR #84, PR #110;
  [`APP-COMPAT-MATRIX.md`](APP-COMPAT-MATRIX.md)), and hardware generalization Phase 1 (PR #79;
  [`HARDWARE-GENERALIZATION-ARCH.md`](HARDWARE-GENERALIZATION-ARCH.md)).
- References: [`SMCPHX-SENSOR.md`](SMCPHX-SENSOR.md),
  [`POWER-SENSORS-BACKLIGHT-UX.md`](POWER-SENSORS-BACKLIGHT-UX.md),
  [`BUILD36-DCN-ZC.md`](BUILD36-DCN-ZC.md).

---

## 2. Release Bundle Inventory & MANIFEST Gates (v0.8.0)

`tools/build_release_bundle.py` packages and verifies the following required artifacts:

| Artifact | Stage path highlights | Verification gate |
|---|---|---|
| `PhxBringup.kext` | `EFI/OC/Kexts/PhxBringup.kext` | `kKextBuild=36` source invariant; 4-token PCI ID match; codesign deep/strict |
| `PhxAccel.kext` | `Library/Extensions/PhxAccel.kext` | PCI ID match against source; `phxfb_bl_gamma` source invariant; codesign |
| `SMCPhxSensor.kext` | `EFI/OC/Kexts/SMCPhxSensor.kext` | 11 SMC keys source invariant; Lilu/VirtualSMC/IOPCIFamily deps; codesign |
| `NMTrust.kext` + `NMTrustList.kext` | `EFI/OC/Kexts/NMTrust.kext`, `Library/Extensions/NMTrustList.kext` | exact **9-CDHash** parity across 11 trust images, 0 missing, 0 stale, 0 duplicates |
| `NVMTLDriver.bundle` | `PhxGPU/NVMTLDriver.bundle` | codesign deep/strict; every Mach-O CDHash in `NMTrustList.kext`; no unlisted Mach-O under `PhxGPU/` |
| `libnullarc_air_nir.dylib` | `PhxGPU/nvmtl/libnullarc_air_nir.dylib` | exact **6** exported symbols; exact **3** `/usr/lib` system dylibs; Graphics ABI v2; trust-listed |
| `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle` | `PhxGPU/nvmtl/`, `Library/Video/Plug-Ins/` | exact **18** exports incl. `_PhxVcnVtCreateInstance`; 5 clear codecs, 0 DRM; trust-listed plugin binary |
| `phx_boot_bringup`, `SSDT-DYTC-50W.aml`, recovery, `install/` | `gpu/phxctl/`, `extras/firebat-u6c/`, `tools/`, `install/` | signed Mach-O; ACPI signature/length/checksum; zero-dep recovery tokens; install scripts present |

Additional gates enforced by the bundler:

- **Source invariants:** `src/phxbringup/v2/PhxV2Tables.h` `kKextBuild == 36`; 11 `SMC_MAKE_IDENTIFIER`
  keys in `SMCPhxSensor.cpp`; `phxfb_bl_gamma` in `phxfb.cpp`; `NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION`
  `2u` and 6 ABI declarations in `nvmtl_air_nir_abi.h`; `NVMTL_AIR_COMPILER_TEX` in the loader header.
- **PCI table:** `0x19001002 0x15bf1002 0x15c81002 0x164e1002` verified against source for both kexts.
- **9-CDHash trust parity:** 11 trust images (9 core GPU images + `libnullarc_air_nir.dylib` + the
  `PhxVcnVideoDecoder` plugin binary), where `libnmxvt.dylib`, `libnvencvt.dylib`, and
  `libphxvcnvt.dylib` share one signed-binary CDHash, yield exactly **9 unique CDHashes**. The 9-CDHash
  count is enforced by default and can be overridden with `--expect-trust-cdhashes`.
- **Manifest schema:** `nullarc-release-manifest/2` with verified file count, CDHash count, and
  `kKextBuild=36` header; deterministic sorted tar members and normalized mtime/uid/gid; full round-trip
  SHA-256 verification of tarball, `MANIFEST.txt`, `SHA256SUMS.txt`, and `RELEASE_NOTES.md`.

Offline verification (no root, no live EFI, no `codesign` needed for the synthetic fixture):

```sh
nice -n 15 bash -n tools/release/build_release.sh
nice -n 15 python3 -m py_compile tools/build_release_bundle.py tools/release/check_pci_matches.py
nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json
nice -n 15 python3 -B tools/build_release_bundle.py --version v0.8.0 \
    --stage-dir <staged-release-tree> --out-dir <out-dir> [--dry-run]
nice -n 15 python3 -m unittest -v tests/test_recovery_and_release.py \
    tests/test_release_pci_matches.py tests/test_release_v080_pipeline.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

See [`RELEASE-PROCESS.md`](RELEASE-PROCESS.md) for the full stage layout, trust-list generation commands,
and sign-off checklist.

---

## 3. Upgrade Instructions (Owner-Approved, Offline-First)

> These steps are documentation for a future owner-approved release. Do not run live mutations from CI
> or automated tests.

1. **Inspect live state read-only** (`kextstat`, `ioreg -rn PhxBringup`, `ioreg -rn PhxAccel`,
   `sysctl debug.phx*`) and record the live build identity and fault counters.
2. **Prepare a staged tree** outside every live path (EFI, `/Library`, `/System`, AuxKC, NVRAM) and run
   `tools/build_release_bundle.py` in `--dry-run` then full mode. Confirm:
   - `kKextBuild=36`, PCI matches, exact 9-CDHash parity, 6/3 AIR-NIR ABI, 18 VCN exports, 5 video codecs,
     SSDT checksum, recovery tokens, and round-trip SHA-256 all pass.
3. **Back up rollback state** (EFI `OpenCore` tree, `NMTrustList.kext`, `AuxiliaryKernelExtensions.kc`,
   prior driver bundle/dylibs) and retain the rollback scripts.
4. **Install with atomic replacement** under explicit owner approval:
   - Never overwrite or run `codesign` in place on the live `NVMTLDriver.bundle`; stage, sign, validate,
     then swap atomically with `renamex_np(..., RENAME_SWAP)`.
   - Write `nvrm610.conf` strictly in place to preserve its hardlink inode.
5. **Regenerate `NMTrustList.kext`** with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` including the exact staged images
   (`--extra-binary` for `libnullarc_air_nir.dylib`, and `--video-plugin-bundle` or `--extra-binary` for
   `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder`), then rebuild AuxKC preserving all
   existing AuxKC kexts. Verify the generated list has the expected CDHashes (9 unique in the release
   bundle gate).
6. **Reboot and validate** only after a fresh rollback point exists; check fault sysctls remain at zero
   drift before declaring acceptance.

See [`INSTALL.md`](INSTALL.md), [`SEAMLESS-UPGRADE-AND-OTA.md`](SEAMLESS-UPGRADE-AND-OTA.md), and
[`ITEM48-SECURITY-AUDIT-AND-NMTRUST.md`](ITEM48-SECURITY-AUDIT-AND-NMTRUST.md).

---

## 4. Rollback & Recovery

- `tools/recovery-rescue.sh` is zero-dependency (no Python, network, curl, wget, or brew on any code path)
  and defaults to dry-run unless `--apply` is passed:
  - `sh tools/recovery-rescue.sh --safe-mode [--volume <vol>] [--apply]` writes all NullArc kill-switches
    and disables non-essential NullArc launch daemons.
  - `sh tools/recovery-rescue.sh --restore-backup [--volume <vol>] [--backup-dir <dir>] [--apply]`
    restores `NVMTLDriver.bundle`, `libphxvcnvt.dylib`, `libnullarc_air_nir.dylib`, `NMTrustList.kext`,
    and AuxKC from the latest complete snapshot.
  - `sh tools/recovery-rescue.sh --restore-efi <disk> [--apply]` mounts EFI (handling spaces in volume
    names), restores the backed-up OpenCore configuration, and unmounts cleanly.
- Retain the prior EFI `OpenCore` backup, prior `NMTrustList.kext` / AuxKC snapshot, and rollback scripts.

---

## 5. Known Boundaries & Safety Invariants

- **SIP boundary:** documented minimal SIP value `0x803`; this release does not weaken SIP, AMFI, or
  Library Validation further. Strict AMFI remains enabled via `NMTrust.kext` + AuxKC `NMTrustList.kext`.
- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37. Never bump it for an
  isolated change.
- **`phxdebug=1` boot-arg:** must remain in OpenCore `boot-args` until userspace `mesboot` selectors
  `102`, `108`–`112` move in-kernel; any `boot-args` change must stay synchronized with sealed
  `boot_args_sha256` startup configs.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the wave32 `RADV_PERFTEST` token,
  and scoped `NVMTL_ALLOW_NN` with exact bounded process names only. Never remove the interlock.
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm` remains opt-in (default `0` coherent fallback). Dynamic BO
  soak, multi-stream, and all 4K codec variants remain bounded by the documented tests.
- **Codec boundaries:** FairPlay/DRM fourccs are excluded. `vp09` is experimental and opt-in only.
  Long-GOP / film-grain / complex-pyramid AV1 streams remain soak-test items.
- **Native Render G2 3D:** offline pure-C11 + ASan/UBSan foundation; live 3D deployment is not claimed
  by this draft.
- **Deferred work:** S0ix sleep and external-display validation remain roadmap items; hardware
  generalization beyond Phase 1 (non-780M APUs / dGPUs) remains planned.
- **Pending Wave 6 sign-off:** `v0.8.0` tag and GitHub Release publication are intentionally not
  performed here. Final packaging requires owner-approved live sign-off and rollback readiness.
- **Offline vs hardware:** all bundler/test results here are CPU-only offline gates; they never
  authorize a GPU/VCN hardware acceptance claim.

---

## 6. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Shell syntax | `nice -n 15 bash -n tools/release/build_release.sh` | exit 0 |
| Python compile | `nice -n 15 python3 -m py_compile tools/build_release_bundle.py tools/release/check_pci_matches.py` | exit 0 |
| Synthetic v0.8.0 stage | `nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9`, `verified_roundtrip=true` |
| Release suites | `nice -n 15 python3 -m unittest -v tests/test_recovery_and_release.py tests/test_release_pci_matches.py tests/test_release_v080_pipeline.py` | all pass |
| Privacy audit | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
