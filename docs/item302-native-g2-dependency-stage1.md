# Item 302 — Native render G2 dependency decoupling, stage 1 (contracts + audit scaffolding, offline)

- **Status:** CPU-only source + contract + audit change; no runtime behavior change, no device/pipeline/decoder
  wiring, no gate default change, no GPU/Metal probe, no live-state read/write, no build/sign/install, no
  deployment/reboot, no hardware claim.
- **Base:** `origin/main` = `23f05b551d9451afe14d150b9b54bead3e4b2559` (PR #259 / Item 298 merge).
- **Plan:** Item 301 native G2 decoupling plan, **PR 1** — contracts, default-OFF standalone gate parser and
  dependency audit scaffolding. PR 1 is the first staged boundary because every later boundary (LLVM-free cold
  AIR decoder, backend-neutral G2 contracts, RADV-free device bootstrap, standalone commit) needs a frozen
  fail-closed gate contract and a static dependency boundary first.
- **Not changed:** `NVMTL_RENDER_G2`, `NVMTL_RENDER_G2_AIR_NIR`, `NVMTL_RENDER_G2_PRIVATE_BUF`,
  `NVMTL_RENDER_G2_MANAGED_BUF`, `NVMTL_AIR_COMPILER_FC`, `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `kKextBuild=36`,
  the Wave32 compute interlock, existing RADV fallback/control semantics and every driver/runtime `.c`/`.m`.

## 1. First implementation boundary selected

Item 301 classifies the current dependencies as **DL** (direct link), **LOAD** (`dlopen`/subprocess),
**SETUP** (device/object-model prerequisite), **FALLBACK** and **COLD** (cold AIR cache only). The first safe
stage is to freeze the standalone contract and make the dependency boundary auditable without claiming or
enabling standalone execution:

| Item 301 PR | Scope | Why not this stage |
|---|---|---|
| **PR 1 (this item)** | Pure-C `NVMTL_RENDER_G2_STANDALONE` parser + source/link audit scaffolding | Small, pure source + contracts, zero runtime wiring; isolates the boundary first. |
| PR 2 | New `libnullarc_air_decode.dylib` LLVM-free cold AIR decoder + loader/cache wiring | New versioned artifact/ABI, synthetic fixtures and fail-closed decode contract; larger. |
| PR 3 | Backend-neutral `nvmtl_g2_backend_ops`, pipeline-shape extraction, translator-free indexing | ABI/API refactor across encoder, pipeline and G2 capture. |
| PR 4 | Standalone `NVMTLDevice`/queue/command-buffer/resource bootstrap | Device bootstrap branch before `nvmtl_vk_init()`; API/ABI-level lifecycle work. |
| PR 5 | Standalone G2 commit/submit adapter + fail-closed no-fallback behavior | Coherency/acquire/release and mock-transport end-to-end work. |
| PR 6 | Release packaging / runtime evidence (owner-gated) | Requires owner-approved hardware procedure; explicitly out of scope. |

No forced runtime patch was made: removing RADV/Vulkan/libLLVM at runtime requires the PR 2/4 boundaries,
which cannot be implemented safely as a small isolated change.

## 2. Current dependency map (evidence anchors at base)

Audited by `tools/audit_native_g2_dependencies.py` (source mode, CPU-only):

| Edge | Class | Anchor at base | Stage 1 status |
|---|---|---|---|
| RADV loader / ICD (`libvulkan_radeon.dylib`) | LOAD + SETUP | `src/nmplugin/nvmtl_vk.c:232`, `:1035` | Known allowed default edge; **not** referenced by standalone core TUs. |
| Vulkan header-only include (`<vulkan/vulkan_core.h>`) | DL none | `src/nmplugin/NVMTLDevice.m:19`, `src/nmplugin/build.sh:29` (`-I"$VK"`) | Build recipe has no `-lvulkan`/`-lLLVM`. |
| Translator (`libnvmtl_translate.dylib`) | LOAD + SETUP | `src/nmplugin/NVMTLLibraryLoad.m:223` | Known allowed default edge; untouched. |
| Cold AIR decode (`air-runtime/libLLVM.dylib`, `LLVMParseBitcodeInContext2`, `air-opt`) | LOAD + COLD | `src/nmplugin/NVMTLLibraryLoad.m:1124`, `:1041`, `:34` | Known allowed cold edge; untouched; deferred to PR 2. |
| G2 AIR -> NIR -> ACO compiler dylib (`libnullarc_air_nir.dylib`) | LOAD (replacement artifact) | `src/nmplugin/nvmtl_air_nir_loader.c:793`, `:59`/header, `tools/stage3_air_nir_poc/build_dylib.sh:87` (`-DAMD_LLVM_AVAILABLE=0`) | Compiler recipe audited LLVM-free/Vulkan-free. |
| Release packaging | control | `tools/release/build_release.sh` (RADV loader, compiler dylib) | Known allowed default release edges. |

Candidate standalone G2 core TUs audited clean (code tokens and string literals) for `dlopen`, `dlsym`,
`posix_spawn`, `popen`/`system`, Vulkan/LLVM includes and calls, `nvmtl_vk_*` calls, and for the zero-IOKit
set IOKit includes/`IOConnect`/`IOService`/`IOMainPort`:

`nvmtl_native_render_g2.c`, `nvmtl_native_render_g2_runtime.c`, `nvmtl_native_async.c`,
`nvmtl_native_device.c`, `nvmtl_native_cmdsched.c`, `nvmtl_native_core_runtime.c`,
`nvmtl_native_isa_cache.c`, `nvmtl_native_scratch.c`, `nvmtl_native_heap.c`, `nvmtl_native_sync.c`,
`nvmtl_native_metal_bus.c` (all zero-IOKit), `nvmtl_native_phx_transport.c` (system IOKit transport allowed),
and `nvmtl_g2_standalone_gate.h`.

## 3. Default-OFF standalone gate contract (unwired in stage 1)

`src/nmplugin/nvmtl_g2_standalone_gate.h` adds `nvmtl_g2_standalone_parse_gate()` and
`nvmtl_g2_standalone_exact_one()`:

- **Env name:** `NVMTL_RENDER_G2_STANDALONE`. **Exact `"1"` only**; unset, `"0"`, `"yes"`, `"true"`,
  `"all"`, `"*"`, whitespace-padded, prefixed/suffixed values all fail closed.
- **Complete existing opt-in:** requires `nvmtl_g2_runtime_parse_gate()` to be active
  (`NVMTL_RENDER_BACKEND=native`, exact `NVMTL_RENDER_ALLOW_PROC` match, `NVMTL_RENDER_G2=1` or alias,
  no `NVMTL_NO_NATIVE_RENDER=1`). The parser never enables, disables or mutates the existing G2 snapshot.
- **Critical identities refused:** `WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`,
  `SystemUIServer` (and path-prefixed/full basenames) are refused via
  `nvmtl_native_optin_critical_process()`, even with exact standalone `"1"` and an explicit allowlist entry.
  NULL/empty identity fails closed.
- **No auto-enable:** `nvmtl_native_optin_apply()` in `NVMTLLibraryLoad.m` does not set
  `NVMTL_RENDER_G2_STANDALONE`; its defaults table is unchanged.
- **No runtime caller yet:** the parser is included only by the CPU test harness. No `.m`/`.c` production
  file references the parser or env name, so default-off runtime behavior, RADV fallback/control and
  fail-closed refusal are byte-for-byte unchanged.
- **Offline CI hygiene:** `NVMTL_RENDER_G2_STANDALONE` is added to the offline CI ambient-env strip list so a
  desktop environment cannot leak it into deterministic CPU tests.

## 4. Audit tool

`tools/audit_native_g2_dependencies.py` (stdlib-only, CPU-only, no scan outside the repository):

- Default source mode reports the known dependency anchors above (fails if any anchor moves), scans the
  candidate standalone core TUs with C comments and string contents masked for code tokens and separately
  scans string literals for forbidden runtime library paths, audits the gate header, and audits the build
  recipes.
- Optional `--artifact KIND=PATH` mode runs `otool -L` and `nm -u` only on explicitly provided artifacts and
  rejects forbidden dependencies/symbols (`libvulkan*`, `libLLVM*`, `air-opt`, `libnvmtl_translate`,
  `LLVM*`, `vk*`, radeon/turnip/translator symbols; `dlopen`/`dlsym` imports for dylibs).
- `--self-test` exercises the comment/string masking, `otool` parser and `nm` parser with synthetic input.
- `--format json` emits `nullarc-native-g2-dependency-audit/1`.

## 5. Files changed

- `src/nmplugin/nvmtl_g2_standalone_gate.h` — new pure-C gate contract (no runtime caller).
- `tests/test_native_render_g2_runtime.c` — `test_item302_standalone_gate_contract()` CPU model coverage
  (default-off, exact-`"1"`, complete G2 opt-in, kill switch, wildcard/mismatch rejection, critical-process
  refusal, unchanged existing G2 snapshot).
- `tools/audit_native_g2_dependencies.py` — new source/link audit tool.
- `tests/test_item302_native_g2_dependency_stage1.py` — source/contract/audit/wiring verification.
- `tools/nullarc_offline_ci.py` — env strip entry + `item302-native-g2-dependency-stage1` suite.
- `Makefile` — `test-item302-native-g2-dependency-stage1` target wired into `check-wave18c`.
- `docs/item302-native-g2-dependency-stage1.md` — this record.

## 6. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --self-test
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item302-native-g2-dependency-stage1
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

## 7. Remaining / not claimed

- This stage provides **Level 0 static isolation only**; it does not remove the RADV/Vulkan/libLLVM runtime
  dependency and makes no Level 1/Level 2 independence claim.
- Still required: PR 2 LLVM-free cold AIR decoder artifact, PR 3 backend-neutral contracts, PR 4 standalone
  device/queue/resource bootstrap, PR 5 standalone submit/fail-closed fallback, and owner-approved PR 6
  runtime evidence. No hardware/live-state work was performed.
