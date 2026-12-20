# Item 76 — translator build pipeline, B-29 and B-36 audit

Status: **Stage 1 offline complete.** A reproducible `libnvmtl_translate.dylib`
build was produced from the pinned NullMoth 2.4.1 source, and the B-29 and
B-36 patches were implemented and verified on the CPU. Nothing was installed,
replaced or loaded: the live `/System/.../NVMTLDriver.bundle`, `/Library`,
EFI, AuxKC, NVRAM, SIP and WindowServer were only read, never written, and no
GPU workload was submitted. Every build and test ran with
`taskpolicy -b nice -n 15 … -j2`.

## 1. Live ABI and provenance

### 1.1 The deployed library

| | |
|---|---|
| Path | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| SHA-256 | `adee7bf50a4f1fd4d1e604cc87f736363eba2f5f23d2e82b1bb31143b92e50a2` |
| Size / arch | 14.4 MiB, `Mach-O 64-bit dynamically linked shared library x86_64` |
| `LC_ID_DYLIB` | `@rpath/libnvmtl_translate.dylib`, current/compat 0.0.0 |
| Linked libraries | `/usr/lib/libiconv.2.dylib`, `/usr/lib/libSystem.B.dylib` |
| `LC_RPATH` / `LC_BUILD_VERSION` | none |
| Exported symbols (`nm -gU`) | 18, listed below |

The library is a Rust `cdylib` built from `metal2vulkan`'s native emitter. It
does **not** link `libLLVM`: `nm -a` contains no LLVM symbol and `otool -L` has
no `air-runtime` dependency. Strings show a static Rust build
(`/build/nvmtl-build/...`, `rustc/48a229c…`).

```
_nvmtl_link_externs              _nvmtl_translate
_nvmtl_link_runtime              _nvmtl_translate_fc
_nvmtl_link_visible              _nvmtl_translate_free
_nvmtl_lower_buffer_addresses    _nvmtl_translate_samplers
_nvmtl_lower_buffer_addresses_ex _nvmtl_translate_set_caps
_nvmtl_lower_buffer_addresses_g2 _nvmtl_translate_set_raster_sample_count
_nvmtl_lower_mesh                _nvmtl_translate_set_threadgroup_lengths
_nvmtl_lower_mesh2               _nvmtl_visible_refs
_nvmtl_reflect
_nvmtl_reflect_fc
```

### 1.2 `air-runtime/libLLVM.dylib`

| | |
|---|---|
| SHA-256 | `c8f4db33ebf63a2e691690435b4a8bf470c0f307b10a09a0c8c58930f0dc499d` |
| Install name | `@loader_path/libLLVM.dylib`, current version 21.1.8 |
| Linked libraries | `libffi`, `libedit`, `libSystem`, `libz`, `@loader_path/libzstd.1.dylib`, `libxml2`, `libc++` |
| Version strings | `LLVM version 21.1.8`, `Homebrew LLVM version 21.1.8` |

No local LLVM development installation exists on this host: `llvm-config` is
absent, there is no `/opt/local/bin/llvm*`, no Homebrew, and Apple clang is
21.0.0. None of that blocks the build — the translator is Rust and parses
textual LLVM IR itself; `libLLVM.dylib` belongs to the wrapper's optional
`llvm-dis` path for AIR bitcode, not to this cdylib's link line.

### 1.3 Pinned source

| | |
|---|---|
| Tarball | `nvmtl-translator-source.tar.gz` from nullarc `v0.3.0-alpha` |
| Tarball SHA-256 | `1252d982578b19e18144266aab994bb354a757c7491dcb33c15518b6791c3f3c` |
| Extracted | `nvmtl-translator-2.4.1/` (`translator/translator`, `translator/wrapper`) |
| Upstream tag | `v2.4.1` = `05d277d37b4e07cda48ef4b7745226ee8c63df33` |
| Byte comparison | `diff -rq <tarball>/translator <git archive v2.4.1>/translator` → empty |

