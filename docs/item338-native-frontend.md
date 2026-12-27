# Item 338 — stage 3I strict native Metal ObjC frontend adapter to stage 3H ABI

- **Status:** CPU-only offline frontend adapter layer, strict Objective-C
  entry, independent production image build wiring, and reproducible
  ownership/closure/privacy tests. **Not GPU execution, not pixel output, not
  hardware acceptance and not a deployment target.** No IOKit device open,
  Metal device init, real GPU submission, deployment, reboot or live-path
  mutation is performed. Only the outermost deterministic mock device
  transport and outer completion/timeout/device-loss events are injected by
  the test harness.
- **Base:** `origin/main` = `9e756b043781db7468b5de41de48da58b41ca3a8` (after
  PR #286 merged; the initial baseline of this worktree was
  `769f306126d93dc6fd77d1202364804fdb2b4ce7`, before #286). Branch:
  `AgnoyZ/item338-native-frontend`, independent PR against `main` containing
  only Item 338 changes.
- **Pinned dependencies (full SHAs):**
  - `#285` / Item 334 — `9225fee5a6a71c41bbec18eede951dc5e1f7661e`
    (`src/native/sync/`, merged into `main`);
  - `#286` / Item 328 — `b21925d38d280b71929a056a954d0a5f25b346fb`
    (`tools/item328_native_standalone/strict_config.h`,
    `build_strict.sh` and strict guards in `nvmtl_vk.c` / `NVMTLGL.m` /
    `NVMTLLibraryLoad.m`; merged into `main` during this work);
  - `#288` / Item 331 — `8a489d6edc0a70df16f426386d782b485568ec90`
    (`src/native/runtime/`, open);
  - `#289` / Item 332 — `74e0831b42f0f147b41f2323039caf7c594ed910`
    (`src/native/resources/`, open);
  - `#291` / Item 333 — `37a2bbcf74416bb84693960abdab16bcabefe73e`
    (`src/native/plan/`, open);
  - `#292` / Item 337 — `c83f94c7124c3c576886fbff3eb0c8e1eadfcf73`
    (`src/native/integration/`, open).
  Unmerged dependencies are only combined in the isolated ignored temporary
  source tree under `build/item338-run/`; every staged file is verified
  against a fixed SHA-256 table and each full commit SHA is printed. Missing
  or drifted prerequisites fail closed with exit status 2.

## 1. Scope and files

New files only (plus one macro-guarded strict ObjC commit hook):

- `src/native/frontend/nvmtl_native_frontend.h` / `.c` — pure-C frontend
  adapter ABI (generation-tagged queue/command-buffer handles, capture
  resource extraction, transactional 3E creation, immutable 3F plan build,
  pre-submit validation, 3D commit through the 3H integration ABI, outer event
  injection, status mapping, deferred notifications).
- `src/native/frontend/nvmtl_native_frontend_status.h` — shared status/handle
  types kept free of native 3D/3E headers (avoids the pre-existing
  `NVMTL_NATIVE_OK` enum-name collision beside `NVMTLObjects.h`).
- `src/native/frontend/nvmtl_native_frontend_bridge.c` — plain-C translation
  between the lightweight ObjC bridge declarations and the full 3H ABI.
- `src/native/frontend/nvmtl_native_frontend_objc.h` / `.m` — strict
  Objective-C entry: reads real `NVMTLCommandBuffer` 2I/2L captures, maps
  queue/command-buffer ownership and generations through the adapter, and
  completes real ObjC scheduled/completed handlers. Compiled as a separate
  translation unit in the independent image only.
- Macro-guarded commit hook in the existing command-buffer `commit` method
  (`#if defined(NVMTL_NATIVE_FRONTEND) && NVMTL_NATIVE_FRONTEND`); the default
  production build defines no macro and compiles it out. The AIR decoder is not
  modified and the Item 327 worktree is untouched.
- `tools/item338_native_frontend/build_image.sh` — independent production
  `NVMTLDriver.frontend` image build (strict standalone config + strict
  frontend hook + 3D/3E/3F/3G/3H/3I objects, sequential single-job).
- `tests/item338_native_frontend_harness.{h,c}` — test-only harness: real
  `nvmtl_native_device` + mock transport, frontend adapter config/observers,
  transport accept/refuse and backend-seqno injection, outer event injection,
  lightweight stats/queries for the ObjC test.
- `tests/item338_fixture*.{h,c}` — wrappers around existing hand-authored
  Item 323 compute and Item 326 VBO VS / constant PS fixtures.
- `tests/item338_air_nir_frontend_stub.c` — clearly labelled deterministic
  external AIR frontend test double (never production).
- `tests/test_item338_native_frontend.m` — genuine Objective-C integration
  test; `tests/test_item338_native_frontend.py` — reproducible build/run and
  source/symbol/dependency/closure/privacy audit; `tests/run_item338_native_frontend.sh`.

The default `NVMTLDriver.bundle` is neither rebuilt, replaced nor deployed.
The independent `NVMTLDriver.frontend` image is not a release artifact.

## 2. Ownership, handles, generations and error mapping

- **ObjC -> adapter:** `NVMTLCommandQueue` identity token maps to a
  generation-tagged frontend queue handle and a real 3D queue created through
  `nullarc_native_integration_queue_create`. `NVMTLCommandBuffer` commits map
  to a generation-tagged logical frontend command-buffer handle. A queue or
  command-buffer handle after destroy/reuse is stale (`ERR_STALE`); slot reuse
  bumps the generation.
- **Captures -> resources:** the adapter validates the real 2I/2L capture, then
  derives the exact resource set/extents from the capture records (buffers,
  render target geometry/pitch/format). It creates matching 3E resources
  transactionally; a failure rolls back every created resource, plan and 3D
  command buffer with no partial submission and no lease/usage leak.
- **Plan immutability:** one immutable 3F plan is built through
  `nullarc_native_integration_plan_create`, validated via
  `nullarc_native_integration_plan_validate`, its digest queried and checked
  against plan info before 3D record/commit. Plan handle/digest/counts are
  stored on the command-buffer record; plan validation after terminal
  destruction fails closed.
- **Resource holding:** creation returns 3E user ref 1; plan build acquires 3E
  leases; 3D `cmdbuf_record` retains each resource and the plan; the adapter
  then releases its caller references. Completion delivers the 3D terminal,
  which releases 3D refs; the adapter destroys the plan owner once, releasing
  leases so 3E physically reclaims each resource and fires one reclaim event.
  `cmdbuf_destroy` while pending invalidates the frontend handle immediately
  while retaining internal records/resources/plan until terminal completion,
  which still reports the original handle once.
- **Submission path:** real 3D queue/command buffer begin/record/end/commit
  through the integration wrapper, real 3G sequence/fence/completion engine,
  real 3E pin/retire, real 3F plan. Transport refusal produces 3G UNSUBMITTED,
  3D terminal error, one resource retirement and no leak; the next submission
  continues the sequence. Timeout is non-terminal; late success/failure
  resolves once; duplicates return `DUPLICATE` without callbacks; device loss
  drains all pending submissions FIFO with `DEVICE_LOST` once each.
- **Notification rule:** internal integration observers only queue events
  under a recursive adapter lock. Plan retirement, user observers and the
  strict ObjC completion handler are dispatched only after the adapter lock is
  released (`notifications_while_locked == 0` asserted); reentrant observer
  queries are counted and complete without deadlock.
- **Error mapping:** capture statuses map to frontend statuses
  (`nvmtl_native_frontend_status_from_capture`), 3D/3H statuses map to frontend
  and back (`status_from_n3d` / `status_to_n3d`); ObjC errors surface explicit
  `native frontend refused/failed ... (frontend/n3d status ...)` text while
  preserving the underlying layer code/detail in the adapter result.
- **Default off / missing backend:** the strict frontend path requires both
  compile-time `NVMTL_NATIVE_FRONTEND=1` and runtime exact
  `NVMTL_NATIVE_FRONTEND=1`. Unset/other keeps the existing strict commit
  refusal unchanged. With opt-in on but no bound frontend backend, the strict
  ObjC commit rejects with `native frontend backend unavailable` and completes
  callbacks once; adapter create with missing device or transport hook returns
  `ERR_MISSING_BACKEND`.

## 3. Tests and deterministic offline evidence

Run (offline CPU only, single-threaded, `nice -n 15`):

```sh
nice -n 15 sh tests/run_item338_native_frontend.sh
# Optional real Mesa AIR frontend (both build/ and build-dbg when present):
MESA_DIR=<external mesa-min> nice -n 15 sh tests/run_item338_native_frontend.sh
```

The runner builds `NVMTLDriver.frontend` in release and
sanitizer modes from the isolated composed tree, links the real
ObjC test against the production objects (replacing only the native loader
with an instrumented copy), and executes real `NVMTLDevice`/`NVMTLCommandQueue`/
`NVMTLCommandBuffer`/encoder methods with hand-authored Item 323 compute and
Item 326 render fixtures:

1. default-off strict refusal (old message), missing-backend strict refusal,
   adapter missing device/transport negatives;
2. compute capture commit: plan/digest/seq/fence/resource retention, injected
   success, scheduled+completed handlers, one terminal/sync/fence/reclaim,
   resource/plan generation bump on reuse, clean zero-leak stats;
3. draw capture commit (64x32 render target + 48-byte vertex buffer):
   plan digest, two resources, host target/vertex bytes unchanged (no GPU
   pixels claimed), fence signaled, reclaims once;
4. multi-pass plan from two real ObjC command buffers via
   `-[NVMTLCommandQueue nvmtlNativeFrontendCommitBatch:error:]`: 2 passes /
   compute+render / 3 resources, one submission and both ObjC completions;
5. out-of-order resolution (3,2 then 1), duplicate events, timeout non-terminal
   state/fence/duplicate/wrong backend seq rejection, late success with
   `timed_out_before_resolution`, timeout + late GPU failure Error/TRANSPORT;
6. rejection boundaries: open encoder, empty render capture, transport refusal
   with consumed sequence and continuation, stale queue handle/generation
   reuse, adapter destroy BUSY while queue live;
7. destroy races: external pending `cmdbuf_destroy`, ObjC command-buffer
   dealloc while pending (associated state invalidates handle, terminal still
   reports original handle once), concurrent duplicate completion from two
   pthreads, queue destroy BUSY then success;
8. device loss with two queued submissions plus a timed-out one: FIFO drain,
   `DEVICE_LOST` once each, device-lost fence/status, repeated-loss/late-event
   duplicates, post-loss commit fail-closed;
9. reentrant observer queries during terminal/reclaim callbacks (no lock held,
   no deadlock; observer reentry count > 0 and `notifications_while_locked=0`).

Evidence line (identical between release and sanitizer runs and between Mesa
release/debug AIR dylibs):

```text
EVIDENCE_ITEM338 mode=real checks=762 failures=0 accepted=17 rejected=2 terminals=18 syncs=18 reclaims=22 qps=14 transport=18/17/1 notifications_outside_lock=72 observer_reentry=12 max_cmdbufs=3 dlopen_calls=1
```

The sanitizer build uses `-fsanitize=address,undefined
-fno-sanitize-recover=all` for the production image, frontend adapter, bridge,
integration, 3D/3E/3F/3G, test harness and ObjC test; the same evidence line
is required for both variants. The test double mode prints the same counts
with `mode=double`.

## 4. Independent production image and dependency audit

`build_image.sh` compiles the production ObjC umbrella plus the full
production native backend list with `NVMTL_NATIVE_STANDALONE=1` from the
pinned #286 strict config and `NVMTL_NATIVE_FRONTEND=1`, plus the new
3D/3E/3F/3G/3H/3I modules and strict ObjC bridge, into
`NVMTLDriver.frontend` with a per-object manifest
(`object/name/origin/sha256/source_sha256`; the runner verifies every source
and object digest).

Audits performed by the runner:

- **Symbol ownership:** each production object's global defined symbols are
  restricted to its component prefix (frontend `_nvmtl_native_frontend_*`,
  bridge `_nvmtl_native_frontend_objc_*`, integration
  `_nullarc_native_integration_*`, 3D `_nvmtl_n3d_*`, 3E
  `_nullarc_native_res_*`, 3F `_nvmtl_native_plan_*`, 3G
  `_nullarc_native_sync_*`); no duplicate global definitions across objects;
  all required real-module symbols are defined in the bundle; test-only
  harness/fixture/mock symbols are absent from the bundle and present in the
  test binary; ObjC strict category methods `nvmtlNativeFrontendHandle` /
  `nvmtlNativeFrontendCommitBatch:error:` exist in the bridge object/bundle.
- **Direct/transitive links and load commands:** `otool -L` on the bundle and
  test binary is system-only (bundle: CoreFoundation, Foundation, IOKit,
  IOSurface, Metal, libc++, libobjc, libSystem); no weak/reexport/upward load
  commands; no forbidden dependency substring.
- **Dynamic loading and forbidden dependencies:** frontend adapter, bridge,
  ObjC bridge, integration, 3D/3E/3F/3G and capture objects import neither
  `dlopen`/`dlsym` nor `posix_spawn`; whole-bundle `nm -u` has zero
  LLVM/Vulkan/Turnip/RADV/metal2vulkan/translator symbols; the only remaining
  `dlopen`/`dlsym` imports are the pre-existing allowed native AIR loader /
  video paths (reported separately), and `posix_spawn` is absent. The test
  harness instruments loader calls and refuses/records any forbidden path or
  image, and the produced bundle has zero forbidden string literals
  (`libLLVM`, `libvulkan`, `vulkan_radeon`, `turnip`, `libnvmtl_translate`,
  `metal2vulkan`, `air-runtime`, `air-opt`).
- **Per-component vs whole image:** component objects (3I frontend/bridge,
  3H integration, 3D/3E/3F/3G, capture) have zero dependency on metal2vulkan,
  Vulkan/Turnip/RADV runtime and libLLVM and no dynamic loader/subprocess
  imports. The independent production image as a whole has only macOS system
  framework/library dependencies and zero forbidden libraries/strings; it is
  distinct from the shipped `NVMTLDriver.bundle`.
- **Default build preservation:** the runner builds the default
  `src/nmplugin/build.sh` output from the composed tree, asserts no frontend
  symbol or strict ObjC entry appears in it, and preprocesses the default
  umbrella to confirm the guarded hook is compiled out. The only existing-file
  edit is the macro-guarded hook; all added diff lines in changed existing
  files are checked to be inside the `NVMTL_NATIVE_FRONTEND` guard.
- **Path/scope/privacy:** changed/new paths are restricted to Item 338
  frontend/tests/tools/doc plus the macro-guarded ObjC commit hook; AIR decoder
  and Item 327 paths are untouched; Item 338 files contain no private absolute
  paths, emails or credential-like tokens.

## 5. Limitations and not claimed

- No GPU/hardware execution, Metal device initialization, IOKit device open,
  GPU submission, pixel rendering or hardware acceptance is performed or
  claimed; host buffer/texture bytes are explicitly checked unchanged.
- Fixtures are hand-authored version-2 bitcode; no Apple AIR toolchain or
  genuine Apple AIR binary is generated. The test double is test-only and not
  part of the production image.
- The frontend adapter supports the guarded strict 2I compute / 2L render
  capture subset and single-source commits plus explicit ordered multi-pass
  ObjC batch submission. `HEAP` resources are not created by this adapter
  (captures use standalone buffers/textures); unsupported formats/sources fail
  closed.
- This item does not modify the AIR decoder, the resource/plan/sync layer
  semantics, the default release path, kernel/kext/AuxKC/EFI/NVRAM, or the
  Item 327 worktree. Full repository CI is left to Item 335; only focused
  suites/regressions are run.
- **Rollback:** remove the added Item 338 files and revert the six guarded
  lines in the command-buffer `commit` file; no default behavior or artifact
  changes when the macro is unset.

## 6. Pull request record

- **PR:** #296 `item338: strict ObjC native frontend adapter to 3H integration ABI`
  <https://github.com/AgnoyZ/nullarc/pull/296> (base `main`, head
  `AgnoyZ/item338-native-frontend`, baseline `9e756b043781db7468b5de41de48da58b41ca3a8`).
- **Dependency state at submission:** #285 and #286 are merged; #288, #289,
  #291 and #292 remain open at the pinned SHAs above. The PR contains only
  Item 338 files plus the six macro-guarded ObjC commit-hook lines.
- **Verified locally (offline CPU only, `nice -n 15`, single job):** release and
  sanitizer tests across double/real-release/real-debug AIR dylibs produced
  identical `checks=762 failures=0` evidence; independent image (69 objects,
  2807 symbols, 67/67 required symbols, 8 system deps, zero forbidden
  deps/symbols/strings), default build (2582 symbols, no frontend entry),
  path/guard/privacy audits and focused regressions passed.
- **Hardware / deployment:** none performed or claimed; no merge, force push,
  branch deletion or deployment. No external co-author attribution is added.
