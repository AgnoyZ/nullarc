# Native Metal Indirect Command Buffer (ICB) & Occlusion / Timestamp Query Foundation (Item 190 / P8-5)

This document specifies the standalone pure-C11 GFX11 (`gfx1103` Phoenix / Radeon 780M) Indirect Command Buffer (`MTLIndirectCommandBuffer`) and Hardware Query / Counter Sample Buffer (`MTLVisibilityResultMode` + `MTLCounterSampleBuffer`) engines implemented in:

- `src/nmplugin/nvmtl_native_icb.h` / `src/nmplugin/nvmtl_native_icb.c`
- `src/nmplugin/nvmtl_native_query.h` / `src/nmplugin/nvmtl_native_query.c`
- `tests/test_native_icb_query.c`

Both modules have **zero Vulkan, zero RADV, zero Mesa runtime, zero Objective-C, and zero IOKit dependencies**, and are verified strictly offline under ASan + UBSan.

---

## 1. Indirect Command Buffer Engine (`nvmtl_native_icb.*`)

### 1.1 Descriptor & 16-Byte Aligned Slot Model
`nvmtl_icb_create()` validates `nvmtl_icb_descriptor` fail-closed:
- `command_types`: non-zero subset of `DRAW`, `DRAW_INDEXED`, `CONCURRENT_DISPATCH`, and `CONCURRENT_DISPATCH_THREADS`.
- `max_command_count`: bounded to `1..65536` (`NVMTL_ICB_MAX_COMMANDS`) with overflow-checked `posix_memalign(..., 16, ...)` slot storage.
- Inheritance invariants: when `inherit_buffers == 1`, `max_vertex_buffer_bind_count`, `max_fragment_buffer_bind_count`, and `max_kernel_buffer_bind_count` must all be `0`; bind counts exceeding `NVMTL_ICB_MAX_BUFFER_BINDS` (8) or mismatched with render/compute `command_types` are rejected.
- `nvmtl_icb_cmd_slot` is 16-byte aligned (`_Alignas(16)` with `_Static_assert` checks on stride and alignment) and stores opcode (`EMPTY`, `DRAW`, `DRAW_INDEXED`, `DISPATCH`, `DISPATCH_THREADS`, `DISPATCH_INDIRECT`), optional pipeline reference, bound vertex/fragment/kernel GPUVAs + offsets, draw counts/offsets/index buffer state, or compute workgroup/threadgroup/indirect args state.

### 1.2 Encoding, Range Reset & Redundant State Optimization
- `nvmtl_icb_reset_range(icb, start, count)` enforces overflow-safe bounds checks (`start <= max && count <= max - start`) and zeroes slots back to `EMPTY`.
- `nvmtl_icb_encode_draw()`, `nvmtl_icb_encode_draw_indexed()`, and `nvmtl_icb_encode_dispatch()` are atomic on failure and validate:
  - Command-type bitmask permission (`NVMTL_ICB_ERR_CMD_MASK`).
  - Inheritance contract (`NVMTL_ICB_ERR_INHERIT`): overriding pipeline/buffers when inherited is rejected; omitting pipeline when `!inherit_pipeline_state` is rejected.
  - 48-bit canonical GPUVM VA bounds (`[0, 2^47)` or `[0xFFFF800000000000, 2^64)`), no hole crossing, 256-byte ISA alignment, 4-byte buffer/indirect alignment, and 2-byte (`UINT16`) / 4-byte (`UINT32`) index buffer alignment.
  - GFX11 compute Wave32 interlock (`wave_size` must be `0` or `32`) and threadgroup limits (`tg_size[i] in 1..1024`, product `<= 1024`).
- `nvmtl_icb_optimize_range()` scans `[start, start+count)` across consecutive active slots (ignoring `EMPTY` slots), sets per-slot `opt_flags` (`SKIP_PIPELINE`, `SKIP_VERTEX_BUFFERS`, `SKIP_FRAGMENT_BUFFERS`, `SKIP_KERNEL_BUFFERS`, `SKIP_PRIM_TYPE`, `SKIP_INDEX_TYPE`), and reports elision counts.

### 1.3 GFX11 PM4 Expansion (`nvmtl_icb_emit_pm4_range`)
Before emitting any dword, `nvmtl_icb_emit_pm4_range()` runs a pre-flight validation pass:
- Rejects mixed GFX/Compute commands incompatible with `inherited_state->pass_kind` (`NVMTL_ICB_ERR_MIXED_QUEUE`).
- Verifies inherited pipeline state when `inherit_pipeline_state == 1` and at least one active slot exists.
- Restores `pm4_out->count_dwords` atomically on buffer overflow (`NVMTL_ICB_ERR_OVERFLOW`).

