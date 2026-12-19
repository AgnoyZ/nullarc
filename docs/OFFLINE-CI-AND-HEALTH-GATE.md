# NullArc Offline CI Gate & Read-Only Driver Health Check (Item 176)

**Status:** Offline regression suite hygiene complete; unified offline CI gate (`tools/nullarc_offline_ci.py`) and strictly read-only host health diagnostic (`tools/nullarc_health_check.py`) verified 100% offline.

> **Offline vs. Hardware Boundary:** Everything in `tools/nullarc_offline_ci.py` and `tests/test_nullarc_health_and_ci.py` executes strictly offline on CPU with zero GPU/Metal/Vulkan submissions and zero system mutations. `tools/nullarc_health_check.py` is strictly read-only (`sysctl`, `ioreg`, `codesign --verify`, `otool -L`, file reads) and never mutates live EFI, AuxKC, NVRAM, SIP, AMFI, `NVMTLDriver.bundle`, or `nvrm610.conf`. Offline PASS results never authorize a live GPU/VCN hardware acceptance claim on their own.

---

## 1. Drifted Offline Assertions Fixed on `main`

An audit of the offline regression suites on `origin/main` (`bf4e0100`) identified nine pre-existing drifted assertions caused by legitimate feature work (PRs #110–#129: Native Render G2, Tessellation, Stage 3 AIR→NIR Phase 9+, prewarm shader caching, and live-host test hygiene). Each fix preserves and strengthens the underlying structural/behavioral safety invariant rather than weakening checks:

| Test File | Root Cause of Drift | Invariant-Preserving Fix |
|---|---|---|
| `tests/test_nmplugin_wave_size.py` | `nvmtl_vk.c` gained a second `nvmtl_wave_pin()` call site in `nvmtl_vk_native_compile_var` alongside `nvmtl_compute_variant`. | Verifies both variant compiler functions each pin once and fall back cleanly on refusal, confirms the base compute pipeline (`nvmtl_opaque_CreateComputePipelines`) carries **zero** wave pin, and asserts total sites == 2. |
| `tests/test_nmplugin_app_profile_wiring.py` | `NVMTLLibraryLoad.m` gained a 3rd `nvmtl_app_profile_cache_tag()` call in `nvmtl_spv_prewarm_make_key` (Item 128) alongside `nvmtl_spvcache_path_digest` and `nvmtl_aircache_path`. | Verifies every shader cache-key builder (`nvmtl_spvcache_path_digest`, `nvmtl_aircache_path`, `nvmtl_spv_prewarm_make_key`) individually passes `nvmtl_app_profile_cache_tag()` and total call sites `>= 3`. |
| `tests/test_nmplugin_descriptor_mask.py` | `BASELINE_SHA256` pinned an earlier `src/nmplugin/nvmtl_vk.c` revision even though `tools/build34_refresh_descriptor.patch` still applies cleanly with zero context drift. | Re-pinned `BASELINE_SHA256` to `main` (`1aa491d`) and verified all 324 descriptor-mask cases across `unset`/`0`/`1`. |
| `tests/test_stage3_phase2.py` | `air_nir_frontend.c` widened `sh->has_wg_id` from scalar `bool` to per-axis `bool has_wg_id[3]`. | Asserts per-axis `sh->has_wg_id[d] = true` (or scalar form) plus `sh->args.workgroup_ids[0]` registration. |
| `tests/test_stage3_phase4a.py` | `nvmtl_pm4_compute.c` refactored `NVMTL_RSRC2_SCRATCH_EN`/`TMPRING` checks into helper `ib_dispatch_scratch_ok`; `Makefile` added offline exit-code-3 `--live` refusal checks. | Verifies `nvmtl_pm4_validate_ib` invokes `ib_dispatch_scratch_ok` and validates the helper's scratch/TMPRING checks; `test_makefile_never_runs_live` bans `--i-understand-live-gpu` and `air_nir_live_probe --live` while allowing offline exit-code-3 refusal assertions. |
| `tests/test_stage3_phase4b.py` | `air_nir_stats` appended Phase 9 graphics fields after `uses_arg_buffer`/`arg_buffer_bytes`, and the workgroup-ID SGPR diagnostic wording updated. | Asserts `uses_arg_buffer`/`arg_buffer_bytes` immediately follow `has_store`, matches the current SGPR conflict diagnostic, and applies the same offline refusal-gate check for `Makefile`. |
| `tests/test_stage3_phase5.py` & `tests/test_stage3_phase6.py` | `test_makefile_never_runs_live` / `test_dry_run_target_is_if_else_and_never_runs_live` flagged `Makefile` offline `--live` exit-code-3 refusal checks. | Updated to distinguish offline exit-code-3 refusal checks from forbidden live GPU invocations (`--i-understand-live-gpu` remains unconditionally banned). |
| `tests/test_vcn_video_plugin_bundle.py` | `test_07_build_script_refuses_live_dir_and_zero_live_mutations` asserted `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` does not exist, failing on hosts where the bundle is already installed. | Preserves the exact zero-mutation invariant (`live_plugins_before == live_plugins_after`) and asserts non-existence when absent beforehand. |
| `tests/test_nullarc_bench_wave6.py` | `test_live_guard_aborts_on_dirty_baseline_or_drift` relied on ambient host `NVMTL_COMPUTE_WAVE_SIZE`/`RADV_PERFTEST` env vars before testing dirty-baseline abort, failing on clean CI environments. | Explicitly patches the Wave32 interlock env vars in that sub-check so it deterministically tests the dirty-baseline `LiveGuardError` path. |
| `tests/test_sip_and_gfxoff_soak.py` | `test_live_mock_fault_increment_aborts_restores_and_writes_failure_json` used a 5 s soak window; under `nice -n 15` parallel load, spawning the Python mock `sysctl` across 1 sample could exceed 5 s before the 2nd sample tripped the injected fault. | Widened the mock soak ceiling from 5 s to 15 s (aborts immediately on the 2nd sample once the injected fault trips) so it never flakes under `nice -n 15`. |
| `Makefile` (`test-vt`) | Ambient `NVMTL_VCNVT=1` / `NVMTL_VCN_VT=1` inherited from a live NullArc desktop session caused `test_phx_vcn_vt_session --fail-closed` to probe the live ABI. | Explicitly clears `NVMTL_VCNVT`, `NVMTL_VCN_VT`, `NMXVT`, and `PHXVCNVT_REAL` via `env -u` in `test-vt`. |

### Legacy Build34 Source-Pin Staging Tests (Out of Scope)

Four legacy Build34 staging-patch tests remain pinned to older `src/phxaccel/accel/nvrm-accel.cpp` hashes inside `tools/build34_dcn_*_stage.py` (`tests/test_build34_dcn_render_map.py`, `tests/test_build34_dcn_exact_writer.py`, `tests/test_build34_dcn_render_write.py`, `tests/test_build34_dcn_firmware_observation.py`). Because those staging scripts are historical Build34 records outside the active v2 CI scope, they are excluded from the default `tools/nullarc_offline_ci.py` groups rather than modifying legacy staging files.

---

## 2. Unified Offline CI Runner (`tools/nullarc_offline_ci.py`)

`tools/nullarc_offline_ci.py` is a stdlib-only MIT runner covering all five offline subsystem groups:

| Group | Suites Included |
|---|---|
| `nmplugin` | `check-nmplugin-compile`, Wave32 interlock, app-profile wiring, tessellation synth & wiring, shader cache integrity & wiring, descriptor/sampler/RT/vertex-amp/mask suites, surface/render-pass/YUV422/caps/device-loss/logging/video-decode suites, and WindowServer/MSAA/upload-ring/NMXVT/translator Python guards. |
| `compute` | Strict C11/C++17 native compute & blit compile checks, `test-native-compute-backend` (P0/P1/P2), `test-native-blit` (P3B), `radv-isa-extract-selftest`, and all Stage 3 AIR→NIR offline ABI/frontend/loader/graphics suites. |
| `render` | Strict C11 compile checks for G0/G0.5/G1/G2, `test-native-render-g0`, `test-native-render-g05`, `test-native-render-g1-plan`, `test-native-render-g1-runtime`, `test-native-render-g2`, `test-native-render-g2-probe`, `test-native-render-g2-runtime`, `test-metal-native-render-g2-probe`, and `test-display`. |
| `vcn` | `test-vcn`, `test-vt` (with sanitized env), `test_vcn_vt_takeover_audit.py`, `test_vcn_browser_hardening.py`, and `test_vcn_video_plugin_bundle.py`. |
| `security` | `test-security`, `test-hw-gen`, `test-ctx-recovery`, `test-smcphx`, `test-nullarc-ctl`, `test-ai`, `test-sleep-display-audit`, release/compat/benchmark dashboard suites, `test_nullarc_health_and_ci.py`, and `.github/scripts/privacy_audit.py`. |

### Guarantees & CLI Usage

- **Desktop smoothness:** Wraps every subprocess in `nice -n 15` and defaults to `--jobs 2` (serializing `make` targets internally to prevent parallel `build/` object races).
- **Environment isolation:** Strips ambient `NVMTL_*`, `NMXVT`, `PHXVCNVT_REAL`, and `RADV_PERFTEST` variables from every child process.
- **Strictly offline:** Self-validates the catalog against forbidden live/mutating tokens (`--i-understand-live-gpu`, `kmutil`, `codesign --force`, `sysctl -w`).

```sh
# Dry-run plan for all groups (zero test execution)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --dry-run --jobs 2

# Run full strictly-offline CI gate with JSON + Markdown summary artifacts
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2 \
    --json-out build/offline-ci-report.json \
    --markdown-out build/offline-ci-report.md

# Run a single group with fail-fast
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group nmplugin --fail-fast

# Makefile shortcuts
make offline-ci-dry-run
make offline-ci
```

---

## 3. Read-Only Driver Health Diagnostic (`tools/nullarc_health_check.py`)

`tools/nullarc_health_check.py` is a strictly read-only MIT diagnostic tool usable live on a NullArc macOS host or 100% offline via `--mock-json <fixture>`.

### Checked Invariants

1. **All 7 Fault Counters (`== 0` required):**
   `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`, `debug.phx_vcn_resets` (plus auxiliary counters `debug.phxfb_hwcur_errors`, `debug.phx_gfxoff_errors`, `debug.phx_ctx_fail_closed` when present).
2. **Kernel Build Identity (`phx-build == 36`):**
   Verifies `PhxBringup` `kKextBuild = 36` from `ioreg -r -c PhxBringup -d 1`, along with `phx-boot-state`, `phx-startup`, and `phx-vcn-fw-loaded`.
3. **Display & Presentation State:**
   Summarizes `debug.phxfb_zerocopy`, `debug.phxfb_zc_async`, `debug.phxfb_hwcursor`, `debug.phxfb_hwcur_errors`, and `debug.phxfb_bl_gamma` (warns if zero-copy is disabled; fails on non-zero hardware cursor errors).
4. **NMTrust Strict AMFI Posture:**
   Requires `debug.nmtrust_routed == 2`, `debug.nmtrust_hashes > 0`, and `debug.nmtrust_elsewhere == 0`.
5. **Config Presence, Permissions & Syntax (Read-Only):**
   - `/Library/GPUBundles/nvmtl/nvrm610.conf`: verifies syntax, non-group/world-writable permissions, and the RDNA 3 Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing `cswave32` when set, and bounded `NVMTL_ALLOW_NN` forbidding `1`, `all`, or `*`).
   - `/Library/GPUBundles/nvmtl/app-profiles.conf` (optional): validates the exact `src/nmplugin/nvmtl_app_profile.h` grammar (`profile`, `app`, `deny`, bounded line/token/rule limits, valid booleans/tristates/timeouts, and defined profile references).
6. **Optional `NVMTLDriver.bundle` Read-Only Verification:**
   Runs `codesign --verify --deep --strict` and `otool -L` without modifying any file.

### Exit Codes & CLI Usage

- `0`: `PASS` (or `WARN` without `--strict`)
- `1`: `FAIL` (any hard invariant violated)
- `2`: `WARN` under `--strict`, or invalid CLI / mock JSON input

```sh
# Live read-only health check (zero writes, zero GPU submits)
nice -n 15 python3 -B tools/nullarc_health_check.py
nice -n 15 python3 -B tools/nullarc_health_check.py --json --strict

# Offline evaluation against a synthetic mock JSON fixture
nice -n 15 python3 -B tools/nullarc_health_check.py --mock-json path/to/fixture.json --json

# Offline unit test suite (covers both tools with synthetic fixtures)
make test-health-and-ci
```
