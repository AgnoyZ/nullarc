# Item 315 — Native Metal G2 stage 3C: production runtime preflight + draw/pass shape integration (offline)

- **Status:** CPU-only source + runtime wiring + focused CPU tests + documentation. Stage 3C wires the
  stage 3A `nvmtl_g2_pipeline_shape` / `nvmtl_g2_backend_ops` contracts, the stage 3B production
  `nvmtl_g2_runtime_adapter` and the `nvmtl_g2_shape_fb_map` mapper into the production Native Render G2
  runtime preflight and draw/pass construction paths. No gate default change, no standalone activation,
  no hardware/live verification claim, no merge.
- **Base:** `origin/main` = `4860bcd` (includes Item 309 PR #266 `6ebda9b` adapter and PR #271 `4860bcd`
  shape->FB mapper).
- **Scope:** Actual ObjC capture producers -> `nvmtl_native_render_g2_runtime.c` -> fresh per-draw
  `nvmtl_g2_runtime_adapter_build_and_commit()` -> committed-shaped pass/draw construction and eligibility
  before ISA registration/emission, with `nvmtl_g2_shape_reject_to_fb()` used for shape rejections with
  explicit legacy resolve/MSAA context. Includes direct/indexed draw handling, per-draw state/pipeline
  switches, multipass `encode_pass_ib` path, MSAA/resolve gates, null/later-draw failure before submit,
  plugin/test build wiring, scoped dependency audits and CPU-only packet/rejection tests.
- **Not changed:** `NVMTL_RENDER_G2`, `NVMTL_RENDER_G2_ENABLE`, `NVMTL_RENDER_G2_AIR_NIR`,
  `NVMTL_RENDER_G2_STANDALONE` (remains unwired/default OFF), `NVMTL_RENDER_G2_PRIVATE_BUF`,
  `NVMTL_RENDER_G2_MANAGED_BUF`, `NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`,
  `NVMTL_NO_NATIVE_RENDER`, `kKextBuild=36`, the Wave32 compute interlock, RADV fallback/control
  behavior, G2 fallback bucket count (13), capture diagnostic count (37), translator/Vulkan/LLVM dependency
  boundaries of the pure modules, and existing capture diagnostics/ObjC behavior.

## 1. Production producer trace (source-backed)

| Producer (actual capture) | Source anchor | Stage 3C consumption |
|---|---|---|
| `nvmtl_g2_runtime_capture_set_pass_info()` / `set_color_attachment()` / `set_depth_attachment()` | `NVMTLObjects.m` `nvmtl_g2_runtime_capture_pass` | pass attachments, geometry, VA/backing, resolve flags, declared depth/stencil flags |
| `nvmtl_g2_runtime_capture_set_pipeline()` | `NVMTLObjects.m` `setRenderPipelineState` + FC hand-off | `nvmtl_g2_runtime_pipeline` + captured VS/PS AIR |
| `setDepthStencilState`, `setStencilReferenceValue`, `setCullMode`, `setFrontFacingWinding`, `setTriangleFillMode`, `setDepthClipMode`, `setDepthBias`, `setViewport`, `setScissorRect`, `setBlendColor` | `NVMTLObjects.m` encoder methods | per-draw `g2_rt_fixed_snapshot` (`draw_fixed[i]`) |
| `drawPrimitives:...`, `drawIndexedPrimitives:...`, indirect draw variants | `NVMTLObjects.m` | `nvmtl_g2_runtime_draw_desc` + draw pipeline index / fixed snapshot |
| VS/PS Graphics ABI v2 compile + binding map | `nvmtl_g2_runtime_compile_graphics_air[_fc]()` (`g2_rt_compile_graphics_fc_direct` / `g2_rt_convert_graphics_result`) | matching compiled `nvmtl_g1_runtime_compiled_shader` (stage set, parsed binding map, texture slots) |

Both production encoding entry points share `g2_rt_encode_pass_internal()`:
`nvmtl_g2_runtime_encode_and_submit()` (single-pass commit) and `nvmtl_g2_runtime_encode_pass_ib()` (used by
`nvmtl_native_render_multipass.c` for multi-pass chains). Direct, indexed and multi-draw state/pipeline
switching all flow through the same per-draw construction loop; multipass invocations therefore receive no
separate or weaker validation path.

## 2. Runtime wiring (stage 3C)

`src/nmplugin/nvmtl_native_render_g2_runtime.c` now includes `nvmtl_g2_runtime_adapter.h` and
`nvmtl_g2_shape_fb_map.h` and performs:

1. **Early preflight retained unchanged.** All legacy early checks still run in their original order before
   compilation and before any shape commit: gate/capture masks, attribute ring/fence, draw list, pipeline
   presence, deferred texture shape pruning, attachment contiguity/count, 4x MSAA `0x400` vs `0x800`
   gates, color format/pitch/dim/VA/write-mask/blend, depth/stencil format/layout/VA/clear fills, depth
   test state, raster state, viewport/scissor, compiler hook invocation, pipeline attachment compatibility,
   Set-0 table planning, and every legacy per-draw geometry/backing/IBO/VBO/aux check.
