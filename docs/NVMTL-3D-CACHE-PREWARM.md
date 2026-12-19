# NVMTL 3D Pipeline & SPIR-V Persistent Disk Cache Prewarm Design

**Status: Standalone C11 module + ASan/UBSan test suite complete (100% offline).**
Date: 2026-12-18. Branch: `AgnoyZ/nvmtl-spv-cache-prewarm` (Item 149).

Implements the standalone cross-version persistent 3D pipeline / SPIR-V disk cache index, integrity verifier, bounded LRU evictor, and asynchronous background prewarm queue designed in `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` §6, with zero modifications to live driver wiring (`NVMTLLibraryLoad.m`, `nvmtl_vk.c`, `Makefile`, or kernel components).

---

## 1. Motivation & Problem Statement

In `NVMTLDriver.bundle`, cold-start 3D stutter in CrossOver/DXMT, Blender, and WebGPU/Chrome comes from four gaps audited in `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` §6.1:

1. **Unnecessary Full Invalidations on Rebuild:** Coupling `gXlateTag` and `MESA_SHADER_CACHE_VERSION` directly to binary Mach-O hashes/UUIDs causes `nvmtl_spvcache_drop_stale()` and Mesa's disk cache to discard valid shaders on unrelated ObjC/PM4 driver rebuilds.
2. **Backend & Mode Collision Risk:** Native Compute Set-0 shaders (`-nb`, PR #85), RADV `bindless-all` 3D VS/PS/CS shaders, and Stage 3 AIR→NIR→ACO shaders share the same `spvcache/` root and require explicit namespace isolation alongside the RDNA 3 Wave32/Wave64 interlock.
3. **Unbounded or Abruptly Halted Disk Growth:** A flat 32 MiB `VkPipelineCache` cap drops new pipelines completely once exceeded, and directory-walk trimming lacks per-app hit-frequency metadata to keep hot 3D pipelines warm.
4. **No Startup Prewarm Path:** Shaders and pipelines compile lazily on the first draw call, creating multi-hundred-millisecond frame-time spikes at app launch.

`src/nmplugin/nvmtl_spv_prewarm.{h,c}` solves all four in a pure C11, zero-external-dependency module ready for opt-in hookup.

---

## 2. Namespace & Cache-Key Contract

Every cached entry is keyed by a validated canonical tuple (`nvmtl_spv_prewarm_key_t`):

| Field | Type / Values | Purpose |
| --- | --- | --- |
| `driver_abi_version` | `uint32_t` (`> 0`) | Semantic translator / driver cache ABI version (decoupled from benign rebuilds) |
| `wave_size` | `32` or `64` | Preserves the RDNA 3 Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`); Wave32 and Wave64 binaries can never collide |
| `contract_version` | C string (default `"a1"`) | Matches `NVMTL_CACHE_CONTRACT_VERSION` in `nvmtl_cache_version.h` |
| `mesa_radv_fingerprint` | C string (non-empty) | RADV `pipelineCacheUUID` / Mesa build fingerprint |
| `backend` | `"radv"` / `"native-nb"` / `"air-nir"` | Isolates RADV bindless-all, PR #85 `-nb` Set-0 Native Compute (`nvmtl_spv_prewarm_xlate_suffix()` → `"-nb"`), and Stage 3 AIR-NIR |
| `stage` | `"vs"` / `"ps"` / `"cs"` | Vertex, Fragment, and Compute shader stage isolation |
| `profile_tag` | C string (optional) | Matches `nvmtl_app_profile_cache_tag()` (`p1-<hex>`) |
| `app_bundle_id` | C string (optional) | App partitioning for per-app hot-set prewarm ranking (metadata; does not split identical shared shaders unless desired) |
| `air_sha256` | `uint8_t[32]` | Content digest of the source AIR module / pipeline recipe |

The canonical 256-bit `key_id` is computed with length-prefixed domain separation (`"nvmtl-spv-prewarm-key-v1"`) using a self-contained FIPS 180-4 SHA-256 implementation so concatenation collisions are impossible.

Safe payload leaf names have the deterministic format:

```text
p1.<backend>.<stage>.w<wave_size>.<64-char-hex-key-id>.nvpp
```

Examples:
- `p1.radv.ps.w32.<hex>.nvpp` — RADV bindless-all 3D fragment shader (Wave32)
- `p1.native-nb.cs.w32.<hex>.nvpp` — Native Compute Set-0 (`-nb`) compute shader (Wave32)
- `p1.air-nir.vs.w32.<hex>.nvpp` — Stage 3 AIR→NIR→ACO NGG-VS binary + GFX11 metadata

---

## 3. On-Disk Binary Formats & Atomic Integrity

All multi-byte integers are serialized explicitly in little-endian byte order. Both the manifest and payload files are written via `open(O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC)` + `write()` + `fsync()` + `rename(2)` into the same directory, guaranteeing readers see either the previous complete file or the new complete file — never a torn write on crash.

### 3.1 Binary Index Manifest (`nvmtl_prewarm_index.bin`)

**Header (`NVMTL_PREWARM_INDEX_HEADER_BYTES = 96` bytes):**

| Offset | Size | Field | Description |
| ---: | ---: | --- | --- |
| 0 | 4 | `magic` | ASCII `"NVPI"` |
| 4 | 2 | `format_version` | `1` (`NVMTL_PREWARM_FORMAT_VERSION`) |
| 6 | 2 | `header_bytes` | `96` |
| 8 | 4 | `record_bytes` | `480` |
| 12 | 4 | `entry_count` | Number of records (`<= 65536`) |
| 16 | 8 | `total_payload_bytes` | Sum of tracked payload sizes |
| 24 | 8 | `generation` | Monotonic save generation |
| 32 | 4 | `entries_crc32c` | Castagnoli CRC32C over all records |
| 36 | 4 | `header_crc32c` | CRC32C over header bytes `[0..36) \|\| [40..96)` |
| 40 | 8 | `entries_fnv1a64` | FNV-1a 64-bit hash over all records |
| 48 | 32 | `entries_sha256` | SHA-256 digest over all records |
| 80 | 16 | `reserved` | Zero-filled |

**Per-Entry Record (`NVMTL_PREWARM_INDEX_RECORD_BYTES = 480` bytes):**

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 32 | `key_id[32]` (re-derived and checked on load) |
| 32 | 4 | `driver_abi_version` |
| 36 | 4 | `wave_size` (`32` or `64`) |
| 40 | 2 | `backend` enum |
| 42 | 2 | `stage` enum |
| 44 | 4 | `entry_flags` (`HAS_SHA256`, `PREWARMED`) |
| 48 | 16 | `contract_version` (NUL-padded) |
| 64 | 64 | `mesa_radv_fingerprint` (NUL-padded) |
| 128 | 48 | `profile_tag` (NUL-padded) |
| 176 | 96 | `app_bundle_id` (NUL-padded) |
| 272 | 32 | `air_sha256[32]` |
| 304 | 96 | `leaf_name` (NUL-padded; validated safe leaf on load) |
| 400 | 8 | `payload_bytes` |
| 408 | 8 | `created_ns` |
| 416 | 8 | `last_access_ns` (used for LRU eviction & recency scoring) |
| 424 | 8 | `hit_count` (used for hot-set prewarm ranking) |
| 432 | 4 | `payload_crc32c` |
| 436 | 4 | `reserved` (0) |
| 440 | 8 | `payload_fnv1a64` |
| 448 | 32 | `payload_sha256[32]` |

### 3.2 Payload Envelope (`*.nvpp`)

**Header (`NVMTL_PREWARM_PAYLOAD_HEADER_BYTES = 64` bytes) + `N` payload bytes:**

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 4 | `magic` (`"NVPP"`) |
| 4 | 2 | `format_version` (`1`) |
| 6 | 2 | `flags` (bit 0 = `HAS_SHA256`) |
| 8 | 8 | `payload_bytes` (`<= max_payload_bytes`, default 64 MiB) |
| 16 | 4 | `payload_crc32c` |
| 20 | 4 | `header_crc32c` (CRC32C over `[0..20) \|\| [24..64)`) |
| 24 | 8 | `payload_fnv1a64` |
| 32 | 32 | `payload_sha256[32]` |
| 64 | `N` | Raw SPIR-V, `VkPipelineCache` shard, or Stage 3 AIR-NIR binary |

### 3.3 Fail-Closed Recovery & Path-Traversal Defense

- **Corruption / Tampering / Unknown Version:** Any header CRC mismatch, bad magic, unknown version, length mismatch, truncation, concurrent growth past `fstat`, or payload CRC32C/FNV-1a/SHA-256 mismatch is rejected fail-closed. With `NVMTL_PREWARM_CFG_QUARANTINE_BAD`, the offending file is atomically moved to `<cache_dir>/.quarantine/` (or unlinked if quarantine fails), telemetry counters (`corrupt_rejections`, `index_corrupt_recoveries`) increment, and callers receive a clean cache miss/error without crashing.
- **Strict Path Safety:** `nvmtl_spv_prewarm_is_safe_leaf()` rejects `/`, `\`, `..`, leading `.` or `-`, and control characters. `nvmtl_spv_prewarm_resolve_safe_path()` resolves the cache root with `realpath()`, verifies `lstat()` rejects symlinks (`S_ISLNK`) and non-regular files, and file reads use `O_NOFOLLOW | O_CLOEXEC`.

---

## 4. Bounded LRU Eviction & Per-App Hot-Set Prewarm

### 4.1 Bounded LRU Eviction

- `nvmtl_spv_prewarm_evict_lru(dir, max_bytes, &report)` (and `nvmtl_spv_prewarm_store_evict_lru()` for an open store) sorts entries by `(last_access_ns ASC, created_ns ASC)` and unlinks oldest verified in-root entries until `total_bytes <= max_bytes` (default `512 MiB`).
- When `NVMTL_PREWARM_CFG_AUTO_EVICT` is enabled, `nvmtl_spv_prewarm_store_put()` automatically enforces the cap before flushing the index.

### 4.2 Per-App Hot-Set Ranking & Async Queue

- `nvmtl_spv_prewarm_plan_hotset(store, &filter, out_items, max_items, &out_count)` filters entries by `app_bundle_id`, `driver_abi_version`, `mesa_radv_fingerprint`, `wave_size`, `backend`, and `stage_mask`, then ranks them by:

  `priority_score = hit_count * 1024 + recency_bonus(0..255) + graphics_stage_bonus(VS/PS: +16, CS: 0)`

- `nvmtl_spv_prewarm_queue_create()` spawns at most `2` conservative background worker threads (`pthread_t`) with a bounded ring buffer. `nvmtl_spv_prewarm_queue_enqueue_hotset()` feeds the top-N shaders for the launching app; each worker loads and integrity-verifies the payload and invokes the caller-supplied `nvmtl_spv_prewarm_callback_fn`.

---

## 5. Follow-Up Integration Hooks (Read-Only Plan)

Designed to wire into `src/nmplugin/` cleanly in a subsequent integration PR without touching live kernel/EFI state:

1. **`NVMTLLibraryLoad.m` (`spvcache` + `MTLLibrary` load):**
   - Open a process-scoped `nvmtl_spv_prewarm_store_t` under `nvmtl_spvcache_dir()` gated by `NVMTL_SPV_PREWARM=1` (keep `NVMTL_SPVCACHE_OFF=1` and `NVMTL_SPV_PREWARM=0` kill switches).
   - Map `nvmtl_compute_backend_disable_bindless_all()` to `NVMTL_PREWARM_BACKEND_NATIVE_NB` vs `NVMTL_PREWARM_BACKEND_RADV`, and populate `wave_size = 32` when the Wave32 interlock is active.
   - At device initialization, call `nvmtl_spv_prewarm_queue_enqueue_hotset()` filtered by `CFBundleIdentifier` / `getprogname()` to pre-populate in-memory `VkShaderModule` / SPIR-V cache entries on background threads (`<= 2` workers) before frame 0.
2. **`nvmtl_vk.c` (RADV Fossilize / `VkPipelineCache` sharding):**
   - Decouple `MESA_SHADER_CACHE_VERSION` from the `NVMTLDriver.bundle` Mach-O UUID by using `NVMTL_CACHE_CONTRACT_VERSION` + RADV `pipelineCacheUUID` (`mesa_radv_fingerprint`) + `wave_size` + `profile_tag`.
   - Record compiled 3D graphics pipeline recipes (`vs_spv_sha256`, `ps_spv_sha256`, render target / blend / depth-stencil state hash) as prewarm payloads; the prewarm callback creates `VkPipeline` objects into the per-app `VkPipelineCache` shard (populating both `VkPipelineCache` and RADV's `MESA_SHADER_CACHE_DIR`) using `VK_PIPELINE_CREATION_FEEDBACK_BIT` telemetry.
3. **Stage 3 AIR→NIR→ACO Cache (`NVMTL_PREWARM_BACKEND_AIR_NIR`):**
   - Store compiled GFX11 Wave32 ISA + `nullarc_air_nir_gfx_meta` directly under `backend = NVMTL_PREWARM_BACKEND_AIR_NIR`, bypassing SPIR-V and `VkPipelineCache` completely for native compositor passes.

---

## 6. Cold-Start Stutter Reduction Benchmark Plan (Offline + Future Authorized Hardware)

### 6.1 Offline CPU Verification (Executed in this PR)

```sh
# ASan + UBSan strict C11 build and test run
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer -Isrc/nmplugin \
  src/nmplugin/nvmtl_spv_prewarm.c tests/test_nvmtl_spv_prewarm.c \
  -lpthread -o /tmp/test_nvmtl_spv_prewarm
nice -n 15 /tmp/test_nvmtl_spv_prewarm

# Zero-leak verification on macOS
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -g -O2 -Isrc/nmplugin \
  src/nmplugin/nvmtl_spv_prewarm.c tests/test_nvmtl_spv_prewarm.c \
  -lpthread -o /tmp/test_nvmtl_spv_prewarm_opt
nice -n 15 leaks -atExit -- /tmp/test_nvmtl_spv_prewarm_opt
```

Offline test coverage (9 test groups, 271 checks, 0 failures, 0 leaks):
1. CRC32C (RFC 3720), FNV-1a 64-bit, and FIPS 180-4 SHA-256 test vectors.
2. Save/load round-trip and manifest persistence across reopen + remove/miss behavior.
3. Cross-version (`driver_abi_version`), Mesa fingerprint, Wave32 vs Wave64, stage (VS/PS/CS), and `-nb` vs `radv` vs `air-nir` namespace isolation.
4. Payload bit-flip, truncation, unknown version, corrupt manifest magic, unknown manifest version, and truncated manifest fail-closed recovery + quarantine.
5. Path-traversal (`../`, `\`, nested paths, hidden/flag names) and symlink-escape rejection.
6. Standalone and automatic bounded LRU eviction ordering (`nvmtl_spv_prewarm_evict_lru`).
7. Per-app hot-set top-N ranking (`nvmtl_spv_prewarm_plan_hotset`) and async multi-worker background prewarm queue execution + telemetry.
8. Concurrent multi-thread reader/writer stress with zero torn reads and zero leftover `.tmp` files.
9. Oversize payload bounds, invalid wave-size rejection, and independent cross-store atomic reload.

### 6.2 Future Authorized Hardware Stutter Benchmark Matrix (Not Run Offline)

Once wired into `NVMTLDriver.bundle` and explicitly authorized for hardware validation:

| Workload | Baseline (Cold Cache) | Target Metric (Warm Prewarmed Cache) | Telemetry Checked |
| --- | --- | --- | --- |
| **Blender EEVEE / Workbench Viewport** | First-frame shader compile hitch + p99 frame time | p95/p99 frame time on first 100 frames; time-to-first-interactive-frame | `hits`, `prewarmed_entries`, `VK_PIPELINE_CREATION_FEEDBACK_BIT` hit rate |
| **CrossOver / DXMT 3D Title** | Level-load shader stutter spikes across multi-process launches | Max single-frame hitch (ms); zero pipeline loss across `NVMTLDriver` rebuilds with unchanged `driver_abi_version` | `hits / (hits + misses)`, `evicted_bytes`, `corrupt_rejections == 0` |
| **Chrome / WebGPU 3D Demo** | WGSL → AIR → SPIR-V → ACO cold startup latency | Cold-launch shader compile time reduction (%) with `NVMTL_SPV_PREWARM=1` vs `0` | Background prewarm queue completion time (ms), zero main-thread stalls |

---

## 7. Phase 2 Driver Wiring (`NVMTLLibraryLoad.m`, Item 151)

Phase 2 wires `src/nmplugin/nvmtl_spv_prewarm.{h,c}` directly into `src/nmplugin/NVMTLLibraryLoad.m` with strict fail-closed opt-in gating and zero impact on default RADV or `-nb` Native Compute behavior.

### 7.1 Environment Controls & Defaults

| Variable | Default | Semantics |
| --- | --- | --- |
| `NVMTL_SPV_PREWARM` | `0` (OFF, fail-closed) | Opt-in gate (`1`/`true`/`yes`/`on`). When unset or `0`, no prewarm store is opened, no background pass runs, and legacy `spvcache` behavior is unchanged. |
| `NVMTL_SPVCACHE_OFF` | unset | Existing kill switch; also disables prewarm unconditionally when set. |
| `NVMTL_SPV_CACHE_MAX_MIB` | `512` (clamped `[16, 16384]`) | Bounded LRU byte cap enforced on store updates and startup prewarm passes (`nvmtl_spv_prewarm_parse_max_bytes()`). |
| `NVMTL_SPV_CACHE_DIR` / `NVMTL_SPVCACHE` | unset (defaults to `<aircache>/../spvcache`) | Optional writable directory override for the SPIR-V cache root (and its `prewarm/` subdirectory); falls back cleanly to default `spvcache` if unset or unwritable. |

### 7.2 Runtime Hook Points & Isolation Invariants

1. **Isolated Subdirectory:** The prewarm index (`nvmtl_prewarm_index.bin`) and payload envelopes (`*.nvpp`) live under `<spvcache>/prewarm/`, keeping legacy `.c3.spv`, `ag1`, and `vkpipe1` files untouched by prewarm eviction or legacy stale-tag sweeps.
2. **Backend & Wave32 Isolation:** `nvmtl_xlate_ready()` records the effective PR #85 `nvmtl_compute_backend_disable_bindless_all()` state into `gSpvPrewarmBindlessDisabled` alongside `gXlateTag`'s `-nb` suffix. `nvmtl_spv_prewarm_build_library_key()` maps `-nb` to `NVMTL_PREWARM_BACKEND_NATIVE_NB` and default bindless-all to `NVMTL_PREWARM_BACKEND_RADV`, with `wave_size` defaulting to `32` (`NVMTL_COMPUTE_WAVE_SIZE=64` → `64`).
3. **Async Store/Hit Recording & Bounded Exit Drain:** On `nvmtl_compile_library_entry()` cache hit or store (when `NVMTL_SPV_PREWARM=1`), `nvmtl_spv_prewarm_note_async()` dispatches `nvmtl_spv_prewarm_store_record_event()` to a single serial `QOS_CLASS_BACKGROUND` GCD queue so first-frame compilation is never blocked on index I/O. An `atexit(nvmtl_spv_prewarm_flush_on_exit)` barrier drains pending queue blocks with a bounded 250 ms timeout so short-lived CLI/probe processes finish their atomic `rename(2)` of `nvmtl_prewarm_index.bin` before exit, while `fsync(2)` is opt-in (`NVMTL_PREWARM_CFG_FSYNC`) rather than blocking APFS flush on every update. On store open, `nvmtl_spv_prewarm_cleanup_stale_temps()` safely removes any orphaned `*.tmp.<dead-pid>.<seq>` files left behind by crashed processes.
4. **Non-Blocking Startup Prewarm + Bounded LRU Pass:** Once the translator tag is known (`nvmtl_xlate_ready()` / first `nvmtl_spvcache_path_digest()`), `nvmtl_spv_prewarm_schedule_startup_pass()` runs a single `dispatch_once` `QOS_CLASS_BACKGROUND` pass (`nvmtl_spv_prewarm_run_hotset_pass()`) filtered by the current app bundle ID (`CFBundleIdentifier` fallback `getprogname()`), backend, wave size, and driver ABI version. It warms the OS page cache, verifies CRC32C/FNV-1a/SHA-256 integrity (quarantining corrupt files fail-closed), and enforces the `NVMTL_SPV_CACHE_MAX_MIB` LRU cap.
5. **Single-TU Build Compatibility:** `NVMTLLibraryLoad.m` embeds `nvmtl_spv_prewarm.c` under `#ifndef NVMTL_SPV_PREWARM_EXTERNAL`, keeping `src/nmplugin/build.sh` linking cleanly with zero undefined symbols and zero build-script conflict while still supporting standalone compilation of `nvmtl_spv_prewarm.c` in unit/integration tests.

### 7.3 Phase 2 Offline Verification Commands

```sh
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer -Isrc/nmplugin \
  src/nmplugin/nvmtl_spv_prewarm.c tests/test_nvmtl_spv_prewarm.c \
  -lpthread -o /tmp/test_nvmtl_spv_prewarm && nice -n 15 /tmp/test_nvmtl_spv_prewarm

nice -n 15 clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer -Isrc/nmplugin \
  src/nmplugin/nvmtl_spv_prewarm.c tests/test_nvmtl_spv_prewarm_wiring.c \
  -lpthread -o /tmp/test_nvmtl_spv_prewarm_wiring && nice -n 15 /tmp/test_nvmtl_spv_prewarm_wiring

nice -n 15 make test-native-compute-backend check-nmplugin-compile
nice -n 15 sh -c 'DRIVER_OUT=/tmp/NVMTLDriver.check OUT=/tmp/nvmtl_build_check src/nmplugin/build.sh && rm -rf /tmp/NVMTLDriver.check /tmp/nvmtl_build_check'
```
