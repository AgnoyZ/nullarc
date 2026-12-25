# Wave 18C Track 2 (W18C-NM2) — G2 Runtime SPI_BARYC_CNTL Whitelist, Texture-View/Upload Hardening, ObjC Capture & Diagnostics

Status: offline-verified, bundle-only (`NVMTLDriver.bundle`), zero dylib/kext/EFI/NVRAM changes.
Scope owner: W18C-NM2 (Item 273). Files touched are strictly the NM2-owned set.

## 1. GFX11 1x `SPI_BARYC_CNTL` whitelist

`air_nir_compiler.c` emits `POS_FLOAT_LOCATION = CENTER (0)` whenever the PS consumes `[[position]]`,
and `SAMPLE (2)` otherwise. On a 1x pipeline the single sample location is the pixel centre, so both
values are hardware-safe:

| Value | Meaning | Rule |
|---|---|---|
| `0x00020000` | `POS_FLOAT_LOCATION=SAMPLE(2)`, ULC=0, FRONT_FACE_ALL_BITS=0 | always valid |
| `0x00000000` | `POS_FLOAT_LOCATION=CENTER(0)`, ULC=0, FRONT_FACE_ALL_BITS=0 | valid only when `SPI_PS_INPUT_ENA` has `POS_x/y/z/w_FLOAT_ENA` (`0x00000F00`) |
| any other bit | CENTROID `0x10000`, reserved `0x30000`, ULC bit 20, FRONT_FACE_ALL_BITS bit 24 | rejected fail-closed |

Shared helper contract (`nvmtl_gfx11_spi_baryc.h`, owned by W18C-NM1):

```c
nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl);                       /* {0x00000000, 0x00020000} */
nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena);   /* + POS_FLOAT_ENA rule */
```

To keep this track standalone on `origin/main` and seamlessly bind to NM1's header once merged,
`nvmtl_native_render_g2_runtime.c`, `nvmtl_native_render_g2.c` and `nvmtl_native_render_g1_runtime.c`
use `__has_include("nvmtl_gfx11_spi_baryc.h")` with a `#ifndef NVMTL_GFX11_SPI_BARYC_H` fallback that
defines the identical constants and inline predicates.

Applied at:

- `nvmtl_native_render_g2_runtime.c`: `validate_shader_invariants` (PS), `g2_rt_validate_compiled_air`,
  `g2_rt_validate_shader_meta` (PS). Every error prints `PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x`
  plus `n_tex/n_samp/n_buf/n_inputs/user_sgprs`.
- `nvmtl_native_render_g2.c`: `nvmtl_g2_validate_ib_ex` and `nvmtl_g2_validate_multipass_ib` accept
  `nvmtl_gfx11_spi_baryc_valid_1x_raw` and reject with
  `"SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)"`. The cold-state preamble
  reset stays `0x00020000` (safe default before the PS pipeline emits its own value).
- `nvmtl_native_render_g1_runtime.c`: `nvmtl_g1_runtime_validate_ps` parity check (G1 `rounded_rect_ps`
  uses `0x00000000` with `SPI_PS_INPUT_ENA=0x0F02` and passes; invalid bits fail closed).

## 2. Texture-view fail-closed hardening

`NVMTLObjects.m` `-[NVMTLEncoder setFragmentTexture:atIndex:]` `_g2Cap` block now inspects the bound
view before admitting it. The G2 T# encoder can only describe the root slice 0 / mip 0 / root pixel
format / root texture type, so a view is rejected when:

- `nt->_baseSlice != 0`
- `nt->_baseLevel != 0`
- `[nt pixelFormat] != [fRoot pixelFormat]`
- `[nt textureType] != [fRoot textureType]`

A rejected view latches `NVMTL_G2_FB_UNSUPPORTED_TEXTURE`, records the shape, logs under
`NVMTL_RENDER_G2_LOG=1`:

```
nvmtl-g2: texture view rejected slot=%u baseSlice=%u baseLevel=%u viewFmt=%u rootFmt=%u viewType=%u rootType=%u
```

and is **not** admitted into `_g2Cap` (no `set_frag_texture_ex`, no native-buf registration, no
IOSurface share promotion). A same-layout identity view (`baseSlice==0 && baseLevel==0 && fmt==rootFmt
&& type==rootType`) remains safe and takes the existing admission path.

Defense-in-depth: `nvmtl_g1_exec_encode_tex_desc_ex` (linear), `nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex`
(tiled depth) and `nvmtl_g1_exec_encode_tex_desc` (legacy surface) reject nonzero `mip_level`/`slice`
with `NVMTL_G1_EXEC_ERR_TEX_DESC` without touching `out_t`. `g2_rt_build_set0_table` forwards
`ts->mip_level`/`ts->slice` into these descriptors.

## 3. 2DArray multi-slice CPU upload

`NVMTLObjects.m` `replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:` now supports
`MTLTextureType2DArray` (`mtl_type == 3`) regions with `depth > 1`:

- Iterates slices `slice .. slice + depth - 1` (plus `region.origin.z` when present), bounded by
  `[self arrayLength]`; out-of-range requests are refused without touching the VkImage or plane.
