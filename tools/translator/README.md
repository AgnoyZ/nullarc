# Translator build pipeline — `libnvmtl_translate.dylib`

Reproducible build of the Metal AIR → SPIR-V translator the NVMTL plugin loads,
from the pinned NullMoth driver 2.4.1 source, plus the nullarc patches for
B-29 (mixed-storage pointer merge) and B-36 (vertex amplification count).

## Licence

The translator is **LGPL-3.0-or-later**. It is derived from
[metal2vulkan](https://github.com/steelbrain/metal2vulkan), Copyright (C) Anees
Iqbal, with NullMoth Systems modifications under the same licence
(`THIRD_PARTY_NOTICES.md`, `LICENSES/LGPL-3.0-or-later.txt`). The patches under
`tools/translator/patches/` are derivative works of that source and stay
LGPL-3.0-or-later, with their upstream derivation stated in each patch header.
The build script and this document are original nullarc code under MIT.

## Pinned provenance

| | |
|---|---|
| Upstream project | `https://github.com/nullmoth/nvidia-macos-driver` |
| Upstream tag | `v2.4.1` = `05d277d37b4e07cda48ef4b7745226ee8c63df33` |
| Source tarball | `https://github.com/luuumi-dev/nullarc/releases/download/v0.3.0-alpha/nvmtl-translator-source.tar.gz` |
| Tarball SHA-256 | `1252d982578b19e18144266aab994bb354a757c7491dcb33c15518b6791c3f3c` |
| Extracted root | `nvmtl-translator-2.4.1/` (contains `translator/translator` and `translator/wrapper`) |
| Live library | `libnvmtl_translate.dylib`, SHA-256 `adee7bf50a4f1fd4d1e604cc87f736363eba2f5f23d2e82b1bb31143b92e50a2`, 14.4 MiB |
| Upstream head inspected | `680aeb08247197aa05c7f380f4ff59189a7bc4ef` (2026-12-14) |

The tarball is byte-identical to the tagged tree: `diff -rq` against
`git archive v2.4.1 translator` reports no differences. Keep the extracted
source and downloads **outside the repository**; the script defaults to
`/tmp/item76-translator-src` and never writes into the worktree except the
build output directory. The build runs in a throwaway copy under that source
directory, so the extracted pinned tree stays pristine and repeated builds do
not need a fresh checkout.

## Prerequisites

- macOS x86_64 (the live library is `x86_64`).
- Rust 1.87 or newer (`rustc 1.90.0` was used). The translator's native emitter
  parses LLVM IR itself; **no LLVM headers or `libLLVM` are needed to build it**.
  The `air-runtime/libLLVM.dylib` next to the live translator is a separate
  Apple-ABI AIR parser used by the wrapper's `llvm-dis` path, not a build input
  of this cdylib.
- Xcode Command Line Tools: `nm`, `install_name_tool`, `codesign`, `shasum`.
- `curl`, `git`; `spirv-dis`/`spirv-val` (SPIRV-Tools) for the offline tests.
- `taskpolicy` is used automatically when present (`taskpolicy -b nice -n 15`)
  so a build never competes with the 120 Hz desktop.

## Usage

```sh
# Print the pinned source, patch series, output directory and tool state.
# Never downloads or writes.
tools/translator/build-translator.sh --dry-run

# With the pinned source extracted: verify every patch applies cleanly.
ITEM76_TRANSLATOR_SRC=/tmp/item76-translator-src \
  tools/translator/build-translator.sh --check

# Full reproducible build: fetch if needed, verify SHA-256, apply the patches,
# build, set @rpath install name, ad-hoc sign, verify the exported ABI.
ITEM76_TRANSLATOR_SRC=/tmp/item76-translator-src \
CARGO=$HOME/.cargo/bin/cargo \
  tools/translator/build-translator.sh
```

Environment:

| Variable | Default | Meaning |
|---|---|---|
| `ITEM76_TRANSLATOR_SRC` | `/tmp/item76-translator-src` | directory holding the tarball and/or extracted source |
| `ITEM76_TRANSLATOR_OUT` | `<repo>/build/translator` | staging output directory |
| `ITEM76_WITH_ITEM35` | `1` | apply `tools/item35-air-imageblock/0001-…patch` first |
| `CARGO` | `cargo` | cargo binary |
| `SKIP_SIGN` | `0` | skip the ad-hoc `codesign` step |

The script never installs anything and never touches
`/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle`,
`/Library/GPUBundles`, EFI, AuxKC, NVRAM or SIP.

## Patch series

Applied in naming order from the extracted source root:

1. `0001-imageblock-per-lane-coordinate-scale.patch` — Item 35's existing
   per-lane imageblock coordinate bound (kept out of this directory because it
   predates Item 76; disable with `ITEM76_WITH_ITEM35=0`).
2. `0002-b29-mixed-storage-pointer-load-phi.patch` — lowers Metal
   `addrspace(0)` pointer merges/selects that join Function-storage and
   Private-storage (or distinct Function/Private) pointers: load-only merges
   emit per-edge loads plus a value phi; store-through or load+store merges
   emit an integer arm-tag phi with tag-guarded stores and tag-selected loads;
   cross-storage Function/Private pointer selects emit guarded stores and
   direct loads. Pointer-escaping or pointer-typed memory uses stay refused.
3. `0003-b36-vertex-amplification-count-abi.patch` — adds
   `nvmtl_translate_set_vertex_amplification_count(u32)` (per-thread, like the
   existing raster-sample-count setter), applies it in the shared option
   wrapper, and honors an optional `"vertex_amplification"` field in the
   `nvmtl_translate_samplers` JSON payload, so the core's existing
   `[[amplification_id]]` → `BuiltIn ViewIndex` (`OpCapability MultiView`, plus
   `Flat` in fragment stages) and `[[amplification_count]]` constant lowering
   is reachable.

## ABI contract

The live 2.4.1 library exports exactly 18 symbols; a candidate must match that
set. The build script compares `nm -gU` output byte-for-byte against the list
and fails on any difference. Patch 3 adds one exported setter, so the candidate
exports 19 and the offline test asserts that exact delta.

```
_nvmtl_link_externs            _nvmtl_translate
_nvmtl_link_runtime            _nvmtl_translate_fc
_nvmtl_link_visible            _nvmtl_translate_free
_nvmtl_lower_buffer_addresses  _nvmtl_translate_samplers
_nvmtl_lower_buffer_addresses_ex   _nvmtl_translate_set_caps
_nvmtl_lower_buffer_addresses_g2   _nvmtl_translate_set_raster_sample_count
_nvmtl_lower_mesh              _nvmtl_translate_set_threadgroup_lengths
_nvmtl_lower_mesh2             _nvmtl_visible_refs
_nvmtl_reflect
_nvmtl_reflect_fc
```

The install name is `@rpath/libnvmtl_translate.dylib`, matching the deployed
library. The live dylib links only `libiconv.2.dylib` and `libSystem.B.dylib`;
it has no `LC_RPATH` and does not link `air-runtime/libLLVM.dylib`.

## Verification

```sh
python3 -B tests/test_translator_pipeline.py
# or
make test-translator-pipeline
```

The test checks the repository layout and licence headers, runs the script's
dry run, applies the patch series with `git apply --check` when the pinned
source is present, and — when a candidate dylib is available at
`ITEM76_TRANSLATOR_DYLIB` or `build/translator/libnvmtl_translate.dylib` —
translates the synthetic B-29/B-36 fixtures and validates the SPIR-V. It never
loads the live bundle and never submits GPU work.

See [`docs/TRANSLATOR-PIPELINE-B29-B36.md`](../../docs/TRANSLATOR-PIPELINE-B29-B36.md)
for the ABI audit, root causes and the reversible Stage 2 repack plan.