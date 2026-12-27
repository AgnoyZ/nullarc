# Item 329 — owned MSL render fixtures, external AIR generation/import and strict 2K/2L render validation

- **Status:** standalone samples, verifier harnesses, acceptance/import/test
  tooling and documentation only. CPU-only; no GPU submission, no deployment,
  no system modification, no compiler/decoder/production-driver change, no
  public `Makefile`/CI/audit-script change. The mainline Item 325 (2K) and
  Item 326 (2L) strict render entry points are reused unchanged. This item
  does not depend on or touch the unmerged 2M AIR decoder work.
- **Base:** `b8d39de` (`origin/main`, merge of #282 Item 326).
- **Measured availability on this host:** the Apple Metal compiler is **not
  installed** (`xcrun --sdk macosx --find metal` and `metallib` exit 72) and no
  project-owned genuine Apple AIR render artifact exists in the worktree. The
  explicit acceptance entry therefore reports **UNAVAILABLE** (exit 2) here and
  never treats hand-authored bitcode stand-ins as genuine Apple AIR. No
  toolchain was installed and no binary fixture was committed.

## 1. Owned MSL render samples (`tests/item329_air_render_samples/`)

All sources are original project-owned MSL, compiled only by the external
fixture generator on a host that has the Apple Metal toolchain. They are never
compiled or run by the verifiers, the production driver, or any GPU path.
`samples.json` is the authoritative descriptor: source SHA-256, stage/entry,
expected constant bits/bindings/USER_DATA and expected support status.

| Sample | Files | Shape | Expectation |
| --- | --- | --- | --- |
| `constant` | `item329_vs_const.metal`, `item329_ps_const.metal` | Constant clip-space `air.position` VS (no arguments) + constant RT0 color PS (no arguments); guarded Item 325 2K constant shape. Expected VS bits `(0.5,-0.5,0.25,1.0)`, PS bits `(0.1,0.5,0.25,1.0)`. | `supported` |
| `vertex_buffer` | `item329_vs_vbo.metal`, `item329_ps_vbo.metal` | VS reads `verts[vid]` as `float4` from `const device float4 *` at Metal binding 1 using `[[vertex_id]]` (`zext`/GEP/load/ret -> `air.position`, no hard-coded output); PS returns constant `(0.25,0.5,0.75,1.0)`. Guarded Item 326 2L VBO shape. | `supported` |
| `color_interp` | `item329_vs_color.metal`, `item329_ps_interp.metal` | VS returns a struct with `[[position]]` plus a `float4 color` varying; PS consumes `[[stage_in]]` and returns the interpolated color. The current 2K/2L guarded subset supports only a single position output / zero PS inputs, so this sample must fail closed and record its first incompatibility. | `first-incompatibility-expected` |

One MSL function per source file keeps each generated artifact a single-entry
module, matching the strict gateway/decoder single-function contract.

## 2. Tool entry (`tools/item329_air_render_fixtures.py`)

The tool reuses the Item 324/2J extraction mechanisms by importing
`tools/item324_air_real_accept.py`: `probe_metal()`, container classification
(`air-bitcode-raw` / `air-bitcode-wrapper` / `metallib` with separate
container/blob/AIR offsets and SHA-256), canonical `xcrun --sdk macosx metal -c`
argv, deterministic Darwin wrapper, clean environment and `otool -L`/`nm -u`
dependency audit helpers. Its own manifest schema is
`nullarc-air-render-fixture-manifest/1` (kind `apple-metal-compiler-air`), one
manifest per stage artifact (`vertex.manifest.json` / `fragment.manifest.json`)
in a per-sample bundle directory.

The Apple toolchain is confined to external fixture generation (`generate`)
and the optional 2J-style local recompile provenance gate in `accept`. The C
verifier (`tests/item329_air_render_accept.c`), the production Objective-C
verifier (`tests/item329_air_render_objc_accept.m`) and the production driver
never invoke or depend on the Apple toolchain.

### Commands

```sh
# Honest availability probe (exit 2 + UNAVAILABLE when Metal is absent)
nice -n 15 python3 -B tools/item329_air_render_fixtures.py probe --json

# Only on a host with the Apple Metal compiler: compile committed MSL samples
# into ignored build output with recorded provenance manifests
nice -n 15 python3 -B tools/item329_air_render_fixtures.py generate \
    --out-dir build/item329-air-render/generated

# Offline import of an existing project-owned fixture bundle (works without
# Metal; statically checked and labelled imported-unverified, NOT acceptance)
nice -n 15 python3 -B tools/item329_air_render_fixtures.py import \
    --sample constant --bundle <existing-bundle-dir> \
    --out-dir build/item329-air-render/imported --json

# Strict real-AIR acceptance: static provenance + local Metal recompile
# provenance match (2J gate; UNAVAILABLE without Metal) + strict C/Mesa
# verifier + production ObjC offline-capture verifier + evidence parity
MESA_DIR=<external Mesa checkout> \
  nice -n 15 python3 -B tools/item329_air_render_fixtures.py accept \
    --sample vertex_buffer --bundle build/item329-air-render/generated/vertex_buffer --json

# Offline verifier/production validation WITHOUT Apple toolchain (never
# claims real acceptance: compiler_verified=false, real_air_acceptance=false)
MESA_DIR=<external Mesa checkout> \
  nice -n 15 python3 -B tools/item329_air_render_fixtures.py validate \
    --sample vertex_buffer --bundle <bundle-dir> --json
```

Exit codes: `0` success / expected outcome, `2` `UNAVAILABLE` (no toolchain,
no bundle input, missing Mesa/Vulkan headers), `3` rejected (static
provenance, container, stage/entry, semantic refusal/first incompatibility),
`1` execution failure. `validate` and `import` never print `ACCEPTED` or claim
genuine Apple AIR provenance.

### Provenance and input validation

Static checks before any verifier run (both `accept` and `validate`): manifest
schema/kind/sample/expectation/stage/entry; source file next to the manifest
must match the exact committed MSL bytes and SHA-256 of the descriptor sample
(a different MSL with a self-consistent hash is rejected); canonical compile
argv `xcrun --sdk macosx metal -c <source> -o <air>`; compiler tool/SDK/version
recorded; compiled AIR output exists and matches metadata; artifact file
size/SHA-256 and container classification (`blob_offset`/`blob_bytes`/
`blob_sha256`, `air_offset`/`air_bytes`/`air_sha256`, explicit `blob_index`
only for `metallib`, `container_build.argv` for MTLB); expected semantics/ABI
block equals the committed sample descriptor; path traversal/absolute names
rejected. `accept` additionally requires the local Apple Metal compiler to
recompile the committed MSL with the recorded canonical argv and match the
artifact's AIR bitstream/blob fingerprints byte-for-byte, and its version must
match the manifest. A static-only or fabricated manifest therefore never
passes acceptance (`UNAVAILABLE` without Metal, `REJECTED` with a compiler).

`import` validates the same static provenance and copies the bundle into
ignored local storage with `import_receipt.json` (`status:
imported-unverified`, `compiler_verified: false`, `real_air_acceptance: false`).
It is an offline fixture store, never an acceptance claim.

## 3. Independent strict verifiers (no Apple toolchain dependency)

### C verifier — `tests/item329_air_render_accept.c`

Consumes raw/wrapper AIR blobs and runs the unchanged mainline strict entries:
`nvmtl_air_strict_compile_expected()` (Item 318 gateway + strict compile) for
vertex and fragment, `nvmtl_air_strict_compile_serialize()` (NVSC v2),
`nvmtl_air_render_pipeline_create()` (Item 325/326 shared GFX11 layout
contract), `nvmtl_air_render_capture_*` (pass/pipeline/buffer binding/draw/end/
validate + real G1 render package preparation and PM4 packet-walk gate) and
`nvmtl_air_decode_semantic_ex()` with the guarded `FLOAT_VECTOR` / `VERTEX_VBO`
flags. It verifies decoded stage/entry identity, exact constant float4 bits,
the decoded `zext/GEP/load/ret` VBO instruction chain, homogeneous/winding/
coverage against the independent raw-buffer reference
(`tests/item326_vertex_ref.h`), pipeline ISA parity, binding/USER_DATA metadata,
PM4 records, untouched host target/vertex-buffer bytes, and
wrong-stage/wrong-entry refusal before any native-frontend `dlopen`. Output:
`EVIDENCE_ITEM329_C ... semantics=ok cpu_reference_only=1
gpu_pixels_not_proven=1`, or `FIRST_INCOMPATIBILITY ...` with structured
gateway guard/decode status, block/record, native status and source digest.
For `expect-unsupported`/`refuse` modes it requires fail-closed refusal with
zero native `dlopen`, zero forbidden calls and no `semantics=ok` evidence.

Forbidden-call instrumentation (`tests/test_item318_forbidden_calls.h`) +
guarded `test_dlopen`/`test_dlsym` assert only the exact
`libnullarc_air_nir.dylib` filename is loaded; no LLVM, `air-opt`, legacy
translator, Vulkan/Turnip/RADV, metal2vulkan or subprocess edge is reached.

### Production Objective-C verifier — `tests/item329_air_render_objc_accept.m`

Built against the production `NVMTLDevice.m` umbrella with
`tests/test_item323_objc_forbidden.h` instrumentation (and audited
`nm -u` undefined symbols). In strict `NVMTL_AIR_STRICT=1` mode it loads VS
and PS artifact containers via `newLibraryWithData:`, checks strict library
stage entries and NVSC blobs, creates functions, a strict render PSO, strict
host-backed single-sample target and strict vertex buffer (VBO sample), creates
the strict render encoder, binds pipeline/viewport/scissor/vertex buffer at
binding 1, draws one triangle, validates the offline capture, verifies host
target/vertex-buffer bytes unchanged and commit refusal with
`strict AIR offline capture validated` + `GPU submission disabled in strict
mode` and exactly-once scheduled/completed callbacks. For constant VS it
requires the `constant VS pipeline preparation only, degenerate triangle, no
valid pixels claimed` message; for VBO it requires the CPU-reference geometry
message and `GPU pixels not claimed`. Evidence is cross-checked key-for-key
against the C verifier (`vs_isa`, `vs_fnv`, `ps_isa`, `ps_fnv`, `user_sgprs`,
binding/size/align, `vb_required`, `pm4_dwords`, load/clear flags), and logs are
checked for forbidden fallback tokens. Unsupported samples must be refused at
library/function/PSO creation with no forbidden runtime.

## 4. Negative coverage and first-incompatibility recording

- **Missing toolchain / no real input:** `probe` exit 2 `UNAVAILABLE`; `generate`
  exit 2 with no files written; `accept` exit 2 `UNAVAILABLE` for static-valid
  manifests, with no verifier evidence and no `ACCEPTED`; `validate` without
  `MESA_DIR` exit 2; missing bundle input exit 2 `UNAVAILABLE`.
- **Truncated inputs:** truncated raw/wrapper/MTLB containers rejected by 2J
  classification; a truncated wrapper artifact with matching manifest hashes
  is rejected statically; truncated raw bitcode is refused by the strict C
  gateway/decoder with structured `FIRST_INCOMPATIBILITY` and no frontend load.
- **Wrong stage/entry:** manifest stage/entry swaps and mismatches rejected;
  the C verifier internally attempts vertex-as-fragment, fragment-as-vertex and
  wrong-entry compilations and requires guarded refusal without native
  `dlopen`; production ObjC strict library/function lookup must not expose a
  mismatched entry.
- **Unsupported semantics:** `color_interp` (varying export/import) is declared
  `first-incompatibility-expected`. On a real compiler-verified artifact the
  guarded 2K/2L path must fail closed; `accept` prints/records
  `FIRST_INCOMPATIBILITY` (stage, entry, gateway status/guard reason, decode
  status/block/record, native status/error, source size/FNV) instead of
  claiming support. The hermetic runner uses a clearly labelled mutated
  hand-authored stand-in (i32 GEP stride) to exercise the same refusal path.
  Any later minimal compatibility fix must be backed by the real artifact
  evidence and keep every other shape rejected; this item does not change the
  compiler/decoder.
- **Provenance/container:** schema/kind/sample/expectation/stage/entry/source
  bytes or hashes, non-committed MSL, compiler tool/SDK/version, non-canonical
  argv, output/artifact sizes/hashes, raw/wrapper/MTLB confusion, MTLB embedded
  blob/AIR hash mismatch, blob_index misuse, traversal/absolute filenames, and
  self-consistent fabricated manifests are all rejected or remain `UNAVAILABLE`
  without Metal.

## 5. Hard dependency boundary

Native Metal only: no `metal2vulkan`, no Vulkan/Turnip/RADV runtime, no
libLLVM, no hidden dynamic loading/renaming bypass, no static bundling of
forbidden libraries, no legacy backend fallback and no stub masquerading as
production. The C/ObjC verifiers link only production strict sources (or
system frameworks in the ObjC harness) and the external Mesa-built
`libnullarc_air_nir.dylib` (which is audited with
`tools/audit_native_g2_dependencies.py --format json` and `otool -L`/`nm -u`);
the only permitted `dlopen` target is that exact dylib filename. Production
`NVMTLDevice.m` stays instrumented/unchanged.

## 6. Verification (CPU-only; evidence)

```sh
# Hermetic samples/provenance/container/import/C-verifier negatives (no Mesa)
nice -n 15 python3 -B tests/test_item329_air_render_fixtures.py

# With an external release/debug Mesa tree: also runs full strict C/Mesa +
# production Objective-C offline validation for constant/vertex_buffer/
# color_interp bundles and checks evidence parity + first incompatibility
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item329_air_render_fixtures.py

# Focused audits
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --format json
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff b8d39de
```

Measured on this host (CPU-only; Apple Metal absent => fixture acceptance
`UNAVAILABLE`):

- Hermetic `nice -n 15 python3 -B tests/test_item329_air_render_fixtures.py`:
  **PASS 224 checks** — sample/descriptor/harness/tool/doc audits,
  probe/generate/accept UNAVAILABLE checks, raw/wrapper/MTLB classification and
  truncated-container negatives, 27 static manifest mutations, offline import
  labelling/negatives, built C verifier fail-closed truncated/unsupported/
  no-frontend checks, ObjC verifier syntax check. Apple Metal is absent, so
  probe reports `metal=False metallib=False local_bundles=0
  status=unavailable` (exit 2) and `accept` reports `UNAVAILABLE` with no
  evidence and no `ACCEPTED`.
- Full offline validation with `MESA_DIR=<external Mesa checkout>`
  (`nice -n 15 python3 -B tests/test_item329_air_render_fixtures.py`):
  **PASS 254 checks** on both the external release (`build`) and debug
  (`build-dbg`, via `MESA_BUILD`) Mesa variants with identical evidence.
  Bundles built by the hermetic runner use clearly
  labelled hand-authored bitcode stand-ins only; `validate` reports
  `compiler_verified=false, real_air_acceptance=false` and never claims genuine
  Apple AIR. Measured strict C vs production ObjC evidence parity (real Mesa
  release build; Objective-C production verifier runs 10395 checks for
  `constant` and 10456 checks for `vertex_buffer`, `dlopen=1 dlsym=7 spawn=0`,
  only `libnullarc_air_nir.dylib` opened):
  - `constant`: `vs_isa=80 vs_fnv=ca1870fe3e3539e9 ps_isa=28
    ps_fnv=80631e497e666f82 user_sgprs=0 binding=0 size=0 align=0
    vb_required=0 pm4_dwords=516 load=0 clear_quad=0` (C and ObjC identical;
    `pos_fmt=4 col_fmt=4 cb_mask=15`, constant degenerate/preparation-only
    message, no GPU pixels claimed).
  - `vertex_buffer`: `vs_isa=104 vs_fnv=0748250d622f16ee ps_isa=28
    ps_fnv=44ae989a49a83dfc user_sgprs=2 binding=1 size=16 align=16
    vb_required=48 pm4_dwords=520 load=0 clear_quad=0` (C and ObjC identical;
    reference `ndc_area2=1.8750`/`-0.5000`, `covA=480 covB=128`, CPU reference
    only, GPU pixels not proven).
  - `color_interp` stand-in: refused at `stage=vertex` with structured
    `FIRST_INCOMPATIBILITY` (gateway guard / decode diagnostics recorded) and
    production ObjC refusal; status
    `offline-first-incompatibility-recorded`.
- Dependency/privacy audits: `tools/audit_native_g2_dependencies.py --format
  json` `ok=true` with 0 violations and `--self-test OK`;
  `.github/scripts/privacy_audit.py --diff b8d39de` 0 violations (see PR for
  exact output). No production file, public `Makefile`, CI registration,
  existing audit script, decoder or render pipeline source is modified by this
  item; production `NVMTLDevice.m` object `nm -u` has no forbidden symbols and
  only instrumented loader/subprocess edges.

## 7. Remaining gaps / limitations (not claimed)

- **No genuine Apple AIR fixture on this host:** the external Metal compiler is
  absent, so real Apple AIR generation, recompile provenance matching and real
  artifact acceptance are unverified/UNAVAILABLE here. `generate` and `accept`
  are ready for a host with the toolchain; the first real artifact will either
  pass the guarded subset or record a structured first incompatibility for
  follow-up (likely Apple module records/attributes and varying exports/inputs).
- **No GPU execution or pixels:** all runs are offline CPU-only pre-submission
  capture and semantic/reference checks. Strict commit always refuses GPU
  submission; the CPU geometry/coverage reference cannot prove GPU pixels.
- **Guarded subset unchanged:** only the Item 325 constant VS/PS and Item 326
  vertex-buffer VS + constant PS shapes are supported by the strict entry
  points; color interpolation, textures/samplers, MRT>0, depth/stencil,
  indexed/instanced draws, blending and other stages remain refused.
- **No 2M dependency:** the unmerged 2M AIR decoder/render pipeline work is not
  modified, required or assumed; all changes here are new standalone files.
