# Item 309 follow-up — pure-C `shape.reject_mask` → `NVMTL_G2_FB_*` mapping (offline)

- **Status:** CPU-only pure-C mapping module + exhaustive mapping tests + differential runtime-preflight
  parity tests + documentation. Originally **unwired** in its follow-up PR from merged main `6ebda9b`
  (PR #266 merge); **Item 315 stage 3C (`docs/item315-g2-runtime-draw-stage3c.md`) now calls this mapper
  from the production G2 runtime for shape rejections with explicit actual context**. No gate activation,
  no default-gate change, no Vulkan/SPIR-V/LLVM/RADV/translator/IOKit dependency, no GPU/Metal/live probe,
  no live-state read/write, no build/sign/install/deploy/reboot, no hardware claim.
- **Scope:** Exact pure-C translation from `nvmtl_g2_pipeline_shape.reject_mask` (stage 3A bits 0..24)
  to the existing 13 legacy `NVMTL_G2_FB_*` fallback telemetry buckets, with explicit legacy context
  for the resolve/MSAA distinctions that `shape.reject_mask` alone cannot encode, fail-closed unknown
  bits, and missing/malformed context handling.
- **Not changed at mapper PR time:** `nvmtl_native_render_g2_runtime.c` legacy preflight/mapping
  behavior, fallback masks and bucket count (13), capture diagnostics (37), `NVMTL_RENDER_G2*` gates,
  `NVMTL_RENDER_G2_STANDALONE` default-OFF/unwired state, `kKextBuild=36`, Wave32 compute interlock,
  draw/commit paths and every existing runtime/AIR/ObjC/build recipe. Stage 3C later wires the mapper
  narrowly in the runtime while preserving those legacy preflight/gate/fallback behaviors; standalone
  remains unwired/default-OFF.

## 1. Mapping module

`src/nmplugin/nvmtl_g2_shape_fb_map.{h,c}` — pure C11; imports only libc memory/string/format helpers
(`nm -u` clean of runtime/backend/loader symbols). Public API:

```c
uint32_t nvmtl_g2_shape_fb_known_reject_mask(void); /* bits 0..24 = 0x01ffffff */
int nvmtl_g2_shape_reject_to_fb(uint32_t reject_mask,
                                const nvmtl_g2_shape_fb_context *ctx,
                                uint64_t *out_fb_mask,
                                char *err, size_t err_len);
```

`nvmtl_g2_shape_fb_context` requires explicit known bits for legacy parity:

- `NVMTL_G2_SHAPE_FB_CTX_SAMPLE_COUNT_KNOWN` — captured pipeline `sample_count` (`0` treated as `1`).
- `NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN` — bit `i` (0..3) set when active color target `i`
  requests resolve (`has_resolve` texture or `MTLStoreActionMultisampleResolve` /
  `StoreAndMultisampleResolve` store action), matching legacy `wants_resolve` / `i != 0` ordering.
- `NVMTL_G2_SHAPE_FB_CTX_DEPTH_RESOLVE_KNOWN` — depth/stencil target resolve request.

## 2. Exact bucket mapping

Legacy reject bits 0..20 keep the legacy `g2_rt_reject_bits_to_fb()` buckets except
`NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED`, which is context-resolved as `0x400` vs `0x800`. Bits
21..24 map the stage 3A extensions onto existing buckets (no new bucket):

| `shape.reject_mask` bit | Legacy `NVMTL_G2_FB_*` bucket | Rationale / legacy anchor |
|---|---|---|
| `NULL_PASS` (0) | `NULL_OR_MALFORMED` `0x80` | legacy null/malformed |
| `MSAA_UNSUPPORTED` (1) | `UNSUPPORTED_RESOLVE` `0x800` if 4x resolve requested; `UNSUPPORTED_MSAA` `0x400` otherwise (incl. 2x/8x capture latch) | `nvmtl_native_render_g2_runtime.c` capture latch `sample_count != 1 && != 4` + preflight `wants_resolve ? 0x800 : 0x400` |
| `MRT_COUNT` (2) | `UNSUPPORTED_MRT` `0x4` | legacy MRT count |
| `COLOR_FORMAT` (3) | `UNSUPPORTED_FORMAT` `0x8` | legacy format |
| `COLOR_GEOMETRY` (4) | `UNSUPPORTED_STATE` `0x10` | legacy color geometry state |
| `DEPTH_FORMAT` (5) | `UNSUPPORTED_FORMAT` `0x8` | legacy depth format |
| `DEPTH_GEOMETRY` (6) | `DEPTH_UNALIGNED_OR_LINEAR` `0x2` | legacy depth layout/combined DS |
| `DEPTH_STATE` (7) | `UNSUPPORTED_STATE` `0x10` | legacy depth/stencil state |
| `VIEWPORT_SCISSOR` (8), `UNSUPPORTED_STAGE` (9), `ATTR_RING` (10), `SCRATCH` (11) | `UNSUPPORTED_STATE` `0x10` | legacy state/stage buckets |
| `DRAW_LIST` (12) | `NULL_OR_MALFORMED` `0x80` | legacy draw list |
| `SHADER_META` (13) | `SHADER_COMPILE_REJECT` `0x20` | legacy shader compile/ABI rejection |
| `VBO_DESC` (14), `IBO_DESC` (15), `BLEND_OR_RASTER` (16), `FENCE_VA` (17) | `UNSUPPORTED_STATE` `0x10` | legacy state buckets |
| `TEXTURE_DESC` (18) | `UNSUPPORTED_TEXTURE` `0x200` | legacy texture descriptor |
| `NVMTL_G2_SHAPE_REJECT_RESOLVE` (19) | `UNSUPPORTED_RESOLVE` `0x800` | legacy resolve |
| `CLEAR` (20) | `UNSUPPORTED_CLEAR` `0x1000` | legacy clear |
| `PIPELINE_FEATURE` (21) | `UNSUPPORTED_STATE` `0x10` | legacy tess/fbfetch/storage/depth-bias capture latches |
| `MALFORMED` (22) | `NULL_OR_MALFORMED` `0x80` | legacy malformed descriptor |
| `BUFFER_BINDING` (23) | `SHADER_COMPILE_REJECT` `0x20` | AIR buffer binding map parsed/validated at compile |
| `BACKEND_OPS` (24) | `INVARIANT_REJECT` `0x40` | internal backend-ops contract failure |

Combination rules:

- Set reject bits OR their mapped buckets. If both `MSAA_UNSUPPORTED` and `RESOLVE` are present,
  both independently indicated buckets are preserved (`0x400 | 0x800 = 0xC00` when context has no
  resolve; `0x800` when context itself requests resolve).
- Unknown reject bits 25..31 **fail closed**: known bits still map, `NVMTL_G2_FB_INVARIANT_REJECT`
  (`0x40`) is added, and status is `NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT`.
- A shape-eligible mask `0` can still return a legacy context-only resolve bucket when context says
  resolve was requested: 1x RT0 resolve → `0x400`, 1x RT1..3 resolve → `0x800`, 1x depth resolve →
  `0x800`; 4x context → `0x400`/`0x800` per color resolve. 2x/8x contexts follow the legacy capture
  latch (`0x400`) even with resolve. When shape reports a non-MSAA reject bit, that bit is
  authoritative and context resolve is not OR'd (matching legacy feature precedence, e.g. 4x +
  fbfetch capture latch `0x10`).