2. **Definitive fresh shape commit as soon as compiled metadata exists.** Immediately after compiling every
   used pipeline and before any `register_isa`, scratch allocation, emitter call or submission:
   - allocate `nvmtl_g2_committed_shape committed_shapes[draw_count]`;
   - for each draw `i`, preserve legacy per-draw fixed-state validation (`g2_rt_cull_from_raw`,
     `g2_rt_winding_from_raw`, `g2_rt_convert_ds`) and then call
     `nvmtl_g2_runtime_adapter_build_and_commit()` with:
     `pipeline = &cap->pipes[pidx].desc`, `depth_stencil = &draw_fixed[i].ds`, per-draw
     `depth_clip_mode/cull_mode/front_face_winding/line_fill/depth_bias`, passed declared depth/stencil
     flags + captured depth attachment metadata, and the matching compiled VS/PS shaders;
   - initialize each committed record (`nvmtl_g2_committed_shape_init`) before the fresh call, verify the
     adapter status + `committed.valid`, `diag_shape`/committed eligible, zero reject mask, ABI/size and
     pass color-target/sample-count consistency, and reject usable shape mismatch as an invariant failure;
   - on any draw's rejection, map the shape reject mask through `nvmtl_g2_shape_reject_to_fb()` with the
     actual capture context and fail closed before any register/scratch/submit (no partial submission);
   - free `committed_shapes` on both success and failure paths.
3. **Committed values drive actual pass construction.** Pass color format/blend/blend_state/write_mask/
   sample_count, depth target format/stencil plane selection/sample_count, pass depth/stencil state and
   pass raster state are overwritten from the freshly committed draw-0 shape (attachment geometry, VA and
   backing stay from the legacy preflight). Scratch bytes per wave are taken as the max of the committed
   shapes.
4. **Committed values drive actual draw construction.** For each draw, the freshly committed shape supplies:
   - raster state (cull/front-face/line-fill), depth/stencil state, per-target write mask, blend mode and
     full blend state;
   - VS/PS descriptor metadata (wave size, RSRC1..4, param exports, PA_CL/pos format, SPI inputs, num
     interp, col format, CB mask, DB shader control, baryc, PS input control, user SGPRs, discard,
     texture flag, buffer binding map + unused mask);
   - vertex-descriptor compact slot mapping (`metal_slot[]`), active attributes (`vertex_attrs[]`) and
     compact layouts (`vertex_layouts[]`) for VBO V# and vertex-input table construction. Raw MTL vertex
     format (needed only by the legacy AIR-typed vertex-input conversion check) is still cross-checked
     against the captured descriptor order;
   - `g2_rt_validate_shader_meta()` remains as the descriptor-vs-compiled/ISA-side legacy check after
     construction.
5. **Eligibility before encoding.** `pass`/`draws` built from committed shapes feed the legacy
   `nvmtl_g2_classify_pass()` and emitter eligibility checks. Emitter/classifier rejection masks remain in
   the `nvmtl_g2_reject_bit_t` (bits 0..20) domain and are mapped only by
   `g2_rt_emitter_reject_bits_to_fb()`; shape reject masks (bits 0..24) never enter that function and are
   mapped only through `nvmtl_g2_shape_reject_to_fb()`.

## 3. Rejection mapping and fallback precedence

- `g2_rt_fill_shape_fb_context()` populates all three explicit required context fields from actual state:
  `sample_count` = captured pipeline `sample_count` (0->1), per-active-color-target `color_resolve_mask`
  (resolve texture or resolve store action), and depth/stencil resolve request. The legacy 4x
  `0x400`/`0x800` distinction and 1x resolve ordering are preserved.
- A mapper error status (`MISSING_CONTEXT`, `MALFORMED_CONTEXT`, `UNKNOWN_REJECT_BIT`) fails closed with the
  mapper's safe bucket plus `INVARIANT_REJECT`; a zero mapped mask is coerced to `INVARIANT_REJECT`.
- Precedence is preserved: legacy early preflight/gates reject first with their exact masks (including 4x
  `0x400`/`0x800`, depth/layout `0x2`, formats `0x8`, state `0x10`, clear/media etc.); per-draw legacy
  fixed-state checks run before the shape gate; shape rejections occur only after those legacy checks pass
  and before any emit/register/submit.
- Shape reject domains are distinct from emitter domains: `g2_rt_emitter_reject_bits_to_fb()` rejects
  out-of-domain bits fail-closed; no legacy mapper call receives a stage 3A shape mask.

## 4. Files changed

- `src/nmplugin/nvmtl_native_render_g2_runtime.c` — wire adapter + contextual mapper; fresh per-draw shape
  commit; committed-shape pass/draw construction; emitter/shape reject domain split; resource cleanup.
- `src/nmplugin/build.sh` — compile/link the four pure-C stage 3A/3B/mapper TUs into the Metal plugin
  bundle.
- `Makefile` — `G2_SHAPE_SRCS`/`G2_SHAPE_HDRS` wiring on every runtime-linking test recipe,
  `check-native-render-g2-runtime-compile` syntax checks, new `test-item315-g2-stage3c` target,
  `check-wave18c` inclusion.
