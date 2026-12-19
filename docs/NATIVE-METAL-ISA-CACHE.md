# Native Metal GFX11 ISA Disk Persistence Cache & Atomic Prewarm Engine (Item 183 / P7-1)

Status: **offline pure-C11 foundation, unit-tested under ASan + UBSan.**
This module is standalone and is intentionally **not wired into the live
runtime paths yet** (`NVMTLObjects.m`, `nvmtl_vk.c`, native compute/render
callers) to keep parallel Item 175 / 178 / 179 / 184 / 185 work conflict-free.
No live GPU work, kext, bundle, AuxKC, EFI, NVRAM or system file is touched by
this code or its tests.

## 1. Objective

Native Metal compiles `AIR -> NIR -> ACO -> GFX11 ISA` without RADV's pipeline
cache. Without a persistent ISA store, every cold process start pays the full
LLVM/NIR/ACO compile cost for the same Metal pipelines, producing visible
startup and shader-switch jank.

This module provides the persistence layer:

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_isa_cache.h` | Public C11 API, format limits, metadata/key/telemetry types |
| `src/nmplugin/nvmtl_native_isa_cache.c` | Self-contained SHA-256, CRC-32, atomic persistence, LRU quota, prewarm index |
| `tests/test_native_isa_cache.c` | Synthetic MIT-style ASan + UBSan offline test suite (452 checks) |
| `Makefile` | `test-native-isa-cache` target + wiring into `TESTS` |
| `src/nmplugin/build.sh` | Compiles/links `nvmtl_native_isa_cache.o` beside the plugin bundle |

Zero external library dependencies: SHA-256 (FIPS 180-4) and IEEE CRC-32 are
implemented in-file; sync uses POSIX `open`/`write`/`fsync`/`rename`/`unlink`
and `pthread_mutex_t`.

## 2. Deterministic Cache Key

`nvmtl_isa_cache_key_t` is a 256-bit SHA-256 digest over a fixed 160-byte
little-endian preimage:

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 12 | Domain tag `"NMIS-KEY-V1\0"` |
| 12 | 4 | `air_nir_abi_version` (`1` = compute ABI v1, `2` = graphics ABI v2) |
| 16 | 4 | `stage` (`1` = CS, `2` = VS, `3` = PS) |
| 20 | 4 | `gfx_ip` (`0x00110001` = GFX1103 / RDNA 3 IGP) |
| 24 | 4 | `wave_size` (`32` or `64`) |
| 28 | 4 | `flags` (caller-defined specialization/opt bits) |
| 32 | 32 | `input_ir_sha256` (SHA-256 of the input AIR bitcode/text) |
| 64 | 32 | `SHA-256(entry_name)` (bounded NUL-terminated entry point name) |
| 96 | 32 | `spec_constants_sha256` (Metal Function Constants specialization digest) |
| 128 | 32 | `compiler_build_fingerprint` (compiler/dylib build identity digest) |

```
nvmtl_isa_cache_key_t = SHA-256(preimage[0..159])
```

`nvmtl_isa_cache_compute_key()` is pure and deterministic; changing any field
(ABI version, stage, GFX IP, wave size, flags, IR digest, entry name, spec
constants, or compiler fingerprint) produces a distinct key. A known FIPS
vector for the baseline synthetic compute metadata is asserted in
`tests/test_native_isa_cache.c`:

```
001b2ca0c5af672f9a9cfa877c81b787e44f7be6dcb87a311aec16f51fcbae72
```

The on-disk filename is the 64 lowercase hex characters plus `.nmisa`:
`<cache_dir>/<hex_key>.nmisa`.

## 3. On-Disk `NMIS` Entry Format (v1)

Every entry is a fixed 320-byte little-endian header followed by the GFX11 ISA
code and the resource binding metadata table:

```
off  size  field
  0     4  magic "NMIS"
  4     4  format_version = 1
  8     4  header_size = 320
 12     4  flags
 16    32  key_sha256 (full cache key digest)
 48     4  air_nir_abi_version
 52     4  stage
 56     4  gfx_ip
 60     4  wave_size
 64     4  rsrc1
 68     4  rsrc2
 72     4  rsrc3
 76     4  rsrc4
 80     4  lds_bytes
 84     4  scratch_bytes
 88     4  spi_ps_input_ena
 92     4  spi_ps_input_addr
 96     4  num_sgprs
