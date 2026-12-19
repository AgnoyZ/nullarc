# Stage 3 Graphics ABI v2 — `libnullarc_air_nir.dylib` & `nvmtl_air_nir_loader` VS/PS Runtime Link

**Status: Complete (100% offline, dual Mesa `build-dbg` + Release `build` verified).**
Extended the Stage 3 runtime compiler dylib (`tools/stage3_air_nir_poc/libnullarc_air_nir.dylib`) and the `NVMTLDriver` opt-in loader (`src/nmplugin/nvmtl_air_nir_loader.{h,c}`) with a strictly additive **Graphics ABI v2** so `NVMTLDriver` can opt-in compile Metal `!air.vertex` (GFX11 Wave32 NGG-VS) and `!air.fragment` (GFX11 Wave32 PS) shaders at runtime and retrieve complete GFX11 graphics register metadata — while keeping all 3 existing **Compute ABI v1** symbols and older v1-only dylibs **100% backward compatible**.

Date: 2026-12-19.
Branch: `AgnoyZ/stage3-air-nir-graphics-abi-v2` (Item 157 / P1-4).
Zero live system mutations, zero GPU submissions, zero `NVMTLObjects.m` / `NVMTLLibraryLoad.m` / `Makefile` changes.

---

## 1. Exported Symbol Surface & System Library Boundary

`libnullarc_air_nir.dylib` is built with `-fvisibility=hidden` and an explicit `-Wl,-exported_symbols_list` enforcing exactly **6 exported symbols** (the 3 unchanged Compute ABI v1 symbols + 3 strictly additive Graphics ABI v2 symbols) and linking ONLY the **3 exact macOS system libraries**.

### `nm -gU tools/stage3_air_nir_poc/libnullarc_air_nir.dylib`

```text
000000000002a9c0 T _nullarc_air_nir_abi_version
000000000002a9d0 T _nullarc_air_nir_compile
000000000002b1d0 T _nullarc_air_nir_compile_graphics
000000000002bcb0 T _nullarc_air_nir_free_graphics_result
000000000002b1c0 T _nullarc_air_nir_graphics_abi_version
000000000002b190 T _nullarc_air_nir_result_free
```

### `otool -L tools/stage3_air_nir_poc/libnullarc_air_nir.dylib`

```text
tools/stage3_air_nir_poc/libnullarc_air_nir.dylib:
	@rpath/libnullarc_air_nir.dylib (compatibility version 0.0.0, current version 0.0.0)
	/usr/lib/libc++.1.dylib (compatibility version 1.0.0, current version 2100.43.0)
	/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1356.0.0)
	/usr/lib/libz.1.dylib (compatibility version 1.2.12)
```

- **Zero** LLVM, RADV, Vulkan, Metal, IOKit, or Mesa dynamic dependencies.
- **Zero** unintended Mesa/NIR/ACO symbol leaks.

---

## 2. Strictly Additive C ABI Contract (`src/nmplugin/nvmtl_air_nir_abi.h`)

### 2.1 Compute ABI v1 (100% Unchanged)
- `NULLARC_AIR_NIR_ABI_VERSION == 1u`
- `nullarc_air_nir_abi_version(void)` → `1u`
- `nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts, nullarc_air_nir_result *out)`
- `nullarc_air_nir_result_free(nullarc_air_nir_result *out)`
- Struct layouts (`nullarc_air_nir_opts`, `nullarc_air_nir_result`, `nullarc_air_nir_arg_slot`) and fail-closed `stage == 1u && flags == 0u` validation are byte-for-byte unchanged.

### 2.2 Graphics ABI v2 (Additive)
- `NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION == 2u`
- `nullarc_air_nir_graphics_abi_version(void)` → `2u`
- `nullarc_air_nir_compile_graphics(const char *ll, const nullarc_air_nir_graphics_opts_t *opts, nullarc_air_nir_graphics_result_t *out)`
- `nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *out)`

