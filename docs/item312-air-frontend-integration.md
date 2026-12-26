# Item 312 — independent offline AIR text frontend / metadata integration

- **Status:** independent offline verification and isolated CPU test only. No production file,
  decoder behaviour, gate, cache namespace, Makefile, CI catalog or installer file was changed;
  no activation, no GPU/Metal/IOKit probe, no live-path read/write, no LLVM code/tool/import.
- **Base:** `origin/main` containing `6008d3e` (PR #265 merge).
- **Added:** `tests/test_item312_air_frontend_integration.c` (original hand-authored bitcode
  fixtures + assertions) and `tests/test_item312_air_frontend_integration.py` (runner).

## 1. What is genuinely integrated

The test feeds `nvmtl_air_decode_to_text()` output from hand-authored
`nvmtl_air_decode_semantic()`-accepted fixtures into the real consumers already in the repository:

1. **Actual AIR text frontend + loader** (when `MESA_DIR`/`MESA_BUILD` point at a built Mesa
   tree): `tests/test_item312_air_frontend_integration.py` builds the real
   `libnullarc_air_nir.dylib` with `tools/stage3_air_nir_poc/build_dylib.sh` into a private
   `build/` directory and runs the real `nvmtl_air_nir_compile()` /
   `nvmtl_air_nir_compile_graphics()` path (`src/nmplugin/nvmtl_air_nir_loader.c` ->
   `air_nir_compile_text()` -> NIR validation -> ACO). No fake frontend or parser substitute is
   used.
2. **Actual pure-C metadata consumers** (always, no Mesa required):
   - `nvmtl_air_nir_cache_entry_name()` (`src/nmplugin/nvmtl_air_nir_isa_cache.c:238`);
   - `nvmtl_air_nir_parse_graphics_bindings()` (loader.c:2318),
     `nvmtl_air_nir_parse_graphics_buffer_usage()` (:2329),
     `nvmtl_air_nir_parse_graphics_texture_usage()` (:2406),
     `nvmtl_air_nir_graphics_arg_list_present()`;
   - `nvmtl_g2_vin_parse_air_inputs()` (`src/nmplugin/nvmtl_native_render_g2_runtime.c:5010`);
   - the loader's compute metadata binding walk (`air_parse_bindings()`, loader.c:1490) is
     exercised through the real compile path: `layout_valid`, `buffer_binding`,
     `buffer_type_size`, `buffer_type_align`, `scalar_binding` and `scalar_bytes` are asserted.

Run:

```sh
# Metadata consumers + negative/unsupported decode coverage (no Mesa):
nice -n 15 python3 -B tests/test_item312_air_frontend_integration.py

# Full check including the real AIR text frontend:
MESA_DIR=<external Mesa checkout> MESA_BUILD=<its build dir> \
  nice -n 15 python3 -B tests/test_item312_air_frontend_integration.py
```

Without `MESA_DIR` the runner still runs the metadata/negative suite (139 checks) and prints a
clean frontend-compile SKIP; with a real Mesa tree it ran 331 checks under ASan/UBSan and passed
against both the release and debug Mesa builds.

## 2. Measured acceptance (real frontend + loader, hand-authored fixtures)

All successful compute modules compiled to a 4-byte ISA ending in `s_endpgm` (`0xBFB00000`),
`wave_size == 32`, direct argument layout, `layout_valid == 1`, and zero diagnostics.

| Fixture shape (emitted text) | Frontend/loader result |
| --- | --- |
| one `uint` scalar, `ret void` / `ret i32 <const>` / `ret i32 %0`, optional `internal` + datalayout | accepted; `user_sgpr_count=1`, `n_scalars=1`, `scalar_binding[0]=0`, `scalar_bytes[0]=4` |
| two `uint` scalars (`i32 %0, i32 %1`) with metadata indices 0,1 | accepted; `user_sgpr_count=2`, `n_scalars=2`, bindings 0,1 |
| `ptr addrspace(1)` + `air.buffer` metadata (`air.location_index` 0,1; address_space 1; size/align 4) | accepted; `user_sgpr_count=2`, `n_buffers=1`, `buffer_binding[0]=0`, size 4, align 4 |
| one buffer metadata arg + one scalar arg | accepted; `user_sgpr_count=3`, `n_buffers=1`, `n_scalars=1`, scalar binding 1, bytes 4, buffer slot 0 (2 words), scalar slot offset 2 |
| `!air.fragment`, no args, `ret void`, `air.render_target` output metadata | accepted; `n_buffers=0`, `n_scalars=0`, `user_sgprs=0`, `num_outputs=1` |
| `!air.vertex` with `air.vertex_input`/`air.position` metadata and `ret void` | metadata consumers accept (cache entry VS, graphics parsers, VIN parser: location 0 float4 valid); graphics **frontend rejects** (see §3) |
| `!air.vertex` with `air.buffer` metadata location 2 | metadata consumers accept (binding 2); graphics frontend rejects as above |

Metadata-consumer facts verified on the emitted text:
- `nvmtl_air_nir_cache_entry_name()` returns the exact entry name only for the matching stage key
  (`!air.kernel`/`!air.vertex`/`!air.fragment`); wrong-stage calls return 0 with `air.nir.entry`.
- Graphics binding/usage/texture parsers accept all emitted `!air.vertex`/`!air.fragment` shapes
  above and reject compute `!air.kernel` text as missing stage metadata; a declared-buffer-count
  disagreement fails closed (`disagrees with the compiled layout counts`).
- `nvmtl_g2_vin_parse_air_inputs()` decodes the emitted `air.vertex_input` node
  (`seen=1`, location 0 present/valid, 4x32 float) and returns 0 for compute/other text.
- For the empty fragment argument list (`!{}`), `nvmtl_air_nir_graphics_arg_list_present()`
  returns 0 while `nvmtl_air_nir_parse_graphics_bindings()` tolerates it as an empty list — an
  existing consumer asymmetry, recorded rather than changed.

## 3. Exact incompatibilities found (pinned by the test)

1. **Vertex stage cannot compile emitted text.** The 2C semantic subset emits only scalar/pointer
   returns, so a canonical `!air.vertex` module has `define void @...` plus output metadata. The
   actual frontend rejects it at `emit_graphics_return_outputs()`
   (`tools/stage3_air_nir_poc/air_nir_frontend.c:8405`): `vertex shader returns void despite
   declared outputs` (`AIR_NIR_ERR_PARSE`, loader `NVMTL_AIR_NIR_ERR_COMPILE`, graphics reason
   `PARSE_ERROR`). Metadata consumers still accept the same text (§2), so this is a frontend
   semantic gap of the 2C subset, not a metadata parse failure.
2. **Fragment with one scalar is rejected by the graphics layout gate.** The emitted
   `!air.fragment` text with one scalar argument parses, then fails the graphics sanity gate:
   `user_sgprs == 1 is not a valid graphics USER_DATA layout`
   (`src/nmplugin/nvmtl_air_nir_gfx_layout.c:489-500`, loader `ERR_COMPILE`, reason
   `SANITY_GATE`). The zero-argument fragment shape compiles.
3. **Integer widths 1..64 vs frontend 1/8/16/32/64.** The decoder accepts `INTEGER` width up to
   64 (`src/nmplugin/nvmtl_air_decode.c:866`) and emits `i<bits>`; `parse_type()` accepts only
   1/8/16/32/64 (`air_nir_frontend.c:655`). Two distinct observed behaviors:
   - emitted `i24` metadata index/type: `read_kernel_metadata()` only recognizes `!{i32 `
     (`air_nir_frontend.c:9896`), so it skips the arg descriptor and fails with
     `!air.kernel declares no arguments` (`:10073`; loader `ERR_COMPILE`);
   - emitted `i24` function return/parameter with a separate `i32` metadata index:
     `register_module_functions()` (`:11491`) clears the type-parse error and drops the
     parameter/return, then the frontend compiles successfully against the metadata
     (`n_scalars=1`, `layout_valid=1`). Acceptance is therefore **not type-faithful**; the 2C
     emitter should restrict widths to the frontend set or the frontend should fail closed.
4. **Unquoted punctuation in function names.** The decoder accepts any printable ASCII
   0x21..0x7e in the strtab name (`nvmtl_air_decode.c:1296`) and emits `@name` without LLVM
   quoting. Observed:
   - `item312,bad` compiles, but both frontend name parsing and
     `nvmtl_air_nir_cache_entry_name()` truncate it to `item312` (mismatch vs decoded name);
   - `item312(bad` is rejected by the frontend: `the parameter list of '@item312' is not
     terminated` (loader `ERR_COMPILE`).
   The semantic name check should be narrowed to a bare identifier (or emit quoted/escaped names
   and teach all text consumers to decode them).
5. **Compute return operands are ignored by the frontend.** `emit_terminator()` ignores `ret`
   operands for compute (`air_nir_frontend.c:8460`), so `ret void`, `ret i32 42` and
   `ret i32 %0` all compile to the same 4-byte `s_endpgm`; return semantics are only checked at
   the decoder/text layer, not in the ISA. This is pinned as current behavior.
6. **Metadata consumers are not interchangeable with frontend validation.** Stage-specific
   consumers accept vertex/fragment text that the graphics frontend later rejects (§3.1/3.2),
   and `nvmtl_air_nir_parse_graphics_bindings()` tolerates an empty argument list that the
   strict presence helper rejects. Both sides remain fail-closed in their own contracts.

## 4. Mesa requirement

The actual AIR text frontend includes Mesa types (`air_nir_frontend.c:31-39`) and
`build_dylib.sh:30-54` requires eight prebuilt Mesa static libraries in `MESA_DIR`/`MESA_BUILD`
(`libnir.a`, `libcompiler.a`, `libaco.a`, `libamd_common.a`, `libaddrlib.a`, `libmesa_util.a`,
`libblake3.a`, `libmesa_util_c11.a`). The repository contains no Mesa headers or libraries and
the frontend has no standalone no-Mesa parser mode. Metadata consumers (`nvmtl_air_nir_loader.c`
parsers, `nvmtl_air_nir_isa_cache.c` entry-name parser, `nvmtl_g2_vin_parse_air_inputs()`) are
pure C and need no Mesa. The test runner therefore skips only the frontend-compile section when
`MESA_DIR` is unset; it never substitutes a fake frontend.

## 5. Remaining genuine AIR fixture, loader and cache gaps

- **Fixtures:** all bitcode is original hand-authored version-2 subset material from the test's
  own bit writer; no real Apple-emitted AIR bitcode is decoded or emitted, and no LLVM
  code/tool/import is used.
- **Semantic coverage:** the 2C subset still lacks real AIR bodies (loads/stores/GEP/control
  flow/calls/intrinsics), aggregates/floats/vectors, multiple blocks/functions,
  metadata blobs/debug metadata and the simdgroup unroll/byte-GEP path, so real AIR kernels
  cannot be fed through the decoder yet.
- **Loader:** compute scalar/buffer metadata binding was exercised end-to-end; vertex/fragment
  compile acceptance is blocked by §3.1/3.2. The Objective-C umbrella consumers
  `nvmtl_entry_of()`, `nvmtl_visible_of()` and `nvmtl_air_names()` in
  `src/nmplugin/NVMTLLibraryLoad.m` are not runtime-exercised by this test (they are static
  functions inside the large plugin umbrella build); they remain a source-level consumer
  contract only. In particular `nvmtl_air_names()` resolves only buffer/texture/sampler nodes
  carrying `air.location_index`/`air.arg_name`, while the 2C scalar nodes surface no named
  arguments.
- **Cache:** no decoder output is wired into cache code; `NVMTL_CACHE_CONTRACT_VERSION` remains
  `a1`, `NVMTL_CACHE_KIND_AIR_TEXT` remains 3, and the AIR text key format is unchanged. The
  integration test disables the disk ISA cache (`NVMTL_AIR_NIR_CACHE=0`) and does not exercise
  cold/warm/corrupt cache equivalence for decoder-emitted text. A future standalone decoder
  still needs a distinct cache namespace/tag, cold-cache evidence, and preservation of the
  current no-activation fail-closed contract.
