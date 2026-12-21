# Wave 10 W10-NM3 (Item 233) — Stage 3 AIR → NIR Multi-Buffer / Inline-Scalar / Multi-Texture Graphics Bridge & Function Constant Persistent ISA Cache

Branch: `AgnoyZ/wave10-nm3-air-nir-multibuf-fc-cache` (offline-first; no `--live`, no install, no system mutation).
This wave closes the multi-buffer, inline scalar, multi-texture and Function Constant persistent-cache gaps.
`kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`). `libnullarc_air_nir.dylib` keeps the
**exact 6 exported symbols** and the **exact 3 `/usr/lib` dependencies** (`libc++.1.dylib`,
`libSystem.B.dylib`, `libz.1.dylib`); this wave does not change the dylib ABI.

## 1. What was missing

Wave 9A landed the opt-in `NVMTL_RENDER_G2_AIR_NIR=1` Graphics ABI v2 bridge and Stage 3 Phase 14/15/16 landed
function constants and the persistent GFX11 disk ISA cache. The loader and the G2 runtime binding gate still
admitted only one buffer BDA, zero inline scalars and one fixed Set-0 slot, which blocks real SceneKit /
CoreImage / 3D-mesh VS+PS shaders that use multiple buffers (VBO + UBO), `setVertexBytes:` / `setFragmentBytes:`
inline scalars, or 2+ sampled textures/samplers. The ObjC layer also kept Metal `MTLFunctionConstantValues` for
the RADV translator but did not hand the structured Stage 3 FC table to the AIR → NIR compiler/cache.

## 2. GFX11 Graphics Binding Layout Contract

New pure C11 unit `src/nmplugin/nvmtl_air_nir_gfx_layout.{h,c}` (no Metal, Vulkan, IOKit, device or dlopen):

`nvmtl_air_nir_gfx_layout_validate()` is deterministic and fail-closed:

* stage must be VS/PS and wave_size must be 32;
* ISA must end in `s_endpgm` (0xBFB00000), and the live-verified classic NGG-VS shape must begin with the
  `s[0:1]` ring_offsets prefix (0xBE8E010C); PS must not contain the unconditional-discard dword;
* RSRC2.SCRATCH_EN must agree with the 256-byte-granular scratch size;
* USER_DATA is bounded by the hardware 16-SGPR limit; `user_sgprs == 1` is invalid;
* **n_buffers ≤ 8**, **n_scalars ≤ 8**, texture+sampler slots ≤ 32;
* direct layout: every buffer BDA (2 words), inline scalar (1 or 2 words), Set-0 desc-table pointer (2 words),
  VS attribute-ring V# (4 words) and VS vertex-input table pointer (2 words) must be in range, non-overlapping
  and cover USER_DATA[0..user_sgprs) with no holes;
* argument-table layout: USER_DATA[0:1] table GPUVA; buffer (8-byte) / scalar (4 or 8-byte) entries aligned,
  non-overlapping, inside an 8-byte-aligned `arg_buffer_bytes` ≤ 1024; desc-table pointer and VS attr ring live
  in USER_DATA after [0:1] with no overlap or overflow;
* VS: varying exports require `vs_has_attr_ring`; zero varyings must not declare one; GE_PC_ALLOC is derived
  from RSRC4.LATE_ALLOC_GS (late_alloc == 0 → 0, else OVERSUB_EN | NUM_PC_LINES(255));
* PS: `SPI_PS_INPUT_ENA/ADDR` Mesa GFX11 validity, `SPI_PS_IN_CONTROL.PS_W32_EN`, non-zero
  `SPI_SHADER_COL_FORMAT`/`CB_SHADER_MASK`, `SPI_BARYC_CNTL == 0x00020000` when interpolating (0 allowed for a
  no-input PS), `DB_SHADER_CONTROL.Z_ORDER == EARLY_Z_THEN_LATE_Z` and `KILL_ENABLE ⇔ has_discard`;
* the split PWS flush + separate 64-bit EOP fence invariant is checked by
  `nvmtl_air_nir_gfx_layout_check_split_pws_fence()`; `nvmtl_air_nir_gfx_layout_check_ge_pc_alloc()` validates
  an emitted GE_PC_ALLOC value.

