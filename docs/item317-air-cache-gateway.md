# Item 317 — standalone AIR cold/warm byte-to-text gateway (isolated versioned C ABI)

- **Status:** isolated, CPU-only standalone gateway and dedicated build/test/docs; no production wiring, no
  driver/plugin/runtime caller, no decoder edits, no gate change, no legacy `a1`/AIR-text cache change, no GPU,
  IOKit, Vulkan, RADV, LLVM, live-state or hardware claim. Current branch merges `origin/main` = `fd490eb`
  (PR #273 / Item 316) and includes only the narrow combined Item 316 audit consumer allowlist plus negative
  regression fixtures (no production/decoder behavior change).
- **Base:** initial gateway base `origin/main` = `12c42a1` (PR #272 merge, Item 315 stage 3C); current PR head
  integrates `origin/main` = `fd490eb16fc3509c139098c78c8ef4e3b505b284` (PR #273 / Item 316) via a normal
  merge commit (first parent `586465c...`, second parent `fd490eb...`, tree `0642231d906b46e63419b275509c208b74870607`).
- **Added:** `src/nmplugin/nvmtl_air_gateway.{h,c}` (original C11 gateway), `tools/item317_air_cache_gateway/
  build_gateway.sh` (standalone build/link target), `tests/test_item317_air_cache_gateway.{c,py}`,
  `tests/test_item317_air_gateway_link.c`, `tests/run_item317_air_cache_gateway.sh`,
  `docs/item317-air-cache-gateway.md`. Narrow consumer-allowlist additions were made to the Item 303 audits
  (`nvmtl_air_gateway.{c,h}` is the only allowed decoder consumer), the Item 316 audit (exact paths plus
  default decoder interface allowlist and negative fixtures), and the dependency audit's standalone core file
  list; no audit rule was weakened. Makefile/CI entries are self-contained and added without editing shared
  prerequisite lines.

## 1. ABI and behavior

`nvmtl_air_gateway.h` declares the versioned `nullarc_air_gateway_*` C ABI
(`NVMTL_AIR_GATEWAY_ABI_VERSION == 1`):

- `nullarc_air_gateway_abi_version()` — reports the ABI version.
- `nullarc_air_gateway_bytes_to_text(air, air_size, stage, entry_name, cache_dir, options, result, diag)` —
  cold/warm conversion to canonical AIR LLVM IR text. `cache_dir` `NULL`/empty disables caching (cold only).
  `options` accepts only `NVMTL_AIR_GATEWAY_OPTIONS_V1 == 0`; non-zero options fail closed.
- `nullarc_air_gateway_free()` — releases caller-owned result text.
- `nullarc_air_gateway_cache_key()` — pure lowercase-64-hex request identity helper (no I/O).
- Stable status/guard-reason/cache-lookup/cache-store/cache-reason strings.

The gateway calls only `nvmtl_air_decode_semantic()` and `nvmtl_air_decode_to_text()` from the existing decoder
plus the established NVC1 record/atomic helpers (`nvmtl_cache_encode`, `nvmtl_cache_decode`,
`nvmtl_cache_read_file`, `nvmtl_cache_write_atomic`) in `nvmtl_cache_rec.h`. It contains no dynamic loader,
subprocess, environment-variable, device, LLVM, Vulkan, RADV, Metal or IOKit dependency and no external
tool/runtime fallback.

### 1.1 Guarded lossless subset (Item 312 frontend traps)

The gateway decodes with the original semantic decoder and then enforces a narrow guard before emitting/storing
text. Only the subset demonstrated lossless by Item 312 is admitted:

- **Stages:** compute (`stage == 1`, `!air.kernel`) and empty-argument fragment (`stage == 3`,
  `!air.fragment`). Vertex is refused before any cache hit with `ERR_UNSUPPORTED_STAGE` (the current frontend
  cannot compile the emitted void-return vertex text).
- **Names:** the function name/requested entry must be a bare identifier `[A-Za-z_][A-Za-z0-9_]*` (1..63
  bytes) and match exactly; punctuation/commas/parentheses and other unsafe names fail closed (Item 312 showed
  unquoted punctuation truncates or breaks frontend parsing).
- **Returns:** only `ret void` is accepted (`ERR_GUARD`, reason `RETURN` otherwise). Non-void return operands
  are refused because the compute frontend drops them (Item 312 incompatibility).
- **Types:** only i32 integer types (including all constants and metadata index values), void, and opaque
  pointers in address space 0 or 1. `i24` (and any other integer width/address space) fails closed with reason
  `TYPE`; this also refuses non-i32 metadata index descriptors that the frontend skips.
- **Metadata:** one reachable metadata graph of the demonstrated shapes only:
  - compute scalar descriptor (5 operands): i32 index, `air.arg_type_name`/`uint`, `air.arg_name`/safe name;
  - compute buffer descriptor (16 operands): i32 index, `air.buffer`, `air.location_index` (contiguous buffer
    ordinal, count 1), `air.read`, `air.address_space` 1, **exact `air.arg_type_size` 4 and
    `air.arg_type_align_size` 4**, `air.arg_type_name`/`uint`, `air.arg_name`/safe name. Only the demonstrated
    `uint` 4/4 size/alignment is admitted; 8/8, 4/2, 4/8 and other values fail closed with `METADATA` until
    independently proven through the real frontend;
  - empty fragment inputs and exactly one `air.render_target` **0** `air.arg_type_name`/`float4` output leaf.
    Nonzero render targets (RT1..7), multiple outputs, other output keys (`air.depth`, etc.) and non-`float4`
    output types fail closed with `METADATA`. Independent real Mesa release/debug probing showed the existing
    GFX11 graphics layout sanity gate rejects a single nonzero render target (`PS SPI_SHADER_COL_FORMAT is
    zero`), so only the demonstrated RT0 is lossless and admitted;
  - empty compute outputs; all metadata records must be reachable from the entry node.
  Unsupported keys/kinds (texture/sampler/sysval keys, depth output, extra unreachable metadata, etc.) fail
  closed with reason `METADATA`. Module triple/datalayout strings must be printable ASCII without quotes,
  backslashes or control characters.
- **Mixed scalar/buffer binding positions:** both demonstrated orderings are accepted and checked through the
  real compute frontend: buffer-then-scalar (arg slots buffer offset 0 size 2, scalar offset 2 size 1;
  buffer binding 0, scalar binding 1) and scalar-then-buffer (metadata order scalar then buffer while direct
  USER_DATA still places buffer at offset 0 size 2 and scalar at offset 2 size 1; scalar binding 0, buffer
  binding 0).
- The emitted text is still produced by the existing canonical text emitter; the gateway additionally validates
  the canonical text shape before returning or caching it.

## 2. Distinct versioned cache namespace and identity

- **Namespace:** `<cache_dir>/air-cache-gateway-v1/<cache-key-hex>.airgw`. Legacy AIR text leaves
  (`<sha>.u2.a1.cll`, contract `a1`, NVC1 kind 3) and the ISA cache (`air-nir-isa-v1`, `.nmisa`) are never read,
  written or removed by the gateway. The shared `NVMTL_CACHE_CONTRACT_VERSION` stays `a1` and
  `NVMTL_CACHE_KIND_AIR_TEXT` stays 3.
- **Key identity (SHA-256):** domain `nullarc-air-cache-gateway-key-v1`, gateway ABI version, decoder identity
  (`decoder contract version << 16 | gateway decoder revision`), options, stage, entry name, exact source
  length and source-bytes SHA-256. The decoder revision is **2** (`0x00010002`): revision 1 accepted wider
  buffer size/alignment metadata, so revision-2 narrowing invalidates those entries by key and payload decoder
  id. Revision-1 gateway files become unreachable stale entries and are left untouched; no legacy cache
  namespace or contract is changed.
- **Record:** existing NVC1 header/checksum with gateway-private `NVMTL_AIR_GATEWAY_RECORD_KIND` (`0x4757`,
  not kind 1..9), payload magic `"AGW1"`, payload version 1, fixed 168-byte header carrying ABI/decoder/stage/
  options/source length/source SHA-256/text length/text SHA-256/NUL-padded entry, followed by canonical text.
  Maximum payload/record sizes are bounded (`4095` text bytes, `4311` record bytes).
- **Validation before hit:** every cache read is bounded (`nvmtl_cache_read_file` with the record cap), checks
  regular-file/symlink state, NVC1 magic/format/kind/payload-length/checksum, payload header format, every
  identity field, text SHA-256, and cached-text structural format (single canonical `define`, `entry:`,
  `ret void`, stage named metadata, node lines) before returning a warm result. Corrupt, truncated, oversized,
  stale, foreign, wrong-kind or identity-mismatched records are rejected with a reason, discarded best-effort,
  and regenerated from the source bytes, so accidental corruption or stale/foreign swaps do not change the
  returned text.
- **Trusted local cache boundary:** the record checksum, text digest and structural checks are integrity
  checks, not authentication. A local writer who can write the cache root and compute a matching request key,
  NVC1 checksum, payload identity, text digest and canonical-looking text can change a warm result; the
  gateway protects against corruption, torn/truncated/oversized files, foreign/stale records and malformed
  cached text, not an adversarial local cache-poisoning boundary. The cache root is treated as a trusted local
  directory. Valid warm records are still returned without invoking the decoder.
- **Cold/warm:** a valid warm record returns the cached text without invoking the decoder (proven with a
  counting decoder wrapper); a cold decode writes atomically via the established same-directory temp-file +
  rename writer. Store failures (unwritable/missing cache root or namespace) are non-fatal and still return the
  correct cold text; failed atomic writes clean up their temporary file; rejected input never writes a record
  and does not even create the namespace directory.

## 3. Standalone build/link and verification

- `sh tools/item317_air_cache_gateway/build_gateway.sh [out.dylib]` (also `make build-item317-air-cache-gateway`)
  builds `libnullarc_air_gateway.dylib` from the gateway and original decoder with `-fvisibility=hidden` and an
  explicit export list containing only the nine `nullarc_air_gateway_*` symbols. `otool -L` shows only system
  libraries; `nm -u` shows no dynamic-loader/subprocess/LLVM/Vulkan/RADV/IOKit imports; `nm -gU` exports no
  decoder/internal symbols. A separate C consumer (`tests/test_item317_air_gateway_link.c`) links the dylib and
  exercises the ABI.
- `tests/run_item317_air_cache_gateway.sh` / `make test-item317-air-cache-gateway` runs the Python runner,
  which compiles the C gateway tests under ASan/UBSan into a hermetic temp directory and exercises:
  * cold then warm hits, exact text/identity parity, warm-hit decoder bypass and injected decoder-failure
    no-fallback behavior;
  * corruption (payload magic/version/ABI/reserved/length/decoder/stage/options/source size/source SHA/entry/
    text SHA/text bytes/non-canonical text, record truncation/oversize/append/checksum/magic/wrong kind) and
    revision-1 (old decoder id/key) stale-entry isolation;
  * stale/foreign valid-record swaps across source/entry/stage and legacy isolation;
  * wrong stage/name, unsafe decoded/caller names, i24/i128-width guard, dropped return operands, unsupported
    buffer size/alignment (8/8, 4/2, 4/8), unsupported fragment outputs (depth, uint type, multiple outputs,
    nonzero RT1/RT7), unsupported stage, malformed/truncated/oversize containers/decoder inputs; every guard
    refusal asserts no output and no cache namespace/record;
  * mixed scalar/buffer binding positions in both buffer-then-scalar and scalar-then-buffer orders;
  * concurrent writers (forked processes writing the same key atomically), unwritable/missing/file cache roots
    and unwritable namespace store failure without temp leftovers;
  * pure-C metadata consumers (`nvmtl_air_nir_cache_entry_name`, graphics bindings parser) on gateway output;
  * optional real CPU frontend compile of cold and warm gateway output through `libnullarc_air_nir.dylib`
    (built from an external Mesa tree with `tools/stage3_air_nir_poc/build_dylib.sh`) with ISA/layout parity.
- Frontend compile requires `MESA_DIR`/`MESA_BUILD` pointing at the external built Mesa release/debug trees
  (same requirement and no-Mesa exit-0 skip as Item 312); without them the runner still runs all gateway/cache/
  metadata/standalone checks and prints a clean frontend-compile SKIP. No fake frontend or Mesa substitute is
  used.
- Focused regression checks for Item 302/303/312 and the privacy/dependency/full offline CI runs are recorded
  below once executed; offline tests never authorize a hardware/runtime claim.

## 4. Measured results (this change, CPU-only)

- `nice -n 15 make -j2 test-item317-air-cache-gateway` (no Mesa): **PASS**; 895 checks passed, frontend
  compile skipped cleanly (`SKIP frontend`). `build-item317-air-cache-gateway` built the standalone dylib
  (57,120 bytes); `otool -L` showed only `@rpath/libnullarc_air_gateway.dylib` + `/usr/lib/libSystem.B.dylib`;
  `nm -gU` exported exactly the 9 gateway ABI symbols; `nm -u` showed 31 system imports with no forbidden
  loader/subprocess/LLVM/Vulkan/RADV/IOKit symbol; the separate C link consumer passed.
- `MESA_DIR=<mesa-min checkout> MESA_BUILD=<release build> nice -n 15 python3 -B
  tests/test_item317_air_cache_gateway.py`: **PASS**; 1157 checks passed; real CPU frontend compiled all
  supported cold/warm gateway outputs (scalar, scalar2, buffer, buffer+scalar, scalar+buffer, internal,
  fragment0) with identical ISA/layout parity, including independent assertions on compiled arg-slot
  offsets/bindings for both mixed scalar/buffer orders and RT0 registers (`spi_shader_col_format == 4`,
  `cb_shader_mask == 0xF`).
- `MESA_DIR=<mesa-min checkout> MESA_BUILD=<debug build> nice -n 15 python3 -B
  tests/test_item317_air_cache_gateway.py`: **PASS**; 1157 checks passed; same cold/warm parity and assertions
  under the debug Mesa build.
- Independent nonzero-RT probe with both real Mesa builds: a single `air.render_target` RT1..7 fragment is
  rejected by the existing GFX11 layout sanity gate with `PS SPI_SHADER_COL_FORMAT is zero`; therefore the
  gateway restricts fragment output to the demonstrated RT0 and tests RT1/RT7 as fail-closed cold refusals with
  no cache record.
- Focused Item 302 dependency audit suite: **PASS** (self-test, source audit 0 violations including clean
  gateway core files, contract test). Focused Item 303 suites: **PASS** (bitstream 106 checks, semantic
  177 checks, both audits clean with the narrow gateway consumer allowlist). Focused Item 312: **PASS**
  (331 checks with the release Mesa frontend; metadata-only run 139 checks).
- Privacy audit: **PASS** (`--diff origin/main` 13 files/0 violations; full tracked repo 2130 files/0
  violations, including all new gateway/test/doc files).

### 4.1 Merged-main integration verification (after merging origin/main fd490eb)

- **Combined consumer allowlist fix:** `tests/test_item316_air_real_decode.py` now permits only the exact
  repository-relative gateway files `src/nmplugin/nvmtl_air_gateway.c` and `src/nmplugin/nvmtl_air_gateway.h`
  to reference decoder interfaces, and only the explicit existing default decoder interface allowlist used by
  the gateway (`nvmtl_air_decode_semantic`, `nvmtl_air_decode_to_text`, default 2C types/constants/status
  values). Extended Item 316 opt-ins (`nvmtl_air_decode_semantic_ex`, `NVMTL_AIR_SEMANTIC_FLAG_*`, float/vector
  extended types/constants) and all other decoder symbols fail the audit from gateway files. Every other
  production file fails on direct decoder references, gateway references/activation tokens, and lookalike
  filenames. Negative regression fixtures cover unexpected decoder callers, lookalike gateway/decoder filenames,
  production gateway activation, gateway extended opt-in/type, and an unneeded decoder interface; a positive
  fixture covers the exact gateway paths with default interfaces only. No production/decoder behavior, gate or
  legacy cache is changed.
- **Real unmodified runners (integrated branch, ASan/UBSan):** Item 316 release and debug Mesa runs **PASS**
  667 checks each with byte-identical release/debug `EVIDENCE` lines (ISA digests/ABI/golden text/binding
  fixture); Item 317 release and debug Mesa runs **PASS** 1157 checks each with identical ISA/binding evidence
  and the standalone gateway dylib at 65,448 bytes (item316-expanded decoder in the same dylib), 9 gateway ABI
  exports, 31 system imports, and only `@rpath/libnullarc_air_gateway.dylib` + `/usr/lib/libSystem.B.dylib`.
- **Focused audits/privacy:** Item 302 dependency audit **PASS**; Item 303 bitstream/semantic suites and both
  audits **PASS**; dependency source audit **PASS** 0 violations; privacy `--diff fd490eb` **PASS** 14 files/0
  violations and full tracked repo **PASS** 2134 files/0 violations.
- **Fresh full unfiltered offline CI JSON (`--jobs 2`, no Mesa):** **PASS** — 99/99 suites passed, 0 failed,
  0 timed out, 0 skipped, duration 776.313 s; `item316-air-real-decode` **PASS** in 9.224 s and
  `item317-air-cache-gateway` **PASS** in 11.644 s, both confirmed present and executed. Evidence:
  `build/item317-pr274-evidence/full-offline-ci.json` (a prior run failed only on an Item 316 doc-token audit
  because the combined-allowlist doc edit briefly removed the required `unwired` token; restored and rerun to
  PASS 99/99).
- **Evidence paths:** local evidence logs are under `build/item317-pr274-evidence/` (ignored build output) in
  the PR worktree: `item316-{release,debug}.log`, `item317-{release,debug}.log`, `audit-item302.log`,
  `audit-item303.log`, `dependency-audit-source.json`, `privacy-diff-main.log`, `privacy-full.log`, and
  `full-offline-ci.json` (plus the earlier failed-run JSON retained as `full-offline-ci-failed-doc-token.json`).

## 5. Skips and remaining gaps

- No production wiring/activation: no driver file calls the gateway, the standalone gate stays default-OFF and
  unwired, and the legacy LLVM/air-opt cold path and `a1` AIR text cache are unchanged.
- The gateway supports only the narrow guarded lossless subset above; real Apple AIR bitcode bodies, other
  stages/metadata/types, non-void returns, aggregate/float/vector types, multiple blocks/functions and control
  flow remain unsupported and fail closed. No genuine AIR fixtures or hardware/GPU/runtime claims are made.
- Frontend compile was measured only when an external Mesa tree is provided; the repository contains no Mesa
  headers/libraries and the runner performs a clean SKIP without `MESA_DIR`/`MESA_BUILD`.
- Nonzero fragment render targets (RT1..7), multiple outputs and buffer sizes/alignments other than the
  demonstrated `uint` 4/4 remain unsupported because real release/debug Mesa probing rejected them or they lack
  independent proof; they fail closed rather than being silently accepted.
- The cache is a trusted local boundary, not an authenticated anti-tamper store: a writer with access to the
  cache root can forge a fully matching record. Checksum/text/structural/identity validation detects accidental
  corruption and stale/foreign records while preserving the decoder bypass for valid warm records.
- Item 316 real f32/vector constant decode is now merged from `main` (`fd490eb`) and remains a separate
  extended decoder opt-in path (`nvmtl_air_decode_semantic_ex` with `FLOAT_VECTOR`); the gateway uses only the
  existing default 2C decoder interfaces and has no extended opt-in. Combined consumer allowlists remain
  narrow (`nvmtl_air_gateway.{c,h}` in Item 303 audits plus exact gateway paths/default interface allowlist in
  the Item 316 audit with negative fixtures), and Makefile/CI additions remain self-contained.
