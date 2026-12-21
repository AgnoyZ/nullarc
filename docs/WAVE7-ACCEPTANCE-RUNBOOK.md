# NullArc Wave 7 Live Acceptance Runbook (`v0.9.0` Gate)

> **Scope & Safety Gate:** This runbook defines the **exact ordered owner-approved live
> acceptance sequence** for the Wave 7 (`v0.9.0`) candidate (`origin/main` `07e018b5`+,
> PR `#156`–`#162` plus the Wave 7C lanes) on Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2).
>
> **Offline automation never executes live steps.** No binary swap, AuxKC rebuild, GPU
> submission, EFI edit, or GitHub Release publication is performed automatically. Every live
> step below requires explicit owner execution, pre/post 7-fault guard verification, and an
> intact rollback path. Offline gates and synthetic fixtures never substitute for live
> hardware acceptance evidence — record observed numbers only after the step actually passes.

---

## Non-Negotiable Invariants Checked Throughout

- `kKextBuild == 36` in `PhxBringup.kext` (never bump to 37).
- Zero-`phxdebug=1` in-kernel boot baseline (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`). Legacy `mesboot` hosts must keep `phxdebug=1`
  synchronized with the sealed `boot_args_sha256` startup configs.
- Strict AMFI remains enabled via `NMTrust.kext` + AuxKC `NMTrustList.kext` (exact **9**
  unique CDHashes across 11 trust images).
- Live `NVMTLDriver.bundle` is **never** overwritten or `codesign`'d in place (atomic
  same-volume `renamex_np(..., RENAME_SWAP)` only).
- `nvrm610.conf` hardlink inode MUST remain identical before and after every step; any edit
  is strictly in-place and preserves the inode.
- Wave32 compute interlock stays intact (`NVMTL_COMPUTE_WAVE_SIZE=32`, Wave32
  `RADV_PERFTEST` token, and exact bounded process names in `NVMTL_ALLOW_NN`).
- All 7 fault sysctls MUST have delta `0` and WindowServer PID MUST remain unchanged:
  `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
  `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`,
  `debug.phx_vcn_resets`.
- Export the Wave32 interlock on every live compute / Metal / VCN probe:
  ```sh
  export NVMTL_COMPUTE_WAVE_SIZE=32
  export RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}"   # value from the live nvrm610.conf / owner baseline
  ```

---

## Pre-Flight: Offline Gates (Owner-Run, Zero Live Mutations)

Run these offline gates before building the staging candidate:

```sh
nice -n 15 python3 -B tests/test_wave7_staging.py
nice -n 15 python3 -B tools/release/verify_wave7_staging.py --self-test --json
nice -n 15 python3 -B tests/test_build_release_bundle.py
nice -n 15 python3 -B tools/release/verify_wave6_staging.py --synthetic-fixture --dry-run --json
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py
```

**Gate:** every command exits `0`, offline CI reports 0 FAIL / 0 TIMEOUT / 0 SKIPPED, and
`privacy_audit.py` reports 0 violations.

---

# Phase A — User-Land-Only Atomic Swap (No Reboot)

Phase A swaps only the user-land bundle/dylibs/plugin/trust-list and rebuilds AuxKC. It
requires **no reboot** and **never touches EFI, `PhxBringup.kext`, NVRAM, SIP, or AMFI**.

## Step 0: Read-Only Live Baseline Capture

Record current live state without mutating any file or submitting any GPU workload:

```sh
kextstat | grep -E 'PhxBringup|PhxAccel|SMCPhxSensor|NMTrust|PhxCPPC'
ioreg -rn PhxBringup | head -n 40
ioreg -rn PhxAccel | head -n 40
sysctl debug.phx_build debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_errors debug.phx_vcn_resets \
       debug.phx_vcn_gpuvm debug.phx_cppc_epp
pgrep -x WindowServer
stat -f '%i %N' /Users/Shared/nvmtl/nvrm610.conf
```

**Gate:** `debug.phx_build == 36`, all 7 fault sysctls readable and baseline recorded,
WindowServer PID recorded, `nvrm610.conf` inode recorded.

## Step A1: Offline User-Land Staging Build & Pre-Swap Verification

Rebuild the Wave 7 user-land staging directory (outside the repo, e.g.
`STAGE_DIR=/Users/Shared/nullarc-wave7-staging`) from `origin/main` (`07e018b5`+):

1. Build `NVMTLDriver.bundle` (P12-1 hot-path caches/elision, P10-1 Compute P3 dispatch,
   P10-3a VMID-B import + shadow diff, P11-1 Phase 15 opt-in loader wiring) in staging only;
   sign in staging and confirm `codesign --verify --deep --strict`.
2. Build `libnullarc_air_nir.dylib` (P11-1 Phase 15 opt-in FC/ArgBuf/3D-Cube loader
   unblocking — exact 6 exports, 3 `/usr/lib` deps, Graphics ABI v2 unchanged).
3. Build `libphxvcnvt.dylib` (P12-2 IOSurface zero-copy output, exact 18 exports) and copy
   byte-identically into `NVMTLDriver.bundle/Contents/MacOS/{libnmxvt,libnvencvt}.dylib`.
4. Build `vcn-plugin-bundle/PhxVcnVideoDecoder.bundle` (exact 5 default clear codecs:
   `avc1`, `avc3`, `hvc1`, `hev1`, `av01`; 0 DRM; `vp09` excluded from the default bundle).
5. Optional: stage `libnvmtl_translate.dylib` (exact 19 exports incl.
   `_nvmtl_translate_set_vertex_amplification_count`) if the translator candidate is part of
   the candidate under test.
6. Generate preview `NMTrustList.kext` via
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` (exact 9 unique CDHashes).
7. Build probes (`build/tools/`): `metal_native_compute_p3_probe`,
   `metal_native_render_g1_probe`, `metal_native_render_g1_compositor_probe`,
   `metal_native_render_g2_probe`, `metal_air_tex_probe`, `native_compute_metal_e2e`, plus
   `bin/atomic_swap` and `apply-wave7.sh` / `rollback-wave7.sh`.
8. Run the 100% offline staging & rollback dry-run checker:

```sh
nice -n 15 python3 -B tools/release/verify_wave7_staging.py \
  --mode userland --stage-dir "$STAGE_DIR" --expect-trust-cdhashes 9 --json
```

**Gate:** exit `0`, `passed: true`, `errors: []`, `manifest_record_count >= 6`,
`components.vcn.byte_identical: true`, `scripts.dry_run.staging_dir_unchanged: true`,
`scripts.dry_run.nvrm610_conf_untouched: true`.

## Step A2: Backup & Atomic User-Land Swap (Owner-Approved Live Mutation)

Review `$STAGE_DIR/WAVE7-STAGING-MANIFEST.txt`, `$STAGE_DIR/apply-wave7.sh`, and
`$STAGE_DIR/rollback-wave7.sh`, then execute:

```sh
sudo bash "$STAGE_DIR/apply-wave7.sh" --apply
```

The script MUST:
1. Back up live `NVMTLDriver.bundle`, `libnullarc_air_nir.dylib`, `libphxvcnvt.dylib`,
   `NMTrustList.kext`, and `AuxiliaryKernelExtensions.kc` with SHA-256 checksums.
2. Swap staged signed binaries atomically via same-volume `renamex_np(..., RENAME_SWAP)`.
3. Install the 9-CDHash `NMTrustList.kext` atomically and rebuild AuxKC with `kmutil create`,
   preserving all 5 required kexts (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`,
   `PhxAccel`, `NMTrustList`).
