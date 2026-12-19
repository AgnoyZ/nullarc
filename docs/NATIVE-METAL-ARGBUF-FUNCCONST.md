# Native Metal Argument Buffers (Tier 1/2) & Function Constants Specialization (Item 188 / P8-3)

Status: **offline pure-C11 foundation, unit-tested under ASan + UBSan.**
Both modules are standalone and intentionally **not wired into live Objective-C
runtime callers yet** (`NVMTLObjects.m`, `nvmtl_vk.c`, `src/air_nir/*`) so
concurrent Native Metal worktrees stay conflict-free. Zero live GPU work,
kexts, bundles, AuxKC, EFI, NVRAM, `nvrm610.conf`, or `NMTrustList.kext` are
touched by this code or its tests. `kKextBuild` remains `36`.

## 1. Module Inventory

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_argbuf.h` | Tier 1/2 Argument Buffer layout schema, GFX11 SRD slot specs, encoder/residency/telemetry APIs |
| `src/nmplugin/nvmtl_native_argbuf.c` | Pure-C11 layout planner, GFX11 V#/T#/S#/ICB/Pipeline encoder, atomic array-range writer, BO residency validator |
| `src/nmplugin/nvmtl_native_funcconst.h` | `MTLFunctionConstantValues` scalar/vector types, schema declarations, SHA-256 digest & ISA cache-key helpers, predicate evaluator |
| `src/nmplugin/nvmtl_native_funcconst.c` | Pure-C11 sorted specialization table, self-contained FIPS 180-4 SHA-256 canonical serializer, `nvmtl_isa_cache_key_t` builder, dead-branch evaluator |
| `tests/test_native_argbuf_funcconst.c` | Synthetic MIT ASan + UBSan offline verification suite (2,589 checks) |
| `Makefile` | `test-native-argbuf-funcconst` target + entry at the end of `TESTS` |
| `src/nmplugin/build.sh` | Compiles and links `nvmtl_native_argbuf.o` and `nvmtl_native_funcconst.o` |

Zero Vulkan, RADV, Mesa runtime, Objective-C, or IOKit dependencies.

## 2. Argument Buffers (Bindless Tier 1 & Tier 2)

### 2.1 GFX11 RDNA 3 Slot Encodings

Every hardware descriptor reuses the repository's verified GFX11 SRD builders
(`nvmtl_pm4_write_gfx11_buf_desc`, `nvmtl_pm4_write_gfx11_tex2d_linear`,
`nvmtl_pm4_write_gfx11_tex2d_array_linear`, `nvmtl_pm4_write_gfx11_uav_tex_srd`,
and `nvmtl_pm4_write_gfx11_sampler`):

| Field Kind | Slot Size | Alignment | Wire Format (Little-Endian) |
| --- | ---: | ---: | --- |
| `BUFFER` | 32 B | 16 B | `[0..15]` 4-DW GFX11 `SQ_BUF_RSRC_WORD0..3` (`word3 = 0x1003DFAC`); `[16..23]` canonical 64-bit effective GPUVA; `[24..31]` 64-bit effective byte length |
| `TEXTURE` | 32 B | 32 B | `[0..31]` 8-DW GFX11 `SQ_IMG_RSRC_WORD0..7` (2D linear SRV, 2D-Array linear SRV, or writable 2D/2D-Array UAV) |
| `SAMPLER` | 16 B | 16 B | `[0..15]` 4-DW GFX11 `SQ_IMG_SAMP_WORD0..3` |
| `INLINE_CONSTANT` | 1..65,536 B | pow2 in 1..64 B | Packed scalar/vector bytes; trailing stride padding zero-filled |
| `INDIRECT_COMMAND_BUFFER` | 16 B | 16 B | `[0..7]` 16B-aligned canonical 64-bit GPUVA; `[8..11]` `icb_handle`; `[12..15]` `max_commands` |
| `COMPUTE_PIPELINE` / `RENDER_PIPELINE` | 16 B | 16 B | Tier 2 only: `[0..7]` `gpu_resource_id`; `[8..11]` kind tag; `[12..15]` flags |

Fields are sorted canonically by Metal `[[id(N)]]` ascending, overlapping or
duplicate ID ranges are refused (`NVMTL_ARGBUF_ERR_DUPLICATE_ID`), and every
offset/span/total length is overflow-checked.

### 2.2 Tier 1 vs Tier 2 Limits

| Limit | Tier 1 (`NVMTL_ARGBUF_TIER_1`) | Tier 2 (`NVMTL_ARGBUF_TIER_2`) |
| --- | ---: | ---: |
| Buffers | 31 | bounded by total slots |
| Textures | 128 | bounded by total slots |
| Samplers | 16 | bounded by total slots |
| Indirect Command Buffers | 16 | bounded by total slots |
| Compute / Render Pipeline IDs | Rejected (`ERR_TIER_LIMIT`) | Supported |
| Total Slots | 4,096 | 65,536 |
| Encoded Buffer Cap | 256 KiB | 4 MiB default (16 MiB hard cap) |

### 2.3 Fail-Closed Encoding & Residency Contract

1. **Target Slice Guards (`nvmtl_argbuf_encoder_init`)**: requires non-NULL
   target pointer, alignment `>= max(16, layout_alignment)` on CPU pointer,
   byte offset, and effective GPUVA, overflow-safe bounds
   `offset + encoded_length <= dst_size`, and canonical 48-bit GPUVM VA
   (`[1, 2^47)` or `[0xFFFF8000_00000000, 2^64)` with non-zero low 48 bits and
   no canonical-half crossing). Zero-initializes the slice on bind.
2. **Atomic Array Range (`nvmtl_argbuf_set_array_range`)**: validates every
   element in pass 1 before mutating any byte or initialized bit in pass 2,
   preventing torn partial writes.
3. **Residency Validator (`nvmtl_argbuf_validate_residency`)**: tracks a dense
   per-slot initialized bitmap and per-slot `(bo_handle, heap_id)` references.
   Before submission, callers supply the declared `useResource:` BO handle set
   and `useHeap:` heap ID set. Any uninitialized required slot returns
   `NVMTL_ARGBUF_ERR_UNINITIALIZED`, and any referenced BO absent from both
   sets returns `NVMTL_ARGBUF_ERR_RESIDENCY` with exact diagnostic fields in
   `nvmtl_argbuf_residency_report_t`.
4. **Structured Telemetry (`nvmtl_argbuf_telemetry_t`)**: counts layouts built
   (Tier 1/2/rejected), SRDs encoded by kind, and every rejection category
   (OOB, type mismatch, unaligned, invalid VA, invalid SRD, residency missing
   BO, residency uninitialized slot).

## 3. Function Constants Specialization Engine

### 3.1 Supported Metal Types & Schema Validation

Supports all 36 Metal function constant scalar and 2/3/4-component vector types:
`BOOL`, `INT8/16/32`, `UINT8/16/32`, `FLOAT16`, `FLOAT32` and their `x2`, `x3`,
`x4` vector forms across indices `0..65535` (up to 1,024 entries per table).

When created with a shader declaration schema (`nvmtl_funcconst_decl_t[]`), the
table:
- Rejects duplicate indices or duplicate non-empty names.
- Enforces exact index/name membership and strict type/byte-size matching.
- Rejects missing required constants fail-closed (`NVMTL_FUNCCONST_ERR_MISSING_REQ`)
  in both `nvmtl_funcconst_validate_required()` and digest/ISA-key computation.

### 3.2 Canonical Serialization & ISA Cache Key Integration

Assigned constants are maintained strictly sorted by Metal constant index,
making canonical serialization and hashing completely independent of insertion
order:

```
"NMFC-SPEC-V1\0" (13 B)
u32_le(entry_count)
for entry in sorted_by_index:
    u16_le(index)
    u16_le(type)
    u32_le(byte_size)
    canonical_value_bytes[byte_size]
