# Wave 18B Integration (Item 272) — Cross-Track Seams & Offline Verification

Wave 18B combines three parallel tracks on top of `main` (`02892a1e`, v0.13.0):

- **Track A (W18B-NM1, PR #234)** — multipass G0 clear-prefix closure (`SPI_BARYC_CNTL=0x00020000`),
  per-draw PS Set-0 descriptor-table VAs (`ps_desc_table_va` / `ps_desc_table_dirty`), depth-RT
  dependency tracking in `written_rts`, and `NVMTL_RENDER_G2_LOG=1` multipass refusal logging
  (`nvmtl-g2: mp-refuse mp_mask=... pass=... reason=...`) with `nvmtl_mp_last_fail_mask()`.
- **Track B (W18B-NM2, PR #235)** — SceneKit 1x capture breadth (sparse Metal buffer slots `0..30`
  remapped to compact `<= 8` G2 BDA slots, vertex layouts `0..30`, undeclared bound slots pruned),
  per-draw fragment texture/sampler snapshots with distinct 64B-aligned Set-0 descriptor tables,
  exact texture-shape / buffer-slot / attachment-subresource diagnostics, bounded read-only
  shadow-compile logging, and commit-site multipass failure attribution into the frozen 13 G2
  fallback buckets.
- **Track C (W18B-NM3, PR #233)** — FC graduation hardening (unsupported FC types refused pre-dlopen
  with deterministic diagnostics, G1/G2 FC gate parity via `nvmtl_air_nir_fc_selected()`),
  `fc_matrix` opt-in probe scene and offline FC matrix.

This branch is **100% offline** (`kKextBuild = 36`, FC and GFX_TEX_EXT exact-`"1"` default-OFF,
4x MSAA fail-closed, Wave32 compute interlock untouched, `air_nir_frontend.c` and `src/phxbringup/`
byte-identical to `origin/main`). No live 780M acceptance has run yet; live claims stay deferred
to the owner-gated Stage S2 checklist.

## Cross-track seams verified

| Seam | Where | Status |
|---|---|---|
| `NVMTL_G2_DRAW_HAS_PS_DESC_TABLE 1` | `nvmtl_native_render_g2.h` (included via `nvmtl_native_render_g2_runtime.h` before the `#ifdef` in `nvmtl_native_render_g2_runtime.c`) | Live |
| `NVMTL_MP_HAS_LAST_FAIL_MASK 1` | `nvmtl_native_render_multipass.h` (included by `NVMTLObjects.m` before the commit-site `#ifdef`) | Live |
| Runtime expected-value walker vs per-draw table override | `g2_rt_build_draw_exp()` in `nvmtl_native_render_g2_runtime.c` now uses `d->ps_desc_table_va` (0 = inherit `pass->set0_table_va`), matching the Track A emitter | Fixed in integration |
| Raw G2 IB validator vs non-textured PS buffer BDAs | `nvmtl_g2_validate_ib_ex()` keeps zero fail-closed on the trailing PS user-data pair; 64B alignment stays fail-closed in the metadata-aware classifier + emitter (a non-textured PS's trailing pair is a 4B-aligned buffer BDA) | Fixed in integration |
| Per-draw pipeline + Set-0 table switching | `g2_emit_draw()` emits the active PS program before the `SPI_SHADER_USER_DATA_PS_0 + 2*ps_nb` table pair; the runtime invariant walker, G2 validator and multipass validator all accept draw-5 pipeline switches with 7 distinct table VAs | Verified |
| 3-pass clear-prefix chain (`compare_sampler_shadow` / `gfx_tex_ext_formats`) | `tests/test_wave18b_integration_cross_track.c` exercises D32F depth LoadActionClear (host fill), two G0 color-clear prefixes, 7 draws / 7 textures / 2 pipelines, depth-RT and color-RT dependency edges, 2 inter-pass barriers | Verified |
| Multipass refusal attribution | `nvmtl_mp_last_fail_mask()` + `nvmtl-g2: mp-refuse mp_mask=0x.. pass=N reason=..`; every MP mask maps to one of the frozen 13 G2 buckets (no 14th key) | Verified |
| G1/G2 FC gate parity | `nvmtl_g1_runtime_fc_optin_enabled()` delegates to `nvmtl_air_nir_fc_selected()`; `PHASE15=1 + FC=0` fails closed on both | Verified |

## Offline test wiring

- `make test-wave18b-multipass` — Track A contract suite (`tests/test_wave18b_multipass_clear.py`).
- `make test-wave18b-scenekit` — Track B contract suite (`tests/test_wave18b_scenekit_contract.py`).
- `make test-wave18b-fc` — Track C loader ASan suite + `tests/test_wave18b_fc_hardening.py`.
- `make test-wave18b-integration` — combined runtime + multipass + G2 C harness
  (`tests/test_wave18b_integration_cross_track.c`) and cross-track contract test
  (`tests/test_wave18b_integration_cross_track.py`).
- `make check-wave18b` — integration target plus the core G2/multipass/Wave 16-17 suites.
- `check-wave18a` now declares `$(TEST_BIN_DIR)/test_wave16_nm2_g2_core` as an explicit prerequisite.

## Deployment scope (Stage S1, bundle-only)

Only userland `NVMTLDriver.bundle` sources change (`src/nmplugin/*.c/.h/.m`). `air_nir_frontend.c`
and `src/phxbringup/` are untouched, so Stage S1 is a single-component `NVMTLDriver.bundle` atomic
swap (`renamex_np(..., RENAME_SWAP)`) with zero dylib/kext/EFI/AuxKC/NVRAM changes and a +1 CDHash
16-CDHash `NMTrustList` superset regeneration via `tools/security/gen-cdhash-manifest.py`.