100     4  num_vgprs
104     4  code_size
108     4  resource_table_size
112    32  input_ir_sha256
144    32  spec_constants_sha256
176    32  compiler_build_fingerprint
208    32  entry_name_sha256
240    64  entry_name (NUL-padded)
304     4  header_crc32 (IEEE CRC-32 over bytes 0..319 with this field zeroed)
308     4  payload_crc32 (IEEE CRC-32 over code || resource_table)
312     8  reserved (zero)
320   ...  code_size bytes of GFX11 ISA + resource_table_size bytes
```

Bounds enforced before allocation/acceptance:

* `code_size` must be non-zero, a multiple of 4, and `<= 16 MiB`
  (`NVMTL_ISA_MAX_CODE_BYTES`).
* `resource_table_size <= 4 MiB` (`NVMTL_ISA_MAX_RESOURCE_TABLE_BYTES`);
  zero-byte resource tables are valid (`NULL` resource pointer).
* `lds_bytes <= 65536` (64 KiB LDS limit), `scratch_bytes <= 16 MiB`,
  `num_sgprs <= 128`, `num_vgprs <= 256`.
* File size must equal exactly `320 + code_size + resource_table_size`; both
  truncated and over-long/trailing-garbage files are rejected.

### 3.1 Strict Read Validation & Auto-Quarantine

`nvmtl_isa_cache_load()` is fail-closed. It rejects and automatically unlinks
(quarantines) any entry that fails any of these checks:

| Rejection | Status | Telemetry |
| --- | --- | --- |
| Missing file | `NVMTL_ISA_ERR_MISS` | `lookups`, `misses` |
| Symlink (`O_NOFOLLOW` -> `ELOOP`) | `NVMTL_ISA_ERR_SYMLINK` | `corrupt_rejects` (symlink left untouched) |
| Unsafe inode (non-regular, `st_nlink != 1`, wrong owner) | `NVMTL_ISA_ERR_CORRUPT` | `corrupt_rejects` |
| Truncated file, bad magic, bad `header_size`, bad reserved bytes | `NVMTL_ISA_ERR_CORRUPT` | `corrupt_rejects` |
| Header or payload CRC-32 mismatch | `NVMTL_ISA_ERR_CORRUPT` | `corrupt_rejects` |
| Bad `format_version` (with valid header CRC) | `NVMTL_ISA_ERR_VERSION` | `version_mismatches` + `corrupt_rejects` |
| ABI version, GFX IP or compiler fingerprint mismatch | `NVMTL_ISA_ERR_VERSION` | `version_mismatches` + `corrupt_rejects` |
| Key preimage / header key / filename key mismatch | `NVMTL_ISA_ERR_CORRUPT` | `corrupt_rejects` |
| Absurd ISA size (`> 16 MiB`) or file `> 20 MiB` cap | `NVMTL_ISA_ERR_OVERSIZE` | `corrupt_rejects` |
| Invalid GFX11 invariant (Wave64 while Wave32 pinned, zero `SPI_PS_INPUT_ENA` for PS, ABI/stage mismatch, register/LDS/scratch bounds, unaligned code) | `NVMTL_ISA_ERR_INVARIANT` | `corrupt_rejects` |

Quarantine only unlinks the path when `lstat` confirms it is still the same
regular file (`st_dev`/`st_ino` match the opened descriptor) and owned by the
caller, so a concurrent good replacement is never removed and symlinks are
never followed. On rejection the entry is also removed from the in-memory LRU
table and prewarm index.

## 4. Atomic Crash-Safe Persistence & Symlink Safety

All writes (entries and the prewarm index) use the same atomic sequence:

1. Write to a unique sibling temp file
   `<cache_dir>/.tmp.<pid>.<seq>.nmisa` opened with
   `O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC` and mode `0600`
   (retried with a new sequence number on `EEXIST`).
2. Validate the opened descriptor through `nvmtl_fd_is_safe_regular()`
   (`nvmtl_file_safety.h`: regular file, `st_nlink == 1`, owner check).
3. Write header + code + resource table (or index bytes), update mtime to the
   monotonic LRU touch timestamp via `futimens`, and optionally `fsync` the
   file when `cfg.fsync_writes != 0`.
4. `close()`, then atomically `rename(2)` over the final path. When
   `fsync_writes` is enabled, the cache directory is also `fsync`ed best-effort.
5. Any error before or during `rename` unlinks the temp file, guaranteeing
   **zero `.tmp` leftovers**.

Safe-open rules reused from `nvmtl_file_safety.h`:

* Entry and index reads use `O_RDONLY | O_CLOEXEC | O_NOFOLLOW`; a symlink at
  the target path fails with `ELOOP` and `NVMTL_ISA_ERR_SYMLINK` without ever
  reading the target.
* `fstat` + `nvmtl_fd_is_safe_regular()` reject non-regular files, hardlinks
  (`st_nlink != 1`), and files not owned by the caller (or root).
* The cache directory itself is validated with `lstat` (`S_ISDIR`, symlink
  rejected with `NVMTL_ISA_ERR_SYMLINK`).
* `rename(2)` replaces a symlink at the final entry path atomically without
  following or modifying its target.

### 4.1 Stale `.tmp` Cleanup on Open

`nvmtl_isa_cache_open()` scans the cache directory for leftover files named
`.tmp.*.nmisa` from crashed writers. Regular files owned by the caller are
unlinked and counted in `tmp_cleaned`; symlinks are skipped (never followed or
deleted). The cleanup covers both entry temps and prewarm-index temps because
they share the temp naming scheme.

## 5. Bounded Disk Quota & LRU Eviction

`nvmtl_isa_cache_config_t` defaults (`nvmtl_isa_cache_config_init()`):

| Field | Default | Meaning |
| --- | --- | --- |
| `max_bytes` | `128 MiB` | Total on-disk bytes across `.nmisa` entries (including 320-byte headers) |
| `max_entries` | `4096` | Maximum cached entry files |
| `require_wave32` | `1` | Reject Wave64 entries (GFX1103 / RDNA 3 Wave32 interlock) |
| `fsync_writes` | `1` | `fsync` temp files + directory after rename (tests may disable for speed) |
| `prewarm_max_keys` | `64` | Top-N recent keys tracked in the prewarm index (max `256`) |

On open, existing `.nmisa` entries are scanned (regular files with valid
64-lowercase-hex names only), ordered by `st_mtime` (nanosecond) and given
strictly increasing monotonic touch timestamps. Store and load hits advance
the touch timestamp and persist it with `futimens`, so LRU order survives
process restarts.

Quota enforcement runs on open and after every successful store:

* Before writing, an entry larger than `max_bytes` is refused with
  `NVMTL_ISA_ERR_QUOTA` (no temp file, no partial file).
* While `total_bytes > max_bytes` or `entry_count > max_entries`, the entry
  with the smallest touch timestamp (never the entry just stored while any
  other candidate exists) is safely unlinked and removed from both LRU and
  prewarm lists; each removal increments `evictions`.

## 6. Atomic Prewarm Index (`nmisa_prewarm_index.bin`)

To let a cold process start re-warm recent Native GFX11 ISA binaries without
invoking LLVM/NIR/ACO, the cache maintains a bounded top-N index of recently
used keys in `<cache_dir>/nmisa_prewarm_index.bin`:

```
Header (32 bytes):
 off  size  field
   0     4  magic "NMIX"
   4     4  format_version = 1
   8     4  key_count (<= 256; trimmed to prewarm_max_keys)
  12     4  reserved (zero)
  16     8  generation (last_touch_ns u64)
  24     4  records_crc32 (IEEE CRC-32 over records region)
  28     4  header_crc32 (IEEE CRC-32 over bytes 0..31 with this field zeroed)

