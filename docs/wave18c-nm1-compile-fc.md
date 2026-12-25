# Wave 18C Track 1 (W18C-NM1, Item 273) — SceneKit PS Compile Unblock + FC Graduation

Pure `NVMTLDriver.bundle`-only change (zero `libnullarc_air_nir.dylib` rebuild, zero kext/EFI/NVRAM/reboot).
`kKextBuild` stays `36`.

## 1. Shared GFX11 `SPI_BARYC_CNTL` 1x whitelist

New header `src/nmplugin/nvmtl_gfx11_spi_baryc.h` (shared contract for the AIR loader layout validator and the
Native Render G1/G2 runtime validators):

- `NVMTL_GFX11_SPI_BARYC_SAMPLE = 0x00020000` (`POS_FLOAT_LOCATION = SAMPLE(2)`).
- `NVMTL_GFX11_SPI_BARYC_CENTER = 0x00000000` (`POS_FLOAT_LOCATION = CENTER(0)`).
- `NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK = 0x00000F00` (`POS_x/y/z/w_FLOAT_ENA`).
- `NVMTL_GFX11_SPI_BARYC_VALID_MASK = 0x00030000`.
- `nvmtl_gfx11_spi_baryc_valid_1x_raw(cntl)` accepts exactly `{0x00020000, 0x00000000}`.
- `nvmtl_gfx11_spi_baryc_valid(cntl, spi_ps_input_ena)` accepts `SAMPLE` always and `CENTER` only when
  `POS_x/y/z/w_FLOAT_ENA` (`0x00000F00`) is set in `SPI_PS_INPUT_ENA`.

`src/nmplugin/nvmtl_air_nir_gfx_layout.c` now validates `r->spi_baryc_cntl` with the shared predicate:

- `num_inputs > 0`: `nvmtl_gfx11_spi_baryc_valid(cntl, spi_ps_input_ena)`; `CENTER` also requires the POS bits in
  `spi_ps_input_addr` (the frontend mirrors ENA == ADDR). `CENTROID` (`0x00010000`), reserved (`0x00030000`),
  `POS_FLOAT_ULC` (bit 20), `FRONT_FACE_ALL_BITS` (bit 24) and any other bit fail closed.
- `num_inputs == 0`: keeps the safe `{0x00000000, 0x00020000}` policy (raw 1x whitelist).
- Diagnostics include both hex values:
  `PS SPI_BARYC_CNTL=0x%08x invalid for SPI_PS_INPUT_ENA=0x%08x (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA)`.

Why this is correct: the dylib's `air_nir_compiler.c:1178` emits `POS_FLOAT_LOCATION = CENTER` whenever the PS
reads `[[position]]` (and `SAMPLE` otherwise). On a 1x pipeline the single sample location is the pixel centre,
so `CENTER` is hardware-equivalent to `SAMPLE` and matches the live-verified G1 rounded-rect contract. The dylib
is untouched; `docs/NATIVE-RENDER-G2-3D-PIPELINE.md` fixes the `POS_FLOAT_LOCATION[17:16]` bitfield typo and
documents the whitelist.

## 2. Metadata-aware live-argument texture scan (loader)

`air_ll_mentions_3d_or_cube_texture()` and the 2D-array/depth2d raw substring helpers stay as cheap pre-filters
and malformed-metadata fallbacks. When a raw match is present, `air_scan_live_texture_args(ll, stage_key, mode)`
walks the parsed `!air.kernel` (compute) / `!air.vertex` / `!air.fragment` (graphics) entry-point argument list
using the same metadata structure as the binding parsers:

- arguments carrying `!"air.arg_unused"` are skipped (no binding slot, no live descriptor);
- only live `air.texture` arguments are matched, by `!"air.arg_type_name"` (direct descriptor spellings only;
  `array_ref<...>` handles and `*_wrapper` field types keep their own gates);
- a live match is rejected pre-dlopen with the exact argument detail:
  `AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed): live arg=%d name=%s type=%s (unused=0)`
  (compute: `AIR texture3d/texturecube descriptors ...`; 2D-array/depth2d use the same suffix);
- missing/malformed/unparseable metadata returns `-1`, so the caller fails closed on the raw substring match
  (never silently bypass malformed IR).

Applied to both compute and graphics paths for `texture3d`/`texturecube`, `texture2d_array` and `depth2d`.
`NVMTL_AIR_COMPILER_GFX_TEX_EXT` stays exact-`"1"` default-OFF; live 2D-array/depth2d descriptors remain strictly
gated by it, while unused arguments no longer over-reject a module. `air_ll_mentions_unsupported_runtime_feature()`
remains strictly fail-closed (including unused unsupported shapes and `array_ref<texture3d/cube/1d>`).