`nullarc_air_nir_graphics_opts_t`:
- `struct_size` (must equal `sizeof(nullarc_air_nir_graphics_opts_t)`),
- `stage`: `NULLARC_AIR_NIR_STAGE_VERTEX (2)` or `NULLARC_AIR_NIR_STAGE_FRAGMENT (3)`,
- `wave_size`: must be `32u` (GFX11 Wave32 interlock),
- `flags`: `0` or `NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES (1u << 0)`.

`nullarc_air_nir_graphics_result_t` returns:
- `stage`, `wave_size` (`32`), `isa` + `isa_bytes` (ACO end-of-code markers stripped; verified `s_endpgm` terminator), `instructions`, `vgprs`, `sgprs`, `lds_bytes`, `exec_size`, `scratch_bytes_per_wave`,
- Common GFX11 program resources: `rsrc1`, `rsrc2`, `rsrc3`, `rsrc4`,
- Stage I/O & capability metadata: `num_inputs`, `num_outputs`, `has_discard`, `has_textures`, `n_textures`, `n_samplers`,
- Vertex (GFX11 NGG-VS) registers: `spi_vs_out_config`, `spi_shader_pos_format`, `pa_cl_vs_out_cntl`, `vs_param_exports`, `vs_has_attr_ring`,
- Fragment (GFX11 PS) registers: `spi_ps_input_ena` (enforced non-zero), `spi_ps_input_addr` (enforced non-zero), `spi_ps_in_control`, `spi_shader_col_format`, `cb_shader_mask`, `spi_baryc_cntl`, `db_shader_control`, `spi_ps_input_cntl_count`, `spi_ps_input_cntl[32]`,
- User SGPR layout: `user_sgprs`, `desc_table_sgpr_offset`, `attr_ring_sgpr_offset`, `arg_abi`, `arg_buffer_bytes`, `n_buffers`, `n_scalars`, `n_arg_slots`, `arg_slots[64]`,
- Structured fail-closed `reason` (`nullarc_air_nir_graphics_reason_t`: `ok`, `invalid_arg`, `unsupported_stage`, `unsupported_feature`, `no_entry`, `parse_error`, `nir_error`, `aco_error`, `sanity_gate`, `nomem`, `abi_unavailable`, `not_selected`) + single-line `diagnostic[256]`.

---

## 3. Opt-In Runtime Loader & Fail-Closed Compatibility (`src/nmplugin/nvmtl_air_nir_loader.{h,c}`)

- **Opt-in gate:** `NVMTL_AIR_GRAPHICS_COMPILER=nir` (default **OFF**). When unset or any value other than exact `"nir"`, `nvmtl_air_nir_compile_graphics()` returns `NVMTL_AIR_NIR_ERR_NOT_SELECTED` (`reason = not_selected`) immediately without calling `dlopen()` or mutating any telemetry counter.
- **Lazy v2 `dlsym` probe:** Compute callers (`nvmtl_air_nir_compile()`) never probe Graphics ABI v2 symbols. Graphics callers lazily probe `nullarc_air_nir_graphics_abi_version`, `nullarc_air_nir_compile_graphics`, and `nullarc_air_nir_free_graphics_result` on the shared `dlopen` handle only when graphics compilation is requested.
- **Older v1-only dylib compatibility:** If an older v1-only `libnullarc_air_nir.dylib` is loaded, compute compilation continues working normally while `nvmtl_air_nir_compile_graphics()` caches the negative probe and fails closed cleanly with `NVMTL_AIR_NIR_ERR_ABI` (`reason = abi_unavailable`) without unloading the v1 handle.
- **Telemetry counters:** Added dedicated graphics counters to `nvmtl_air_nir_telemetry`: `graphics_attempts`, `graphics_hits`, `graphics_unsupported_fallbacks`, `graphics_compile_failures`, `graphics_abi_unavailable`. Unsupported features (such as texture shaders without `ALLOW_TEXTURES`, or invalid stage/flags) increment `graphics_unsupported_fallbacks` without incrementing `graphics_compile_failures`.

---

## 4. Dual Mesa Verification Results (`build-dbg` & Release `build`)