```

Canonicalization normalizes `BOOL` components to `0`/`1`, encodes multi-byte
integers/floats in little-endian order, and canonicalizes IEEE-754 `FLOAT16`
and `FLOAT32` NaN payloads to quiet NaNs (`0x7E00` / `0x7FC00000`).

`nvmtl_funcconst_compute_isa_key()` computes the 256-bit SHA-256 digest over
this canonical stream, copies it into `nvmtl_isa_entry_meta_t.spec_constants_sha256`,
and calls `nvmtl_isa_cache_compute_key()` (`NMIS-KEY-V1`), guaranteeing:
- Identical specialization sets inserted in different orders yield the exact
  same 256-bit `nvmtl_isa_cache_key_t`.
- Distinct specialization values or types never collide in the GFX11 ISA disk
  cache.

### 3.3 Offline Dead-Branch & Active Resource Binding Evaluator

`nvmtl_funcconst_eval_predicates()` evaluates specialization predicates
(`BOOL_TRUE/FALSE`, `EQ/NE/RANGE_I64`, `EQ/RANGE_U64`, `EQ/RANGE_F32`,
`IS_DEFINED`) against a `nvmtl_funcconst_table_t` to compute deterministic
64-bit `active_branch_mask`, `dead_branch_mask`, `active_buffer_mask`,
`active_texture_mask`, and `active_sampler_mask` bitmasks before shader
compilation or dispatch. Incompatible constant types (e.g., vectors or floats
under integer ops) and out-of-range branch bits fail closed with
`NVMTL_FUNCCONST_ERR_PREDICATE`.

## 4. Offline Verification Summary

Executed strictly offline at low CPU priority (`nice -n 15`, `-j2`, zero live
GPU submissions):

1. `nice -n 15 make -j2 test-native-argbuf-funcconst` — **PASS** (`2,589`
   checks, `0` failures, `-fsanitize=address,undefined -fno-sanitize-recover=all
   -Wall -Wextra -Werror`).
2. `nice -n 15 make check-nmplugin-compile` — **PASS** (syntax check of
   `NVMTLDevice.m` + `nvmtl_vk.c`).
3. `src/nmplugin/build.sh` into temporary output directory — **PASS** (`0`
   warnings on all pure-C11 translation units including `nvmtl_native_argbuf.c`
   and `nvmtl_native_funcconst.c`, temp output removed).
4. `python3 -B .github/scripts/privacy_audit.py` — **PASS** (`0` violations).