- `bytesPerImage` defaults to `bytesPerRow * height` when 0 (Metal spec); multiplication and
  `bytesPerImage * depth` overflow are refused.
- Each slice is written to the VkImage and mirrored to the linear `_g2NativeBuf` plane using the same
  destination slice index (`start + zi + _baseSlice`), so RADV and native G2 views stay consistent.
  The mirror helper validates geometry/overflow internally and fails safe (returns 0) without
  corrupting memory.
- Non-3D / non-2DArray depth or `origin.z` remains refused as before. `replaceRegion:mipmapLevel:`
  with `depth > 1` continues to forward to the slice method with `bytesPerImage = row * height`.

## 4. Diagnostics (SceneKit M1 ready)

- **T# encode reject** (`g2_rt_build_set0_table`):
  ```
  fragment texture T# encode rejected slot=%u ov_fmt=%u tiling=%u %ux%u pitch=%u array=%u alloc=%llu vmid_b=%d stride_ok=%d tex_type=%u slice=%u mip=%u
  ```
  `vmid_b` is a boolean (`0`/`1`); no raw VMID-B VA is logged.
- **Binding counts** in G2 compile/meta/invariant failure strings: `n_tex`, `n_samp`, `n_buf`,
  `n_inputs`, `user_sgprs` (plus bound texture/sampler counts where relevant).
- **Per-slot rejected texture shape log** under `NVMTL_RENDER_G2_LOG=1`: up to 8 lines per capture
  (`G2_RT_TEX_SHAPE_LOG_MAX`), while the structured first-shape latch (`tex_shape_valid` / `tex={...}`)
  and the frozen 37-bit capture diagnostic mask are unchanged.
- **`_airFcHash`**: the otherwise-unconsumed 8-byte digest prefix is logged under
  `NVMTL_RENDER_G2_LOG=1` (`nvmtl-g2: FC specs hash=... n=...`). `NVMTLObjects.h`/`NVMTLLibraryLoad.m`
  are untouched.

## 5. Frozen invariants preserved

- `kKextBuild = 36` (`src/phxbringup/v2/PhxV2Tables.h`, untouched).
- `NVMTL_G2_CAP_DIAG_COUNT = 37u` and the frozen 13 G2 fallback buckets (`NVMTL_G2_FB_REASON_COUNT = 13`).
- 4x MSAA stays fail-closed (`NVMTL_G2_FB_UNSUPPORTED_MSAA = 0x400`, `NVMTL_G2_FB_UNSUPPORTED_RESOLVE = 0x800`);
  the resolve-action/MSAA refusal strings are unchanged.
- `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remains exact-`"1"` opt-in (loader untouched by this track).
- No changes to `src/phxbringup/`, `src/phxaccel/`, `tools/security/`, `tools/stage3_air_nir_poc/`,
  `Makefile`, `tools/nullarc_offline_ci.py`, or license files.

## 6. Cross-track integration notes

- **NM1**: once `nvmtl_gfx11_spi_baryc.h` is merged, the three `__has_include` blocks automatically
  bind to NM1's authoritative constants/predicates; the fallback block is then inactive.
- **NM3**: `NVMTLObjects.m` call sites keep `nvmtl_vk_native_buf_mark_cpu_upload(...)` compatible.
  Full-plane bounds are known at the mirror call site in `replaceRegion:...slice:...` (`region` covers
  the full width/height at `level + _baseLevel`, and `start..start+nz` covers the requested layers); a
  future `_ex`/full-plane upload helper can be wired there in a 3-line hook. Coherency headers,
  `nvmtl_vk.c`, `NVMTLEventSync.m`, `nvmtl_native_render_multipass.{c,h}` are untouched by NM2.
- `tests/test_wave18b_scenekit_contract.py` required no token updates: all pinned G2 runtime/ObjC
  diagnostic tokens and frozen invariants still match.

## 7. Offline verification

Run under `nice -n 15`:

```sh
make -j2 build/tests/test_native_render_g2 build/tests/test_native_render_g2_runtime
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g2
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g2_runtime
python3 -B tests/test_wave18b_scenekit_contract.py
python3 -B tests/test_wave18c_g2_baryc_views.py
python3 -B tests/test_wave18c_g2_tex_diag.py
python3 -B .github/scripts/privacy_audit.py --diff origin/main...HEAD
```

Coverage added:

- `tests/test_native_render_g2.c`: raw IB + multipass validator whitelist accept `{0x00000000, 0x00020000}`,
  reject CENTROID/reserved/bit 20/bit 24/`0x000A0000`; cold-state reset stays `0x00020000`.
- `tests/test_native_render_g2_runtime.c`: compile-hook and meta/invariant whitelist cases (CENTER with
  `0x0F02` accepted; CENTER without POS_FLOAT_ENA rejected; invalid bits rejected with hex/ENA/count
  diagnostics); T# reject diagnostic fields (and no raw VA); view `slice`/`mip_level` rejection;
  2DArray `RGBA32Float` `IMG_FMT=63 TYPE=13 DEPTH=2`; `nvmtl_g1_exec_encode_tex_desc_ex` slice/mip
  rejection; bounded per-slot rejected texture logging.
- `tests/test_wave18c_g2_baryc_views.py`, `tests/test_wave18c_g2_tex_diag.py`: source/contract pins.
