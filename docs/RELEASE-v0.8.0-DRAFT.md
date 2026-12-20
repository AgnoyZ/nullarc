# NullArc v0.8.0 Release Notes (DRAFT)

> **Status: DRAFT — release pipeline preparation only.**
>
> This draft is based on `origin/main` at `bf4e0100` (66 merged PRs, `#64`–`#129`, since `v0.7.0`,
> superseding the earlier `9770450` / 56-PR `#64`–`#119` baseline).
> **Superseded for final `v0.8.0` notes by [`RELEASE-v0.8.0.md`](RELEASE-v0.8.0.md)**, with the
> Wave 6 Final r2 live acceptance archived in
> [`WAVE6-FINAL-ACCEPTANCE-0642E840.md`](WAVE6-FINAL-ACCEPTANCE-0642E840.md); this file is retained as
> the historical pre-Wave-6 pipeline baseline.
> **No git tag has been created and no GitHub Release has been published.** Final `v0.8.0` packaging and
> publication remain pending **Wave 6 Final live acceptance & packaging sign-off** by the project owner
> (see [`WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md`](WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md)). Nothing in this
> document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, or GPU workload mutations; offline gates never
> substitute for hardware acceptance evidence.

---

## 1. Highlights Since v0.7.0

### 1.1 VCN 4.0.2 4K GPUVM Dynamic BO + Cold-Start Video Plugin & Browser Hardening

PRs: `#67`, `#69`, `#81`, `#86`, `#90`, `#104`, `#109`, `#110`, `#121`.

- **Dynamic GPUVM BO mode (`debug.phx_vcn_gpuvm=1`, opt-in; default `0` coherent fallback)** lifts the
  fixed 128 MiB coherent arena ceiling for high-ref 4K streams while keeping bounded fragmentation.
- **4K HEVC Main10 P010 acceptance (live-verified Wave 5):** `0` errors and `BO drain=0` with dynamic GPUVM BOs.
- **`PhxVcnVideoDecoder.bundle`** cold-start CoreMedia VideoToolbox decoder plug-in under
  `/Library/Video/Plug-Ins/`: 5 default clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`),
  hardware-accelerated, **zero DRM/FairPlay fourccs** (`drmi`, `zavc`, `cavc`, `qavc`, `qhvc`, `chvc`,
  `ohvc`, `qvp9`, `qav1` forbidden). Experimental `vp09` remains opt-in only.
- **PR #121 (`avc3`/`hev1` + sandbox hardening — Wave 6 Final pending live acceptance):**
  `NMXVT_Register` registers `avc3`/`hev1` alongside `avc1`/`hvc1`, handles in-band parameter sets in
  routing/decoding, and prioritizes `NMXAccel`-first sandbox-safe opens.
- **`libphxvcnvt.dylib`** exports the exact 18-symbol VCN factory surface including
  `_PhxVcnVtCreateInstance` (Item 155).
- References: [`VCN-GPUVM-DYNAMIC-BO-DESIGN.md`](VCN-GPUVM-DYNAMIC-BO-DESIGN.md),
  [`VCN-COLD-START-VIDEO-PLUGIN.md`](VCN-COLD-START-VIDEO-PLUGIN.md),
  [`VCN-BROWSER-MEDIA-TAKEOVER.md`](VCN-BROWSER-MEDIA-TAKEOVER.md).

### 1.2 Stage 3 AIR→NIR Compiler Phases 6–11, Graphics ABI v2 & 2D Texture Runtime

PRs: `#65`, `#74`, `#94`, `#97`, `#108`, `#116`, `#118`, `#122`, `#126`.

- **Self-contained pure-buffer coverage (live-verified Phase 6+P1 compute; offline Phase 10/11):**
  **894 / 900 (99.3%)** compile cleanly through G1 validation and G2 ACO Wave32 with **0 crashes** in
  Release (`875 / 900` Debug, 0 crashes).
- **Opt-in 2D texture frontend (`NVMTL_AIR_COMPILER_TEX=1`, Phase 10 → Phase 11 offline-verified):**
  bounded 2,000-file texture window rose from Phase 10 (`541 / 744 = 72.7%`, base `536 / 744 = 72.0%`)
  to **665 / 744 (89.4%)** Release and **663 / 744 (89.1%)** Debug with **0 crashes**; pure-2D
  (`texture2d` + `depth2d`) reached **574 / 576 (99.7%)** Release / **572 / 576 (99.3%)** Debug.
  `texture2d_array` is modelled in the offline frontend (`91/91`) while `nvmtl_air_nir_loader.c` rejects
  it fail-closed at runtime before `dlopen` so Wave 6 executes pure-2D/`depth2d` only.