Emitted GFX11 packets align with the existing native PM4 headers:
- **Render draws**:
  - Pipeline changes: `SET_SH_REG` (`0x76`) on `SPI_SHADER_PGM_LO_ES/HI_ES` (`0xB320`/`0xB324`, NGG-VS; never legacy `0xB120`) and `SPI_SHADER_PGM_LO_PS/HI_PS` (`0xB020`/`0xB024`), encoded as `VA >> 8`.
  - Buffer bindings: `SET_SH_REG` (`0x76`) on `SPI_SHADER_USER_DATA_GS_0` (`0xB230`) / `SPI_SHADER_USER_DATA_PS_0` (`0xB030`) only for slots whose effective VA changed.
  - Draw setup: `SET_UCONFIG_REG_INDEX` (`0x7A`, `idx=1`) `VGT_PRIMITIVE_TYPE` (`0x30908`), `SET_UCONFIG_REG` (`0x79`) `GE_INDX_OFFSET` (`0x30928`), `VGT_INSTANCE_BASE_ID` (`0x30968`), `PKT3_NUM_INSTANCES` (`0x2F`).
  - Non-indexed draw: `PKT3_DRAW_INDEX_AUTO` (`0x2D`, 2 payload: `vertex_count`, `DI_SRC_SEL_AUTO_INDEX=2`).
  - Indexed draw: `SET_UCONFIG_REG_INDEX` (`0x7A`, `idx=2`) `VGT_INDEX_TYPE` (`0x3090C`) + `PKT3_DRAW_INDEX_2` (`0x27`, 5 payload: `max_indices`, `ibo_va_lo`, `ibo_va_hi`, `index_count`, `DI_SRC_SEL_DMA=0`).
- **Compute dispatches**:
  - Optional inter-dispatch barrier when `emit_compute_barriers == 1`: `PKT3_EVENT_WRITE` (`CS_PARTIAL_FLUSH`, `0x0407`) + `PKT3_ACQUIRE_MEM` (`GCR_CNTL = 0xC381`).
  - Pipeline / buffer / threadgroup updates: `SET_SH_REG` on `COMPUTE_PGM_LO/HI` (`0xB830`), `COMPUTE_USER_DATA_0` (`0xB900`), `COMPUTE_NUM_THREAD_X/Y/Z` (`0xB81C`).
  - Direct dispatch: `PKT3_DISPATCH_DIRECT` (`0xC0031502`, 4 payload) with `COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN` (plus `PARTIAL_TG_EN` for `CONCURRENT_DISPATCH_THREADS`).
  - Indirect dispatch: `PKT3_DISPATCH_INDIRECT` (`0xC0021602`, 3 payload carrying full 64-bit effective VA; never emits `PKT3_SET_BASE` on MEC).

---

## 2. GFX11 Occlusion Query & Counter Sample Buffer (`nvmtl_native_query.*`)

### 2.1 Multi-RB `ZPASS_DONE` Occlusion Heap (`MTLVisibilityResultMode`)
Phoenix (`gfx1103`, Radeon 780M) has **4 render backends (RBs)** (configurable `1..8`, default `4`, with configurable `active_rb_mask`). Each occlusion query slot occupies `rb_count * 16` bytes (64 bytes for 4 RBs):

```
slot_base + 16*r + 0 : uint64_t rb[r].begin  (bit 63 = hardware valid bit, bits [62:0] = Z-pass count)
slot_base + 16*r + 8 : uint64_t rb[r].end    (bit 63 = hardware valid bit, bits [62:0] = Z-pass count)
```

- **Begin PM4 (`7` dwords)**:
  1. `SET_CONTEXT_REG` (`0x69`) `DB_COUNT_CONTROL` (`0x28004`) = `0x00000382` (`PERFECT_ZPASS_COUNTS=1 | ZPASS_ENABLE=1 | SLICE_EVEN_ENABLE=1 | SLICE_ODD_ENABLE=1`).
  2. `EVENT_WRITE` (`0x46`, 3 payload) `ZPASS_DONE` (`event=1 | index=1 << 8 = 0x0101`) writing `begin_va = slot_base`.
