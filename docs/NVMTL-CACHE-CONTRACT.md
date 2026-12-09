# NVMTL shader cache contract

Status: implemented on `AgnoyZ/item32-cache-integrity`, extended with per-app
compile profiles on `AgnoyZ/item34-app-profiles` (both offline-validated; no
hardware run). This document is the contract the driver's caches are held to.
It covers every cache the plugin owns under the NVIDIA/Metal-over-Vulkan path,
plus the Mesa shader disk cache the driver points NVK/RADV at. See
`docs/NVMTL-APP-PROFILES.md` for the profile format and evidence.

## Why

The caches were treated as trusted local files: a hit was any file that was
large enough and began with the right magic. A truncated entry, a torn write on
a file system without atomic replace, a damaged inode, or an entry left by a
different compiler build could be handed to the translator or the Vulkan
driver as if it were whole. The AIR text cache also keyed only on the AIR bytes,
so a reader/unroll change reused text the previous build produced.

## Record format

New entries are a fixed header plus payload (`src/nmplugin/nvmtl_cache_rec.h`):

| offset | size | field |
|-------:|-----:|-------|
| 0 | 4 | magic `NVC1` |
| 4 | 2 | record format version (little endian) |
| 6 | 2 | payload kind |
| 8 | 8 | payload length (little endian) |
| 16 | 32 | SHA-256 of the payload |
| 48 | n | payload |

Decoder rules, in order:

1. fewer than 48 bytes → `TRUNCATED`;
2. wrong magic → `MAGIC`;
3. format version mismatch → `VERSION` (cross-version entry);
4. kind mismatch → `KIND`;
5. claimed length over the caller's per-entry bound → `OVERSIZE`;
6. claimed length ≠ the bytes after the header → `LENGTH`;
7. SHA-256 mismatch → `CHECKSUM`.

The payload pointer is never returned before every rule passes, so a caller
cannot consume a partial blob. The length check makes a truncated or over-long
file a miss; the digest makes silent corruption a miss.

## Caches

`[.<profile>]` is present only for a process that matched an app profile.
Without it every name is exactly the Item #32 name; see "Per-app compile
profiles" below.

| cache | file | key | payload | bound |
|---|---|---|---|---|
| AIR → LLVM IR text | `<airsha>.<u0\|u2>.<contract>[.<profile>].cll` | SHA-256(AIR) | LLVM IR text | 256 MiB |
| AIR → SPIR-V | `<sha>.<stage>.<xlateTag>[.<profile>].c3.spv` | SHA-256(AIR/tail) | SPIR-V | 256 MiB |
| function-constant specialization | `<sha>.fc1.<xlateTag>[.<profile>].c3.spv` | SHA-256(AIR+config) | SPIR-V | 256 MiB |
| linked program | `<sha>.lk1.<xlateTag>[.<profile>].c3.spv` | SHA-256(link key) | SPIR-V | 256 MiB |
| variant | `<sha>.variant1.<xlateTag>[.<profile>].c3.spv` | SHA-256(AIR+config) | SPIR-V | 256 MiB |
| reflection | `<sha>.refl1.<xlateTag>[.<profile>].c3.spv` | SHA-256(AIR+config) | reflection JSON | 64 MiB |
| metallib index | `idx2-<hex>.plist` | SHA-256(library) | binary plist | 64 MiB |
| library key memo | `lk1-<hex>.bin` | path hash | fixed 128-byte record | exact |

The index and the library-key memo are derived from the library bytes/path and
do not compile, so they are deliberately not profile-scoped.

All reads go through `nvmtl_cache_read_file` (regular file only, `fstat` size
bound before allocation, rejects a file that grows while it is read) and
`nvmtl_cache_load_record` (record decode, or legacy structural validation).

## Atomic writes

Every write uses `nvmtl_cache_write_atomic`: a same-directory
`<path>.tmp-<pid>-<seq>` created `O_EXCL`, fully written, `fsync` best effort,
closed, then `rename(2)` over the final path. A reader therefore sees either the
old complete file or the new complete file, never a mixture. Concurrent writers
to one path each use a distinct temp name; the last rename wins and the loser's
temp file is unlinked. `fsync` is best effort because some sandboxes deny it;
the rename is what makes replacement atomic for readers.

## Versioning and migration

- **Record format**: `NVMTL_CACHE_FORMAT_VERSION` in the header. A mismatch is
  a miss, not a mis-parse. Bump it only for a layout change.
- **Contract version**: `NVMTL_CACHE_CONTRACT_VERSION`
  (`src/nmplugin/nvmtl_cache_version.h`) is in the AIR text file name and in
  the Mesa cache namespace. Bump it when the AIR reader, unroll pipeline,
  translation contract, or cache semantics change.
- **SPIR-V family**: the translator's `gXlateTag` (SHA-256 of the translator
  dylib, plus the unroll marker) is already in every file name, so a translator
  change already invalidates those entries. Legacy raw `.c3.spv` files are still
  read after structural validation, so an in-place upgrade keeps them.