4. Verify `nvrm610.conf` inode unchanged and WindowServer PID unchanged. Do **not** reboot.

## Step A3: Post-Swap 7-Fault Guard Check

Re-read all 7 fault sysctls, WindowServer PID, and `nvrm610.conf` inode immediately after
Step A2 (and after every subsequent live step):

```sh
sysctl debug.phx_build debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_errors debug.phx_vcn_resets
pgrep -x WindowServer
stat -f '%i %N' /Users/Shared/nvmtl/nvrm610.conf
```

**Gate:** every fault sysctl delta == `0`, `debug.phx_build == 36`, WindowServer PID
unchanged, `nvrm610.conf` inode unchanged. Any violation triggers Step A9 rollback.

## Step A4: P12-1 — WindowServer 120 Hz CPU Hot-Path A/B (`NVMTL_WS_HOTPATH_OPT`)

The hot-path optimization is default ON. Compare the explicit kill-switch (`0`) against the
enabled path (`1`) using the same desktop workload. `NVMTLDriver` loads `nvrm610.conf` into
the process environment at startup, so changing `NVMTL_WS_HOTPATH_OPT` for WindowServer
requires an owner-controlled WindowServer/login restart; **write `nvrm610.conf` strictly
in-place** and re-verify the hardlink inode before and after.