`src/nmplugin/nvmtl_air_nir_loader.h` documents the loader (`NVMTL_AIR_NIR_ERR_*`, `ERR_UNSUPPORTED = -6`) vs
dylib ABI (`NULLARC_AIR_NIR_ERR_*`, `ERR_UNSUPPORTED = -3`) status-code namespace.

## 3. `NVMTL_AIR_COMPILER_FC` graduation (default-ON)

`nvmtl_air_nir_fc_selected(phase15_env, fc_env)`:

| `NVMTL_AIR_COMPILER_FC` | `NVMTL_AIR_COMPILER_PHASE15` | result |
|---|---|---|
| unset / empty | any | `1` (default-ON for AIR-NIR opt-in processes) |
| `"1"` | any | `1` |
| `"0"` | any (incl. `"1"`) | `0` (strict kill-switch) |
| any other non-empty (e.g. `"true"`, `"1 "`) | `"1"` | `1` |
| any other non-empty | unset / other | `0` (falls back to `PHASE15` exact `"1"`) |

The G1 mirror `nvmtl_g1_runtime_fc_optin_enabled()` delegates to the same selector. `NVMTL_AIR_COMPILER_GFX_TEX_EXT`
is **not** graduated (exact `"1"`, default-OFF). WindowServer/MTKView/SceneKit processes that do not opt into the
AIR-NIR compiler never consult this gate.

### Type-name spelling alignment (read-only live-dylib audit)

`tools/stage3_air_nir_poc/air_nir_frontend.c` `fc_type_layout()` splits the base name at the first digit before
matching: `int8`/`uint8`/`int16`/`uint16` parse as `int`/`uint` with 8/16 components (32-bit elements), and
`int32`/`uint32`/`int64`/`uint64` exceed its 16-component cap. None are width-matched to their `MTLDataType`
widths, so `air_fc_type_name_supported()` keeps them **fail-closed pre-dlopen** together with `double`, `bfloat`,
`struct`, `array`, `matrix`, `long2..4`, `ulong2..4` and unknown spellings. The accepted spellings are unchanged:
scalar/vector `bool`/`boolean`/`char`/`uchar`/`short`/`ushort`/`int`/`uint`/`half`/`float` (1..4 components) and
scalar `long`/`ulong`.

## 4. Offline verification

- `tests/test_air_nir_loader.c` (ASan/UBSan): `nvmtl_gfx11_spi_baryc_valid*` matrix; layout validator
  CENTER+POS pass / CENTER-without-POS fail with hex diagnostic / invalid bits fail; live-argument scan
  (unused vs live 3D/cube/2D-array/depth2d, malformed metadata fail-closed); full 38-type FC matrix + marshaling;
  cache digest distinctness across all mapped types; FC gate matrix.
- `tests/test_wave18c_scenekit_compile.py`: source/header/doc contract, pre-dlopen live-argument diagnostics,
  and real-dylib compile of `tests/fixtures/stage3_air_nir/w18c_ps_unused_cube_live_2darray.ll` under
  `GFX_TEX_EXT=1` (no `TEX3D=1`) -> `baryc=0x00000000`, `ps_in_ena=0x00000F02`, layout validation passes;
  `w18c_ps_live_cube.ll` rejected pre-dlopen with exact arg detail.
- `tests/test_wave18c_fc_graduation.py`: G1/G2 gate parity harness, real-dylib compile of
  `w18c_ps_fc_scalars.ll` (11 scalar families) and `w18c_ps_fc_vectors.ll` (27 vector constants) with the
  default env (no `FC=1`), exact folded NIR bit-pattern assertions, per-family mutation distinctness,
  `FC=0` + `PHASE15=1` rejection, compute FC path, and ISA cache distinctness.
- All compilation/tests run under `nice -n 15`; no GPU workload, no live probe, no sudo.

## 5. Cross-track note

Legacy tests that still pin FC default-OFF are owned by other tracks / historical suites and were intentionally
not edited here (disjoint file ownership): `tests/test_wave18a_fc_handoff.m`,
`tests/test_wave18b_integration_cross_track.c`, `tests/test_wave17_nm2_g2_coverage.c`,
`tests/test_wave16_nm3_mixed_cb.c`, `tests/test_stage3_phase18_graphics.py`. They need the same
`unset -> 1 / FC=0 -> 0` pin update in the integration track.