`gh release list` shows no translator-source asset on `AgnoyZ/nullarc`
v0.4.0; the source asset exists on `luuumi-dev/nullarc` v0.3.0-alpha. The
upstream repository head inspected was
`680aeb08247197aa05c7f380f4ff59189a7bc4ef` (2026-12-14).

### 1.4 Upstream 2.4.1 → head delta relevant to B-29/B-36

- `pointer_merge_meta` still contains the same `pointer merge storage
  mismatch` refusal at head; upstream has **not** fixed B-29.
- `phi_merge.rs` at head adds a *mixed BDA address phi* path (a bare loaded
  device pointer joined with a constant-offset GEP of one) and switches to
  `fxhash` maps. That path is for `PhysicalStorageBuffer`/address phis, not
  for Function-vs-Private pointer merges.
- The core of **both** 2.4.1 and head already lowers `[[amplification_id]]` to
  `BuiltIn ViewIndex` (`OpCapability MultiView`) and `[[amplification_count]]`
  to a constant when `TransformOptions::vertex_amplification_count > 1`
  (`passes/stage_input/mod.rs`, tests in `native/tests/interface.rs`).
- 2.4.1's wrapper never sets that option. Head's wrapper sets it only in
  `nvmtl_translate_samplers` from a JSON `"vertex_amplification"` field
  (`if amp>1`), not in the plain `nvmtl_translate` ABI the plugin uses for
  ordinary pipelines.
- Upstream v3.4.1 carries the `validation/fixtures/public` files that the
  2.4.1 release tarball omits; they were used only to run the upstream test
  suite in the external `/tmp` tree and are not part of any nullarc commit.
  The 2.4.1 suite cannot even compile without them (`include_str!` in
  `native/tests/interface.rs`). With those fixtures copied in, the 2.4.1
  library test target reports 2168 passed, 15 failed, 1 ignored; the same
  target built from the **unpatched** 2.4.1 tree with the same fixtures fails
  the identical 15 tests (2167 passed). The 15 failures are fixture/version
  and message-string skew in that release, not a regression from the two
  patches in this directory.

## 2. Reproducible build

`tools/translator/build-translator.sh` implements fetch → SHA-256 verify →
extract → `git apply` (Item 35, then B-29, then B-36) → `cargo build --release
-j2` → install name → ad-hoc signature → `nm -gU` ABI check. It writes only to
`build/translator` (git-ignored) or `ITEM76_TRANSLATOR_OUT`; downloads and
extraction live under `/tmp/item76-translator-src`, and each build runs in a
throwaway copy of the extracted tree so the pinned source stays pristine.

| | |
|---|---|
| Toolchain | rustc/cargo 1.90.0 (rust-version requirement: 1.87) |
| Unpatched 2.4.1 build | `1e256f1ffbcd52931c08367e5a185c50dcbec84d270f4d938feec90c28f9b45a`, 18 exports |
| Patched candidate | `9c2efceb53077ebc8055de913d3aeebe02b507b8755ab877a258b6b57b328022`, 14,670,032 bytes |
| Install name | `@rpath/libnvmtl_translate.dylib` |
| Exports | 19 = the live 18 + `nvmtl_translate_set_vertex_amplification_count` |
| Signature | ad-hoc (`codesign --force --sign -`), staged only |
| Staged at | `build/translator/libnvmtl_translate.dylib` (git-ignored; the earlier load-only candidate remains under `${HOME}/phx-live-evidence/item76-translator-stage/`; neither is installed) |

The candidate is not byte-identical to the live library (different Rust build
environment and the intentional patches); parity is verified as ABI set,
install name, linkage and behaviour, not bytes.

## 3. B-29 — `pointer merge storage mismatch Function vs Private`

### 3.1 Root cause

`translator/translator/src/native/emitter/pointers/phi_merge.rs`,
`pointer_merge_meta`:

```rust
if saw_meta && merged.storage != meta.storage {
    return Err(format!(
        "native emitter: pointer merge storage mismatch {:?} vs {:?} at {value:?} across {values:?}", …
```

A Metal `addrspace(0)` pointer has no Vulkan storage class of its own. The
emitter assigns provenance per value: an `alloca` is emitted as a
`StorageClass::Function` `OpVariable`, while a module-scope `addrspace(0)`
global (and an unmodeled generic pointer) is `StorageClass::Private`. LLVM
allows a `phi ptr` over both; SPIR-V does not: Vulkan permits a pointer
`OpPhi` only in the `StorageBuffer`, `Workgroup` and
`PhysicalStorageBuffer` classes. Merging the two therefore aborts translation.

### 3.2 Reproducer

`tests/fixtures/translator/b29_pointer_merge_loads.ll` is an original synthetic
AIR module with a diamond whose join selects between a function-local `alloca`
and an `internal global i32` in addrspace(0). The deployed and locally built
unpatched 2.4.1 both refuse it with the exact B-29 string:

```
native emitter: pointer merge storage mismatch Function vs Private
  at Global("@g_private") across [Local("%local"), Global("@g_private")]
```

### 3.3 Patch 0002 — mixed-storage pointer lowering

`0002-b29-mixed-storage-pointer-load-phi.patch`:

- pre-scans pointer uses (`pointer_load_uses`, `pointer_nonload_uses`,
  `pointer_non_mem_uses`) in `emit_function`;
- when a pointer phi's arms are a mix of `Function` and `Private` storage and
  **every** use of the phi is a non-pointer load, emits, per incoming edge, an
  `OpLoad` from that edge's own pointer, then a phi of the loaded values in
  the merge block, and marks the load results as already materialized;
- when a mixed `Function`/`Private` (or distinct `Function`/`Private`) pointer
  phi is stored through, or both loaded and stored through, emits an integer
  arm-tag `OpPhi` in the merge block and lowers each load/store through the
  phi via tag-selected arm loads (`OpSelect`) and tag-guarded stores
  (`OpIEqual` + `OpBranchConditional` + `OpStore` to each concrete arm);
- cross-storage `Function`/`Private` pointer `select`s allow guarded stores
  and direct arm loads without an invalid pointer select/phi;
- any pointer-escaping or pointer-typed memory use (for example `ptrtoint`,
  a derived GEP, or a pointer-typed load/store) keeps the existing refusal.

This is exact: each arm's load/store executes on the concrete pointer for the
active arm, and no Function/Private pointer phi or select is emitted.

Verified with the candidate:

```
$ tools/item35-air-imageblock/translate_air.py <candidate> \
      tests/fixtures/translator/b29_pointer_merge_loads.ll kernel /tmp/b29.spv
wrote 676 bytes sha256=703481be44dbb515627bec08413c7463602d0ffb295b50c40f834d8d8b025294
$ spirv-val /tmp/b29.spv   # VALID
```

Disassembly of the load-only fixture shows the loads in the two predecessor
blocks (`%23 = OpLoad %uint %20` for the alloca, `%25 = OpLoad %uint
%g_private`) and `%27 = OpPhi %uint %23 %22 %25 %24`; no pointer phi exists.
The store-through fixture emits an integer arm-tag `OpPhi %uint` and guarded
stores to the Function alloca and Private global; `spirv-val` accepts it.

The negative control `b29_pointer_merge_escape.ll` converts the merged pointer
to an integer via `ptrtoint`. It still fails with `pointer merge storage
mismatch Function vs Private`, which is correct: an escaped address must name
one concrete object, and no Vulkan pointer storage class can hold both a
Function and a Private pointer.

### 3.4 What this does and does not fix