1. **Control (`NVMTL_WS_HOTPATH_OPT=0`)** — record WindowServer CPU with `sample` during a
   repeatable desktop workload (window drag, Mission Control/Expose, 120 Hz scroll):
   ```sh
   sudo sample WindowServer 10 -file /tmp/wave7_ws_hotpath_off.sample.txt
   ```
   Capture the Liquid Glass / translucent material desktop visual check (no flicker, no
   tearing, no compositor artifacts, smooth 120 Hz animation).
2. **Opt-in/default (`NVMTL_WS_HOTPATH_OPT=1`)** — repeat the identical workload and capture:
   ```sh
   sudo sample WindowServer 10 -file /tmp/wave7_ws_hotpath_on.sample.txt
   ```
3. Compare `NVMTLDriver`/WindowServer hot-path frames in both samples and confirm the
   hot-path sample shows reduced per-frame CPU time with identical visual output. The
   read-only offline report helper parses the two dumps without running `sample`/sysctl:
   ```sh
   python3 -B tools/bench/p12_ws_hotpath_ab.py \
     --baseline /tmp/wave7_ws_hotpath_off.sample.txt \
     --candidate /tmp/wave7_ws_hotpath_on.sample.txt \
     --json-out /tmp/wave7_ws_hotpath_ab.json \
     --md-out /tmp/wave7_ws_hotpath_ab.md
   ```

**Gate:** Liquid Glass visual check passes in both runs, 7-fault guard delta == `0` after
each run, WindowServer PID stable within each run, `nvrm610.conf` inode unchanged. Any
visual regression or compositor artifact triggers Step A9 rollback.

## Step A5: P12-2 — VCN IOSurface Zero-Copy Direct Decode (`PHX_VCN_ZEROCOPY_OUT`)

`PHX_VCN_ZEROCOPY_OUT` is a kill-switch: unset or `1` enables the zero-copy path (subject to
fail-closed alignment/format checks); `0` forces the proven copy path.

1. **Control (`PHX_VCN_ZEROCOPY_OUT=0`):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   PHX_VCN_ZEROCOPY_OUT=0 \
     tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128 \
       --plugin "$STAGE_DIR/libphxvcnvt.dylib" | tee /tmp/wave7_vcn_zerocopy_off.txt
   ```
2. **Opt-in (`PHX_VCN_ZEROCOPY_OUT=1`):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   PHX_VCN_ZEROCOPY_OUT=1 \
     tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128 \
       --plugin "$STAGE_DIR/libphxvcnvt.dylib" | tee /tmp/wave7_vcn_zerocopy_on.txt
   ```
3. Confirm decoded pixels are bit-identical between the copy and zero-copy paths, zero-copy
   hits are reported, and fallback counters are categorized (stride/format/other).

**Gate:** both runs exit `0`, hardware decode selected, 0 decode errors, `debug.phx_vcn_errors`
and `debug.phx_vcn_resets` delta == `0`, 7-fault guard delta == `0`.

## Step A6: P10-1 — Compute P3 4-Workload Live Dispatch (`RADV` vs `native+P3+Wave32`)

The four P3 workloads are `rmsnorm`, `gemv`, `moe`, and `uav` (`--workload all`).