The loader runs the full contract over every graphics compile result and over every disk-cache hit. Sibling
tracks (W10-NM1/W10-NM2) can call the same pure helper from the G2 runtime without touching the loader.

## 3. Loader cache key folding

`nvmtl_air_nir_graphics_opts` gains optional `max_buffers` / `max_scalars` / `max_texture_slots` caps (0 selects
the 8/8/32 contract defaults; out-of-contract caps fail closed with `invalid_arg`). The loader packs the
effective caps into `nvmtl_air_nir_cache_id_t.gfx_binding_opts` and the persistent disk ISA cache folds them into
the preimage flags bits [26:13] (`NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK`). The typed Function Constant table remains
in the canonical spec digest (sorted by index, value bytes, type and width), so two different FC value sets for
the same function name produce **distinct SHA-256 cache keys** and repeated identical FC values take a warm
disk-cache HIT with byte-for-byte ISA parity.

## 4. Metal MTLFunctionConstantValues wiring

New pure C11 unit `src/nmplugin/nvmtl_air_nir_fc_encode.{h,c}`:

* `nvmtl_air_nir_fc_encode()` converts bounded Metal entries (index, MTLDataType
  Bool/Char/UChar/Short/UShort/Int/UInt/Half/Float + 2/3/4 vectors, Long/ULong, raw little-endian bytes) into a
  deterministic **sorted, duplicate-free** `nullarc_air_nir_fc_spec_t[]`, a canonical `FC1|index:type:hex|...`
  string and its SHA-256 digest. Duplicate indices use later-entry override; Bools are normalized to 0/1.
* Unsupported MTLDataType, payload size mismatch, null payload, count overflow and output overflow fail closed.
* `NVMTLFunction` preserves `_airFcSpecs`, `_airFcSpecStr` and `_airFcHash` only when constants are supplied
  (zero cost when absent). The compute pipeline forwards `_airFcSpecs` through
  `nvmtl_vk_compute_pipeline_attach_air_fc()` into `nvmtl_air_nir_compile_ex()`. The new
  `nvmtl_function_air_nir_compile_graphics()` forwards `_airFcSpecs` / `_airFcSpecStr` into
  `nvmtl_air_nir_compile_graphics_ex()` (or `_g2_ex()` when only the G2 bridge is selected).

## 5. Fixtures and offline verification

New MIT fixtures under `tests/fixtures/stage3_air_nir/`:

* `gfx_vs_multibuf_scalar.ll` — VBO + UBO (2 buffer BDAs) + inline uint scalar, VS attribute ring.
* `gfx_ps_multibuf_scalar_dualtex_fc.ll` — 2 buffers + inline scalar + 2 textures + 2 samplers + float/bool FC.
* `gfx_ps_argtable_8buf.ll` — eight buffers + scalar forcing the overflow argument-table layout.
* `compute_fc_scale_bias.ll` — required bool + optional float FC for cache-key separation.

`tests/test_air_nir_loader.c` adds layout-contract positive/negative checks (SGPR overlap/overflow,
`user_sgprs == 1`, non-Wave32, missing attr ring, bad `SPI_PS_INPUT_ENA`/`SPI_BARYC_CNTL`/`DB_SHADER_CONTROL`,
bad GE_PC_ALLOC, arg-table misalignment/overlap, split PWS/fence), FC encoder checks (sorting, dedup/override,
all scalar/vector families, fail-closed types/sizes/count) and cache-key separation. `tests/test_wave10_air_nir_multibuf_fc.py`
drives the real `libnullarc_air_nir.dylib` read-only fixtures, verifies `s_endpgm`, valid GFX11 metadata, the
exact 6 exports / 3 `/usr/lib` dependencies and compute+graphics persistent cache miss/store → warm-HIT
separation across distinct FC values.

Wired as `make check-wave10-air-nir-multibuf-fc` / `test-wave10-air-nir-multibuf-fc` and the
`wave10-air-nir-multibuf-fc` suite in `tools/nullarc_offline_ci.py`. Strictly offline: no GPU/Metal/IOKit probe,
no system/EFI/AuxKC/NVRAM mutation, no reboot.
