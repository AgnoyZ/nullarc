# Wave 6 — AIR 2D Texture (`T#+S#`) Runtime Wiring, Metal API Probe & Offline Staging

**Status: Superseded for Wave 6 Final by [`docs/WAVE6-FINAL-STAGING-1AA491DF.md`](WAVE6-FINAL-STAGING-1AA491DF.md) (`origin/main` `1aa491df`, PR #114–#134).**
Earlier unified Wave 6 offline staging baseline (0 GPU submissions, 0 live-system mutations):
Branch: `AgnoyZ/wave6-unified-staging-4e9b91fe` (Item 168 / P3-3), based on `origin/main` `4e9b91fe`
(PR #114–#123, including PR #121 VCN hardening and PR #122 AIR 2D texture runtime).
Date: 2026-12-19.

This document records the Wave 6 delta, the end-to-end `NVMTL_AIR_COMPILER_TEX=1` runtime wiring in
`NVMTLDriver`, the PR #121 `avc3`/`hev1` VCN routing and NMXAccel-first sandbox hardening, the
standalone Metal API 2D texture probe (`tools/metal_air_tex_probe.m`), and the unified offline
user-space staging/rollback contract rebuilt at `4e9b91fe`. **No live file was modified and no device was opened**
(`NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI,
`nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched by this work).

---

## 1. Wave 6 delta

| PR | Scope | Contribution to Wave 6 |
| --- | --- | --- |
| #114 | Render G1 pre-live hardening | GFX11 VRS reset, split VS/PS UBO BDA, `SPI_TMPRING_SIZE`, live guard |
| #115 | Render G2 3D pipeline prototype | Standalone GFX11 3D pipeline (DB, VBO/IBO, MRT), offline only |
| #116 | Stage 3 Graphics ABI v2 (Item 157) | Additive VS/PS ABI v2 (3 more exported symbols, 6 total; compute ABI v1 unchanged) |
| #117 | Render G1 hardware ABI fixes (Item 158) | NGG-VS SGPR prefix, PS alpha_func, `GE_PC_ALLOC`, split `RELEASE_MEM` |
| #118 | Stage 3 Phase 10 opt-in 2D texture (Item 160) | Additive `NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES` + `NULLARC_AIR_NIR_SLOT_DESC_TABLE`; loader `NVMTL_AIR_COMPILER_TEX=1` gate; `T#`/`S#` metadata export; front-end gather/wide-vector lowering |
| #119 | Render G1 Scene 3 SPI fix | `SPI_PS_INPUT_ENA` invariant and Scene 3 PS ISA |
| #120 | v0.8.0 release bundler gates | `nullarc-release-manifest/2`, exact 9-CDHash parity, AIR-NIR ABI and 18-export VCN gates, deterministic round-trip |
| #121 | VCN browser hardening (Item 163) | `NMXVT_Register` registers `avc3`/`hev1`; routing/decoder in-band parameter sets; NMXAccel-first sandbox opens |
| #122 | Wave 6 AIR 2D texture (Item 162 / P2-2) | Driver-side AIR 2D texture runtime glue, Metal API probe, initial offline Wave 6 staging docs |
| #123 | Wave 4–6 benchmark dashboard | Dashboard expansion for Wave 4–6 subsystems and 7-fault guard (offline only) |
| **this PR** | **Item 168 / P3-3** | **Unified Wave 6 offline staging rebuild at `4e9b91fe`: driver + AIR-NIR dylib + rebuilt VCN plugin dylibs + 9-CDHash trust preview + refreshed manifest/rollback contract** |

Wave 6 adds the missing runtime bridge between Phase 10's `nvmtl_air_nir_loader` texture metadata and the
native compute async runtime, adds the PR #121 VCN `avc3`/`hev1` registration and sandbox-open hardening,
then packages the release dylib, driver bundle, VCN plugin dylibs, trust-list preview, and probe for a
future, separately-approved live trial.

---

## 2. End-to-end `NVMTL_AIR_COMPILER_TEX=1` runtime wiring

### 2.1 Audit result

Before this PR, `NVMTLObjects.m` / `NVMTLDevice.m` already fed translator-produced AIR LLVM IR to
`nvmtl_air_nir_loader`, recorded texture/sampler bindings via `nvmtl_vk_native_rec_note_texture/sampler`,
and selected the AIR path per compute pipeline once `NVMTL_AIR_COMPILER_TEX=1` was set. The loader already
carried `has_textures`, `desc_table_sgpr_offset`, and `tex_slots[]`, but the **runtime glue was missing**:

1. `nvmtl_vk.c`'s native AIR plan builder rejected every `p->native_textures` pipeline.
2. The native async runtime (`nvmtl_native_async.{h,c}`) validated/encoded AIR layouts only for buffers and
   scalars: it had no descriptor-table slots, no `T#`/`S#` table writer, no texture BO staging, and its
   address gate/layout validator ignored texture slots.

### 2.2 Glue implemented (fail-closed, default OFF)

- **`src/nmplugin/nvmtl_vk.c`** — `nvmtl_vk_native_air_plan_build()` now accepts pipelines with 2D
  textures/samplers only when `nvmtl_air_nir_textures_enabled()` is true (`NVMTL_AIR_COMPILER_TEX=1`
  exact), validates AIR metadata against the recorded Metal texture/sampler descriptors and pipeline
  Set-0 masks (`read` requires `tex|stex`, `access::write` requires `stex`, samplers require `samp`),
  and fills `plan->air.tex_slots[]`. `nvmtl_vk_native_commit()` stages AIR-referenced textures into host
  buffers with writeback only for AIR write slots and cleans up on any failure; texture dispatches are
  counted in AIR texture telemetry.
- **`src/nmplugin/nvmtl_native_async.{h,c}`** — extends `nvmtl_native_async_air_layout` with
  `has_textures`, `n_textures`, `n_samplers`, `desc_table_sgpr_offset`, `desc_table_bytes`,
  `n_tex_slots`, and `tex_slots[32]` (`texture_2d` / `sampler`, Metal index, 32-byte table offset,
  access-write flag, staged buffer index, format/dims/pitch/sampler metadata). Adds strict layout and
  descriptor validation, descriptor-table BO ownership/bounds/poison/alignment checks, texture binding
  arena checks (256-byte VA alignment + backing size), and PM4 `T#`/`S#` encoding at each slot's
  32-byte table offset via `nvmtl_pm4_write_gfx11_tex2d_linear` and `nvmtl_pm4_write_gfx11_sampler`.
  Direct layouts place the table pointer VA in `USER_DATA[desc_table_sgpr_offset:...]`; argument-table
  layouts use `USER_DATA[0:1]` for the argument table and `USER_DATA[2:3]` for the descriptor table
  (`user_sgpr_count = 4`).
- **`src/nmplugin/nvmtl_air_nir_loader.c`** — `validate_layout()` now validates texture/sampler metadata:
  `desc_table_bytes == n_tex_slots * 32`, aligned non-overlapping 32-byte slots inside the table,
  valid slot kind/access flags, texture/sampler counts matching the slot enumeration, and direct/arg
  `desc_table_sgpr_offset` consistency (`USER_DATA` slot offset + 2 user SGPRs).
- **`NVMTLObjects.m`** required no change: pipeline creation already consumes the loader descriptor metadata
  and dispatch recording already routes AIR texture pipelines to the native commit path.

### 2.3 AIR descriptor table layout

The AIR program argument metadata places 2D texture and sampler descriptors at 32-byte table strides
(`table_byte_off = metadata_index * 32`): a `T#` occupies 8 dwords (32 B) and an `S#` occupies 4 dwords
at its 32-byte slot base. The runtime builds descriptors directly at that offset inside the VMID B
descriptor-table BO (1024-byte table stride per table slot) and does **not** use the RADV two-pass
mixed-table layout. All validation (format support, 256-byte row-pitch and VA alignment, bounds, sampler
feature limits, Set-0 mask coverage) runs before PM4 emission and fails closed to the existing native
Set-0 / RADV fallback on any mismatch.

### 2.4 Invariants preserved

- `NVMTL_AIR_COMPILER_TEX` unset or any value other than exact `"1"` keeps textures **off**: loaders
  refuse before `dlopen` (`unsupported_fallbacks`, `compile_failures=0`) and native AIR texture plans are
  never built (zero behavior change on the default path).
- `kKextBuild` remains `36`; `src/phxbringup/PhxBringup.cpp`, `nvmtl_native_render_g2.*`, and
  `tools/stage3_air_nir_poc/air_nir_frontend.c` are untouched.
- Wave32 compute interlock is preserved: every live Metal compute run must keep
  `NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST` carrying the Wave32 token, with scoped
  `NVMTL_ALLOW_NN` only when required.

---

## 3. Standalone Metal API 2D texture AIR probe

`tools/metal_air_tex_probe.m` is a self-contained, MIT-licensed Objective-C CLI that compiles two real
MSL compute kernels through public `[MTLDevice newLibraryWithSource:...]` and runs them on a deterministic
`64x64` `RGBA32Float` texture (a format supported by the GFX11 `T#` encoder: `VK_FORMAT_R32G32B32A32_SFLOAT`
→ `NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT`):

| Kernel | Binding shape | Verification |
| --- | --- | --- |
| `tex_copy_f32` | `texture2d<float, access::read> [[texture(0)]]`, `device float4 *dst [[buffer(0)]]`, `constant uint2 &dims [[buffer(1)]]` | Bit-exact `4096/4096` pixels, `max_delta=0` |
| `tex_sample_f32` | `texture2d<float, access::sample> [[texture(0)]]`, `sampler [[sampler(0)]]`, same buffers | Linear clamp-to-edge sampler at pixel centers; passes within `1e-3` absolute tolerance and reports exact count |

CLI contract:

- `--help` — print usage, exit 0, zero Metal calls.
- `--dry-run` — print planned kernels, texture format/dimensions, pixel count, and active
  `NVMTL_COMPUTE_BACKEND`, `NVMTL_AIR_COMPILER`, `NVMTL_AIR_COMPILER_TEX`, `NVMTL_COMPUTE_WAVE_SIZE`
  values; prints `gpu_calls=0`; exit 0; zero Metal calls.
- `--live` — refused with exit 3 and `gpu_calls=0 state=refused` unless `--i-understand-live-gpu` is also
  supplied; with both flags runs the two dispatches and prints per-kernel `PASS/FAIL`, `pixels`, `exact`,
  `max_delta`, `elapsed_ms`, and a `summary:` line.
- Exit codes: `0` pass/help/dry-run, `1` kernel verification failure, `2` usage error, `3` live refused
  without acknowledgement, `4` Metal setup/runtime failure.

The probe never installs, swaps, signs, or reloads any driver bundle and has no references to live system
paths or kernel-cache tools.

---

## 4. Verification procedure

### 4.1 Offline gates (performed for this PR; zero GPU)

```sh
# Unit tests (ASan + UBSan, -Wall -Wextra -Werror)
nice -n 15 make -j2 build/tests/test_air_nir_loader build/tests/test_native_compute_backend
nice -n 15 build/tests/test_air_nir_loader
nice -n 15 build/tests/test_native_compute_backend

# Mesa integration gates (release Mesa tree, no GPU)
MESA_DIR="$MESA_DIR" MESA_BUILD="$MESA_BUILD" \
  nice -n 15 python3 -B tests/test_stage3_phase10_tex_cov.py
MESA_DIR="$MESA_DIR" MESA_BUILD="$MESA_BUILD" \
  nice -n 15 python3 -B tests/test_stage3_graphics_abi_v2.py

# Offline probe test (compiles probe, checks --help/--dry-run/--live refusal; zero Metal calls)
nice -n 15 python3 -B tests/test_metal_air_tex_probe.py

# VCN hardening and v0.8.0 release-pipeline gates
nice -n 15 python3 -B tests/test_vcn_browser_hardening.py
nice -n 15 python3 -B tests/test_release_v080_pipeline.py
nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json

# Driver build (0 new warnings) + privacy audit
nice -n 15 sh src/nmplugin/build.sh
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

During these gates the staging release dylib is verified with:
`nm -gU` = exact 6 ABI symbols; `otool -L` = exact 3 system libraries
(`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`). The rebuilt VCN plugin binary is verified with
`nm -gU` = exact 18 exports (including `_PhxVcnVtCreateInstance`) and `codesign --verify --strict`.
The trust-list preview is verified to contain exactly 9 unique CDHashes across 11 images with
`plutil -lint`.

### 4.2 Future live opt-in procedure (NOT executed in this PR; requires explicit owner approval)

Only after reviewing the staging manifest and scripts, with a fresh backup/rollback path:

1. Run the control first: unset `NVMTL_AIR_COMPILER_TEX` (or set `0`) with
   `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_COMPUTE_WAVE_SIZE=32` and the Wave32
   `RADV_PERFTEST` token; confirm the probe reports bit-exact outputs and texture kernels stay on the
   existing fail-closed fallback path (`dispatches_air_nir` unchanged for textures).
2. Run the opt-in probe:
   `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 NVMTL_COMPUTE_WAVE_SIZE=32`
   plus the Wave32 `RADV_PERFTEST` token, invoking the staged probe with `--live --i-understand-live-gpu`.
3. Check per-kernel telemetry (`tex_copy_f32` bit-exact `4096/4096`; `tex_sample_f32` within tolerance),
   `dispatches_air_nir` / AIR texture counters, all `debug.phx*` fault counters (`0`), WindowServer PID
   unchanged, `nvrm610.conf` inode unchanged, and zero-copy gates `1/1/1/1/1`.
4. Any mismatch, fault counter increment, or WindowServer PID change triggers immediate execution of the
   reviewed rollback script; no reboot is performed automatically.

---

## 5. Unified offline Wave 6 user-space staging package (`4e9b91fe`)

The staging package is assembled **outside the repository** (not committed) under a dedicated staging
directory, refreshed cleanly from `origin/main` `4e9b91fe` (PR #114–#123). It contains:

- `libnullarc_air_nir.dylib` — release build from `4e9b91fe` (`MESA_BUILD=$MESA_DIR/build`, Mesa-min
  `0001`-only host tree), ad-hoc signed, exact 6 exports, exact 3 system dependencies, plus a Debug
  `build-dbg` build for parity recording when available.
- `libphxvcnvt.dylib` (with byte-identical `libnmxvt.dylib` / `libnvencvt.dylib` copies) — rebuilt from
  `4e9b91fe` (`src/nmplugin/build-phxvcnvt.sh`), containing PR #121 `avc3`/`hev1` registration and
  routing hardening, ad-hoc signed (`com.nullarc.phxvcnvt`), exact 18 exported symbols including
  `_PhxVcnVtCreateInstance`.
- `NVMTLDriver.bundle/` — read-only copy of the live Wave 5B bundle with `Contents/MacOS/NVMTLDriver`
  replaced by the `4e9b91fe` build (PR #121 + PR #122) and nested `Contents/MacOS/libnmxvt.dylib` /
  `libnvencvt.dylib` replaced by the rebuilt VCN plugin; `Info.plist`, `libnvmtl_translate.dylib` and
  `air-runtime/*` remain byte-identical to live. The staging bundle is re-signed ad-hoc in staging only
  (identifier `com.nullmoth.NVMTLDriver`) and passes `codesign --verify --deep --strict`.
- `vcn-plugin-bundle/PhxVcnVideoDecoder.bundle` — offline rebuild from
  `src/vcn_plugin_bundle/build_bundle.sh` (5 clear codecs, 0 DRM), verified byte-identical to the live
  baseline binary and `Info.plist`.
- `bin/metal_air_tex_probe`, `bin/atomic_swap` (+ `src/atomic_swap.c`) — compiled probe and
  same-volume `renamex_np(RENAME_SWAP)` helper.
- `NMTrustList.kext/` — **preview only** trust-list bundle generated from the staged GPU tree plus
  unchanged live baseline images with `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`,
  covering the exact **9 unique CDHashes across 11 images** (driver, translate/runtime, rebuilt VCN
  copies sharing one CDHash, `libLLVM`, `libzstd`, Vulkan/RADV, `libnullarc_air_nir.dylib`, and the
  unchanged video decoder).
- `WAVE6-STAGING-MANIFEST.txt` — old vs staged UUID / CDHash / SHA-256 for every changed binary,
  trust-list preview entries, offline verification logs, and baseline live invariants.
- `apply-wave6.sh` and `rollback-wave6.sh` — ready-to-review scripts (`bash -n` validated, **never
  executed**). Both default to `--dry-run`; `--apply` requires root. All live binary swaps (including
  `NVMTLDriver.bundle` with nested `libnmxvt`/`libnvencvt`, `libnullarc_air_nir.dylib`, and
  `nvmtl/libphxvcnvt.dylib`) use same-volume `renamex_np(RENAME_SWAP)`.

### 5.1 Staged artifact identities (`4e9b91fe`)

| Artifact | UUID | CDHash | SHA-256 |
| --- | --- | --- | --- |
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `DEF95A36-592E-3B1C-A7E8-9B861184C179` | `6a7e5bc71a2f2b5d689341923b4d1faa1ba66629` | `9e557afd30ad9d1918c490cadc56611d992fab3d027cab87da5d6e2a80d3d9d6` |
| `libnullarc_air_nir.dylib` (release) | `240133A9-ABE2-3BAA-8906-E590D1ED7AF2` | `0f71340f38368e5dc7123a2c8c7bf7db9275238b` | `8240f8ac8fef94d8bb47c7994060664fa8c5e7e3ecd2ba4fcaa9ee364aac9d29` |
| `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` | `D4F8CB50-79B6-3E27-B577-6D62E65427DA` | `44377e776c4d9592ad8a43102dbae03b127e59ad` | `7aba74a4173fa93be9ee00d286fb13b7653b194cd6158de9115021b4e403ec0a` |
| `debug-parity/libnullarc_air_nir.build-dbg.dylib` | `1B36E900-F605-392E-8CE8-1D2184DA6E19` | `d15425cb108ad7de628f092d275c728e1028d579` | `2d2f993b535167d47de9e76707727e05ad9610cddfad776b76080b3941a86953` |
| `NMTrustList.kext` preview (9 unique CDHashes / 11 images) | — | `5cdb9613439a12e51511a0c7138d51d0bc71970c` | Info.plist `a393be3abbba43dc0be9a1f7485e7add3cf9a8575c8ee41d7483c2c444ef93c6` |

Staged trust-list preview CDHashes: **new** driver `6a7e5bc71a2f2b5d689341923b4d1faa1ba66629`,
`libnullarc_air_nir.dylib` `0f71340f38368e5dc7123a2c8c7bf7db9275238b`, VCN
`44377e776c4d9592ad8a43102dbae03b127e59ad` (shared by `libnmxvt.dylib`, `libnvencvt.dylib`, and
`libphxvcnvt.dylib`); **unchanged live baseline** translate `7a3d5b10ace6c3d21d6d02c54c851f1e5528d462`,
`libLLVM` `cc6e91c737330392ed8e5c111495866d2b4975c4`, `libzstd` `eb0b2195688537171afec10e8442b0beca54f516`,
`libvulkan.1.4.362` `76382ae84de9b3f51308d889e47f38c6d50ede2f`, `libvulkan_radeon`
`8b3c737ffbab111c3f9c95ba81c14a5f0c985219`, `PhxVcnVideoDecoder` `ed3251db5b7808d59254887acfb0166a6d5e67c0`.
Live baseline invariants recorded read-only and unchanged: WindowServer PID `204`, `nvrm610.conf` inode
`7384478`, live `NVMTLDriver` UUID `009D6216-A058-3A71-A338-405BFF5A9349`, live
`libnullarc_air_nir.dylib` UUID `A3AE6F5C-798D-3357-9EED-9494701F73F4`, live VCN plugin UUID
`5928AEC4-2E0C-3D6F-B992-F3E50CC47A6B`, live `PhxVcnVideoDecoder` UUID `65EF6591-E6A4-34AD-85DD-211F13359EE2`
and live `NMTrustList.kext` CDHash `7e677ffac2155c458ed2bfd758374fa051644f9c`.

---

## 6. Fail-closed rollback contract

- **No live mutation by default:** `apply-wave6.sh` and `rollback-wave6.sh` do nothing without `--apply`
  and refuse `--apply` unless running as root. Neither script reboots.
- **Atomic replacement only:** live replacements use same-volume `renamex_np(..., RENAME_SWAP)` via a
  compiled helper (`NVMTLDriver.bundle` — carrying nested `libnmxvt.dylib`/`libnvencvt.dylib` —
  `libnullarc_air_nir.dylib`, `nvmtl/libphxvcnvt.dylib`, and `NMTrustList.kext`); live bundles are never
  overwritten or signed in place.
- **Backup first:** `--apply` copies the current live `NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`,
  `nvmtl/libphxvcnvt.dylib`, `NMTrustList.kext`, and `AuxiliaryKernelExtensions.kc` into a timestamped
  `/private/var/db/...` backup directory with checksums and a generated restore manifest before any swap.
- **Trust + AuxKC regeneration:** after swapping the signed staged driver/dylib/VCN plugin, the signed
  9-CDHash `NMTrustList.kext` preview (`com.nullarc.NMTrustList`) is installed atomically, and AuxKC is
  rebuilt with `kmutil create` and verified to preserve all 5 required kexts
  (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`, `PhxAccel`, `NMTrustList`) before atomic publish.
- **Preserve hardlinks and identity:** `nvrm610.conf` is never replaced or rewritten (inode `7384478`
  check); `PhxBringup` remains build `36`; EFI, NVRAM, SIP, and AMFI are never touched.
- **Rollback:** restores the backed-up Wave 5B `NVMTLDriver` (UUID `009D6216-A058-3A71-A338-405BFF5A9349`),
  prior `libnullarc_air_nir.dylib` (UUID `A3AE6F5C-798D-3357-9EED-9494701F73F4`), live-baseline VCN plugin
  `libphxvcnvt.dylib`/`libnmxvt.dylib`/`libnvencvt.dylib` (UUID `5928AEC4-2E0C-3D6F-B992-F3E50CC47A6B`),
  and prior `NMTrustList.kext` via atomic swaps, rebuilds the 5-kext AuxKC, and verifies WindowServer PID
  and `nvrm610.conf` inode are unchanged.
- **Default-off guarantee:** removing `NVMTL_AIR_COMPILER_TEX=1` disables all AIR 2D texture paths with
  zero behavioral change on the existing native Set-0 / RADV fallback, regardless of installed binaries.
