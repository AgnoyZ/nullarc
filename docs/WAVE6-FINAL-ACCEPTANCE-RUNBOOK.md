# NullArc Wave 6 Final Live Acceptance Runbook (`v0.8.0` Gate)

> **Scope & Safety Gate:** This runbook defines the **exact ordered owner-approved live
> acceptance sequence** for the unified Wave 6 Final staging candidate (`origin/main`
> `bf4e0100`+, PR `#114`–`#129`) leading to `v0.8.0` release sign-off on Radeon 780M
> (`gfx1103`, macOS 26.7.2).
>
> **Offline automation never executes live steps.** No binary swap, AuxKC rebuild, GPU
> submission, or GitHub Release publication is performed automatically. Every live step
> below requires explicit owner execution, pre/post 7-fault guard verification, and an
> intact rollback path.

---

## Non-Negotiable Invariants Checked Throughout

- `kKextBuild == 36` in `PhxBringup.kext` (never bump to 37).
- `phxdebug=1` remains in OpenCore `boot-args` and synchronized with sealed `boot_args_sha256`.
- Strict AMFI remains enabled via `NMTrust.kext` + AuxKC `NMTrustList.kext` (exact **9**
  unique CDHashes across 11 trust images).
- Live `NVMTLDriver.bundle` is **never** overwritten or `codesign`'d in place (atomic
  same-volume `renamex_np(..., RENAME_SWAP)` only).
- `nvrm610.conf` hardlink inode MUST remain identical before and after every step.
- Wave32 compute interlock stays intact (`NVMTL_COMPUTE_WAVE_SIZE=32`, Wave32
  `RADV_PERFTEST` token, and exact bounded process names in `NVMTL_ALLOW_NN`).
- All 7 fault sysctls MUST have delta `0` and WindowServer PID MUST remain unchanged:
  `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
  `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`,
  `debug.phx_vcn_resets`.

---

## Step 0: Read-Only Live Baseline Capture

Record current live state without mutating any file or submitting any GPU workload:

```sh
kextstat | grep -E 'PhxBringup|PhxAccel|SMCPhxSensor|NMTrust'
ioreg -rn PhxBringup | head -n 40
ioreg -rn PhxAccel | head -n 40
sysctl debug.phx_build debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_errors debug.phx_vcn_resets
pgrep -x WindowServer
stat -f '%i %N' /Users/Shared/nvmtl/nvrm610.conf
```

**Gate:** `debug.phx_build == 36`, all 7 fault sysctls readable and baseline recorded,
WindowServer PID recorded, `nvrm610.conf` inode recorded.

---

## Step 1: Offline Staging Rebuild & Pre-Swap Verification

Rebuild the unified Wave 6 Final user-space staging directory (outside the repo, e.g.
`STAGE_DIR=/Users/Shared/nullarc-stage-wave6-final`) from `origin/main` (`bf4e0100`+):

1. Build `libnullarc_air_nir.dylib` (Phase 11 — exact 6 exports, 3 `/usr/lib` deps,
   `89.4%` Release / `89.1%` Debug 2D tex coverage, `99.7%` pure-2D, `48/113` graphics).
2. Build `libphxvcnvt.dylib` (PR `#121` `avc3`/`hev1` + NMXAccel-first, exact 18 exports)
   and copy byte-identically into `NVMTLDriver.bundle/Contents/MacOS/{libnmxvt,libnvencvt}.dylib`.
3. Build `NVMTLDriver.bundle` (PR `#121`, `#122`, `#127` G1 opt-in, `#128` tessellation
   hang fix, `#129` G2 3D opt-in) in staging only; sign in staging and confirm
   `codesign --verify --deep --strict`.
4. Build `vcn-plugin-bundle/PhxVcnVideoDecoder.bundle` (5 clear codecs, 0 DRM).
5. Generate preview `NMTrustList.kext` via
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` (exact 9 unique CDHashes).
6. Build probes: `metal_air_tex_probe`, `metal_native_render_g1_probe`,
   `native_render_g2_probe`, `metal_native_render_g2_probe`, and `bin/atomic_swap`.
7. Run the 100% offline staging & rollback dry-run checker:

```sh
nice -n 15 python3 -B tools/release/verify_wave6_staging.py \
  --stage-dir "$STAGE_DIR" --expect-trust-cdhashes 9 --json
```

**Gate:** exit `0`, `passed: true`, `errors: []`, `apply-wave6.sh --dry-run` &
`rollback-wave6.sh --dry-run` exit `0` with `staging_dir_unchanged: true`.

---

## Step 2: Backup & Atomic Swap (Owner-Approved Live Mutation)

Review `$STAGE_DIR/WAVE6-STAGING-MANIFEST.txt`, `$STAGE_DIR/apply-wave6.sh`, and
`$STAGE_DIR/rollback-wave6.sh`, then execute:

```sh
sudo bash "$STAGE_DIR/apply-wave6.sh" --apply
```

The script MUST:
1. Back up live `NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`, `libphxvcnvt.dylib`,
   `NMTrustList.kext`, and `AuxiliaryKernelExtensions.kc` with SHA-256 checksums.
2. Swap staged signed binaries atomically via same-volume `renamex_np(..., RENAME_SWAP)`.
3. Install the 9-CDHash `NMTrustList.kext` atomically and rebuild AuxKC with `kmutil create`,
   preserving all 5 required kexts (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`,
   `PhxAccel`, `NMTrustList`).
