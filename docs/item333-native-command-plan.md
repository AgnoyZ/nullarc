# Item 333 — 3F native unified immutable command plan

- **Status:** CPU-only offline source + normal/negative tests + dependency audit.
  3F converts validated native compute dispatch and render draw encoding
  records (2I / 2L captures) into verifiable immutable command plans with
  opaque generated resource handles, ordered passes/operations, explicit
  budgets, bounds/order/generation rejection, and typed C ABI callbacks to the
  adjacent 3D (queues), 3E (resources) and 3G (completion/notification)
  layers. No GPU submission, deployment, merge, live-system access, driver or
  pixel claim is made.
- **Base:** `origin/main` at `b8d39de` (PR #282, includes Item 326 2L render
  capture, Item 325 2K render capture, Item 323 2I compute capture and the
  stage 3A–3C contracts), fast-forwarded to current `origin/main` `550c62a7`
  (PR #284 documentation/AGENTS/README update only). Branch
  `AgnoyZ/item333-native-plan`; independent PR. No public file, `Makefile`, CI
  registration, other task directory or default path was modified.

## 1. Existing implementation and 3A–3C contract check (reuse, not duplicate)

This matches the AGENTS.md "Independent Native Metal" component boundaries:
the command planner records immutable dispatch and draw operations, validates
resource ranges and pass order before handing a plan to submission, tracks
completion per non-zero queue/sequence identity, and never releases or
rewrites GPU resources, PM4 or AIR. The released RADV path and its gates are
untouched; no final `NVMTLDriver.bundle` rebuild is involved because this item
adds only the isolated `src/native/plan/` layer and its tests/docs.

The existing 2I/2L pure-C capture modules are the producers for 3F:

- **2I (`Item 323`)**: `nvmtl_air_compute_capture.{h,c}` exposes
  `nvmtl_air_compute_capture_validate()`, dispatch count/record getters and
  `nvmtl_air_compute_dispatch_record_t` (grid/tg/thread counts, NVSC pipeline
  identity/ISA digest, buffer resource id/offset/length/required/access/flags,
  scalar bytes, user-data count, captured PM4 dwords).
- **2L (`Item 325/326`)**: `nvmtl_air_render_capture.{h,c}` exposes
  `nvmtl_air_render_capture_validate()`, draw count/record getters and
  `nvmtl_air_render_draw_record_t` (pass target geometry/format/load/store/
  clear, draw parameters, viewport/scissor, target/vertex/fragment resource
  ids and extents, VS/PS pipeline identity, G1 preparation counters and
  captured PM4 dwords).

3F reuses those public validation/record interfaces directly (the capture
adapter calls `*_validate`, `*_dispatch_count/_record`, `*_draw_count/_record`
and preserves their numeric constants via `_Static_assert` parity checks). It
does not re-implement NVSC parsing, IR/ISA validation, `gfx1100` layout checks,
G1 PM4 emission or the CP packet-walk gate; those remain in the 2I/2L modules
and the shared stage 3A–3C pipeline/graphics contracts.

Stage 3A–3C boundaries reviewed and left unchanged:

- 3A `nvmtl_g2_pipeline_shape.h` / `nvmtl_g2_backend_ops.h` — fail-closed
  pipeline-shape and ABI-versioned ops-table pattern (`abi_version`,
  `struct_size`, required callback, `reserved[4]` zero). 3F's 3D/3E/3G callback
  tables mirror this validation pattern and reject stale/unknown domains
  fail-closed.
- 3B `nvmtl_g2_runtime_adapter.h` — captured producer metadata -> normalized
  shape -> fresh committed copy; 3F does not accept mutable caller shapes and
  never invokes a backend/pipeline callback.
- 3C `nvmtl_native_render_g2_runtime.c` wiring — production preflight and
  no-partial-submission-before-validation ordering; 3F preserves the same
  discipline for plan build/verify/submit. 3F does not call or alter 3A/3B/3C
  or the G2 runtime/gates; render pipeline identity is carried from the
  already-validated 2L record (which itself re-runs the shared graphics layout
  contract and G1 validator). If a later 3D runtime consumes a G2 plan, the 3A
  shape builder/3B adapter/3C runtime stay authoritative for G2 pipeline
  eligibility; 3F only checks plan-level resource references, order, bounds,
  budgets and encoding identity.

## 2. Files added

- `src/native/plan/nvmtl_native_plan_abi.h` — shared C ABI boundary: opaque
  generated resource handle, submission identity, 3D/3E/3G typed callback
  tables.
- `src/native/plan/nvmtl_native_plan.h` / `.c` — immutable plan value types,
  budgets, transactional builder, canonical digest, validation, accessors and
  submission orchestration. Pure C11 over libc only; no capture/runtime includes.
- `src/native/plan/nvmtl_native_plan_capture.h` / `.c` — 2I compute and 2L
  render capture adapters, multi-pass build helpers, encoding digest and
  field-for-field source-sequence verification.
- `tests/item333_native_plan_test.c` — hermetic CPU C harness (normal and
  negative behavior, mocks for 3D/3E/3G callbacks, real 2I/2L capture modules).
- `tests/item333_native_plan_test.py` — reproducible real-module archive link,
  sanitized/release runs, dependency/symbol audit and evidence comparison.
- `docs/item333-native-command-plan.md` — this record.

No Rust was added. The new plan module has zero dependency on metal2vulkan,
Vulkan/Turnip/RADV, Metal/IOKit or libLLVM.

## 3. Unified C ABI and adjacent-layer integration points

`nvmtl_native_plan_abi.h` defines the cross-layer C ABI:

- **Opaque resource handle (3E owns allocation/lifetime):**
  `nvmtl_native_resource_handle_t` is a non-zero `uint64_t` with
  bits 63..32 = non-zero generation, bits 31..0 = non-zero slot
  (`nvmtl_native_resource_handle_make(slot, generation)`). Zero handles, zero
  slots and zero generations are rejected (`ERR_HANDLE_GENERATION`). Plans
  store handles and extent/binding metadata only, never a raw pointer, capture
  base token or 3E context pointer.
- **Submission identity (3D owns queues):**
  `nvmtl_native_submission_t { uint64_t queue_id; uint64_t sequence; }`.
  `queue_id` must be non-zero and a returned `sequence` must be non-zero and
  strictly greater than the previous in-queue sequence (verified when 3D
  supplies `last_sequence`; 3D owns the counter and atomicity).
- **3E resource query callback:**
  `nvmtl_native_resource_ops_t.query(ctx, handle, out_info)` returns
  `abi_version = 1`, `live`, `kind`, echoed handle and current extent.
  Optional at build finalize and submit (when omitted the immutable snapshot is
  still structurally validated); when supplied, stale generation (`live == 0`
  or handle echo mismatch), kind mismatch, short extent or query error rejects
  fail-closed before any submission.
- **3D queue callbacks:**
  `nvmtl_native_queue_ops_t.submit(ctx, queue_id, plan, completion_ops,
  out_submission)` receives the complete immutable plan once and must accept
  atomically or return non-zero with no partial enqueue. Optional
  `last_sequence(ctx, queue_id, out_last)` enables strict sequence-increase
  checking by 3F. `submit` receives the 3G completion sink so completion is
  bound to the exact submission.
- **3G completion/notification callback:**
  `nvmtl_native_completion_ops_t.notify(ctx, completion)` with
  `nvmtl_native_completion_t { queue_id, sequence, plan_digest, status }`.
  `nvmtl_native_plan_completion_init()` fills a matching completion record from
  the plan and submission; 3F passes the sink through and never fabricates a
  completion itself.
- **Submission ordering / no partial submission:**
  `nvmtl_native_plan_submit()` validates the whole immutable plan, queue id,
  3D/3G ops tables and every resource handle (via 3E when supplied) before
  invoking any 3D `last_sequence`/`submit` callback. On any rejection or submit
  failure `*out_submission` stays `{0,0}`, no completion is emitted and no
  earlier pass/resource is submitted. The C harness verifies zero callback
  invocations for null/invalid args, zero queue id, malformed ops tables,
  3E stale/dead/short/kind/handle/ABI responses (including a stale handle
  discovered on the fifth resource), queue errors and invalid sequences.

Integration points: 3D implements `nvmtl_native_queue_ops_t`; 3E implements
`nvmtl_native_resource_ops_t` and issues handles; 3G implements
`nvmtl_native_completion_ops_t` and validates `plan_digest`/submission identity.
3F is the sole owner of plan construction, immutability validation and the
pre-submit gate.

## 4. Immutable plan and 2I/2L conversion

Plan value model (all value-copy accessors; no mutators):

- Ordered passes: `COMPUTE` or `RENDER` (geometry/format/load/store/clear and
  target reference), each with ordered ops (`COMPUTE_DISPATCH` or
  `RENDER_DRAW`) and contiguous `first_op`/`op_count` ranges.
- Compute dispatch op: `source_index`, grid/tg/thread counts, pipeline identity
  (stage/native kind/entry/ISA bytes/instruction/VGPR/SGPR/RSRC/wave/exec/
  user-SGPR/arg-ABI/ISA FNV-1a 64), buffer references (handle, role, binding,
  access, flags, offset/length/required), scalar bindings and user-data count.
- Render draw op: `source_index`, triangle parameters, viewport/scissor,
  target/vertex/fragment references, VS/PS identity, render pipeline identity,
  G1 summary and encoding summary.
- Encoding records are **not** PM4/AIR copies: the plan stores only the source
  PM4 dword count, first/last dword and FNV-1a 64 digest over the source PM4
  dwords hashed as little-endian bytes. No PM4 or AIR bytes are rewritten.
  Because the 2L capture can embed a capture-only host placement token in its
  PM4 evidence, the encoding/plan digest is process-local to the captured
  records while handles, order, bounds and pipeline identities remain stable.
- A finalized plan is one self-contained value allocation with fixed array
  offsets (no pointer fields), a canonical FNV-1a digest over all values, and
  a full `nvmtl_native_plan_validate()` self-check. Accessors copy values out.
- Budgets (`nvmtl_native_plan_limits_t`): passes (16), total ops (64),
  ops/pass (16), resources (32), total encoding dwords (default 65,536; hard
  262,144), bindings/op (16). Tighter budgets are configurable and rejection
  codes are distinct (`ERR_BUDGET_*`). Invalid limits (zero/over-hard/ordering)
  fail closed.
- Bounds: every reference checks non-zero length/required,
  `offset <= length` and `required <= length - offset` without overflow,
  declared extent equality, role/kind/access/binding validity and resource-kind
  accounting; out-of-range offsets/overflow reject with `ERR_BOUNDS`.
- Order: pass/op sequence is preserved; each op's `source_index` must equal its
  pass-local index and each pass range is contiguous; pass count/op count must
  match the original source sequence during verification.

Conversion entry points (`nvmtl_native_plan_capture.h`):

- `nvmtl_native_plan_adapter_add_compute_capture()` — validates the 2I
  capture, validates the resource-id->handle map (non-zero unique ids, unique
  valid generated handles), converts every dispatch record in order, maps each
  capture resource id to its 3E handle and drops all base tokens. Transactional:
  on failure the builder is rolled back to its exact pre-call state.
- `nvmtl_native_plan_adapter_add_render_capture()` — same for a 2L capture
  (single render pass target/draw records, per-draw viewport/scissor, target +
  vertex + fragment references), requiring all records to agree on pass
  metadata.
- `nvmtl_native_plan_build_from_sources()` (and single-capture helpers) —
  preserves source array order across multi-pass compute/render sequences; on
  any failure `*out_plan == NULL` (no partial plan).
- `nvmtl_native_plan_verify_sources()` / pass verifiers — re-validate each
  source capture and compare every plan pass/op field-for-field against the
  original command sequence (pass order/kind/geometry, op order/source_index,
  handles from mapping, offsets/lengths/required/access/flags, grid/tg,
  scalars, pipeline identities, encoding digests, G1 summary). A swapped pass
  order, truncated sequence, different handle generation or appended command
  returns `ERR_VERIFY`.

## 5. Verification (CPU-only; evidence)

Run (offline, single-threaded, `nice -n 15`):

```sh
nice -n 15 python3 -B tests/item333_native_plan_test.py
```

Measured on this host (macOS, CPU-only, `nice -n 15`, single job):

- The runner compiles the real production `src/native/plan/` core + capture
  adapter into `libnullarc_native_plan.a` and links the C harness against that
  archive and the real 2I/2L capture modules
  (`nvmtl_air_compute_capture.c`, `nvmtl_air_render_capture.c`, NIR loader
  with redirected loader symbols, compute emission, PM4 render/tex, G1
  plan/exec).
- **Sanitized** (ASAN + UBSAN) and **release** runs both pass:
  **`Item333 native plan: 755 checks, 0 failures`** each; evidence lines are
  byte-identical across the two builds:
  - `EVIDENCE item333_compute ops=2 dwords=74 dwords1=74 isa0=4b3cc77f9c2f79a8`
  - `EVIDENCE item333_render ops=2 dwords0=644 dwords1=644 target_handle=0000000500000003 vertex_handle=0000000200000004`
  - `EVIDENCE item333_multipass passes=4 ops=6 resources=7 dwords=2154 order_verified=1 multi_pass=1 budgets_checked=1 synthetic_nvsc_real_capture_api=1 cpu_only=1 gpu_submission=0`
- Coverage includes: 2I compute dispatch conversion (two dispatches, offsets
  0/4, lengths 256/512) and exact verify; 2L render draw conversion (two draws
  with distinct viewport/scissor, target+vertex references) and verify;
  4-pass compute/render/compute/render multi-pass order and per-pass verify;
  all six budget dimensions (passes, ops, ops/pass, resources, encoding
  dwords, bindings/op) + invalid limits; bounds/overflow/extent/kind/
  handle/order/pass-state/op-kind negatives; builder mark/rollback; 3E
  finalize query modes (live/error/dead/short/kind/wrong-handle/ABI/reserved);
  3D/3G callback success, monotonic sequence (1 then 2), completion digest
  correlation, malformed ops tables, queue submit/sequence rejection, stale
  resource on a late handle, and transactional adapter rollback with no
  partial plan / no partial submission.
- **Dependency audit** (performed by the runner and reproducible; per
  component): the plan core imports only libc
  (`calloc/free/realloc/memcmp/memset/memcpy/vsnprintf`) plus compiler-inserted
  `bzero`/stack-check helpers and zero capture/driver symbols; the capture
  adapter imports only libc/compiler helpers, the public
  `nvmtl_native_plan_*` API and the existing 2I/2L capture public API
  (`validate/count/record/status_str`), with no dlopen/dlsym/subprocess/LLVM/
  Vulkan/Metal/IOKit symbols; the static archive defines the public
  plan/submit/verify symbols; the release linked test binary imports no
  forbidden symbols, has no dynamic-loader fallback imports and `otool -L`
  lists only `/usr/lib/libSystem.B.dylib`. The sanitized/release harness is
  run in a minimal isolated environment (`PATH=/usr/bin:/bin:/usr/sbin:/sbin`,
  private `HOME`/`TMPDIR`) and makes zero device/driver calls. The final
  `NVMTLDriver.bundle` dependency report is not applicable here (bundle not
  rebuilt/changed by this isolated item).
- **Injected test vs production capability:** NVSC fixtures are synthetic
  v2 containers injected through the real pure-C 2I/2L capture modules. They
  exercise real capture validation, real native compute dispatch/PM4
  preparation and real G1 render package/PM4 packet-walk preparation offline;
  they do **not** use real Apple AIR, Mesa/NIR/ACO compilation, a device or
  GPU submission. The production capability delivered is the offline 3F
  immutable plan layer and its C ABI; this is not a whole-driver acceptance or
  GPU execution claim.
- Full repository CI was deliberately not run for this isolated item (per task
  constraints); existing 2I/2L capture modules were compiled/linked unmodified
  in the real-module archive link.

## 6. Limitations / not claimed

- 3D queues, 3E resource allocation and 3G completion/notification are
  **interfaces plus mock-tested callback contracts** here, not concrete
  implementations; this item owns 3F only.
- No GPU/AIR/Mesa/real-driver execution, pixel output, hardware verification,
  deployment, install, reboot, NVRAM/AuxKC/EFI change, merge or force push was
  performed.
- Stage 3A–3C contracts and surrounding runtime files remain untouched; 3F
  does not claim standalone driver readiness, full graphics compute coverage,
  or any change to default paths/gates.