Records (key_count * 40 bytes, sorted most-recent first):
   0    32  key_sha256
  32     8  last_used_ns (u64)
```

* Persistence is atomic via the same `.tmp.<pid>.<seq>.nmisa` + `rename` path,
  triggered on store, load hit, prewarm update, eviction, `close`, and the
  explicit `nvmtl_isa_cache_flush_index()`.
* On open, a corrupt or truncated index (bad magic/size/header CRC/records
  CRC) is counted in `corrupt_rejects` and unlinked; a valid-CRC future
  version is counted in `version_mismatches` + `corrupt_rejects` and unlinked.
  Open never fails because of a bad index. If no index keys survive, the
  prewarm list is seeded from the most recent scanned entries.
* `nvmtl_isa_cache_prewarm()` walks the top-`max_items` (0 = configured
  `prewarm_max_keys`) keys in recency order, loads and fully validates each
  entry (same CRC/invariant/key checks as `load`, including recomputing the
  key from the header and matching it to the requested key), invokes the
  caller callback **outside** the cache lock with borrowed `code` and
  `resource_table` pointers, and frees the buffers afterward. Missing files
  are reported (`missing`) and pruned from the index; corrupt/version-mismatch
  entries are quarantined, reported (`rejected`), and pruned.
* `nvmtl_isa_prewarm_report_t` reports `planned`, `loaded`, `missing`,
  `rejected`, `bytes_loaded`.

## 7. Telemetry

`nvmtl_isa_cache_get_stats()` returns a snapshot of:

| Counter | Increment site |
| --- | --- |
| `lookups` | Every `nvmtl_isa_cache_load()` call (valid args) |
| `hits` | Load matched and validated an entry |
| `misses` | Load found no entry at the key path |
| `stores` | Successful atomic store |
| `corrupt_rejects` | Any rejected on-disk entry/index (CRC, truncation, magic, oversize, invariant, symlink, unsafe inode, format/ABI/fingerprint mismatch) |
| `version_mismatches` | Format version, ABI version, GFX IP or compiler fingerprint mismatch |
| `evictions` | LRU quota evictions (bytes or entry count) |
| `prewarm_planned` | Each key planned in a prewarm pass |
| `prewarm_loaded` | Each key validated and loaded during prewarm |
| `tmp_cleaned` | Each stale `.tmp.*.nmisa` regular file removed on open |

## 8. Public API Summary

```c
void nvmtl_isa_cache_config_init(nvmtl_isa_cache_config_t *cfg, const char *cache_dir);
nvmtl_isa_status_t nvmtl_isa_cache_compute_key(const nvmtl_isa_entry_meta_t *meta,
                                               nvmtl_isa_cache_key_t *out_key);
