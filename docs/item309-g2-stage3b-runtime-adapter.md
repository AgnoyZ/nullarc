# Item 309 — Native render G2 production runtime adapter, stage 3B (offline)

- **Status:** CPU-only source + adapter + focused tests + documentation. The stage 3B adapter was
  originally delivered as an **unwired** integration boundary; **stage 3C (Item 315,
  `docs/item315-g2-runtime-draw-stage3c.md`) now wires it into the production G2 runtime preflight and
  draw/pass construction**. No RADV/Vulkan/translator/LLVM/SPIR-V change, no GPU/Metal/IOKit probe, no
  live-state read/write, no build/sign/install, no deployment/reboot, no hardware acceptance claim.
- **Base:** `origin/main` = `aa31059` (Item 304 PR #262 merge, includes Item 303 PR #263).
- **Scope:** Item 301 PR 3 second half (production adapter from the actual captured descriptor and
  Graphics ABI v2 AIR metadata producers into the stage 3A `nvmtl_g2_pipeline_shape` /
  `nvmtl_g2_backend_ops` contracts), plus focused CPU fixtures, differential parity against the
  existing pure-C G2 classifier/emitter/runtime CPU path, invalid/unsupported rejection tests
  (including 4x MSAA zero backend callbacks) and source/symbol/dependency audits.
- **Not changed:** `NVMTL_RENDER_G2`, `NVMTL_RENDER_G2_ENABLE`, `NVMTL_RENDER_G2_AIR_NIR`,
  `NVMTL_RENDER_G2_STANDALONE` (remains unwired/default OFF), `NVMTL_RENDER_G2_PRIVATE_BUF`,
  `NVMTL_RENDER_G2_MANAGED_BUF`, `NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`,
  `NVMTL_NO_NATIVE_RENDER`, `kKextBuild=36`, the Wave32 compute interlock, RADV fallback/control
  behavior, fallback telemetry buckets, capture diagnostics, and every existing runtime/AIR/ObjC
  driver file. The Item 303 LLVM-free AIR decoder is not referenced. No file owned by the Item 305
  probe or Item 308 buffer-lifetime work is touched.

## 1. Producer trace (source-backed)

The adapter consumes only the existing plain-data producer structs (read-only) and performs no
runtime/loader/compiler calls:

| Shape input | Actual producer | Source anchor |
|---|---|---|
| Color formats, write masks, 1-source blend, sample count, unsupported feature flags, vertex descriptor | `nvmtl_g2_runtime_pipeline` | `NVMTL…mm` `setRenderPipelineState` capture → `nvmtl_g2_runtime_capture_set_pipeline()` |
| Depth/stencil compare/ops/references/masks | `nvmtl_g2_runtime_depth_stencil` | `setDepthStencilState` / stencil-ref capture → `nvmtl_g2_runtime_capture_set_depth_stencil()` |
| Depth/stencil attachment formats, split-plane flag, declaration flags | `nvmtl_g2_runtime_depth_attachment` + `set_pass_info` flags | render-pass attachment capture → `nvmtl_g2_runtime_capture_set_depth_attachment()` |
| Depth clip mode, cull mode, front-face winding, line fill, depth bias | per-draw fixed snapshot (`g2_rt_fixed_snapshot`) | `nvmtl_g2_runtime_capture_set_{depth_clip_mode,cull_mode,front_facing_winding,line_fill,depth_bias}` |
| VS/PS AIR metadata (Wave32, RSRC1..4, scratch, user SGPRs, attr ring, SPI/DB/col-format/baryc, PS input control, binding maps, base-instance slot) | `nvmtl_g1_runtime_compiled_shader` | Graphics ABI v2 result conversion + `nvmtl_air_nir_parse_graphics_bindings()` in `nvmtl_native_render_g2_runtime.c` (`g2_rt_compile_graphics_fc_direct` / `g2_rt_convert_graphics_result`) |

Two producer details are deliberately explicit:

- `depth_clip_mode` is taken from the captured draw fixed snapshot (the source the existing runtime
  encoder uses), not from the potentially stale `depth_stencil.depth_clip_clamp` mirror.
- `has_depth_bias` is captured on the capture record, not on `nvmtl_g2_runtime_pipeline`.

## 2. Production adapter (`src/nmplugin/nvmtl_g2_runtime_adapter.{h,c}`)

- `nvmtl_g2_runtime_adapter_input` references the real captured producer structs above.
- `nvmtl_g2_runtime_adapter_normalize()` converts them into `nvmtl_g2_metal_pipeline_desc` +
  `nvmtl_g2_air_metadata` with no invented defaults:
  - unset/mismatched shader `stage`, missing compiled VS/PS metadata, and missing
    `has_binding_map` (buffer or texture/sampler bindings, or even empty stage metadata) are
    rejected instead of falling back to the dense identity mapping;
  - inconsistent `tex_slot_count != n_textures + n_samplers` is rejected;
  - a declared depth/stencil attachment without captured attachment metadata, a captured depth
    attachment without a format, a declared stencil attachment without a stencil format/plane, or
    non-zero attachment metadata with `present=0` is rejected;
  - raw producer booleans/counts are passed through so the checked builder applies its existing
    fail-closed validation.
- `nvmtl_g2_commit_shape_copy()` is the thin in-tree production `commit_pipeline_shape` adapter:
  it validates the fresh shape and copies it by value into caller-owned
  `nvmtl_g2_committed_shape`; it never retains the transient stack-local shape pointer.
- `nvmtl_g2_runtime_adapter_build_and_commit()` normalizes the real producer structs and calls
  `nvmtl_g2_backend_build_and_commit()` with the store adapter. Unsupported/malformed input
  returns `NVMTL_G2_BACKEND_ERR_REJECTED` with zero backend callback invocations and invalidates
  any stale committed snapshot.
- Isolation: the adapter translation unit imports only libc memory/string/format symbols and the
  checked `nvmtl_g2_backend_build_and_commit` entry point (verified with `nm -u`). No Vulkan,
  SPIR-V, LLVM, RADV, translator, AIR-NIR loader, IOKit, Metal framework, `dlopen`/`dlsym`,
  subprocess or environment calls. Conversion for the existing RADV/compiler capture path remains
  in its existing runtime TUs and is not pulled into the independent adapter.

## 3. Unwired / default compatibility / standalone gate

- **Stage 3C wiring update:** `nvmtl_native_render_g2_runtime.c` now calls the adapter per captured draw
  after compiling the matching VS/PS and consumes the committed shape for pass/draw construction and
  eligibility; it maps shape rejections with `nvmtl_g2_shape_reject_to_fb()`. The original stage 3B rule
  below applied at the time of this PR and remains true for every other production file and for the
  default-OFF gates:
- No other existing `.c`/`.h`/`.m`/`.mm` production file references the adapter or the stage 3A
  contracts; default RADV/compat behavior, fallback masks/buckets, telemetry and gates are unchanged.
- `NVMTL_RENDER_G2_STANDALONE` remains unwired/default-OFF pending the Item 303 semantic cold AIR
  decoder and the standalone device/queue bootstrap. The original stage 3B adapter PR was not called by
  `nvmtl_native_render_g2_runtime.c` and made no runtime independence claim; stage 3C wires the
  production runtime path without activating standalone execution.
- 4x MSAA and any non-1 sample count are refused before any backend callback
  (`NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED`); combined depth/stencil, dual-source blend, depth
  bias, unsupported formats/features and missing metadata are likewise fail-closed.

## 4. Files changed

- `src/nmplugin/nvmtl_g2_runtime_adapter.h` — production adapter input/committed-shape/ops API.
- `src/nmplugin/nvmtl_g2_runtime_adapter.c` — pure-C producer normalization + in-tree store adapter.
- `tests/test_item309_g2_runtime_adapter.c` — CPU fixture/matrix tests (real producer structs,
  normalization, missing metadata, 4x zero callbacks, stale state, value-copy store adapter).
- `tests/test_item309_g2_differential.c` — differential parity against existing G2
  classifier/emitter/helper contracts.
- `tests/test_item309_g2_runtime_differential.c` — differential parity against the existing
  capture → mock compile hook → `nvmtl_g2_runtime_encode_pass_ib()` CPU path.
- `tests/test_item309_g2_stage3b.py` — source/symbol/dependency audit + C test driver.
- `tests/run_item309_g2_stage3b.sh` — standalone offline runner.
- `docs/item309-g2-stage3b-runtime-adapter.md` — this record.
- `tests/test_item304_g2_backend_stage3a.py` — allow the isolated stage 3B adapter files as the
  only new stage 3A consumers at stage 3B (all runtime/AIR/gate files were audited unwired then; stage 3C
  narrows that audit to name the single runtime consumer explicitly).
- `tools/audit_native_g2_dependencies.py` — add the adapter sources to the standalone-core scan.
- `Makefile`, `tools/nullarc_offline_ci.py` — wire the focused Item 309 suite into offline CI.

## 5. Verification (CPU only; no hardware claim)

```sh
nice -n 15 sh tests/run_item309_g2_stage3b.sh
nice -n 15 make -j1 test-item309-g2-stage3b
nice -n 15 sh tests/run_item304_g2_backend_stage3a.sh
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --self-test
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Expected C summaries (CPU fixtures/mocks only): `Item309 stage 3B adapter: 1561 checks, 0
failures`, `Item309 stage 3B differential: 314 checks, 0 failures`, `Item309 stage 3B runtime
differential: 277 checks, 0 failures`, `Item309 G2 shape->FB map: 1367 checks, 0 failures`
(follow-up mapper, see `docs/item309-g2-shape-fb-map.md`).

## 6. Gaps / not claimed

- **Stage 3C follow-up update:** the adapter was originally **not yet wired** into
  `nvmtl_native_render_g2_runtime.c` preflight or per-draw encoding in stage 3B; Item 315 stage 3C now
  wires it per draw and consumes committed shapes for pass/draw construction while retaining the legacy
  nonshape checks (attachment VAs, backing, load/store/resolve geometry, per-draw descriptor-vs-compiled
  and ISA checks). The shape builder has one `MSAA_UNSUPPORTED` bit and carries no resolve/store-action
  flags, so the legacy preflight keeps its `wants_resolve ? 0x800 : 0x400` gates and shape rejections use
  `nvmtl_g2_shape_fb_map.{h,c}` with explicit legacy resolve/MSAA context (`docs/item309-g2-shape-fb-map.md`).
  The original stage 3B unwired mapper note is retired by stage 3C; default-OFF gates and standalone
  remain unwired/default-OFF.
- True standalone independent execution remains blocked by the Item 303 semantic AIR decoder
  (currently container/record traversal only; `docs/item303-llvm-free-air-decode.md` §2 states
  "Supported AIR semantic records: none yet" and rejects `MODULE`/`TYPE`/`FUNCTION`/`METADATA`
  records with `NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD`) and the missing standalone
  device/queue/resource bootstrap (Item 301 PR 4; the standalone gate parser remains unwired in
  `nvmtl_g2_standalone_gate.h`). The adapter consumes the existing Graphics ABI v2
  compiled-shader metadata producer; no LLVM/translator/Vulkan calls are added to the independent
  adapter path, but the upstream producer edge is unchanged.
- No full independence (Level 1/2) claim, no GPU/live probe, no deployment, no hardware
  acceptance claim and no merge. Full CPU-only offline CI and privacy audit are verified before
  opening this separate PR.