1. **Offline pre-checks (0 GPU calls):**
   ```sh
   nice -n 15 build/tools/metal_native_compute_p3_probe --self-test
   nice -n 15 build/tools/metal_native_compute_p3_probe --validate-source
   ```
2. **Control (RADV, default env):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
     build/tools/metal_native_compute_p3_probe --live --i-understand-live-gpu \
       --workload all | tee /tmp/wave7_p3_radv.txt
   ```
3. **Opt-in (`native+P3+Wave32`):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1 \
     build/tools/metal_native_compute_p3_probe --live --i-understand-live-gpu \
       --workload all | tee /tmp/wave7_p3_native.txt
   ```
   (`NVMTL_NO_NATIVE_COMPUTE=1` is the kill-switch and overrides everything.)

**Gate:** all 4 workloads PASS in both runs with bit-exact results, native dispatch counters
show the P3 dispatches were not silently routed to RADV, and 7-fault guard delta == `0`.

## Step A7: P10-3a/b — G1/G2 Linear IOSurface VMID-B & Shadow Diff

1. **Control (RADV) and opt-in G1 Metal probe:**
   ```sh
   build/tools/metal_native_render_g1_probe --live --i-understand-live-gpu \
     | tee /tmp/wave7_g1_control.txt

   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe \
   NVMTL_AIR_GRAPHICS_COMPILER=nir \
     build/tools/metal_native_render_g1_probe --live --i-understand-live-gpu \
       | tee /tmp/wave7_g1_optin.txt
   ```
2. **G1 compositor probe with shadow pixel diff enabled (`NVMTL_RENDER_SHADOW_DIFF=1`):**
   ```sh
   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_compositor_probe \
   NVMTL_AIR_GRAPHICS_COMPILER=nir NVMTL_RENDER_SHADOW_DIFF=1 NVMTL_RENDER_SHADOW_DIFF_TOL=1 \
     build/tools/metal_native_render_g1_compositor_probe --live --i-understand-live-gpu \
       | tee /tmp/wave7_g1_shadow_diff.txt
   ```
3. **G2 Metal 3D probe control and opt-in (`NVMTL_RENDER_G2=1`):**
   ```sh
   build/tools/metal_native_render_g2_probe --live --i-understand-live-gpu \
     | tee /tmp/wave7_g2_control.txt

   NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe \
   NVMTL_RENDER_G2=1 NVMTL_AIR_GRAPHICS_COMPILER=nir \
     build/tools/metal_native_render_g2_probe --live --i-understand-live-gpu \
       | tee /tmp/wave7_g2_optin.txt
   ```
   (`NVMTL_NO_NATIVE_RENDER=1` is the kill-switch and overrides everything.)

**Gate:** G1 scenes `4096/4096` exact (control and opt-in); compositor shadow diff passes
with `compared > 0` and `max_delta <= tolerance`; G2 5 scenes / 6 checks `4096/4096` exact
in both modes; 7-fault guard delta == `0`; WindowServer PID unchanged.

## Step A8: P11-1/2 — Stage 3 Phase 15/16 (`NVMTL_AIR_COMPILER_PHASE15=1`) & ISA Cache Warm-Start

Phase 15 opt-in loader unblocking (Function Constants, Argument Buffers/Bindless,
`texture3d`/`texturecube`) is landed offline (PR `#161`). Phase 16 graphics live parity and
persistent GFX11 ISA cache warm-start wiring is an active Wave 7C lane (P11-2); run the
warm-start check only once the P11-2 candidate is staged.

1. **Control (Phase 15 default OFF):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_TEX=1 \
   NVMTL_AIR_COMPILER_PHASE15=0 \
     build/tools/metal_air_tex_probe --live --i-understand-live-gpu \
       | tee /tmp/wave7_phase15_off.txt
   ```
2. **Opt-in (`NVMTL_AIR_COMPILER_PHASE15=1`):**
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
   NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_AIR_COMPILER_PHASE15=1 \
     build/tools/metal_air_tex_probe --live --i-understand-live-gpu \
       | tee /tmp/wave7_phase15_on.txt
   ```
   Granular gates (`NVMTL_AIR_COMPILER_FC=1`, `NVMTL_AIR_COMPILER_ARGBUF=1`,
   `NVMTL_AIR_COMPILER_TEX3D=1`) may be exercised individually; default behavior must stay
   strictly unchanged when `NVMTL_AIR_COMPILER_PHASE15` is unset/`0`.