4. Verify `nvrm610.conf` inode unchanged and WindowServer PID unchanged. Do **not** auto-reboot.

---

## Step 3: Post-Swap 7-Fault Guard Check

Re-read all 7 fault sysctls, WindowServer PID, and `nvrm610.conf` inode immediately after
Step 2 (and after every subsequent live step):

```sh
sysctl debug.phx_build debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_errors debug.phx_vcn_resets
pgrep -x WindowServer
stat -f '%i %N' /Users/Shared/nvmtl/nvrm610.conf
```

**Gate:** every fault sysctl delta == `0`, `debug.phx_build == 36`, WindowServer PID unchanged,
`nvrm610.conf` inode unchanged. Any violation triggers immediate Step 12 rollback.

---

## Step 4: Compatibility Matrix Dry-Run & Gated Live Suite

Run dry-run first (0 GPU submissions), then owner-gated live run:

```sh
nice -n 15 python3 -B tools/nullarc_compat_matrix.py --dry-run --format json --output /tmp/wave6_compat_dry.json

# Live (requires Wave32 interlock env + explicit acknowledgement):
NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
  python3 -B tools/nullarc_compat_matrix.py --run --i-understand-live-gpu \
    --suite all --format json --output /tmp/wave6_compat_live.json
```

**Gate:** 0 unexpected failures, 0 fault sysctl drift, WindowServer PID unchanged.

---

## Step 5: AIR→NIR Phase 11 2D Texture Probe (`NVMTL_AIR_COMPILER_TEX=1`)

1. **Control (default-OFF):** run with `NVMTL_AIR_COMPILER_TEX` unset / `0` and confirm
   `tex_copy_f32` and `tex_sample_f32` pass on the fail-closed fallback path:
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=0 \
     "$STAGE_DIR/bin/metal_air_tex_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_air_tex_control.txt
   ```
2. **Opt-in (`NVMTL_AIR_COMPILER_TEX=1`):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 \
     "$STAGE_DIR/bin/metal_air_tex_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_air_tex_optin.txt
   ```

**Gate:** `tex_copy_f32` exact `4096/4096` (`max_delta=0.000000`), `tex_sample_f32` PASS
within tolerance, `compile_failures=0`, 7-fault guard delta == `0`.

---

## Step 6: Native Render G1 Metal Opt-In Probe (PR `#127`)

1. **Control (RADV default):** run with `NVMTL_RENDER_BACKEND` unset:
   ```sh
   "$STAGE_DIR/bin/metal_native_render_g1_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_g1_metal_control.txt
   ```
2. **Opt-in (exact process allowlist + Graphics ABI v2):**
   ```sh
   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe \
   NVMTL_AIR_GRAPHICS_COMPILER=nir \
     "$STAGE_DIR/bin/metal_native_render_g1_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_g1_metal_optin.txt
   ```

**Gate:** `solid_quad`, `textured_quad`, and `rounded_rect_clip` (`g1b_fallback=radv`) all
`4096/4096` exact PASS, 7-fault guard delta == `0`, WindowServer PID unchanged.

---

## Step 7: Native Render G2 3D Probes (PR `#124` + PR `#129`)

1. **Standalone G2 IP_GFX 3D probe (`tools/native_render_g2_probe.c`):**
   ```sh
   "$STAGE_DIR/bin/native_render_g2_probe" --dry-run
   "$STAGE_DIR/bin/native_render_g2_probe" --live --suite --i-understand-live-gpu \
     | tee /tmp/wave6_g2_standalone.txt
   ```
2. **Metal G2 3D opt-in probe (`tools/metal_native_render_g2_probe.m`, control then opt-in):**
   ```sh
   "$STAGE_DIR/bin/metal_native_render_g2_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_g2_metal_control.txt

   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe \
   NVMTL_RENDER_G2=1 NVMTL_AIR_GRAPHICS_COMPILER=nir \
     "$STAGE_DIR/bin/metal_native_render_g2_probe" --live --i-understand-live-gpu \
     | tee /tmp/wave6_g2_metal_optin.txt
   ```

**Gate:** all 4 standalone scenes (`3d-indexed-triangle-color`, `3d-depth-occlusion`,
`3d-mrt2-dual-color`, `3d-fallback-rejection`) PASS with 0 leaked BOs; all 5 Metal scenes /
6 checks (`vbo_triangle`, `indexed_quad_u16`, `indexed_quad_u32`, `depth_d32f_overlap`,
`stencil_mrt`, `failclosed_d16_depth`) PASS `4096/4096` exact; 7-fault guard delta == `0`.