- **Graphics VS/PS corpus expansion (PR #126, offline-verified):** rose from `28 / 113` to
  **48 / 113** (`4/36` VS + `44/77` PS) on both Release and Debug with **0 crashes** and 4/4 Phase 9 G1
  exact ISA parity preserved.
- **Driver-side 2D texture runtime wiring & probe (PR #122 — Wave 6 Final pending live acceptance):**
  `NVMTL_AIR_COMPILER_TEX=1` (default OFF, fail-closed) wires `T#`/`S#` descriptor tables at 32-byte
  slots into `nvmtl_vk.c` + `nvmtl_native_async.{h,c}` + `nvmtl_air_nir_loader.c`; standalone MIT probe
  `tools/metal_air_tex_probe.m` (`tex_copy_f32`, `tex_sample_f32`) ready for Wave 6 Final live check.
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
  [`STAGE3-AIR-NIR-PHASE11-TEX85-GFX.md`](STAGE3-AIR-NIR-PHASE11-TEX85-GFX.md),
  [`STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md`](STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md),
  [`STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`](STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md),
  [`WAVE6-AIR-TEX-STAGING.md`](WAVE6-AIR-TEX-STAGING.md).

### 1.3 Native Render G0.5 → G1 Live 780M Compositor Breakthrough, G1/G2 Metal Opt-In Wiring & Tessellation Hang Fix

PRs: `#72`, `#73`, `#76`, `#80`, `#98`, `#101`, `#105`, `#107`, `#113`, `#114`, `#115`, `#117`, `#119`, `#124`, `#127`, `#128`, `#129`.

- **G0 → G0.5 → G1 progression (live-verified):** solid fills, textured quads, rounded-rect SDF clips,
  and multi-layer WindowServer-style compositor scenes on `IP_GFX`.
- **G1 live 780M compositor breakthrough (live-verified):** **3/3 × 4/4 live 780M pixel pass, 0 faults**
  across the multi-layer compositor suite (see [`NATIVE-RENDER-G1C-PROBE.md`](NATIVE-RENDER-G1C-PROBE.md)).
- **Pre-live hardening and cold-state fixes:** PR #113 VRS 1x1 cold-state reset / attribute-ring base,
  PR #114 pre-live hardening, PR #115 G2 3D pipeline prototype, PR #117 hardware ABI fixes, PR #119 scene-3 SPI fix.
- **G1b read-only shadow profiler** wired into `NVMTLDriver.bundle` for non-intrusive scene capture.
- **G1 Metal runtime opt-in wiring (PR #127 — offline-verified, pending Wave 6 Final live acceptance):**
  strict default-OFF gate (`NVMTL_RENDER_BACKEND=native` + exact `NVMTL_RENDER_ALLOW_PROC` +
  `NVMTL_AIR_GRAPHICS_COMPILER=nir`, kill-switch `NVMTL_NO_NATIVE_RENDER=1`), Graphics ABI v2 VS/PS
  hook, 5 GFX11 hardware-invariant validators, and standalone MIT probe `tools/metal_native_render_g1_probe.m`
  (`solid_quad`, `textured_quad`, `rounded_rect_clip`).
- **G2 3D hardware ABI alignment + Metal 3D opt-in wiring (PR #124, PR #129 — offline-verified, pending Wave 6 Final live acceptance):**
  GFX11 3D hardware ABI alignment (dynamic `GE_PC_ALLOC`, split PWS vs 64-bit EOP fence `RELEASE_MEM`,
  `SPI_PS_INPUT_ENA/ADDR` + `SPI_BARYC_CNTL`, DB `SW_MODE=24` `SW_64KB_Z_X` 64 KiB-aligned Z/S, 2-MRT),
  3D Stage 3 fixtures, standalone `tools/native_render_g2_probe.c`, independent default-OFF Metal 3D gate
  (`NVMTL_RENDER_G2=1` / `NVMTL_RENDER_G2_ENABLE=1`), and synthetic MIT probe `tools/metal_native_render_g2_probe.m`
  (5 scenes / 6 checks: `vbo_triangle`, `indexed_quad_u16/u32`, `depth_d32f_overlap`, `stencil_mrt`, `failclosed_d16_depth`).
- **Tessellation GFX11 ring hang root-cause fix (PR #128 — offline-verified, pending controlled live verification):**
  eliminates 5 GPU-path defects in `nvmtl_tess_synth.h` / `nvmtl_tess_draw.h` / `NVMTLObjects.m` / `NVMTLDevice.m`:
  (1) TCS NaN/negative factor sanitization & outer-usable gating before `Log2`/`Ceil`/`Exp2`,
  (2) per-patch factor offsets indexed by loaded `patch_id` instead of draw order,
  (3) overflow-safe factor/patch-index/control-point-index/indirect buffer bounds validation before encoding,
  (4) direct patch draws with `instanceCount == 0` no longer rewritten to 1 instance,
  (5) NaN-safe `maxTessellationFactor` clamping. Shared-path fix (no app blocklist, no CPU fallback);
  offline `test-nmplugin-tess-synth` (84 checks ASan+UBSan + `spirv-val`) + `test-nmplugin-tess-wiring` (5 tests) PASS.
- References: [`NATIVE-RENDER-G05-TEXTURED-QUAD.md`](NATIVE-RENDER-G05-TEXTURED-QUAD.md),
  [`NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md`](NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md),
  [`NATIVE-RENDER-G1A-EXECUTOR.md`](NATIVE-RENDER-G1A-EXECUTOR.md),
  [`NATIVE-RENDER-G1B-SHADOW-WIRING.md`](NATIVE-RENDER-G1B-SHADOW-WIRING.md),
  [`NATIVE-RENDER-G1C-PROBE.md`](NATIVE-RENDER-G1C-PROBE.md),
  [`NATIVE-RENDER-G1-METAL-OPTIN.md`](NATIVE-RENDER-G1-METAL-OPTIN.md),
  [`NATIVE-RENDER-G2-3D-PIPELINE.md`](NATIVE-RENDER-G2-3D-PIPELINE.md),
  [`NATIVE-RENDER-G2-METAL-OPTIN.md`](NATIVE-RENDER-G2-METAL-OPTIN.md),
  [`ITEM169-TESS-HANG-FIX.md`](ITEM169-TESS-HANG-FIX.md).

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
- **Reliability & release automation (PR #84, PR #110, PR #120, PR #123, PR #125):** SDMA0 unfreeze and
  GFXOFF-gated residency (`debug.phx_gfxoff` default `0`; [`GFXOFF-SDMA0-RESIDENCY.md`](GFXOFF-SDMA0-RESIDENCY.md)),
  Compatibility Matrix harness ([`APP-COMPAT-MATRIX.md`](APP-COMPAT-MATRIX.md)), Wave 4–6 Benchmark Dashboard
  ([`BENCHMARK-DASHBOARD.md`](BENCHMARK-DASHBOARD.md)), Wave 6 offline staging/rollback verifier, and
  hardware generalization Phase 1 (PR #79; [`HARDWARE-GENERALIZATION-ARCH.md`](HARDWARE-GENERALIZATION-ARCH.md)).

### 1.6 Live-Verified vs. Wave 6 Final Pending Live Acceptance

| Capability / PR Range | Verification Status | Notes |
| --- | --- | --- |
| Wave 5 / 5B baseline (`PhxBringup` build 36, `PhxAccel` gamma-2.2 + ZC 120 Hz, `SMCPhxSensor` 11 keys, `NMTrust` strict AMFI, VCN 4K Main10 P010 `BO drain=0`, Stage 3 pure-buffer compute, P3B 7/7 native blit, G1 standalone compositor `3/3 × 4/4` 0 faults) | **Live-verified on 780M (`gfx1103`)** | Cited from published live reports in `docs/`; 0 fault drift, WindowServer PID unchanged. |
| PR #121 VCN `avc3`/`hev1` routing + NMXAccel-first sandbox opens | **Offline-verified; pending Wave 6 Final live acceptance** | Requires staged `libphxvcnvt.dylib` / nested `libnmxvt`/`libnvencvt` swap. |
| PR #122 + #126 AIR→NIR Phase 11 2D texture (`89.4%` Release / `89.1%` Debug, pure-2D `99.7%`, graphics `48/113`) + `metal_air_tex_probe` | **Offline-verified; pending Wave 6 Final live acceptance** | Requires staged `libnullarc_air_nir.dylib` + `NVMTLDriver.bundle` swap and opt-in `NVMTL_AIR_COMPILER_TEX=1` probe run. |
| PR #127 Native Render G1 Metal opt-in wiring + `metal_native_render_g1_probe` | **Offline-verified; pending Wave 6 Final live acceptance** | Default-OFF; requires opt-in `NVMTL_RENDER_BACKEND=native` + exact `NVMTL_RENDER_ALLOW_PROC` live comparison vs RADV control. |
| PR #124 + #129 Native Render G2 3D ABI + Metal 3D opt-in wiring + `native_render_g2_probe` / `metal_native_render_g2_probe` | **Offline-verified; pending Wave 6 Final live acceptance** | Independently default-OFF (`NVMTL_RENDER_G2=1`); live 3D acceptance not claimed until owner-approved run passes with 0 faults. |
| PR #128 Tessellation factor sanitization + patch-draw bounds hang fix | **Offline-verified; pending controlled live acceptance** | Shared GPU path in `NVMTLDriver.bundle`; requires staged bundle swap and controlled live check under 7-fault guard. |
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
  `2u` and 6 ABI declarations in `nvmtl_air_nir_abi.h`; `NVMTL_AIR_COMPILER_TEX` in the loader header;
  tessellation patch-draw bounds/direct-draw validators (`nvmtl_tess_synth.h` / `nvmtl_tess_draw.h`);
  and strict default-OFF G1/G2 opt-in gate tokens (`nvmtl_native_render_g1_runtime.h` /
  `nvmtl_native_render_g2_runtime.h`). Optional `--check-privacy-audit` runs `.github/scripts/privacy_audit.py`
  and fails closed on any non-zero violation count.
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
- **Native Render G1/G2 Metal opt-in & Tessellation fix (PR #124, #127, #128, #129):** offline-verified
  under ASan/UBSan + `spirv-val` + offline probe tests; live G1/G2 Metal probe execution and controlled
  tessellation live acceptance remain pending Wave 6 Final owner-approved sign-off (see
  [`WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md`](WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md)). No live hardware numbers are
  claimed prior to live execution.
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
