# Wave 6 Final — Full Offline User-Space Staging & Verification (`1aa491df`)

**Status: Wave 6 Final offline staging complete and 100% verified (0 GPU submissions, 0 live-system mutations).**
Branch: `AgnoyZ/wave6-final-staging-1aa491df` (Item 181 / P6-4), aligned to `origin/main` `1aa491dff1875e98fb4ce215dc8529fb1706cd99`
(PR `#114`–`#134`).
Date: 2026-12-19.

This document records the complete Wave 6 Final offline staging build assembled from `origin/main`
`1aa491df` into `/Users/Shared/nullarc-wave6-final-staging-20261219/` (leaving all prior staging
directories untouched), along with exact Mach-O UUIDs, CDHashes, SHA-256 checksums, ABI verification
gates, `NMTrustList.kext` 9-CDHash preview, and `tools/release/verify_wave6_staging.py` verification
output.

> **Hard Safety Gate:** **No live file was modified and no GPU device was opened.**
> Live `NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`, `libphxvcnvt.dylib`, `PhxVcnVideoDecoder.bundle`,
> `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf` (inode `7384478`), WindowServer
> (PID `204`), and `PhxBringup.kext` (`kKextBuild = 36`) remain untouched.
> See [`docs/WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md`](WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md) for the
> owner-approved live swap and acceptance sequence, and [`docs/WAVE6-AIR-TEX-STAGING.md`](WAVE6-AIR-TEX-STAGING.md)
> for the earlier Wave 6 staging baseline (`4e9b91fe`).

---

## 1. Included Wave 6 Final Scope (`origin/main` `1aa491df`, PR `#114`–`#134`)

| PR Range | Subsystem | Staged Capability / Fix |
| --- | --- | --- |
| `#114`, `#117`, `#119`, `#127`, `#130` | Native Render G1 + Compositor + Shadow Diff | GFX11 G1 hardware ABI fixes, Metal G1 opt-in (`NVMTL_RENDER_BACKEND=native`, exact `NVMTL_RENDER_ALLOW_PROC`), expanded 2D compositor, opt-in shadow pixel diff |
| `#115`, `#124`, `#129` | Native Render G2 3D | Standalone GFX11 3D pipeline (DB, VBO/IBO, MRT) and Metal G2 3D opt-in (`NVMTL_RENDER_G2=1`) |
| `#116`, `#118`, `#122`, `#126`, `#133` | Stage 3 AIR→NIR (Phase 10–12) | Graphics ABI v2 (6 exports / 3 `/usr/lib` deps), `NVMTL_AIR_COMPILER_TEX=1` 2D + `texture2d_array` runtime opt-in, Phase 12 VS/PS coverage, `MAX_LABELS=8192` |
| `#121` | VCN 4.0.2 Browser Hardening | `avc3`/`hev1` VideoToolbox registration, in-band parameter sets, NMXAccel-first sandbox opens (18 exports) |
| `#128` | Tessellation Hang Fix (Item 169) | 5-defect root fix on the shared GPU path (no app blocklist, no CPU fallback) |
| `#131` | Native Compute P2 | GFX11 dynamic LDS, atomics gate, batched indirect dispatch, Metal P2 probe |
| `#132` | Driver State Hardening (Item 174) | `sRGB` + `ShaderWrite` mutable storage view, dummy storage pool, G12 multi-pipeline state isolation |
| `#120`, `#123`, `#134` | Release & Verification Automation | `nullarc-release-manifest/2`, Wave 6 Final dashboard/compat/staging verifier (`verify_wave6_staging.py`) |
| **this PR** | **Item 181 / P6-4** | **Full offline Wave 6 Final staging build at `1aa491df` + `verify_wave6_staging.py` real `CMClassImplementations` & `_PhxVcnVideoDecoder_CreateInstance` alignment** |

---

## 2. Offline Staging Directory & Manifest Table

Offline staging directory (outside git): `/Users/Shared/nullarc-wave6-final-staging-20261219/`

### 2.1 Primary Staged User-Space Binaries & Bundles