---

## Step 8: VCN 4.0.2 `avc3`/`hev1` & 4K Main10 P010 GPUVM Check (PR `#121`)

Verify VideoToolbox `avc3` / `hev1` routing and 4K Main10 P010 GPUVM decode with
`debug.phx_vcn_gpuvm=1` (opt-in):

- Confirm `debug.phx_vcn_decodes` increments on `avc3`, `hev1`, `hvc1`, `avc1`, and `av01`
  test streams.
- Confirm `debug.phx_vcn_errors` delta == `0`, `debug.phx_vcn_resets` delta == `0`, and
  `bo_drain == 0` (no leaked GPUVM BOs).

---

## Step 9: Controlled Tessellation Safety Check (Post-PR `#128`)

1. Confirm offline tessellation gates are green before any live dispatch:
   ```sh
   nice -n 15 make -j2 test-nmplugin-tess-synth test-nmplugin-tess-wiring
   ```
2. Capture pre-run 7-fault sysctl snapshot (specifically `debug.phx_hang_kills` and
   `debug.phx_soft_resets`).
3. Run the controlled tessellation verification workload against the newly swapped
   `NVMTLDriver.bundle` (shared GPU path — no app blocklist, no CPU fallback).
4. Capture post-run 7-fault snapshot and record `/tmp/wave6_tess_gate.txt`.

**Gate:** `debug.phx_hang_kills` delta == `0`, `debug.phx_soft_resets` delta == `0`, all 7
fault sysctls delta == `0`, WindowServer PID unchanged. Any hang or fault triggers Step 12
immediate rollback.

---

## Step 10: Benchmark Capture & Dashboard Generation

Aggregate all captured Wave 6 Final probe reports into sanitized Markdown, HTML+SVG, and JSON:

```sh
nice -n 15 python3 -B tools/nullarc_bench_dashboard.py \
  --inputs /tmp/wave6_compat_live.json \
  --release-name v0.8.0-wave6-final \
  --air-nir-report /tmp/wave6_air_tex_optin.txt \
  --g1-metal-report /tmp/wave6_g1_metal_optin.txt \
  --g2-report /tmp/wave6_g2_standalone.txt \
  --g2-report /tmp/wave6_g2_metal_optin.txt \
  --tess-gate-report /tmp/wave6_tess_gate.txt \
  --fail-on-regression 5.0 \
  --out-md /tmp/wave6_final_dashboard.md \
  --out-html /tmp/wave6_final_dashboard.html \
  --out-json /tmp/wave6_final_dashboard.json
```

**Gate:** exit `0`, `passed: true`, `has_any_fault_drift: false`, zero PII tokens.

---

## Step 11: `v0.8.0` Release Gate (Offline Assembly + Owner Sign-Off)

Assemble and verify the deterministic `v0.8.0` release bundle (do **NOT** run
`gh release create` until owner explicitly signs off):

```sh
nice -n 15 python3 -B tools/build_release_bundle.py \
  --version v0.8.0 \
  --stage-dir "$RELEASE_STAGE_DIR" \
  --out-dir "$RELEASE_OUT_DIR" \
  --expect-trust-cdhashes 9 \
  --check-privacy-audit \
  --json
```

Verify:
- `kext_build == 36`, `trust_cdhash_count == 9`, `verified_roundtrip == true`.
- `libnullarc_air_nir.dylib` exact 6 exports / 3 `/usr/lib` deps.
- `libphxvcnvt.dylib` exact 18 exports; `PhxVcnVideoDecoder.bundle` 5 clear codecs / 0 DRM.
- `privacy_audit.py` **0 violations**.
- Update `docs/RELEASE-v0.8.0-DRAFT.md` with actual observed live numbers only after Steps 2–10
  pass, then obtain explicit owner approval before tagging `v0.8.0` or publishing a release.

---

## Step 12: Immediate Rollback Command

If **any** step encounters a pixel mismatch, non-zero fault sysctl delta, hang kill, BO leak,
or WindowServer PID change, abort immediately and run:

```sh
sudo bash "$STAGE_DIR/rollback-wave6.sh" --apply
```

Verify post-rollback:
- WindowServer PID unchanged and `nvrm610.conf` inode unchanged.
- Prior live `NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`, `libphxvcnvt.dylib`, and
  `NMTrustList.kext` UUIDs/CDHashes restored and 5-kext AuxKC rebuilt cleanly.
- If macOS cannot reach the desktop, boot into macOS Recovery Terminal and use the
  zero-dependency rescue script:
  ```sh
  sh tools/recovery-rescue.sh --safe-mode --apply
  sh tools/recovery-rescue.sh --restore-backup --apply
  ```