## 3. Missing/malformed context and legacy limits

`shape.reject_mask` alone does **not** carry pipeline `sample_count`, per-color resolve requests or
depth resolve requests. Missing context must never invent `0x400` vs `0x800`:

- Missing required context (`ctx == NULL` or any required `known` bit absent) returns
  `NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT`, maps known bits with the legacy pre-resolve MSAA safe
  bucket `NVMTL_G2_FB_UNSUPPORTED_STATE` (`0x10`), and adds `NVMTL_G2_FB_INVARIANT_REJECT` (`0x40`).
  A zero mask with missing context likewise fails closed to `0x40`.
- Unknown context `known` bits, out-of-range `color_resolve_mask` (> `0xF`), non-boolean
  `depth_resolve_requested`, or an inconsistent `MSAA_UNSUPPORTED` reject with 1x/no-resolve context
  return `NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT` and fail closed (`INVARIANT_REJECT` plus the
  legacy pre-resolve bucket where applicable).
- Other legacy preflight checks are not encoded in `shape.reject_mask` and are **not** synthesized by
  this mapper: attachment `sample_count` mismatches, unsupported load/store actions, resolve target
  geometry/VAs/native backing, depth/stencil store actions, per-draw descriptor-vs-compiled checks,
  and ISA/endpgm/discard validators. Callers must retain the legacy preflight for those until the
  shape contract captures them.

