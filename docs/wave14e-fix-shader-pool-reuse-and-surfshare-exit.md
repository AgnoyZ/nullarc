# Wave 14E (Item 259) — Shader ISA Pool Dedup/Reuse & Process-Exit SurfaceShare Release Closure

Offline root-cause fix for the two functional misses recorded in the Wave 14D Stage S2B
acceptance (`STAGE-S2-ACCEPTANCE.md`, Gate S2-1):

1. **Case A 64-shader registration exhaustion (`nvmtl-g2: refuse mask=0x100`)** — frames 1–32
   succeeded natively, frames 33–60 fell back to RADV because `g2_rt_register_isa()` registers
   VS + PS on every render pass and `nvmtl_native_async_register_shader()` allocated a fresh BO
   and consumed a fresh slot on every call with zero reuse.
2. **Non-zero `surfshare_live_end` at exit (3/3/1/1 in Cases A/B/C/D1, 1 in
   `metal_native_present_probe`)** — the final `CAMetalLayer` drawable pool still holds external
   references to the final drawables' IOSurfaces at process exit, so the runtime dead-reclaim
   rule (`CFGetRetainCount <= 1`) never evicted those keep entries and their SurfaceShare grants
   stayed live through the exit telemetry line.

No kext, EFI, AuxKC, NVRAM or `tools/stage3_air_nir_poc/` (`libnullarc_air_nir.dylib`) changes;
`kKextBuild` stays `36`.

## 1. Content-addressed shader ISA registration pool

Files: `src/nmplugin/nvmtl_native_async.h`, `src/nmplugin/nvmtl_native_async.c`

- `nvmtl_native_async_register_shader()` now stores an owned exact copy of each registered ISA
  (`isa_copy`, `isa_dwords`, `isa_hash`) alongside the BO handle, GPU VA and arena id.
- Every registration computes a 64-bit FNV-1a hash of the ISA dwords, then under `rt->lock`
  scans the registered entries for `isa_dwords` + `isa_hash` equality followed by an exact
  `memcmp()` of the full ISA bytes. On a match it returns the existing 256-byte-aligned GPU VA
  immediately: **zero new BO allocation, zero new pool slot, zero new arena entry**. A steady
  state renderer that registers VS + PS every pass consumes 2 slots total (verified for 200+
  identical registrations in `test_native_compute_backend.c`).
- Dedup is checked **before** the capacity limit, so a full pool still serves any ISA it already
  holds. Distinct ISAs with the same length (or any hash collision) fail the exact `memcmp()` and
  allocate distinct slots; genuinely new ISAs past capacity still fail closed with `-1` and a
  zeroed output VA, leaking no BO.
- `NVMTL_NATIVE_ASYNC_MAX_SHADERS` is raised from `64` to **`256`** distinct ISAs for real
  multi-shader applications, with the same bounded memory profile (one ISA-sized BO + copy per
  distinct shader, freed on `nvmtl_native_async_close()`).
- `nvmtl_native_async_stats` adds `shaders_registered` and `shader_reuse_hits` counters.

## 2. Process-exit SurfaceShare release closure

Files: `src/nmplugin/nvmtl_surf_share.h`, `src/nmplugin/nvmtl_surf_share.c`,
`src/nmplugin/NVMTLObjects.m`

- New `unsigned nvmtl_surf_share_release_all_for_exit(void)` snapshots every live binding of the
  current `(connection, epoch)` registration, clears the binding table (`live -> 0`, bumps the
  bindings generation) **before** issuing `phx_ss_release()` for each snapshot handle, and counts
  each successful kernel release in `g_ss_releases_total`. It is idempotent (a second call sees
  no bindings and issues zero selector calls), and stale entries from a dead registration are
  dropped without touching the live selector. Late `NVMTLTexture` destructors /
  `nvmtl_surf_share_retire_grant()` calls find no binding and never double-release.
- **Runtime safety is unchanged**: `nvmtl_surface_keep_reclaim_dead_shared()` still evicts only
  entries with `CFGetRetainCount(b->_surf) <= 1`, and `nvmtl_native_telemetry_emit_now()` never
  calls release-all.
- `nvmtl_native_telemetry_atexit()` (the `atexit` handler registered by the driver constructor),
  when opt-in `NVMTL_TELEMETRY_SUMMARY` is enabled, now runs dead-reclaim -> present-pool
  teardown -> `nvmtl_surf_share_release_all_for_exit()` **before** emitting
  `NVMTL_TELEMETRY_SUMMARY tag=exit`. This closes the remaining final-drawable grants so
  `surfshare_live_end == 0` and `surfshare_releases == surfshare_exports` in Cases A/B/C/D1 and
  `metal_native_present_probe`, and frees the process's kernel SurfaceShare slots explicitly
  before the connection closes. Ordinary process exit with telemetry off is unchanged.
- Also fixes `nvmtl_surf_share_close()` so the release counter increments once per successful
  release in its loop (the increment was previously outside the loop).

## 3. Probe Case B cosmetic denominator

File: `tools/metal_native_multiframe_e2e_probe.m`

- Case B reads back two frames per drawable size across `resizes + 1` sizes. Added
  `probe_resize_readback_total(resizes) = (resizes + 1) * 2` and used it in the Case B summary
  line, so a passing 3-size run prints `readback_ok=6/6` instead of `readback_ok=6/5`. Covered
  by `--self-test` and `test_wave14e_shader_pool_and_surfshare_exit.py`.

## Tests & offline gates

- `test-native-compute-backend` (`tests/test_native_compute_backend.c`):
  `test_async_register_shader_dedup_and_capacity` — 200 identical registrations reuse one slot
  (0 new BOs, identical VA), same-length/different-bytes and different-length ISAs get distinct
  slots, 256 distinct slots fill cleanly, the 257th distinct ISA fails closed with no BO leak,
  and an already-held ISA still resolves when full.
- `test-nmplugin-surfshare` (`tests/test_surf_share_lifecycle.cpp`):
  `testExitReleaseAllClosesLiveBindingsOnce` — release-all closes refs > 0 and unowned bindings
  once (`live_end == 0`, releases == exports), is idempotent, and later retire calls never
  double-release.
- `test-wave14e` (`tests/test_wave14e_shader_pool_and_surfshare_exit.py`) — source contracts,
  extracted `nvmtl_native_telemetry_atexit()` ordering harness (reclaim -> teardown -> release-all
  -> emit, telemetry-on/off/json), probe Case B formula + clean `--self-test`/`--dry-run`/
  `--validate-source` compile, doc and `kKextBuild == 36`.
- Run `make test-wave14e`, the full `python3 -B tools/nullarc_offline_ci.py --jobs 1`,
  real-dylib G2 bridge suites, `NVMTLDriver.bundle` offline rebuild/codesign and the privacy
  audit. All strictly offline (no `--live` GPU probes).