void nvmtl_isa_cache_key_to_hex(const nvmtl_isa_cache_key_t *key, char out_hex[65]);
const char *nvmtl_isa_status_name(nvmtl_isa_status_t status);

nvmtl_isa_status_t nvmtl_isa_cache_open(const nvmtl_isa_cache_config_t *cfg,
                                        nvmtl_isa_cache_t **out_cache);
void nvmtl_isa_cache_close(nvmtl_isa_cache_t *cache);

nvmtl_isa_status_t nvmtl_isa_cache_store(nvmtl_isa_cache_t *cache,
                                         const nvmtl_isa_entry_meta_t *meta,
                                         const uint8_t *code, size_t code_size,
                                         const uint8_t *resource_table,
                                         size_t resource_table_size);

nvmtl_isa_status_t nvmtl_isa_cache_load(nvmtl_isa_cache_t *cache,
                                        const nvmtl_isa_entry_meta_t *expected,
                                        nvmtl_isa_entry_meta_t *out_meta,
                                        uint8_t **out_code, size_t *out_code_size,
                                        uint8_t **out_resources, size_t *out_resource_size);
void nvmtl_isa_cache_free_buffers(uint8_t *code, uint8_t *resources);

nvmtl_isa_status_t nvmtl_isa_cache_prewarm(nvmtl_isa_cache_t *cache,
                                           uint32_t max_items,
                                           nvmtl_isa_prewarm_cb_fn cb,
                                           void *user_ctx,
                                           nvmtl_isa_prewarm_report_t *out_report);