- `tools/nullarc_offline_ci.py` — add `item315-g2-stage3c` offline CI suite.
- `tools/audit_native_g2_dependencies.py` — include stage 3A pure shape/backend sources in the standalone
  core audit.
- `tests/test_item315_g2_stage3c_runtime.c` — CPU-only production-chain tests: real capture -> mock
  Graphics ABI v2 compile hook -> runtime encode commit; direct/indexed/vertex-descriptor scenes,
  pipeline+state switching, split depth/stencil, texture metadata, multipass `encode_pass_ib`, MSAA/resolve
  gates, nulls, later-draw shape failure before submit; packet byte parity against a reference
  `nvmtl_g2_emit_pass()` built from committed shapes; rejection mask/telemetry assertions.
- `tests/test_item315_g2_stage3c.py`, `tests/run_item315_g2_stage3c.sh` — runner, source/wiring/scoped
  audit, pure-object symbol/dependency audit and ASan/UBSan C test driver.
- `tests/test_native_render_g2_runtime.c`, `tests/test_wave17_nm2_g2_coverage.c`,
  `tests/test_wave18b_integration_cross_track.c`, `tests/test_native_render_multipass.c`,
  `tests/test_native_metal_bus.c` — synthetic mock compiler hooks now populate the real Graphics ABI v2
  binding-map/tex-slot fields the production producer always sets (sparse/unused overrides preserved).
  Python test harnesses that link the runtime directly (`test_wave17_nm2_g2_coverage.py`,
  `test_wave17_integration_wiring.py`, `test_wave16_nm3_mixed_cb.py`,
  `test_item312_air_frontend_integration.py`, `test_wave18b_fc_hardening.py`,
  `test_wave18c_fc_graduation.py`, `test_wave18c_integration_cross_track.py`,
  `test_wave9a_g2_air_nir.py`) include the four pure stage 3C TUs in their compile lists.
- `tests/test_item309_g2_stage3b.py`, `tests/test_item304_g2_backend_stage3a.py` — scoped audits allow
  exactly the single production runtime consumer and assert the adapter/mapper wiring; all other
  production files remain unwired.
- `docs/item309-g2-stage3b-runtime-adapter.md`, `docs/item309-g2-shape-fb-map.md`,
  `docs/item304-native-g2-backend-ops-stage3a.md` — stage 3C wiring notes (module histories retained).
- `docs/item315-g2-runtime-draw-stage3c.md` — this record.

## 5. Verification (CPU only; no hardware claim)

```sh
nice -n 15 sh tests/run_item315_g2_stage3c.sh
nice -n 15 make -j2 test-item315-g2-stage3c
nice -n 15 sh tests/run_item309_g2_stage3b.sh
nice -n 15 sh tests/run_item304_g2_backend_stage3a.sh
nice -n 15 make -j2 test-item303-air-decode-bitstream test-item303-air-decode-semantic
nice -n 15 make -j2 test-native-render-g2-runtime test-native-render-multipass \
    test-wave17-nm2 test-wave18b-integration test-wave18b-multipass test-wave18b-scenekit \
    test-wave18c-integration test-native-metal-bus
nice -n 15 make -j2 check-native-render-g2-runtime-compile
nice -n 15 make -j2 check-nmplugin-compile   # when the declared Vulkan headers are present
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --self-test
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B .github/scripts/privacy_audit.py
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2 --format json
```

Expected C summary for the new suite: `Item315 stage 3C runtime: 99 checks, 0 failures` (CPU fixtures and
mocks only; ASan/UBSan enabled by the Python driver). Existing stage 3A/3B C suites keep their previous
summary counts; existing G2 runtime/multipass/coverage/bus suites remain green.

## 6. Gaps / not claimed

- CPU-only/offline evidence; **no GPU, Metal, IOKit, RADV or live-state execution**, no hardware
  acceptance claim. `NVMTL_RENDER_G2_STANDALONE` remains default-OFF/unwired; default gates and fallback
  behavior for RADV/control paths are unchanged.
- Multipass coordination (`nvmtl_native_render_multipass.c`) is unchanged; it reaches the same wired
  `encode_pass_ib()` internal path and remains covered by the existing multipass CPU suite plus the
  stage 3C `encode_pass_ib` reference-parity scene.
- Texture Set-0 T#/S# descriptor-table construction remains in the legacy runtime helpers (preserved
  legacy binding check); stage 3C validates the PS texture/sampler metadata and consumes committed shape
  shader fields, but does not move T#/S# descriptor encoding itself into the shape contract.
- Full runtime independence (Level 1/2) is not claimed; the existing AIR->NIR compiler and default RADV
  dependency edges remain untouched. `docs/item303-llvm-free-air-decode.md` semantic decoder and
  standalone device/queue bootstrap remain prerequisites for standalone execution.
- Shape contract coverage is deliberately pipeline+fixed-state; attachment VA/backing/load-store/resolve
  geometry and other legacy nonshape checks remain enforced by retained legacy preflight checks.