| Artifact (relative to staging dir) | Mach-O UUID | CDHash (20-byte SHA-256) | SHA-256 |
| --- | --- | --- | --- |
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `8D50BE7B-6438-3624-AFCC-865D0058544B` | `f24e589d773b4c8831c8d4457feee5eb3e2e17b4` | `483bce423bb58b5384e6c252e61003aa9d11a5263f365007561629c0467c700f` |
| `NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib` | `D4F8CB50-79B6-3E27-B577-6D62E65427DA` | `44377e776c4d9592ad8a43102dbae03b127e59ad` | `7aba74a4173fa93be9ee00d286fb13b7653b194cd6158de9115021b4e403ec0a` |
| `NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib` | `D4F8CB50-79B6-3E27-B577-6D62E65427DA` | `44377e776c4d9592ad8a43102dbae03b127e59ad` | `7aba74a4173fa93be9ee00d286fb13b7653b194cd6158de9115021b4e403ec0a` |
| `libnullarc_air_nir.dylib` (Release) | `B434CC56-B15A-3E22-917D-F07F83A0D763` | `473c0a370b50ab548cd3dbd3f4bd40f7e9e7cead` | `59de084d730c3725bdb794074a5cdaf91c39158237cfbec65ff9a4c7a3460dd1` |
| `libphxvcnvt.dylib` | `D4F8CB50-79B6-3E27-B577-6D62E65427DA` | `44377e776c4d9592ad8a43102dbae03b127e59ad` | `7aba74a4173fa93be9ee00d286fb13b7653b194cd6158de9115021b4e403ec0a` |
| `vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |
| `NMTrustList.kext` preview (9 unique CDHashes / 11 images) | — | `b22a6f73e558a502c0ae56c0da234c9515dd2fd0` | `Info.plist`: `e049e5e16dd1835d24aaa86f6564291c155484af02625aa85422a6a89f3decbc` |

### 2.2 Staged Debug Parity, Atomic Swap Helper & Acceptance Probes

| Artifact (relative to staging dir) | Mach-O UUID | CDHash (20-byte SHA-256) | SHA-256 |
| --- | --- | --- | --- |
| `debug-parity/libnullarc_air_nir.build-dbg.dylib` | `CAA6BB53-2B87-32A7-81E9-D6EB090F98C6` | `6afeb89f33518dc4d867fb1481e4c6ba6d3acf0e` | `4ddd6f08d598b6f29b2ffa9039bf87e2d873ef7b87b117f87f5f6ae076a794f9` |
| `bin/atomic_swap` | `FB02C01D-353C-351F-9690-D3D804FD1B60` | `f291f1d483305969c2682c22faaa23862b1195c2` | `b7cd7dbaf7ad26c986aec8ba591aa26aa1fcdb5a57961ffb33568483fc1ad743` |
| `bin/metal_air_tex_probe` | `CEC0D7B9-3B60-3978-8EE9-FB1783771384` | `a9912f771d7f0965bf7105ea4a5b0948f36bb713` | `4ea1fb80447acd89a19cf6559ee81e56e93b2705721d61c4fde9b35b84eeffc7` |
| `bin/metal_native_render_g1_probe` | `0ED269D5-BE23-3C4F-88CE-37CBA1FB88F2` | `e86d3efeb24cb24ff1b3da05260ebb9e191c579a` | `11f8f70db98c0baf91afac9cef5eb80fa27afb2ad77562c2feb3375a23599397` |
| `bin/metal_native_render_g1_compositor_probe` | `1FFDF595-814F-3DBC-96F9-C7E6A07C744B` | `074be2e6a2408ee2fe7cc7f22e6149306fdd581d` | `4e88b9ad0a1537c4de6e1891cd7dbf068f9a41966256c97d59b3e7290d55e3a7` |
| `bin/metal_native_render_g2_probe` | `443950F9-1534-3CCD-8606-7394702BB3C4` | `87f935a3bb9c998ef5937a94436ebe8ea76c127d` | `c3e7f469634dccad970e8d849630c93e823aa639cdee2c4886ff48b56cd9cd1d` |
| `bin/metal_native_compute_p2_probe` | `5D6259FA-581A-30DA-AD86-DD158203319E` | `21d021c208239c6eda631b4aa4113a3e27f28014` | `baefb9c613022bd740d5ae9893a19adb8681b77f03eb97850cf5f655465be915` |
| `bin/native_render_g2_probe` | `C32354C2-F0FB-304C-9F36-3BCCCF7F9A52` | `02f7ea95824523ab0256fc988117a7295b5313dc` | `b123c2e1ee35f54f3d301c26a5e52f117d6eebd94e7d1084694d357b27056915` |

All 6 staged probes passed `--dry-run` with zero Metal/GPU calls.

---

## 3. Exact 9-CDHash `NMTrustList.kext` Preview (11 Images → 9 Unique)

Generated strictly offline with `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`:

| Status | CDHash (20-byte SHA-256) | Image(s) Covered |
| --- | --- | --- |
| **NEW (`1aa491df`)** | `f24e589d773b4c8831c8d4457feee5eb3e2e17b4` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` |
| **NEW (Phase 12)** | `473c0a370b50ab548cd3dbd3f4bd40f7e9e7cead` | `nvmtl/libnullarc_air_nir.dylib` |
| **NEW (PR `#121`)** | `44377e776c4d9592ad8a43102dbae03b127e59ad` | `nvmtl/libphxvcnvt.dylib`, `NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib`, `NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib` (3 byte-identical copies) |
| Unchanged live | `7a3d5b10ace6c3d21d6d02c54c851f1e5528d462` | `NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| Unchanged live | `cc6e91c737330392ed8e5c111495866d2b4975c4` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` |
| Unchanged live | `eb0b2195688537171afec10e8442b0beca54f516` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` |
| Unchanged live | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `nvmtl/libvulkan.1.4.362.dylib` |
| Unchanged live | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `nvmtl/libvulkan_radeon.dylib` |
| Unchanged live | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` (offline rebuild byte-identical to live) |