- **End PM4 (`7` dwords)**:
  1. `EVENT_WRITE` (`0x46`, 3 payload) `ZPASS_DONE` (`0x0101`) writing `end_va = slot_base + 8`.
  2. `SET_CONTEXT_REG` (`0x69`) `DB_COUNT_CONTROL` (`0x28004`) = `0x00000000`.
- **Resolution (`nvmtl_occlusion_resolve_slot`)**:
  - Checks bit 63 (`NVMTL_QUERY_ZPASS_VALID_BIT`) on both `begin` and `end` for every enabled RB in `active_rb_mask`. Missing valid bits fail closed with `NVMTL_QUERY_ERR_NOT_READY`.
  - Computes per-RB delta using 63-bit modular subtraction `(end - begin) & 0x7FFFFFFFFFFFFFFFULL` so 63-bit counter wrap-around is exact.
  - Sums across active RBs (saturating on 64-bit sum overflow); returns `total` for `NVMTL_VISIBILITY_COUNTING`, `(total > 0) ? 1 : 0` for `NVMTL_VISIBILITY_BOOLEAN`, and `0` for `NVMTL_VISIBILITY_DISABLED`.

### 2.2 GPU Timestamps & Pipeline Statistics (`MTLCounterSampleBuffer`)
- **Timestamp Sampling PM4 (`8` dwords)**:
  - `PKT3_RELEASE_MEM` (`0xC0064900`) with `w2 = 0x60000000` (`DATA_SEL = 3`, 64-bit GPU clock, `DST_SEL = MEM`, `PWS_ENABLE = 0`):
    - GFX queue: `w1 = 0x00000528` (`BOTTOM_OF_PIPE_TS = 40`, `EVENT_INDEX = 5`).
    - Compute queue: `w1 = 0x0000062F` (`CS_DONE = 47`, `EVENT_INDEX = 6`, zero GCR bits per GFX11 hardware constraint).
- **Pipeline Statistics PM4 (`4` dwords, GFX queue only)**:
  - `PKT3_EVENT_WRITE` (`0x46`, 3 payload) `SAMPLE_PIPELINESTAT` (`event=30 | index=2 << 8 = 0x021E`) targeting `begin_va` (`+0`) or `end_va` (`+88`) within each 176-byte slot pair (`11 x uint64_t` per snapshot). Rejected with `NVMTL_QUERY_ERR_DOMAIN` on compute queues.
- **64-bit Counter Copy Helper (`6` dwords)**:
  - `PKT3_COPY_DATA` (`0xC0044000`, `flags = 0x00110502`: `SRC=MEM_TC_L2(2)`, `DST=MEM(5)`, `COUNT=64BIT`, `WR_CONFIRM=1`) for 8-byte aligned canonical GPUVAs.
- **Overflow-Safe 128-Bit Clock Calibration Math**:
  - `nvmtl_query_ticks_to_ns()` evaluates `floor(((__uint128_t)delta_ticks * 1000000000ULL) / gpu_clock_hz)` (default `100 MHz` on Phoenix `gfx1103`) without 64-bit multiplication overflow, reserving `UINT64_MAX` (`NVMTL_COUNTER_ERROR_VALUE`) for error sentinels.
  - `nvmtl_query_resolve_timestamps()` propagates `NVMTL_COUNTER_ERROR_VALUE` for unsampled (`0`) or sentinel (`UINT64_MAX`) slots and supports optional `(cpu_ns_0, gpu_tick_0)` calibration anchors for both forward and pre-anchor timestamps (failing closed to `NVMTL_COUNTER_ERROR_VALUE` on underflow `< 0` or overflow `>= UINT64_MAX`).

---

## 3. Offline Verification Results

Strictly offline validation (zero live GPU submissions, zero system mutations):

- `nice -n 15 make -j2 test-native-icb-query` (ASan + UBSan, `-std=c11 -Wall -Wextra -Werror`): **163 checks, 0 failures**.
- `nice -n 15 make check-nmplugin-compile`: **OK** (syntax check of `NVMTLDevice.m` + `nvmtl_vk.c` untouched).
- `src/nmplugin/build.sh` staged into a temporary directory: **0 warnings** in `nvmtl_native_icb.c` and `nvmtl_native_query.c`, full bundle link succeeded.
- `python3 .github/scripts/privacy_audit.py --diff origin/main`: **0 violations** (8 changed files scanned, strict diff mode).