nvmtl_isa_status_t nvmtl_isa_cache_flush_index(nvmtl_isa_cache_t *cache);
void nvmtl_isa_cache_get_stats(nvmtl_isa_cache_t *cache,
                               nvmtl_isa_cache_stats_t *out_stats);
```

`nvmtl_isa_entry_meta_t` carries both the key-preimage fields and the GFX11
program metadata (`rsrc1..4`, `lds_bytes`, `scratch_bytes`,
`spi_ps_input_ena`, `spi_ps_input_addr`, `num_sgprs`, `num_vgprs`, plus
`code_size` / `resource_table_size` populated from the payload lengths).
On lookup, the caller only needs the key-preimage fields valid in `expected`;
program metadata is returned in `out_meta` verbatim from the validated header.
The cache instance is internally mutex-protected (`pthread_mutex_t`).

## 9. Offline Test Suite & Build Verification

`tests/test_native_isa_cache.c` runs entirely on CPU under
`-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all`
using only `mkdtemp` directories cleaned up before exit:

```sh
nice -n 15 make test-native-isa-cache
nice -n 15 make check-nmplugin-compile
```

Coverage includes:

1. Deterministic FIPS SHA-256 key vector and sensitivity to every preimage
   field (ABI version, stage, GFX IP, wave size, flags, IR hash, entry name,
   spec constants, compiler fingerprint).
2. Compute (CS) + Graphics (VS/PS) round-trip store/load verifying exact ISA
   bytes, resource table, `rsrc1..4`, LDS/scratch, `spi_ps_input_*`,
   SGPR/VGPR metadata, zero-length resource tables, and independent CRC-32
   verification of raw on-disk `NMIS` bytes.
3. Bit-flip corruption in header and payload, truncation (mid-payload and
   below header), trailing garbage, bad magic, format-version mismatch,
   ABI/GFX-IP/compiler-fingerprint mismatch, absurd `> 16 MiB` ISA size, and
   invalid GFX11 invariants (Wave64 under Wave32 pin, zero `SPI_PS_INPUT_ENA`
   for PS, ABI/stage mismatch, LDS/SGPR/VGPR bounds, unaligned code); every
   rejected entry is verified unlinked and counted.
4. Symlink attacks: symlinked cache dir, symlinked entry path, and a
   pre-seeded `.tmp.<pid>.1.nmisa` symlink collision all refused without
   following or modifying the outside target; atomic `rename` replaces an
   entry symlink without touching its target.
5. Quota LRU eviction by `max_bytes` (touch A, store D -> evicts B) and by
   `max_entries`, plus oversize-entry refusal with zero leftovers.
6. Stale `.tmp.*.nmisa` cleanup on startup (`tmp_cleaned`), preservation of
   unrelated files and symlinks, and zero temp leftovers on success and on
   rename failure.
7. Atomic prewarm index raw layout/CRC verification, recency ordering, cold
   reopen prewarm callback verification, corrupt-index recovery and slot
   seeding, missing-key pruning, corrupt-entry quarantine during prewarm, and
   `prewarm_max_keys` top-N capping.
8. `fsync_writes = 1` store/load/flush path and invalid-argument/config edges.

`src/nmplugin/build.sh` compiles the module with `-std=c11 -Wall -Wextra -Werror`
and links `nvmtl_native_isa_cache.o` beside the plugin bundle; the module is
standalone and introduces no new dependencies.

## 10. Scope Boundaries & Future Wiring

* **Offline only:** no Metal/Vulkan/IOKit calls and no GPU work; unit tests
  never authorize a hardware acceptance claim.
* **No runtime callers in this PR:** `NVMTLObjects.m`, `nvmtl_vk.c`,
  `nvmtl_native_compute*`, `nvmtl_native_render_*`, `src/vcn/*` and
  `tools/stage3_air_nir_poc/*` are untouched to avoid conflicts with active
  parallel work.
* **Future integration points:** call `nvmtl_isa_cache_load()` in the native
  compute/render compile paths before invoking AIR->NIR->ACO, call
  `nvmtl_isa_cache_store()` on compile success, and run
  `nvmtl_isa_cache_prewarm()` from a low-priority startup queue using the
  returned metadata to stage ISA uploads without recompiling.
