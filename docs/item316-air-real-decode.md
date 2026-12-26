# Item 316 — real f32/vector constant-return AIR semantic decode (original C)

- **Status:** CPU-only original C source + original hand-authored bitcode fixtures + real external-Mesa
  frontend/loader evidence; no LLVM code/imports/tools for decoding, no translator, SPIR-V, Vulkan or RADV
  dependency, no production activation, no runtime caller, no gateway/legacy-gate change, no cache
  namespace change (`NVMTL_CACHE_CONTRACT_VERSION` stays `a1`), no GPU/Metal/IOKit probe, no install,
  deployment or system mutation.
- **Base:** `origin/main` including `12c42a1` (PR #272 merge).
- **Independent PR:** item317 remains separate; this item does not touch any cache gateway or old test
  expectation.

## 1. Apple Metal compiler availability (measured on this host)

Genuine AIR input from tiny original MSL would use the installed `xcrun metal` compiler. That compiler is
not installed on this host:

| Check | Result |
| --- | --- |
| `xcode-select -p` | `/Library/Developer/CommandLineTools` (no Xcode application) |
| `ls /Applications \| grep -i xcode` | no `Xcode.app` |
| `xcrun --sdk macosx --find metal` | `xcrun: error: unable to find utility "metal", not a developer tool or in PATH` (exit 72) |
| `xcrun --find metallib` | same diagnostic (exit 72) |
| `/Library/Developer/CommandLineTools/usr/bin` | no `metal`/`metallib` tool |

No install was attempted. **Blocker:** the Metal compiler is not available on this host, so no genuine
Apple `.air` binary was generated or committed. Verification uses original hand-authored bitcode
fixtures, while the reproducible generator is included and exits cleanly with this diagnostic when the
compiler is missing:

```sh
nice -n 15 python3 -B tools/item316_air_real_gen.py        # exit 2 + diagnostic when metal is absent
```

The generator embeds tiny original MSL for `fragment float4` constant color, `vertex float4` constant
position and a minimal compute store, and would invoke only `xcrun --sdk macosx metal -c` into ignored
`build/` output. No binary fixtures are committed.

## 2. Bitcode format confirmation (published docs + controlled reference fixtures)

LLVM's published *LLVM Bitcode File Format* documents version-1 relative operand encoding for function
instruction operands (for example `RET`), and does not document the `CONSTANTS_BLOCK` aggregate record
layout. The decoder follows these independently confirmed facts:

- **`CST_CODE_AGGREGATE` operands are absolute value-list IDs, not relative IDs.** Controlled standalone
  reference: an original tiny C fixture compiled with the installed `clang` as a bitcode input generator
  only (kept under ignored `build/`, never decoded with any LLVM tool and never committed) and inspected
  with an original standalone bitstream record dumper. A constant `struct S { int a; int b; float c; }`
  produced `CST_CODE_AGGREGATE [8, 9, 10]` after scalar constants at value IDs `5, 6, 7` (relative
  encoding would have been `[3, 2, 1]`); `int *arr[2] = { &x, &y }` produced `[0, 1]`, the absolute module
  global IDs. Function `RET` remained relative as documented and is preserved unchanged.
- **`CST_CODE_DATA` (record code 22) is the common representation for constant numeric vectors** in
  modern bitcode. The same controlled reference emitted `v4f { 0.1f, 0.5f, 0.25f, 1.0f }` as
  `CST_CODE_DATA [1036831949, 1056964608, 1048576000, 1065353216]` — raw IEEE-754 f32 bit patterns
  `0x3DCCCCCD, 0x3F000000, 0x3E800000, 0x3F800000` in lane order. `v4i`, `v4s`, `v4c`, `v2d` and
  `v2l` vectors used one raw operand per element, zero-extended to 64 bits (for example `-1` as i32 is
  `4294967295`, `-100` as i16 is `65436`, a 64-bit element is one full 64-bit operand).

The hermetic tests do not invoke clang or any LLVM tool; they use original hand-authored fixtures with
fixed explicit value-ID vectors derived from these rules.

## 3. Implemented semantic decode (original C, `nvmtl_air_decode.{h,c}`)

`nvmtl_air_decode_semantic_ex(air, size, flags, info, mod, err)` is additive; the existing
`nvmtl_air_decode_semantic()` forwards `flags = 0` and its pinned 2C accepted subset/status codes are
unchanged (item303/item312 tests still pass unedited). With
`NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR` the same original C reader additionally accepts:

- **Types:** `TYPE_CODE_FLOAT` (f32 only, `float_bits = 32`) and `TYPE_CODE_VECTOR` with 1..4 lanes of
  f32 or integer. Integer widths in the extended path are restricted to the frontend's `1/8/16/32/64`
  set so no type is silently dropped; vector element types must be already-decoded scalar integer/float
  types (no nested/void/function/pointer elements). Half/double/aggregate/struct/other types, >4-lane
  vectors and out-of-range type refs fail closed.
- **Constants:**
  - `CST_CODE_FLOAT`: exact 32-bit IEEE-754 pattern; rejects operands wider than 32 bits and non-float
    set types.
  - `CST_CODE_AGGREGATE`: vector literal whose operands are **absolute** value IDs that must resolve to
    earlier scalar constants of the vector's element type; absolute ID `0` (function value), out-of-range
    IDs, non-constant targets (arguments), wrong element types and wrong lane counts fail closed.
  - `CST_CODE_DATA` (code 22): vector constant with raw per-element operands; supports f32 and integer
    vectors, checking lane count and that every raw operand fits the element width (64-bit elements use a
    full 64-bit operand). Non-vector set types and over-width operands fail closed.
  - `CST_CODE_NULL` for a vector zeroinitializer. `NULL` is refused for scalar float.
- **Function/entry:** single-block relative-operand `RET` of a decoded f32/vector constant or argument
  with matching return type; single AIR entry metadata graph (`!air.vertex` / `!air.fragment`,
  outputs/inputs nodes, argument descriptors, `air.position`, `air.render_target`, `air.buffer`
  descriptors) via the existing strict `METADATA_*` subset. Unsupported instructions (calls,
  loads/stores, GEP, matrix markers), metadata records outside the subset, multiple blocks/functions and
  malformed/truncated/oversize input remain structured fail-closed errors. The extended path also
  refuses function names outside the bare unquoted identifier set `[A-Za-z_.$][A-Za-z0-9_.$]*`; unknown
  flags return `ERR_ARG`.
- **Text:** `nvmtl_air_decode_to_text()` emits the canonical subset extended with `<N x float>` /
  `<N x i32>` types/constants and exact `float 0x%08X` patterns (frontend-exact bit spelling, no decimal
  round-trip), vector literals `<float 0x..., ...>` / `<i32 ..., ...>` and `zeroinitializer`. The 2C text
  output for old fixtures is byte-identical.

The extended API had no runtime caller in Item 316 itself; Item 316 remains unwired as a standalone
decoder change. Item 318 later narrows the production consumer edge to the exact gateway v2
(`src/nmplugin/nvmtl_air_gateway.{c,h}`, which now uses `nvmtl_air_decode_semantic_ex` /
`NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR` for proven constant VS/PS) plus the pure-C strict loader
(`src/nmplugin/nvmtl_air_loader_strict.{c,h}`) called only by `NVMTLLibraryLoad.m` under
`NVMTL_AIR_STRICT=1`; decoder source is unchanged. No default gate or `a1` cache record/key changed,
and the decoder remains free of LLVM/Vulkan/RADV/dlopen/env/I/O/cache calls (audited by the test runner;
combined allowlist negative fixtures cover unexpected callers, lookalike filenames, production direct
gateway activation and unneeded interfaces).

## 4. Verification

Run:

```sh
# Hermetic (no Mesa): decode/text/metadata/negative checks, 184 checks
nice -n 15 make -j1 test-item316-air-real-decode

# With the external Mesa tree: also builds the real libnullarc_air_nir.dylib, compiles decoded VS/PS
# text and independently written golden expected text, and compares ISA/ABI (667 checks)
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 make -j1 test-item316-air-real-decode

# Optional: print stable ISA/ABI/golden-text evidence lines (also identical across release/debug)
ITEM316_EVIDENCE=1 MESA_DIR=... MESA_BUILD=... nice -n 15 make -j1 test-item316-air-real-decode
```

The external release (`.../mesa-min/build`) and debug (`.../mesa-min/build-dbg`) builds were both
exercised; both passed all 667 checks and produced byte-identical evidence lines (ISA bytes, FNV-1a ISA
digest, ABI registers and golden-text digest). `tests/test_item316_air_real_decode.py` drives the
ASan/UBSan harness, the static source/symbol audit and the optional dylib build; repository privacy audits
were run separately (`privacy_audit.py --diff origin/main`, full, and explicit staged/new-file scan:
0 violations).

Decoded fixtures and measured independent evidence:

| Fixture (`bytes -> decoder -> text`) | Real frontend/loader/ISA evidence |
| --- | --- |
| `!air.fragment`, `define <4 x float> @item316_ps_const()`, aggregate constants `ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>` | decoder text equals independently written `kGoldenPsConst`; compiling decoder text and golden text gives byte-identical ISA and identical ABI; stage `FRAGMENT`, entry `item316_ps_const`, Wave32, `num_outputs=1`, `n_buffers=0`, `n_scalars=0`, `user_sgprs=0`, `arg_abi=DIRECT`, `spi_shader_col_format=4` (MRT0 FP16_ABGR), `cb_shader_mask=0xF`; release/debug ISA 28 bytes/7 instructions, digest `20614ef9033d74dc`, ends `s_endpgm`, contains an export dword (`& 0xFFFF0000 == 0xF8000000`) |
| Same fragment with lane 0 changed `0x3DCCCCCD -> 0x41200000` | decoder text equals independent `kGoldenPsConstAlt`, golden ISA/ABI match, and ISA differs from the original color |
| `!air.fragment` `item316_ps_data` using `CST_CODE_DATA [0x3DCCCCCD, 0x3F000000, 0x3E800000, 0x3F800000]` | exact lane bits/order; text equals independent `kGoldenPsData`; golden ISA/ABI match; emitted ISA bytes and digest `20614ef9033d74dc` are identical to the aggregate-constant fixture with the same color |
| `!air.vertex`, `define <4 x float> @item316_vs_pos()`, constant `(0.5,-0.5,0.25,1.0)`, `air.position` output | exact golden text/ISA/ABI match; stage `VERTEX`, entry `item316_vs_pos`, Wave32, `num_outputs=1`, `user_sgprs=0`, `arg_abi=DIRECT`, `vs_param_exports=0`, `vs_has_attr_ring=0`, `spi_shader_pos_format=4`; release/debug ISA 80 bytes/20 instructions, digest `695ce8e6c638006b`, export + `s_endpgm` |
| `!air.vertex` `item316_vs_abs_a` with fixed explicit absolute IDs `[7,5,6,4]` (`f3,f1,f2,f0`) after unrelated preceding module float constants (IDs 1..3) | exact decoded bits `0x3F800000, 0x3F000000, 0x3E800000, 0x3DCCCCCD`; wrong relative resolution `[1,3,2,4]` would silently select different valid floats `0x3E4CCCCD, 0x3F400000, 0x3D4CCCCD, 0x3DCCCCCD`; exact golden text/ISA/ABI match (84 bytes/21 instructions, digest `e8d6c2dd97c32343`), differs from plain position VS |
| `!air.vertex` `item316_vs_abs_b` fixed absolute IDs `[1,7,1,4]` — repeated references and a direct preceding module-constant lane `m0,f3,m0,f0` | exact bits `0x3E4CCCCD, 0x3F800000, 0x3E4CCCCD, 0x3DCCCCCD`; goldens match (80 bytes/20 instructions, digest `de8a25da08526b3b`), distinct from the other VS results |
| `!air.fragment` with one `air.buffer` arg (`ptr addrspace(1)`) + constant color, fixed absolute aggregate IDs `[6,7,7,8]` shifted by module constants and argument | exact golden text/ISA/ABI match; `n_buffers=1`, `n_scalars=0`, `user_sgprs=2`, slot 0 `BUFFER`/index 0/offset 0/size 2; `nvmtl_air_nir_parse_graphics_bindings()` independently resolves nonzero binding 2 (`air.location_index` i32 2,1; size/align i32 16); ISA 28 bytes/7 instructions, digest `0705af182fa20a24` |
| `!air.fragment` returning `zeroinitializer` via `CST_CODE_NULL` | exact golden text/ISA/ABI match; `num_outputs=1`, `user_sgprs=0`, MRT0 metadata; ISA 16 bytes/4 instructions, digest `cd2bb3ed550106b9`, differs from color ISA |
| `<4 x i32>` `CST_CODE_DATA` `item316_int_data` (`[0xFFFFFFFF,0x80000000,0x7FFFFFFF,0]`) | exact raw bit preservation and signed canonical text `<i32 -1, i32 -2147483648, i32 2147483647, i32 0>` |
| Extended decode negatives | old 2C API refuses float/vector (`ERR_UNSUPPORTED_SEMANTIC`), unknown flags `ERR_ARG`, half/double type, vector count 0/5, void/bad element, extended `i24`, >32-bit float operand, float record on i32, null scalar float, aggregate wrong lane count / absolute ID 0 / oob / wrong element type / argument lane / scalar type, `CST_CODE_DATA` wrong lane count / >32-bit operand / scalar type (f32 and i32), return type mismatch, call instruction, punctuated name, missing named metadata/strtab and truncated bytes all fail with structured errors |

## 5. Remaining gaps (not claimed)

- **Genuine Apple AIR:** no Apple `.air` is generated or decoded here; Apple's real module records
  (`METADATA_STRINGS` blob encoding, extra named metadata, globals, function attributes/attachments,
  debug metadata) and real AIR bodies (loads/stores/GEP/control flow/calls/intrinsics, simdgroup
  unroll/byte-GEP) remain unverified/unsupported. The Metal generator is ready for a host with the
  toolchain; real bitcode would be the next step to add those records with actual record dumps.
- **Graphics coverage:** only constant f32/vector returns with the existing metadata subset (plus one
  buffer binding); varying interpolation, position/attribute load instructions, textures/samplers,
  MRT >0 and non-constant arithmetic are not decoded. No GPU execution or packet submission is claimed
  (ISA/ABI evidence is offline CPU-only).
- **Compatibility:** the old `nvmtl_air_decode_semantic()` keeps its pinned 2C acceptances (including
  integer widths outside the frontend set and unquoted punctuation) because item312 pins those as old
  behavior; callers choosing the type-faithful extended path use `nvmtl_air_decode_semantic_ex()` with
  the flag. Standalone dylib ABI/loader/cache namespace activation remain separate from this decoder change;
  Item 318 wires the scoped gateway v2 + strict loader path behind `NVMTL_AIR_STRICT=1` and keeps the
  default path unchanged.