The nullarc AIR cache contains the real Geekbench MPSGraph modules
(`~/Library/Caches/nvmtl/aircache/`), including `depthwiseConv_3x3`
(539,884 bytes, 126 `phi ptr` instructions). Direct translation of that cached
text stops earlier at `unsupported Metal visible function reference`, because
the plugin first links visible functions; no post-link dump of the failing
module exists in the cache or evidence directories. At its merge sites the
module loads **and stores** through the merged pointer group (for example
`%1338 = load float, ptr %1335` followed by `store float %1338, ptr %1334`).
That store-through/load+store merge shape — both mixed `Function`/`Private`
and two-`Function`-alloca forms, including loop backedges — now translates to
valid SPIR-V with no pointer phi, and escaping uses remain refused. Geekbench
6 Metal is still not claimed to work end-to-end until the linked module is
available offline and a live run is owner-approved.

## 4. B-36 — vertex amplification `[[amplification_id]]` / `[[amplification_count]]`

### 4.1 Root cause

The 2.4.1 core already contains the multiview lowering:

```rust
} else if role_is("amplification_count") {
    let val = ctx.const_int_of(*pty, i64::from(ctx.vertex_amplification_count));
} else if role_is("amplification_id") && ctx.vertex_amplification_count == 1 {
    let val = ctx.const_int_of(*pty, 0);
} else if role_is("amplification_id") {
    … BuiltIn::ViewIndex …   // with OpCapability MultiView
}
```

`TransformOptions::vertex_amplification_count` defaults to **1**, and 2.4.1's C
ABI has no way to raise it: `nvmtl_translate` always builds default options.
The plugin therefore sees constant 0 for `amplification_id` and constant 1 for
`amplification_count`, and no `ViewIndex`, which is exactly the behaviour
`src/nmplugin/nvmtl_vertex_amplification.h` documents. The defect was an ABI
gap, not a missing emitter.

### 4.2 Patch 0003

`0003-b36-vertex-amplification-count-abi.patch` adds, beside the existing
raster-sample-count setter:

```rust
thread_local! { static VAC: Cell<u32> = const { Cell::new(0) }; }
#[no_mangle]
pub extern "C" fn nvmtl_translate_set_vertex_amplification_count(n: u32) { … }
fn apply_vac(o) -> o { if o.vertex_amplification_count <= 1 { let n = …; if n > 1 { o.vertex_amplification_count = n; } } o }
```

and calls `apply_vac` from the shared `apply_tg`, which every translation entry
(including `nvmtl_translate_samplers` and the retry path) already uses. The
setter is per-thread, matching the existing sample-count design: the plugin
calls it before translating the stages of an amplified pipeline. In addition,
`nvmtl_translate_samplers` accepts an optional `"vertex_amplification"` JSON
field (1..=32) to set the count for that call without mutating thread-local
state. Counts outside the valid range fall back to the single-view path.

### 4.3 Verification

`tests/fixtures/translator/b36_vertex_amplification.ll` declares both
`[[amplification_id]]` and `[[amplification_count]]`;
`b36_fragment_amplification.ll` covers the fragment stage (`Flat` decoration
on `ViewIndex`).

| Case | Result | SPIR-V |
|---|---|---|
| Vertex count 0 / 1 | 432 bytes, `e09bbe60…e9f2c2d5` | no `MultiView`, no `ViewIndex`; `OpConstant %ushort 0` and `%ushort 1` |
| Vertex count 2 | 508 bytes, `ef5d70f6…ac57ca28` | `OpCapability MultiView`, `OpDecorate %7 BuiltIn ViewIndex`, `OpConstant %ushort 2` |
| Vertex count 4 | valid | `OpCapability MultiView`, `BuiltIn ViewIndex`, `OpConstant %ushort 4` |
| Vertex count 99 (clamped) | valid | single-view constants 0 / 1, no `MultiView` / `ViewIndex` |
| Fragment count 2 | valid | `OpCapability MultiView`, `BuiltIn ViewIndex`, `Flat`, `OpConstant %ushort 2` |
| Sampler JSON `vertex_amplification: 2` | valid | `OpCapability MultiView`, `BuiltIn ViewIndex`, `OpConstant %ushort 2` |