## 4. Tests (CPU-only, no GPU/live probes)

- `tests/test_item309_g2_fb_map.c` — 1,367 checks, exhaustive pure mapping:
  every defined reject bit, all pairs, exhaustive 2^16 low-bit subsets with both MSAA buckets,
  exhaustive 2^9 high-bit subsets combined with MSAA+RESOLVE, all-25-bit union, all
  sample_count × 16 color resolve masks × depth resolve contexts (valid/invalid 4x, 8x/2x capture
  latch, 1x resolve target ordering), unknown bits 25..31, missing/partial/malformed context,
  combined flags, output/error handling.
- `tests/test_item309_g2_runtime_differential.c` — extended legacy-decision differential against the
  real capture → mock compile hook → `nvmtl_g2_runtime_encode_pass_ib()` CPU preflight (277 checks):
  valid 4x no resolve (`0x400`), 4x resolve texture/store (`0x800`), invalid 4x sample mismatch,
  unsupported depth format, fbfetch latch, fbfetch+resolve, 8x/2x resolve capture latch (`0x400`),
  1x resolve texture/store (`0x400`), 1x MRT1 resolve (`0x800`), 1x depth resolve (`0x800`), 4x
  depth-only resolve (`0x400`), unsupported color format (`0x8`), zero write mask (`0x10`),
  tessellation (`0x10`), combined D24S8 (`0x2`), plus existing accepted and rejected scenes — each
  mapped mask must equal the runtime legacy fail mask and shape rejections keep zero callbacks.
- Existing 3A/3B suites and audits remain green; source audit verifies no runtime/backend/loader/
  Vulkan/translator/LLVM/IOKit calls in the mapper object (`nm -u` libc-only); at mapper PR time no
  existing production file referenced the mapping symbols (unwired), and stage 3C now scopes the sole
  production caller to `nvmtl_native_render_g2_runtime.c` (standalone gate remains unwired).

## 5. Files changed

- `src/nmplugin/nvmtl_g2_shape_fb_map.h` — mapper API, context/status contracts.
- `src/nmplugin/nvmtl_g2_shape_fb_map.c` — pure-C mapping implementation.
- `tests/test_item309_g2_fb_map.c` — exhaustive pure mapping tests.
- `tests/test_item309_g2_runtime_differential.c` — extended legacy preflight differential parity.
- `tests/test_item309_g2_stage3b.py` — mapping source/object audit + new test driver.
- `tests/test_item304_g2_backend_stage3a.py` — allow the isolated mapper files as stage 3A consumers.
- `tools/audit_native_g2_dependencies.py` — add mapper sources to standalone-core audit.
- `docs/item309-g2-shape-fb-map.md` — this record.
- `docs/item309-g2-stage3b-runtime-adapter.md` — reference the follow-up mapper and updated counts.

## 6. Verification (CPU only; no hardware claim)

```sh
nice -n 15 sh tests/run_item309_g2_stage3b.sh
nice -n 15 make -j2 test-item309-g2-stage3b
nice -n 15 sh tests/run_item304_g2_backend_stage3a.sh
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --self-test
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B .github/scripts/privacy_audit.py
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Expected C summaries: `Item309 G2 shape->FB map: 1367 checks, 0 failures`, `Item309 stage 3B
runtime differential: 277 checks, 0 failures`, plus unchanged adapter (1561) and emitter
differential (314) suites.

## 7. Gaps / not claimed

- In its original follow-up PR the mapper was **unwired**; Item 315 stage 3C now calls it from the
  production runtime with explicit actual context while default-OFF gates and standalone activation
  remain unchanged. No runtime independence claim is made.
- Legacy preflight still owns the context not represented in `shape.reject_mask` (attachment sample
  counts, load/store actions, resolve target geometry/VAs/native backing, depth/stencil store
  actions, descriptor-vs-compiled checks, ISA validators). Stage 3C retains those checks and calls
  the mapper only together with complete actual context.
- No GPU/live verification, no hardware acceptance claim and no merge of this follow-up PR.