- `NMTrustList.kext` bundle CDHash: `b22a6f73e558a502c0ae56c0da234c9515dd2fd0`
- `NMTrustList.kext/Contents/Info.plist` SHA-256: `e049e5e16dd1835d24aaa86f6564291c155484af02625aa85422a6a89f3decbc` (`plutil -lint` OK)
- `NVMTLDriver.bundle/Contents/Info.plist` SHA-256: `a40b634f3f1283f6c4875648fc9855e210ccc3c9938f8cbdfbe7d28cdfef300a` (byte-identical to live)

---

## 4. ABI, Invariant & Offline Verifier Summary

| Gate | Result | Details |
| --- | --- | --- |
| `kKextBuild` (`src/phxbringup/v2/PhxV2Tables.h`) | **PASS** | `36` (unchanged) |
| `MAX_LABELS` (`tools/stage3_air_nir_poc/air_nir_frontend.c`) | **PASS** | `8192` |
| `libnullarc_air_nir.dylib` Release & Debug parity | **PASS** | Exact **6** exported symbols (`nm -gU`), exact **3** system libs (`otool -L`: `libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), `codesign --verify --strict` PASS |
| `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` | **PASS** | Exact **18** exported symbols incl. `_PhxVcnVtCreateInstance`, 3 byte-identical copies sharing 1 CDHash, `codesign --verify --strict` PASS |
| `PhxVcnVideoDecoder.bundle` | **PASS** | 5 clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM, `_PhxVcnVideoDecoder_CreateInstance` exported, `codesign --verify --deep --strict` PASS |
| `NVMTLDriver.bundle` & `NMTrustList.kext` | **PASS** | Both pass `codesign --verify --deep --strict`; exact **9** unique CDHashes across 11 trust images |
| `apply-wave6.sh` & `rollback-wave6.sh` | **PASS** | `bash -n` PASS; `--dry-run` PASS (`rc=0`, `staging_dir_unchanged: true`); atomic `renamex_np(RENAME_SWAP)` only; preserves `nvrm610.conf` inode `7384478` and 5-kext AuxKC; backup before swap; never auto-reboots |
| `tools/release/verify_wave6_staging.py --stage-dir /Users/Shared/nullarc-wave6-final-staging-20261219 --expect-trust-cdhashes 9 --json` | **PASS** | `passed: true`, `errors: []`, `manifest_record_count: 14`, `staging_dir_unchanged: true` |
| `tests/test_wave6_staging_checker.py` | **PASS** | `7/7` tests OK (including real `CMClassImplementations` codec & `_PhxVcnVideoDecoder_CreateInstance` export checks) |
| `tests/test_release_v080_pipeline.py` & `tools/build_release_bundle.py --synthetic-fixture --dry-run` | **PASS** | `63/63` tests OK; `verified_roundtrip: true`, `kext_build: 36`, `trust_cdhash_count: 9` |
| Live baseline post-check (read-only) | **UNCHANGED** | WindowServer PID `204`, `nvrm610.conf` inode `7384478`, live `NVMTLDriver` UUID `009D6216-A058-3A71-A338-405BFF5A9349`, live `libnullarc_air_nir.dylib` UUID `A3AE6F5C-798D-3357-9EED-9494701F73F4`, live `libphxvcnvt.dylib` UUID `5928AEC4-2E0C-3D6F-B992-F3E50CC47A6B`, live `NMTrustList.kext` CDHash `7e677ffac2155c458ed2bfd758374fa051644f9c` |

### Verifier Alignment Fix Included in This PR

While running `tools/release/verify_wave6_staging.py` (from PR `#134`) against the real offline-built
`PhxVcnVideoDecoder.bundle`, two schema mismatches were identified and fixed in
`tools/release/verify_wave6_staging.py` and `tests/test_wave6_staging_checker.py`:

1. `PhxVcnVideoDecoder.bundle/Contents/Info.plist` now parses `CMClassImplementations[*].CMMatchingInfo.VTCodecType`
   (and `VTIsHardwareAccelerated == true`), matching `src/vcn_plugin_bundle/Info.plist.in` and
   `tools/build_release_bundle.py` while keeping backwards-compatible fallbacks for legacy plist keys.
2. `PhxVcnVideoDecoder` now checks for `_PhxVcnVideoDecoder_CreateInstance` (the actual `CMFactoryFunction`
   exported by `src/vcn_plugin_bundle/phx_vcn_cm_plugin.c`), while `libphxvcnvt.dylib` / `libnmxvt.dylib` /
   `libnvencvt.dylib` continue to enforce exact 18 exports including `_PhxVcnVtCreateInstance`.