- **AIR text**: the name now carries the contract version, so text produced by
  an older reader/unroll pipeline is unreachable and is not read. Old
  `<sha>.ll` / `<sha>.u2.ll` entries are left to the size trimmer; the cost is
  one re-read of those AIR modules after the upgrade. This is the deliberate
  migration: correctness over reuse.
- **Metallib index**: record `v` is now 2 and carries `tag`. A v1 record is
  rebuilt (it is a derived index, not user state).
- **Library key memo**: unchanged (path + stat + edge digests, exact size).
- **App profile**: `NVMTL_APP_PROFILE_SCHEMA` is part of the profile component
  in every name. Bumping it makes all older profile entries unreachable and
  the SPIR-V stale sweep drops them. The default profile's component is empty,
  so its names and the record format are unchanged from Item #32.

## Per-app compile profiles

A profile selects the one compile-affecting switch the audit found
(`NVMTL_NO_AIR_UNROLL`, `unroll=off`) for one executable, matched on the same
`getprogname()` identity the rest of the plugin uses. A matched profile adds
`p1-<16 hex of SHA-256(schema|name|unroll=...)>` to the six shader cache names
above; the empty default tag leaves them byte-for-byte as Item #32 wrote them.
Two profiles that compile differently therefore cannot share an entry, a
profile's option change invalidates its own old entries, and the stale sweep
removes names from an older schema while keeping other current-schema profiles
that another running app may own. The Mesa disk cache namespace gains the same
component only for a matched profile. Details: `docs/NVMTL-APP-PROFILES.md`.

## Mesa shader disk cache

The driver does not own Mesa's entry format; `util_disk_cache` does. The driver
only chooses a writable directory (`MESA_SHADER_CACHE_DIR`) and now also sets
`MESA_SHADER_CACHE_VERSION` (unless the user set it) to
`nvmtl-<contract>-<driver image UUID prefix>`. A rebuilt plugin therefore gets a
new namespace, and a bundled NAK/RADV change is invalidated by Mesa's own
versioning and pipeline keys.

## Legacy structural validators (compatibility path)

- **SPIR-V** (used by the SPIR-V, function-constant, linked and variant caches):
  header magic, version in `[1.0, 2.0)`, non-zero id bound, then a walk of the
  instruction stream whose word counts must land exactly on the last byte with
  at least one instruction. A SPIR-V module has no total-length word, so this
  walk is the only way to prove a legacy blob is whole.
- **AIR text** (available in the helper, not consulted by the AIR cache): the
  cache deliberately does not read untagged `.ll` entries, because that would
  defeat the contract-version invalidation. The validator exists for callers
  that do accept legacy text: non-empty printable text containing an LLVM IR
  marker (`target triple`, `define `, or `; ModuleID`) and no spliced NUL. It
  cannot prove the tail of a text file is present; new entries are checksummed
  records instead.

## Not done here

- No targeted warmup. Cold/hot first-frame measurements have not been taken,
  so there is no evidence yet about which variants need warming; adding warmup
  without that evidence is deferred.
- Runtime cost of a cache hit is unmeasured: a hit now pays a SHA-256 over the
  payload, and the SPIR-V family also walks the instruction stream. Both are
  linear in the shader size and expected to be small, but no hardware timing
  exists yet. Likewise, the first launch after the contract-version change
  re-reads AIR modules that older builds had cached as text.
- The AIR text cache has no total-size trimmer; only the SPIR-V cache is
  size-trimmed. Observed while auditing; not changed by this work.
- The per-entry bounds are generous (256 MiB). They stop unbounded allocation;
  they are not a statement that such a shader exists.
- App profiles have not been exercised in a real app: the first-launch
  recompile after assigning a profile, and the cache hit/miss timing with a
  profile active, are unmeasured (offline validation only).
- Old same-schema profile entries (the profile's options changed but the schema
  did not) are unreachable but are not swept by name; the SPIR-V size trimmer
  reclaims them like any other unreachable entry.

## Offline gates

- `tests/test_nmplugin_cache_integrity.c` (ASan/UBSan): round-trip for every
  kind, truncation at every boundary, payload/magic/version/kind/length
  corruption, oversize refusal, SPIR-V and AIR validators, bounded reads,
  atomic replace, six concurrent writers racing a reader, cross-version
  rejection.
- `tests/test_nmplugin_cache_wiring.py`: proves the driver's call sites use the
  bounded/checksummed/versioned helpers and that no unbounded cache read
  remains.
- `tests/test_nmplugin_app_profile.c` (ASan/UBSan): profile identity and
  matching, target-vs-control process scoping, compile-affecting option
  coverage in cache names, Item #32 default names, stale-profile invalidation
  and strict bounded parsing.
- `tests/test_nmplugin_app_profile_wiring.py`: proves the profile is read from
  a bounded root-owned file, applied before the translator tag, and passed to
  the SPIR-V, AIR and Mesa key sites.
- Full plugin bundle build (`src/nmplugin/build.sh` equivalent) still succeeds
  with the same warning count as the baseline.