All validate with `spirv-val`. The output is SPIR-V 1.4, where `MultiView` is
core, so no `OpExtension "SPV_KHR_multiview"` line is needed or emitted; a
lower SPIR-V target would require the extension, and the module cleanup already
derives capability requirements from the builtin.

### 4.4 Plugin stays fail-closed

`supportsVertexAmplificationCount:2` remains **NO**. The translator can now
produce correct multiview SPIR-V, but the plugin's render path still must bind
the multiview render pass (`VkRenderingInfo::viewMask = 3` for two views),
layered attachments, per-view viewports and the `amplification_count` value for
each pipeline. That wiring belongs in a dedicated follow-up with its own
CPU-only contract tests and a live check; this change deliberately does not
weaken the `nvmtl_capability_contract.h` gate.

## 5. Licence compliance

- `libnvmtl_translate.dylib` and both patches are LGPL-3.0-or-later, derived
  from metal2vulkan (Copyright (C) Anees Iqbal) and NullMoth modifications.
  Each patch header states the derivation and the licence.
- The corresponding source is the pinned tarball plus
  `tools/translator/patches/*.patch`; the build script reproduces the library
  from them. No upstream tree is vendored into the repository.
- `tools/item35-air-imageblock/0001-…patch` remains the Item 35 LGPL patch and
  is applied first by default.
- The build script, this document, the fixtures and the Python test are
  original nullarc code under MIT. No copyright header was removed and no
  derived file was relicensed.
- The plugin loads the library with `dlopen` and calls only its C ABI, so the
  LGPL library stays replaceable; no LGPL code is statically linked into the
  PolyForm-Noncommercial plugin.

## 6. Reversible Stage 2 repack and validation plan (not executed)

Stage 2 changes a live system bundle and therefore needs explicit owner
approval. The plan keeps every step reversible and byte-accounted:

1. **Freeze and record.** Record the live bundle tree hashes, the translator
   SHA-256 `adee7bf5…`, its CDHash, the `NMTrustList.kext` state and the five
   `debug.phx*` counters. Confirm WindowServer PID is stable and all counters
   are 0; abort on a dirty baseline.
2. **Stage, never edit in place.** Copy the bundle to
   `${HOME}/phx-live-evidence/item76-translator-stage/bundle/`, replace only
   `Contents/MacOS/libnvmtl_translate.dylib` with the staged candidate,
   ad-hoc sign the staged library, and verify `otool -L`, `nm -gU` and a
   `dlopen` smoke test (translate the fixtures) before touching the live path.
3. **Atomic swap.** Use `renamex_np(…, RENAME_SWAP)` on a same-filesystem
   staging path; never overwrite or `codesign` the live library in place
   (that causes WindowServer `SIGBUS`). Keep the swapped-out original inode as
   the rollback copy.
4. **Trust list.** Regenerate `NMTrustList.kext` with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and rebuild
   AuxKC preserving every existing AuxKC kext. This is an AuxKC mutation and
   needs the same owner approval.
5. **Validate.** Load the plugin, translate the Item 35, B-29 load-only and
   B-36 count=2 fixtures, run `test-nmplugin-*` and the translator test on the
   CPU, and confirm WindowServer PID and counters. Only with owner approval
   and the Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`,
   `RADV_PERFTEST` containing the configured token, scoped `NVMTL_ALLOW_NN`)
   may any GPU workload run; a hang-counter change aborts the rollout.
6. **Roll back** by swapping the original library back with
   `RENAME_SWAP`, restoring the original `NMTrustList.kext` and AuxKC, and
   re-verifying the baseline hashes.

Stage 2 is out of scope for this item and no step above has been performed.