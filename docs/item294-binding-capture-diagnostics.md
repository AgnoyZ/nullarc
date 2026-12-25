# Item 294 — capture-only bounded `NVMTL_RENDER_G2_LOG` VS/PS buffer-binding diagnostic (offline)

- **Status:** offline implementation + CPU-only model/source tests. No Metal/GPU call, no live probe, no host
  state change, no driver build/sign/install, no reboot, no gate default change, no hardware claim.
- **Base:** `origin/main` = `9e4203cbf8fa0f8e35c1fc250cab2b9008a65c9b` (PR #254 / Item 293 merge; Items 291-293
  preserved). Worktree branch `AgnoyZ/item294-binding-capture` at base.
- **Frozen invariants kept:** `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `NVMTL_RENDER_G2_PRIVATE_BUF` and
  `NVMTL_RENDER_G2_MANAGED_BUF` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays default-ON with
  exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37 capture diagnostic bits and 13
  G2 fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched.

## 1. Purpose and boundary

Item 275 §6 requires a **capture-only** diagnostic path (no submit) that logs the exact
`stage/slot/metal_index/offset/size/storage` for every PS/VS buffer binding of the SceneKit pass before any live
attempt. Item 293 recorded that this evidence gap was still open. Item 294 adds that bounded diagnostic contract
using only already-captured G2 metadata:

- no GPU/Metal/Vulkan call, no native-buffer acquisition, no compile, no validation/commit behavior change;
- read-only over the capture struct; never latches `ineligible_mask`, never touches mirrors or native refs;
- exact `"1"` `NVMTL_RENDER_G2_LOG` gate only (default OFF; unset/`0`/any other value emits zero lines);
- at most **64** binding lines plus at most one truncation summary line, each line a fixed 192-byte buffer;
- every reported line contains only captured numeric/enumerated facts:
  `nvmtl-g2: bind stage=<vs|ps> slot=<shader slot|none|unknown> metal_index=<N|none>
  offset=<byte offset> size=<bound size> storage=<shared|managed|private|unbound|none|unknown>
  state=<live|unused|undeclared|missing|unknown>`.
  Item 295 additively extends the same bounded diagnostic with indexed-draw IBO rows
  (`stage=ibo offset=... size=... storage=... state=indexed|unknown`); see
  `docs/item295-index-buffer-binding-capture.md`. The VS/PS row format, exact gate and 64-line
  global bound are unchanged.

The diagnostic never emits raw GPU VAs, native buffer pointers, Metal object identity, shader/argument names,
surface/cache identifiers, or any unbounded data.

## 2. Fail-closed state contract

- **Captured metadata:** `g2_rt_pipeline` stores bounded per-stage AIR buffer-slot metadata (`n_buffers`,
  `unused_mask`, dense-slot -> Metal `metal_index[8]`) parsed from the already-captured VS/PS AIR. The
  diagnostic copy additionally requires the strict argument metadata list; a missing argument child fails closed
  without changing the existing Item 285 commit liveness parser contract.
- **`live`:** declared Metal slot, not `!"air.arg_unused"`, bound in the captured slot snapshot. Reports the
  captured byte offset, bound size and storage class (`shared`; `managed` when the Item 287 flag is set;
  `private` when the Item 275 flag is set). The ObjC bind hook also records the real Metal storage class
  (`NVMTL_G2_BUF_STORAGE_*`) unconditionally so a Managed buffer is still reported as `managed` when the
  Managed mirror gate is OFF; this marker is diagnostic metadata only and never changes validation/commit.
- **`unused`:** declared dense slot explicitly marked `!"air.arg_unused"`; bound or unbound, reported separately
  from live slots (never treated as a live requirement).
- **`undeclared`:** a captured bound Metal slot the shader does not declare (`slot=none`), matching Metal
  semantics; never guessed into a shader slot.
- **`missing`:** a declared live slot with no captured binding (`offset=0 size=0 storage=unbound`).
- **`unknown` / fail-closed:** missing stage metadata, missing argument metadata list, or malformed metadata
  (out-of-range/duplicate mapping, parser rejection) emits only captured binding facts with `slot=unknown` and
  `state=unknown` (and one bounded `slot=unknown metal_index=none` summary when a stage has no bindings). It
  never fabricates `live`/`unused`/`undeclared`/`missing` claims. Ambiguous `air.arg_unused` metadata stays
  fail-closed as `live`, never downgraded to `unused`.
- **Representative captures:** the diagnostic walks the captured draws (deduplicating identical lines), falling
  back to the encoder-level captured slot arrays when no draw was recorded. Varying bindings stop at 64 unique
  lines and emit one `nvmtl-g2: bind truncated max=64` summary line.

## 3. Source paths

- `src/nmplugin/nvmtl_air_nir_loader.{h,c}` — `nvmtl_air_nir_graphics_arg_list_present()` strict metadata-list
  presence helper (no change to Item 285 parser semantics).
- `src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` — captured bounded diagnostic metadata,
  `nvmtl_g2_runtime_capture_mark_buffer_storage()`,
  `nvmtl_g2_runtime_capture_log_buffer_bindings()`, bounded emit/dedup helpers.
- `src/nmplugin/NVMTLObjects.m` — capture-end call after `nvmtl_g2_runtime_capture_end(_g2Cap)` (the
  exact log gate and all bounds live in the C entrypoint).
- `tests/test_native_render_g2_runtime.c` — `test_item294_binding_capture_diag()` model coverage.
- `tests/test_air_nir_loader.c` — strict argument-list presence and unchanged buffer-usage parser checks.
- `tests/test_item294_binding_capture_diag.py` — source/invariant contract.
- `docs/item294-binding-capture-diagnostics.md` — this record.

## 4. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item294-binding-capture-diag
nice -n 15 make -j2 check-stage3-air-nir-phase5
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Model coverage: live shared/managed and unused private captured VS/PS slots with exact fields; unbound
`unused`/`missing` declared slots; bound `undeclared` Metal slot; default-OFF and non-`"1"` gate silence;
read-only/no-latch/no-native-acquisition/no-compile/no-submit assertions; no raw VA/pointer/object identity
substrings; missing stage metadata; missing argument metadata list with bounded summary; malformed metadata;
ambiguous `air.arg_unused` fail-closed as `live`; 64-line bound with truncation summary; no-draw encoder-level
fallback.

## 5. Remaining / not claimed

- No SceneKit hardware success claim. No GPU run, hardware probe, deployment, live-state read/write or reboot
  was performed; the default-OFF Private/Managed mirrors, 4x MSAA and live regression remain offline-only.
- Item 275 §6's diagnostic contract is now implemented and CPU-tested offline; the next live evidence step still
  needs an owner-approved candidate build and the Item 289/291 Phase C runbook with the pixel diff. The runtime
  still has no live SceneKit 1x success claim: `NVMTL_RENDER_G2_PRIVATE_BUF=1` and
  `NVMTL_RENDER_G2_MANAGED_BUF=1` remain default-OFF and unverified on hardware.
- Item 295 extends this same bounded diagnostic to indexed-draw IBO binding rows
  (`docs/item295-index-buffer-binding-capture.md`); no live evidence for VS/PS/IBO binding rows exists yet.