3. **Cold-vs-warm ISA cache check (Phase 16 / P11-2 when staged, `cold-vs-warm ISA cache`):** run the same pipeline
   twice — first with an empty persistent GFX11 ISA cache directory (cold compile) and then
   with the populated cache (warm-start) — and confirm the warm run reports cache hits with
   bit-identical ISA output and lower pipeline-creation latency.

**Gate:** `tex_copy_f32` / `tex_sample_f32` `4096/4096` exact in both runs,
`compile_failures=0`, cold-vs-warm ISA output bit-identical when P11-2 is staged, 7-fault
guard delta == `0`.

## Step A9: P13-D — Compatibility Matrix (`compute_metal_e2e`)

Run the dry-run first (0 GPU submissions), then the owner-gated live compute suite:

```sh
nice -n 15 python3 -B tools/nullarc_compat_matrix.py --dry-run --format json \
  --output /tmp/wave7_compat_dry.json

NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
  nice -n 15 python3 -B tools/nullarc_compat_matrix.py --run --i-understand-live-gpu \
    --suite compute --format json --output /tmp/wave7_compat_live.json
```

The `compute` suite includes the three `compute_metal_e2e` rows
(`compute_metal_e2e_radv`, `compute_metal_e2e_native`, `compute_metal_e2e_air_nir`).

**Gate:** dry-run exit `0`; live matrix 0 unexpected failures; `compute_metal_e2e` rows PASS
with 0 fault drift and WindowServer PID unchanged.

## Step A10: P10-2 — `NVMTL_BACKEND=native` Opt-In Smoke

Exercise the unified opt-in native bus (`NVMTL_BACKEND=native`) with the existing probe set
and confirm default RADV fallback remains unchanged when unset:

```sh
# Default passthrough (NVMTL_BACKEND unset): must behave as RADV control.
NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
  build/tools/metal_air_tex_probe --live --i-understand-live-gpu \
    | tee /tmp/wave7_backend_default.txt

# Opt-in unified native bus.
NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
NVMTL_BACKEND=native \
  build/tools/metal_air_tex_probe --live --i-understand-live-gpu \
    | tee /tmp/wave7_backend_native.txt
```

**Gate:** default passthrough and opt-in runs both PASS, unsupported operations fall back
or fail closed per the documented strictness gate, 7-fault guard delta == `0`.

## Step A11: Phase A Rollback Command

If **any** Phase A step encounters a pixel mismatch, non-zero fault sysctl delta, hang kill,
BO leak, or WindowServer PID change, abort immediately and run:

```sh
sudo bash "$STAGE_DIR/rollback-wave7.sh" --apply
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

---

# Phase B — Kext Build 36 + AuxKC + Controlled Reboot

Phase B runs only after Phase A passes cleanly. It stages `PhxBringup.kext` (`kKextBuild=36`)
and a reboot rollback bundle. **Never auto-reboot:** the owner performs any reboot manually
after reviewing the staged kext and rollback bundle.

## Step B1: Full-Mode Staging Verification (Offline)

Assemble the full staging directory (`--mode full`) containing the Phase A user-land
artifacts plus:

- `PhxBringup.kext` (`Contents/Info.plist` + `Contents/MacOS/PhxBringup`, `kKextBuild=36`).
- `reboot-rollback/rollback-reboot.sh` and `reboot-rollback/README.txt` (reboot rollback
  bundle capturing the prior kext/AuxKC restore path).
- `WAVE7-STAGING-MANIFEST.txt` with `# kext_build=36`.

Run the offline verifier:

```sh
nice -n 15 python3 -B tools/release/verify_wave7_staging.py \
  --mode full --stage-dir "$STAGE_DIR" --expect-trust-cdhashes 9 --json
```