All 4 MIT synthetic WindowServer G1 fixtures compiled end-to-end through `nvmtl_air_nir_loader` → `dlopen(libnullarc_air_nir.dylib)` → Graphics ABI v2 and matched Phase 9 CLI (`air_nir_phase1`) **dword-for-dword in Wave32 ISA** and **bit-for-bit in GFX11 register metadata** on **both** Mesa `build-dbg` and Release `build`:

| Fixture | Stage | ISA (B / insn) | Wave | User SGPRs (extra offsets) | `RSRC1 / RSRC2 / RSRC3 / RSRC4` | Key GFX11 Graphics Metadata | Parity vs `air_nir_phase1` |
| --- | --- | ---: | ---: | --- | --- | --- | --- |
| `gfx_vs_quad_pos_uv.ll` | NGG-VS (`2`) | 592 B / 148 | 32 | `6` (`attr_ring=2`) | `082C0003 / 0000000D / 003FFFFF / 03800001` | `vs_out_cfg=00000000 pos_fmt=00000004 pa_cl_vs_out=00000000 params=1 attr_ring=1 scratch=2304` | **Exact ISA & RSRC match** |
| `gfx_ps_solid_color.ll` | PS (`3`) | 56 B / 14 | 32 | `2` | `002C0001 / 00000004 / 007F003F / 00020000` | `ps_in_ena=00000002 ps_in_ctrl=00008000 col_fmt=00000004 cb_mask=0000000F baryc=00020000 db_ctrl=00000010` | **Exact ISA & RSRC match** |
| `gfx_ps_textured_quad.ll` | PS (`3`) | 268 B / 67 | 32 | `4` (`desc_table=2`) | `022CC001 / 00000009 / 007F003F / 00040000` | `ps_in_ena=00000002 ps_in_ctrl=00008001 col_fmt=00000004 cb_mask=0000000F ps_cntl=1 tex=1 samp=1 scratch=1024` | **Exact ISA & RSRC match** |
| `gfx_ps_rounded_rect_mask.ll` | PS (`3`) | 240 B / 60 | 32 | `2` | `002CC001 / 00000004 / 007F003F / 00040000` | `ps_in_ena=00000F02 ps_in_ctrl=00008000 col_fmt=00000004 db_ctrl=00000050 discard=1` | **Exact ISA & RSRC match** |

### Full Offline Suite Verification

| Suite | Result |
| --- | --- |
| `build/tests/test_air_nir_loader` (ASan+UBSan) | **PASS (391 checks)** — v1 compute + v2 graphics defaults, telemetry, fail-closed checks |
| `tests/test_stage3_graphics_abi_v2.py` (`build-dbg` & Release `build`) | **12/12 PASS** on both trees (exact 6 symbols, 3 system libs, v1-only compat, 4/4 G1 exact ISA parity) |
| `tests/test_stage3_phase7.py` (`build-dbg` & Release `build`) | **17/17 PASS** on both trees |
| `tests/test_stage3_phase8.py` (`build-dbg` & Release `build`) | **16/16 PASS** on both trees |
| `tests/test_stage3_phase9_graphics.py` (`build-dbg` & Release `build`) | **17/17 PASS** on both trees |
| `make check-native-compute-compile test-native-compute-backend check-nmplugin-compile` | **PASS** (0 new warnings; 4,340 + 333 ASan/UBSan checks) |
| `nice -n 15 sh src/nmplugin/build.sh` (full bundle link + cleanup) | **PASS** (`built NVMTLDriver.new`, 0 new warnings, cleaned afterwards) |
| `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** |

---

## 5. Reproducing (100% Offline)

```sh
# No-Mesa offline unit & contract checks
nice -n 15 make -j2 check-native-compute-compile test-native-compute-backend check-nmplugin-compile
python3 -B tests/test_stage3_graphics_abi_v2.py

# Dual Mesa tree verification (run for build-dbg and Release build)
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg   # then $MESA_DIR/build
nice -n 15 python3 -B tests/test_stage3_graphics_abi_v2.py
nice -n 15 python3 -B tests/test_stage3_phase7.py
nice -n 15 python3 -B tests/test_stage3_phase8.py
nice -n 15 python3 -B tests/test_stage3_phase9_graphics.py
```