**Gate:** exit `0`, `passed: true`, `manifest_kext_build: 36`, `errors: []`,
`scripts.dry_run.staging_dir_unchanged: true`.

## Step B2: Controlled Kext Install & Reboot (Owner-Approved)

Follow the owner-reviewed `apply-wave7.sh --apply` plan to place the staged
`PhxBringup.kext` (build 36) in the boot kext path and rebuild AuxKC preserving all 5
required kexts (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`, `PhxAccel`,
`NMTrustList`). Keep the `reboot-rollback/` bundle and USB EFI backup intact, then perform
the owner-controlled reboot manually.

After reboot, verify:

```sh
kextstat | grep -E 'PhxBringup|PhxAccel|SMCPhxSensor|NMTrust|PhxCPPC'
ioreg -rn PhxBringup | grep -E 'phx-build|phx-boot-state|phx-startup|phx-debug'
sysctl debug.phx_build debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_errors debug.phx_vcn_resets
stat -f '%i %N' /Users/Shared/nvmtl/nvrm610.conf
```

**Gate:** `phx-build=36`, `phx-boot-state=2`, `phx-debug=No`, all 7 fault counters `0`,
`nvrm610.conf` inode unchanged.

## Step B3: P12-3 — SDMA6 Recovery & GFXOFF Soak (`CPPC_EPP=160` Compatible)

1. Offline pre-checks (0 sysctl/MMIO/GPU calls):
   ```sh
   nice -n 15 tools/power/phx_gfxoff_soak.sh --self-test
   nice -n 15 python3 -B tests/test_gfxoff_soak_compat.py
   ```
2. Confirm the live power profile uses a safe `CPPC_EPP` (golden baselines `160` for the
   ThinkBook 16 G6+ AHP or `128` generic; values `< 96`, especially `64`, are refused):
   ```sh
   sysctl debug.phx_cppc_epp debug.phx_pm_throttler debug.phx_gfxoff_sdma_ok debug.phx_gfxoff_errors
   ```
3. **Controlled SDMA6 stop/resume/recovery check:** exercise the SDMA6 recovery path with
   the owner-approved harness and confirm the engine resumes cleanly with no fault-counter
   drift (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
   `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`,
   `debug.phx_vcn_resets` all `0 → 0`).
4. **30-minute soak (`--duration 1800`):**
   ```sh
   sudo tools/power/phx_gfxoff_soak.sh --live \
     --duration 1800 --idle-ms 500 --sample-sec 5 --with-mix \
     --out-dir /private/var/tmp/gfxoff-soak-wave7-$(date -u +%Y%m%d-%H%M%SZ)
   ```

**Gate:** soak exits `0`, `summary.json` reports `"pass": true`, `gfxoff_entries` delta `> 0`
(and `wakes_delta > 0` under `--with-mix`), `gfxoff_errors` max `0`, every fault counter max
and last value `0`, `windowserver_pid_stable` true, `CPPC_EPP` in the safe baseline (`160`
or `128`; never `< 96`), and no thermal/clock anomaly.

## Step B4: P12-2b — `debug.phx_vcn_gpuvm=1` 4K AV1/VP9 Decode & `WebKit.GPU` Pool-Bytes

1. Enable dynamic VCN GPUVM explicitly (opt-in, default `0`):
   ```sh
   sudo sysctl -w debug.phx_vcn_gpuvm=1
   sysctl debug.phx_vcn_gpuvm debug.phx_vcn_gpuvm_bos debug.phx_vcn_gpuvm_bytes \
          debug.phx_vcn_gpuvm_faults
   ```
2. **4K AV1 8-bit / 10-bit decode** with the conformant 4K fixtures (generated offline via
   `tools/vcn/gen_av1_4k_fixtures.py`):
   ```sh
   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
     tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128 \
       --plugin "$STAGE_DIR/libphxvcnvt.dylib" \
       --input tests/fixtures/av1/av1_4k_8bit_3840x2160.ivf \
       --input-bit-depth 8 --input-expect-frames 1 \
       | tee /tmp/wave7_vcn_4k_av1_8bit.txt

   NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST="${WAVE32_RADV_PERFTEST_TOKEN}" \
     tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128 \
       --plugin "$STAGE_DIR/libphxvcnvt.dylib" \
       --input tests/fixtures/av1/av1_4k_10bit_3840x2160.ivf \
       --input-bit-depth 10 --input-expect-frames 1 \
       | tee /tmp/wave7_vcn_4k_av1_10bit.txt
   ```
3. **4K VP9 broker check:** confirm the documented macOS x86_64 VideoToolbox codec-set
   boundary (`-12906`, zero plugin factory calls) with `--expect-vp9-broker-block` on a
   VP9 `.ivf` input; errors/resets must stay `0 → 0`.
4. **`WebKit.GPU` pool-bytes verification:** confirm the sandboxed `com.apple.WebKit.GPU`
   process reports the expected VCN pool bytes (`phx-vcn-gpuvm-pool-bytes` /
   `phx-vcn-arena-pool-bytes`) via the owner-run audit:
   ```sh
   nice -n 15 python3 -B tools/vcn_vt_takeover_audit.py --query-vt \
     | tee /tmp/wave7_vcn_webkit_gpu_pool.txt
   ```
   Confirm the reported pool bytes are non-zero/consistent with the configured budget and
   `debug.phx_vcn_gpuvm_faults` delta == `0`.

**Gate:** 4K AV1 8-bit and 10-bit decode PASS with hardware decoder selected and 0 errors,
`debug.phx_vcn_gpuvm_faults` delta == `0`, `debug.phx_vcn_errors`/`debug.phx_vcn_resets`
delta == `0`, `debug.phx_vcn_gpuvm_bos`/`bytes` return to baseline after teardown, and the
`WebKit.GPU` pool-bytes check matches the configured budget. VP9 `-12906` is an expected
documented broker boundary (not a plugin failure).

## Step B5: Phase B Rollback Command

If **any** Phase B step encounters a fault, hang, pool leak, or post-reboot regression:

1. Disable opt-in GPUVM / GFXOFF immediately:
   ```sh
   sudo sysctl -w debug.phx_vcn_gpuvm=0
   sudo sysctl -w debug.phx_gfxoff=0
   ```
2. Run the reboot rollback bundle (restores the prior `PhxBringup.kext` / AuxKC path):
   ```sh
   sudo bash "$STAGE_DIR/reboot-rollback/rollback-reboot.sh" --apply
   ```
3. If macOS cannot reach the desktop, boot into macOS Recovery Terminal and use:
   ```sh
   sh tools/recovery-rescue.sh --safe-mode --apply
   sh tools/recovery-rescue.sh --restore-backup --apply
   ```
4. Keep the `reboot-rollback/` bundle, soak CSV/JSON, and `/var/log/phx-power-tune.log`
   intact for review.

---

## Post-Acceptance: `v0.9.0` Release Gate (Offline Assembly + Owner Sign-Off)

After Phase A and Phase B pass with observed live numbers recorded (never fabricated):

```sh
nice -n 15 python3 -B tools/build_release_bundle.py \
  --version v0.9.0 \
  --stage-dir "$RELEASE_STAGE_DIR" \
  --out-dir "$RELEASE_OUT_DIR" \
  --expect-trust-cdhashes 9 \
  --check-privacy-audit \
  --json
```

Verify:
- `verification.release_profile == "v0.9.0"`, `kext_build == 36`, `trust_cdhash_count == 9`,
  `verified_roundtrip == true`.
- `libnullarc_air_nir.dylib` exact 6 exports / 3 `/usr/lib` deps.
- `libphxvcnvt.dylib` exact 18 exports; `PhxVcnVideoDecoder.bundle` exact 5 default clear
  codecs / 0 DRM; optional staged `libnvmtl_translate.dylib` exact 19 exports.
- `privacy_audit.py` **0 violations**.
- Update `docs/RELEASE-v0.9.0-DRAFT.md` with actual observed live numbers only after all
  steps pass, then obtain explicit owner approval before tagging `v0.9.0` or publishing a
  release.
